#include "app/app.hpp"

#include <shellapi.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <thread>

namespace mask::app {

App* App::activeInstance_ = nullptr;

// =====================================================================================
//  Static OS & Engine Callback Trampolines
// =====================================================================================

void App::OnWatchdogSafeStopStatic(mask::core::SafeStopReason reason) noexcept {
    if (activeInstance_ == nullptr) {
        return;
    }
    App& self = *activeInstance_;
    self.sharedState_.flushAllRequested.store(true, std::memory_order_release);
    self.sharedState_.automationPaused.store(true, std::memory_order_release);
    self.sharedState_.activeLayerMask.store(1U, std::memory_order_release);
    self.activeRuleMask_.store(0ULL, std::memory_order_release);
    self.runActive_ = false;

    self.ruleScheduler_.AbortAllWorkers();
    self.outputHub_.ReleaseAllNeutral();
    (void)mask::hid::NativeHidTransport::Instance().ReleaseAllNeutral();
    self.remapEngine_.ResetStateAndSuppression();
    self.gamepadEngine_.ResetState(0ULL);

    (void)reason;
    self.NotifyUi();
}

void App::OnWatchdogAuxCleanupStatic() noexcept {
    if (activeInstance_ == nullptr) {
        return;
    }
    activeInstance_->remapEngine_.ResetStateAndSuppression();
    activeInstance_->gamepadEngine_.ResetState(0ULL);
}

void App::OnPhysicalDeviceTransitionStatic(
    const uint8_t deviceId[32],
    uint8_t deviceKind,
    uint16_t vk,
    bool isDown,
    uint64_t nowTsc
) noexcept {
    if (activeInstance_ == nullptr) {
        return;
    }
    activeInstance_->remapEngine_.OnPhysicalDeviceTransition(deviceId, deviceKind, vk, isDown, nowTsc);

    if (activeInstance_->recorder_.IsRecording()) {
        // Skip left-clicks over Mask's own focused window so clicking Stop doesn't pollute the chain
        const bool skipOwnUiClick = (vk == VK_LBUTTON) &&
                                    activeInstance_->windowFocused_ &&
                                    activeInstance_->cursorInside_;
        if (!skipOwnUiClick) {
            const uint64_t ticksPerMs = activeInstance_->timingEngine_.NanosecondsToTsc(1'000'000ULL);
            activeInstance_->recorder_.OnInputTransition(
                vk, isDown, 0, 0, 0, nowTsc, static_cast<double>((std::max<uint64_t>)(1ULL, ticksPerMs)));
        }
    }
}

void App::OnTriggerComplexSeqStatic(uint8_t sequenceIndex) noexcept {
    if (activeInstance_ == nullptr) {
        return;
    }
    activeInstance_->seqEngine_.TriggerSequence(sequenceIndex);
}

void App::OnToggleMacroSlotFromSeqStatic(uint8_t slotIndex) noexcept {
    if (activeInstance_ == nullptr) {
        return;
    }
    HWND hwnd = activeInstance_->hwnd_;
    if (hwnd != nullptr && IsWindow(hwnd)) {
        PostMessageW(hwnd, WM_APP_TOGGLE_MACRO_SLOT, static_cast<WPARAM>(slotIndex), 0);
    }
}

void App::OnCommandApprovalStatic(
    uint8_t sequenceIndex,
    uint16_t stepIndex,
    bool isShellCommand,
    const wchar_t* commandText
) noexcept {
    if (activeInstance_ == nullptr) {
        return;
    }
    activeInstance_->QueueCommandApproval(sequenceIndex, stepIndex, isShellCommand, commandText);
}

void App::OnRuntimeBridgeNotifyStatic(
    const mask::runtime::RuntimeBridgeCommand& cmd,
    const char* resolvedText
) noexcept {
    if (activeInstance_ == nullptr) {
        return;
    }
    activeInstance_->QueueBridgeUiNotification(cmd, resolvedText);
}

// =====================================================================================
//  UI Notification, Sound, Toast & Engine Sync
// =====================================================================================

void App::NotifyUi() noexcept {
    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        if (!uiNotifyPending_.exchange(true, std::memory_order_acq_rel)) {
            PostMessageW(hwnd_, WM_APP_ENGINE_STATE, 0, 0);
        }
    }
}

void App::PlayFeedbackTone(bool high) noexcept {
    const DWORD freq = high ? 880U : 520U;
    std::thread([freq]() noexcept {
        (void)Beep(freq, 26U);
    }).detach();
}

void App::ShowToast(HWND hwnd, const wchar_t* message) noexcept {
    if (message == nullptr || message[0] == L'\0') {
        toastText_.clear();
        toastStartTick_ = 0ULL;
    } else {
        toastText_.assign(message);
        toastStartTick_ = GetTickCount64();
    }
    model_.SetToast(message);
    if (hwnd != nullptr && IsWindow(hwnd)) {
        motion_.RequestFrames(0.35f);
        EnsureAnimTimer(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void App::SyncAllEnginesFromModel() noexcept {
    model_.ApplySettings();
    CompileAndPublishActiveGraph();

    // Sync RemapEngine device nicknames & refresh physical device/monitor cache
    if (!model_.workspace.deviceNicknames.empty()) {
        remapEngine_.ApplyDeviceNicknames(
            model_.workspace.deviceNicknames.data(),
            model_.workspace.deviceNicknames.size()
        );
    } else {
        remapEngine_.ApplyDeviceNicknames(nullptr, 0U);
    }
    remapEngine_.RefreshRawInputDevices();
    remapEngine_.RefreshMonitors();
    model_.RefreshDevicesAndMonitors(&remapEngine_);

    // Sync active layer's Gamepad config from published snapshot
    gamepadEngine_.SyncFromActiveLayer(timingEngine_.ReadTsc());

    // Wake conditional/audio/watchdog subsystems cleanly
    pixelEngine_.NotifySnapshotUpdated();
    audioEngine_.NotifySnapshotUpdated();
    if (watchdog_) {
        watchdog_->SetTimeoutMs(model_.settings.watchdogTimeoutMs);
    }
    SyncMonitorBoundsToEngine();

    if (hwnd_ != nullptr) {
        UpdateTrayTooltip(hwnd_);
    }
}

void App::SyncMonitorBoundsToEngine() noexcept {
    controlEpoch_.fetch_add(1ULL, std::memory_order_release);
}

void App::OnForegroundAppChanged(const wchar_t* exeName, const wchar_t* windowTitle) noexcept {
    (void)windowTitle;
    if (exeName != nullptr && exeName[0] != L'\0') {
        sharedState_.SetForegroundExeLower(mask::rules::WideToUtf8(exeName));
    } else {
        sharedState_.SetForegroundExeLower("");
    }

    if (model_.recordingActive || settingsOpen_ || !captureTarget_.IsNone() ||
        eyedropperActive_ || textEdit_.active) {
        return;
    }

    const std::string exeUtf8 = (exeName != nullptr) ? mask::rules::WideToUtf8(exeName) : std::string{};
    if (exeUtf8.empty()) {
        return;
    }
    std::string exeLower = exeUtf8;
    for (char& c : exeLower) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c + ('a' - 'A'));
        }
    }

    for (size_t i = 0U; i < banks_.size(); ++i) {
        const auto& bank = banks_[i].Data().bank;
        if (!bank.autoSwitch || bank.autoSwitchExe.empty()) {
            continue;
        }
        std::string target = bank.autoSwitchExe;
        for (char& c : target) {
            if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c + ('a' - 'A'));
            }
        }
        if (exeLower == target || exeLower.find(target) != std::string::npos) {
            if (static_cast<int>(i) != bankIndex_) {
                SwitchToBank(hwnd_, static_cast<int>(i));
                wchar_t msg[128]{};
                const std::wstring wname = mask::rules::Utf8ToWide(bank.name);
                swprintf_s(msg, L"Switched to %ls", wname.empty() ? L"bank" : wname.c_str());
                ShowToast(hwnd_, msg);
            }
            return;
        }
    }
}

void App::StopEverythingRunning() noexcept {
    sharedState_.flushAllRequested.store(true, std::memory_order_release);
    sharedState_.activeLayerMask.store(1U, std::memory_order_release);
    sharedState_.radialMenuVisible.store(false, std::memory_order_release);
    activeRuleMask_.store(0ULL, std::memory_order_release);
    controlEpoch_.fetch_add(1ULL, std::memory_order_release);

    if (model_.recordingActive) {
        recorder_.DiscardRecording();
        model_.recordingActive  = false;
        model_.recordingRuleIdx = -1;
    }
    if (eyedropperActive_) {
        CancelTriggerEyedropper(hwnd_);
    }

    gamepadEngine_.ResetState(0ULL);
    remapEngine_.ResetStateAndSuppression();
    ruleScheduler_.AbortAllWorkers();
    outputHub_.ReleaseAllNeutral();
    (void)mask::hid::NativeHidTransport::Instance().ReleaseAllNeutral();
    {
        int unusedSlice = -1;
        (void)radialOverlay_.HideAndCommit(unusedSlice);
    }

    if (hwnd_ != nullptr) {
        UpdateTrayTooltip(hwnd_);
    }
}

void App::UpdateTriggerSuppression() noexcept {
    const bool typingInMask = windowFocused_ && textEdit_.active;
    sharedState_.suppressTriggers.store(
        typingInMask && model_.settings.suppressWhileTypingInApp,
        std::memory_order_release);

    if (eyedropperActive_) {
        uint64_t word0 = sharedState_.watchedVkBits[0].load(std::memory_order_acquire);
        word0 |= (1ULL << VK_LBUTTON);
        sharedState_.watchedVkBits[0].store(word0, std::memory_order_release);
    } else {
        model_.PublishWatchedKeys();
    }
}

// =====================================================================================
//  Native C++23 UMDF2 Transport Startup Worker (Off UI Thread)
// =====================================================================================

void App::StartOutputWorker() noexcept {
    if (outputWorkerBusy_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (outputWorker_.joinable()) {
        outputWorker_.join();
    }

    model_.outputState = OutputState::Starting;
    wcscpy_s(model_.outputMessage, L"Initializing native C++23 UMDF2 HID transport...");
    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    const std::wstring mouseProf = model_.mouseProfileId;
    const std::wstring kbProf    = model_.keyboardProfileId;
    const std::wstring gpProf    = (_wcsicmp(model_.gamepadProfileId, L"none") == 0)
        ? L""
        : std::wstring(model_.gamepadProfileId);

    outputWorker_ = std::thread([this, mouseProf, kbProf, gpProf]() noexcept {
        auto& transport = mask::hid::NativeHidTransport::Instance();
        transport.SetTscFrequencyHz(timingEngine_.GetTscFrequencyHz()); // measured once, at startup
        const bool ok = transport.InitializeLiveHardware(
            mouseProf.c_str(),
            kbProf.c_str(),
            gpProf.empty() ? nullptr : gpProf.c_str()
        );

        mask::hid::NativeHidTelemetry telem{};
        transport.QueryTelemetry(telem);

        OutputState outSt = OutputState::Unavailable;
        if (telem.controllersLive) {
            outSt = OutputState::Ready;
        } else if (!telem.elevated) {
            outSt = OutputState::NeedsAdmin;
        } else if (!telem.driverInstalled) {
            outSt = OutputState::Unavailable;
        } else {
            outSt = ok ? OutputState::NotResponding : OutputState::Unavailable;
        }

        // Register virtual mouse & keyboard VID/PIDs so GameInput ignores loopback synthetic devices.
        // Do NOT register Xbox 360 0x045E:0x028E (physical Xbox 360 controllers share it).
        if (telem.controllersLive) {
            uint16_t mVid = 0U, mPid = 0U, kVid = 0U, kPid = 0U, gVid = 0U, gPid = 0U;
            transport.GetActiveHardwareIds(mVid, mPid, kVid, kPid, &gVid, &gPid);
            if (mVid != 0U && mPid != 0U) {
                mask::input::RegisterVirtualDeviceVidPid(mVid, mPid);
            }
            if (kVid != 0U && kPid != 0U) {
                mask::input::RegisterVirtualDeviceVidPid(kVid, kPid);
            }
        }

        model_.outputState         = outSt;
        model_.driverInstalled     = telem.driverInstalled;
        model_.processElevated     = telem.elevated;
        model_.deliversEveryReport = telem.deliversEveryReport;
        model_.releasesOnExit      = telem.releasesOnExit;
        model_.mouseTransportIdx   = telem.mouseTransportIdx;
        model_.kbTransportIdx      = telem.kbTransportIdx;
        model_.gamepadTransportIdx = telem.gamepadTransportIdx;

        const wchar_t* lastMsg = transport.GetLastStatusMessage();
        if (lastMsg != nullptr && lastMsg[0] != L'\0') {
            wcsncpy_s(model_.outputMessage, lastMsg, _TRUNCATE);
        } else {
            switch (outSt) {
                case OutputState::Ready:
                    wcscpy_s(model_.outputMessage, L"Native UMDF2 virtual mouse, keyboard & gamepad active.");
                    break;
                case OutputState::NeedsAdmin:
                    wcscpy_s(model_.outputMessage, L"Run as Administrator to activate live UMDF2 virtual HID hardware (Loopback active).");
                    break;
                case OutputState::Unavailable:
                    wcscpy_s(model_.outputMessage, L"UMDF2 driver not deployed. Click Fix / Provision or install driver.");
                    break;
                default:
                    wcscpy_s(model_.outputMessage, L"UMDF2 transport did not respond within timeout.");
                    break;
            }
        }

        outputWorkerBusy_.store(false, std::memory_order_release);
        if (hwnd_ != nullptr && IsWindow(hwnd_)) {
            PostMessageW(hwnd_, WM_APP_OUTPUT_STATE, static_cast<WPARAM>(outSt), 0);
        }
    });
}

void App::RestartAsAdministrator(HWND hwnd) noexcept {
    (void)SaveAllBanksAndSettings();

    wchar_t exePath[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath))) == 0U) {
        ShowToast(hwnd, L"Unable to locate MaskEngine.exe path for elevation.");
        return;
    }

    mask::hid::NativeHidTransport::Instance().Shutdown(false);

    SHELLEXECUTEINFOW sei{};
    sei.cbSize       = sizeof(sei);
    sei.fMask        = SEE_MASK_NOCLOSEPROCESS;
    sei.hwnd         = hwnd;
    sei.lpVerb       = L"runas";
    sei.lpFile       = exePath;
    std::wstring params = L"--relaunched";
    if (const wchar_t* dir = AppModel::DataDirOverride(); dir[0] != L'\0') {
        params += L" --data-dir \"" + std::wstring(dir) + L"\"";
    }
    sei.lpParameters = params.c_str();
    sei.nShow        = SW_SHOWNORMAL;

    if (ShellExecuteExW(&sei)) {
        if (sei.hProcess != nullptr) {
            CloseHandle(sei.hProcess);
        }
        if (hwnd != nullptr && IsWindow(hwnd)) {
            DestroyWindow(hwnd);
        }
    } else {
        const DWORD err = GetLastError();
        if (err == ERROR_CANCELLED) {
            ShowToast(hwnd, L"Elevation cancelled \u2014 continuing in Simulate/Loopback mode.");
        } else {
            wchar_t msg[128]{};
            swprintf_s(msg, L"Failed to restart as Administrator (Win32 %lu).", err);
            ShowToast(hwnd, msg);
        }
        StartOutputWorker();
    }
}

// =====================================================================================
//  Clipboard Helpers
// =====================================================================================

void App::CopyTextToClipboard(HWND hwnd, std::wstring_view text) noexcept {
    if (!OpenClipboard(hwnd)) {
        return;
    }
    EmptyClipboard();
    const size_t bytes = (text.size() + 1U) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hMem != nullptr) {
        auto* dst = static_cast<wchar_t*>(GlobalLock(hMem));
        if (dst != nullptr) {
            if (!text.empty()) {
                std::memcpy(dst, text.data(), text.size() * sizeof(wchar_t));
            }
            dst[text.size()] = L'\0';
            GlobalUnlock(hMem);
            if (SetClipboardData(CF_UNICODETEXT, hMem) == nullptr) {
                GlobalFree(hMem);
            }
        } else {
            GlobalFree(hMem);
        }
    }
    CloseClipboard();
}

std::wstring App::ReadTextFromClipboard() noexcept {
    std::wstring result;
    if (!OpenClipboard(hwnd_)) {
        return result;
    }
    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
    if (hData != nullptr) {
        const auto* ptr = static_cast<const wchar_t*>(GlobalLock(hData));
        if (ptr != nullptr) {
            result.assign(ptr);
            GlobalUnlock(hData);
        }
    }
    CloseClipboard();
    return result;
}

} // namespace mask::app
