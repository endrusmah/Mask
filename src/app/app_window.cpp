// Window lifecycle, D2D monochrome frame rendering, UiFrame assembly, idle-0% timer
// gating, and approval/bridge cross-thread mailboxes for mask::app::App.

#include "app/app.hpp"

#include <wtsapi32.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace mask::app {

namespace {

[[nodiscard]] double QueryClockSec() noexcept {
    static const double kInvFreq = []() noexcept -> double {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        return (freq.QuadPart > 0) ? (1.0 / static_cast<double>(freq.QuadPart)) : 0.0;
    }();
    LARGE_INTEGER cnt{};
    QueryPerformanceCounter(&cnt);
    return static_cast<double>(cnt.QuadPart) * kInvFreq;
}

[[nodiscard]] mask::ui::ThemeMode ActiveTheme(const mask::settings::AppSettings& s) noexcept {
    return (s.accentPreset == 1U) ? mask::ui::ThemeMode::Paper : mask::ui::ThemeMode::Obsidian;
}

[[nodiscard]] mask::ui::MotionQuality ActiveMotionQuality(const mask::settings::AppSettings& s) noexcept {
    if (s.animationQuality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        return mask::ui::MotionQuality::Off;
    }
    if (s.reducedMotion || s.animationQuality == static_cast<uint8_t>(mask::settings::AnimationQuality::Reduced)) {
        return mask::ui::MotionQuality::Reduced;
    }
    return mask::ui::MotionQuality::Full;
}

} // namespace

// =====================================================================================
//  Top-Level Entry & Lifecycle
// =====================================================================================

int App::Run(const LaunchOptions& opts) noexcept {
    activeInstance_ = this;

    int rc = 1;
    if (opts.selfTest) {
        rc = RunSelfTest();
    } else if (opts.bench) {
        rc = opts.benchRing ? (mask::hid::NativeHidTransport::RunRingBenchmark() ? 0 : 1)
            : opts.probeDelivery ? RunDeliveryProbe(opts.probeSimulated) : opts.benchLatency ? RunLatencyBenchmark() : RunBenchmark();
    } else {
        rc = RunGuiLoop(opts);
    }

    activeInstance_ = nullptr;
    return rc;
}

int App::RunGuiLoop(const LaunchOptions& opts) noexcept {
    if (mask::input::GameInputGlobalContext::engineWakeEvent == nullptr) {
        mask::input::GameInputGlobalContext::engineWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (mask::input::GameInputGlobalContext::outputWakeEvent == nullptr) {
        mask::input::GameInputGlobalContext::outputWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (mask::input::GameInputGlobalContext::watchdogWakeEvent == nullptr) {
        mask::input::GameInputGlobalContext::watchdogWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    // 1. Load Settings + 3 node-graph banks (with one-way legacy workspace migration on first run)
    (void)model_.LoadSettingsFromDisk();
    sharedState_.simulateOnly.store(model_.settings.simulateOnlyDefault, std::memory_order_release);
    sharedState_.inspectorEnabled.store(false, std::memory_order_release);
    sharedState_.automationPaused.store(true, std::memory_order_release);
    runActive_ = false;

    const int loadStatus = LoadGraphBanksFromDisk();
    model_.ApplySettings();
    mask::hid::NativeHidTransport::Instance().SetWindowsInput(model_.settings.windowsInput != 0U);
    CompileAndPublishActiveGraph();

    // 2. Register window class
    const HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_DBLCLKS;
    wc.lpfnWndProc   = &App::MainWindowProc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&wc)) {
        if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return 1;
        }
    }

    // 3. Determine initial DPI & window bounds
    const HDC screenDc = GetDC(nullptr);
    const UINT initialDpi = (screenDc != nullptr)
        ? static_cast<UINT>(GetDeviceCaps(screenDc, LOGPIXELSX))
        : 96U;
    if (screenDc != nullptr) {
        ReleaseDC(nullptr, screenDc);
    }
    const float dpiScale = static_cast<float>((std::max)(96U, initialDpi)) / 96.0f;

    int winW = static_cast<int>(std::lround(kDefaultWidthDip * dpiScale));
    int winH = static_cast<int>(std::lround(kDefaultHeightDip * dpiScale));
    int winX = CW_USEDEFAULT;
    int winY = CW_USEDEFAULT;

    // -1 means nothing was saved yet: the stored size is a raw-pixel default that ignores DPI.
    if (model_.settings.rememberWindowBounds &&
        model_.settings.windowX != -1 && model_.settings.windowY != -1 &&
        model_.settings.windowW >= static_cast<int>(kMinWidthDip) &&
        model_.settings.windowH >= static_cast<int>(kMinHeightDip)) {
        winW = model_.settings.windowW;
        winH = model_.settings.windowH;
        if (model_.settings.windowX != -1 && model_.settings.windowY != -1) {
            POINT testPt{ model_.settings.windowX + winW / 2, model_.settings.windowY + 32 };
            HMONITOR mon = MonitorFromPoint(testPt, MONITOR_DEFAULTTONULL);
            if (mon != nullptr) {
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (GetMonitorInfoW(mon, &mi)) {
                    const int maxW = mi.rcWork.right - mi.rcWork.left;
                    const int maxH = mi.rcWork.bottom - mi.rcWork.top;
                    winW = (std::min)(winW, maxW);
                    winH = (std::min)(winH, maxH);
                    winX = std::clamp<int>(model_.settings.windowX, mi.rcWork.left, mi.rcWork.right - winW);
                    winY = std::clamp<int>(model_.settings.windowY, mi.rcWork.top, mi.rcWork.bottom - winH);
                }
            }
        }
    }
    if (winX == CW_USEDEFAULT) {
        RECT wa{};
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0U, &wa, 0U)) {
            winW = (std::min)(winW, static_cast<int>(wa.right - wa.left));
            winH = (std::min)(winH, static_cast<int>(wa.bottom - wa.top));
            winX = wa.left + ((wa.right - wa.left) - winW) / 2;
            winY = wa.top + ((wa.bottom - wa.top) - winH) / 2;
        }
    }

    HWND hwnd = CreateWindowExW(
        WS_EX_APPWINDOW,
        kWindowClass,
        kWindowTitle,
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        winX, winY, winW, winH,
        nullptr,
        nullptr,
        hInst,
        this
    );
    if (hwnd == nullptr) {
        return 1;
    }
    hwnd_ = hwnd;

    RefreshAppIcons(hwnd);
    ApplyWin11Chrome(hwnd);
    ApplyAlwaysOnTop(hwnd);
    (void)WTSRegisterSessionNotification(hwnd, NOTIFY_FOR_THIS_SESSION);

    // 4. Initialize D3D11 / DXGI Flip-Model / Direct2D 1.1 monochrome renderer
    if (!canvas_.Initialize(hwnd)) {
        MessageBoxW(hwnd, L"Failed to initialize graphics.", L"Mask", MB_ICONERROR | MB_OK);
        WTSUnRegisterSessionNotification(hwnd);
        DestroyWindow(hwnd);
        return 1;
    }
    canvas_.SetDpi(static_cast<float>((std::max)(96U, static_cast<UINT>(GetDpiForWindow(hwnd)))));
    canvas_.SetUiScale(static_cast<float>(model_.settings.uiScalePct) / 100.0f);
    frameStartSec_ = QueryClockSec();
    lastFrameSec_  = frameStartSec_;

    // 5. Start runtime subsystems
    sharedState_.engineRunning.store(true, std::memory_order_release);
    pixelEngine_.SetSnapshotHolder(&snapshotHolder_);
    pixelEngine_.Start();

    audioEngine_.SetSnapshotHolder(&snapshotHolder_);
    audioEngine_.Start();

    remapEngine_.SetSnapshotHolder(&snapshotHolder_);
    remapEngine_.Start();

    gamepadEngine_.SetSnapshotHolder(&snapshotHolder_);
    gamepadEngine_.SetDispatcher(nullptr);
    gamepadEngine_.SyncFromActiveLayer(timingEngine_.ReadTsc());

    seqEngine_.SetSnapshotHolder(&snapshotHolder_);
    seqEngine_.SetCommandApprovalCallback(&App::OnCommandApprovalStatic);
    seqEngine_.SetBridgeNotifyCallback(&App::OnRuntimeBridgeNotifyStatic);
    seqEngine_.Start();

    radialOverlay_.SetReducedMotion(model_.settings.reducedMotion);

    watchdog_ = std::make_unique<mask::safety::Watchdog>(
        sharedState_,
        &App::OnWatchdogSafeStopStatic,
        model_.settings.watchdogTimeoutMs
    );
    watchdog_->SetAuxCleanupCallback(&App::OnWatchdogAuxCleanupStatic);

    // 6. Start worker threads
    std::atomic<bool> engReady{false};
    std::atomic<bool> inReady{false};
    engineThread_    = std::thread([this, &engReady]() noexcept { EngineThreadMain(false, &engReady); });
    gameInputThread_ = std::thread([this, &inReady]() noexcept { GameInputThreadMain(&inReady); });
    watchdog_->Start();

    StartOutputWorker();

    (void)appSwitcher_.Start(hwnd, [this](const wchar_t* exe, const wchar_t* title) noexcept {
        OnForegroundAppChanged(exe, title);
    });

    model_.RefreshDevicesAndMonitors(&remapEngine_);
    model_.RefreshRunningApps(hwnd);
    SyncMonitorBoundsToEngine();

    // 7. Show or tray-hide window
    if (opts.startMinimized || model_.settings.startMinimized) {
        HideToTray(hwnd);
    } else {
        if (model_.settings.minimizeToTray) {
            AddTrayIcon(hwnd);
        }
        const bool devState = !opts.uiState.empty() && !opts.dataDir.empty();
        if (devState) {
            ApplyDevUiState(hwnd, opts.uiState);
        }
        ShowWindow(hwnd, devState ? SW_SHOWNOACTIVATE : SW_SHOWNORMAL);
        UpdateWindow(hwnd);
        windowFocused_ = (GetForegroundWindow() == hwnd);
        UpdateUiTimerCadence(hwnd);
        EnsureAnimTimer(hwnd);
    }

    if (loadStatus == 3) {
        ShowToast(hwnd, L"Migrated previous flows into banks");
    }

    // 8. Standard Win32 message loop
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0U, 0U) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // 9. Deterministic teardown
    appSwitcher_.Stop();
    radialOverlay_.Shutdown();
    if (model_.recordingActive) {
        recorder_.DiscardRecording();
        model_.recordingActive = false;
    }

    sharedState_.engineRunning.store(false, std::memory_order_release);
    sharedState_.engineWakeSeq.fetch_add(1U, std::memory_order_release);

    if (HANDLE ew = mask::input::GameInputGlobalContext::engineWakeEvent)   SetEvent(ew);
    if (HANDLE ow = mask::input::GameInputGlobalContext::outputWakeEvent)   SetEvent(ow);
    if (HANDLE ww = mask::input::GameInputGlobalContext::watchdogWakeEvent) SetEvent(ww);

    if (gameInputThread_.joinable()) gameInputThread_.join();
    if (engineThread_.joinable())    engineThread_.join();
    if (outputWorker_.joinable())    outputWorker_.join();

    if (watchdog_) {
        watchdog_->Stop(true);
        watchdog_.reset();
    }
    seqEngine_.Stop();
    remapEngine_.Stop();
    audioEngine_.Stop();
    pixelEngine_.Stop();

    mask::hid::NativeHidTransport::Instance().Shutdown(false);
    RemoveTrayIcon(hwnd);
    WTSUnRegisterSessionNotification(hwnd);
    canvas_.Shutdown();
    DestroyAppIcons();
    hwnd_ = nullptr;

    return static_cast<int>(msg.wParam);
}

// =====================================================================================
//  Rendering & UiFrame Assembly
// =====================================================================================

mask::ui::UiFrame App::BuildUiFrame(HWND hwnd, float nowSec, float dtSec) noexcept {
    mask::ui::UiFrame f{};
    f.doc     = &ActiveDoc();
    f.compile = &compileResult_;
    f.selectedNodes = selectedNodes_;
    f.selectedLink  = selectedLink_;
    if (!selectedNodes_.empty()) {
        f.inspectorMode = mask::ui::InspectorMode::Node;
    } else if (selectedLink_ != mask::graph::kInvalidLink) {
        f.inspectorMode = mask::ui::InspectorMode::Link;
    } else {
        f.inspectorMode = mask::ui::InspectorMode::Profile;
    }
    f.bankIndex = bankIndex_;
    for (size_t i = 0U; i < mask::graph::kBankCount; ++i) {
        const std::wstring w = mask::rules::Utf8ToWide(banks_[i].Data().bank.name);
        if (!w.empty()) {
            f.bankNames[i] = w;
        } else {
            wchar_t buf[16]{};
            swprintf_s(buf, L"Profile %zu", i + 1U);
            f.bankNames[i] = buf;
        }
    }

    f.settings = &model_.settings;
    f.theme    = ActiveTheme(model_.settings);
    f.pal      = &mask::ui::Palette(f.theme);
    f.motion   = ActiveMotionQuality(model_.settings);

    const bool paused = sharedState_.automationPaused.load(std::memory_order_acquire);
    f.runState = runActive_
        ? (paused ? mask::ui::RunState::Paused : mask::ui::RunState::Running)
        : mask::ui::RunState::Ready;

    switch (model_.outputState) {
        case OutputState::Ready:      f.hardware = mask::ui::HardwareState::Connected; break;
        case OutputState::NeedsAdmin: f.hardware = mask::ui::HardwareState::AdminRequired; break;
        case OutputState::Starting:   f.hardware = mask::ui::HardwareState::Starting; break;
        default:                      f.hardware = mask::ui::HardwareState::Disconnected; break;
    }
    f.windowsInput = model_.settings.windowsInput != 0U;
    if (f.windowsInput && f.hardware != mask::ui::HardwareState::Starting) {
        f.hardware = mask::ui::HardwareState::Connected;
    }
    f.elevated          = model_.processElevated;
    f.triggersActivated = sharedState_.graphTelemetry.triggerActivations.load(std::memory_order_relaxed);
    f.activeInstances   = sharedState_.graphTelemetry.activeInstances.load(std::memory_order_relaxed);
    f.telemetry         = &sharedState_.graphTelemetry;
    f.nowTsc            = timingEngine_.ReadTsc();
    f.tscFreq           = (std::max<uint64_t>)(1ULL, timingEngine_.GetTscFrequencyHz());
    f.panicLabel        = L"Left Ctrl + Right Ctrl + Esc";
    f.clicks            = clicks_;
    f.keys              = keys_;
    f.pauseLabel        = mask::graph::KeyDisplayName(model_.settings.pauseHotkeyVk);

    if (!toastText_.empty() && toastStartTick_ != 0ULL) {
        const ULONGLONG age = GetTickCount64() - toastStartTick_;
        if (age < kToastLifetimeMs) {
            f.toast = toastText_;
            if (age > kToastLifetimeMs - 350ULL) {
                f.toastAlpha = static_cast<float>(kToastLifetimeMs - age) / 350.0f;
                motion_.RequestFrames(0.10f);
            } else {
                f.toastAlpha = 1.0f;
            }
        } else {
            toastText_.clear();
            toastStartTick_ = 0ULL;
        }
    }

    f.monitors.reserve(static_cast<size_t>((std::max)(0, model_.monitorCount)));
    for (int i = 0; i < model_.monitorCount; ++i) {
        const auto& m = model_.monitors[static_cast<size_t>(i)];
        mask::ui::MonitorLabel ml{};
        wchar_t label[64]{};
        swprintf_s(label, L"Monitor %d  %dx%d", i + 1, m.right - m.left, m.bottom - m.top);
        ml.label  = label;
        ml.bounds = RECT{m.left, m.top, m.right, m.bottom};
        f.monitors.push_back(std::move(ml));
    }

    f.devices.reserve(static_cast<size_t>((std::max)(0, model_.physicalDeviceCount)));
    for (int i = 0; i < model_.physicalDeviceCount; ++i) {
        const auto& d = model_.physicalDevices[static_cast<size_t>(i)];
        mask::ui::DeviceLabel dl{};
        dl.label = (d.nickname[0] != L'\0') ? d.nickname
                 : ((d.displayName[0] != L'\0') ? d.displayName : L"Device");
        dl.id    = d.deviceIdHex;
        f.devices.push_back(std::move(dl));
    }

    f.loupe            = loupeSample_;
    f.eyedropperActive = eyedropperActive_;

    f.cursorX      = cursorDipX_;
    f.cursorY      = cursorDipY_;
    f.cursorInside = cursorInside_;
    f.mouseDown    = leftMouseDown_;
    f.hovered      = hoveredCmd_;
    f.pressed      = pressedCmd_;
    f.textEdit     = textEdit_;
    f.captureTarget = captureTarget_;
    f.dropdown     = dropdown_;

    f.settingsOpen        = settingsOpen_;
    f.settingsTab         = settingsTab_;
    f.diagnosticsExpanded = diagnosticsExpanded_;
    f.diagnosticsText     = diagnosticsText_;
    f.inspectorScroll     = inspectorScroll_;
    f.settingsScroll      = settingsScroll_;

    f.timeSec   = nowSec;
    f.dtSec     = dtSec;
    f.maximized = (hwnd != nullptr) && (IsZoomed(hwnd) != FALSE);

    RECT cli{};
    if (hwnd != nullptr && GetClientRect(hwnd, &cli)) {
        const float effScale = (std::max)(0.5f, canvas_.EffectiveScale());
        f.windowW = static_cast<float>((std::max)(1L, cli.right - cli.left)) / effScale;
        f.windowH = static_cast<float>((std::max)(1L, cli.bottom - cli.top)) / effScale;
    }
    return f;
}

void App::RefreshDeliveryCounts() noexcept {
    const auto copy = [](const mask::core::LaneDelivery& d) {
        return mask::ui::DeliveryLane{d.sent, d.confirmable, d.confirmed, d.lost, d.rejected, d.confirmationAvailable};
    };
    const mask::core::DeliveryStats stats = mask::hid::NativeHidTransport::Instance().QueryDeliveryStats();
    clicks_ = copy(stats.mouse);
    keys_ = copy(stats.keyboard);
}

void App::RenderFrame(HWND hwnd) noexcept {
    if (hwnd == nullptr || hiddenToTray_ || IsIconic(hwnd)) {
        return;
    }
    if (canvas_.IsOccluded()) {
        occludedSkip_ = true; // Nothing of the window is visible; OnUiTimer repaints once it is
        return;
    }
    RefreshDeliveryCounts();
    RECT cli{};
    if (!GetClientRect(hwnd, &cli)) {
        return;
    }
    const UINT pxW = static_cast<UINT>((std::max)(1L, cli.right - cli.left));
    const UINT pxH = static_cast<UINT>((std::max)(1L, cli.bottom - cli.top));
    const float dpi = (devDpi_ > 0.0f)
        ? devDpi_
        : static_cast<float>((std::max)(96U, static_cast<UINT>(GetDpiForWindow(hwnd))));

    const double nowAbs = QueryClockSec();
    const float nowSec = static_cast<float>(nowAbs - frameStartSec_);
    const float dtSec  = std::clamp(static_cast<float>(nowAbs - lastFrameSec_), 1.0f / 240.0f, 0.05f);
    lastFrameSec_ = nowAbs;

    if (IsLoupeActive()) {
        UpdateLoupeSample();
    } else {
        loupeSample_.valid = false;
    }

    const mask::ui::ThemeMode theme = ActiveTheme(model_.settings);
    const mask::ui::MonoPalette& pal = mask::ui::Palette(theme);
    // Without focus no animation frames follow, so changes jump straight to their end state.
    const mask::ui::MotionQuality mq = windowFocused_ ? ActiveMotionQuality(model_.settings) : mask::ui::MotionQuality::Off;

    if (!canvas_.BeginFrameMono(hwnd, pxW, pxH, dpi, pal.canvasBg)) {
        return;
    }

    motion_.BeginFrame(dtSec, mq);
    hits_.Clear();

    shellState_.zoomPct = static_cast<int>(std::lround(std::clamp(canvasState_.zoom, 0.25f, 2.5f) * 100.0f));
    mask::ui::UiFrame frame = BuildUiFrame(hwnd, nowSec, dtSec);
    ApplyDevLook(frame);
    lastLayout_ = mask::ui::ComputeShellLayout(frame, shellState_, motion_);
    if (fitPending_) {
        fitPending_ = false;
        FitCanvasToView(canvasState_, ActiveDoc(), lastLayout_.canvasBody, false, {});
        if (frame.timeSec < 1.0f) {
            canvasState_.camX = canvasState_.targetCamX; // First frame: no fly-in
            canvasState_.camY = canvasState_.targetCamY;
            canvasState_.zoom = canvasState_.targetZoom;
        }
    }

    mask::ui::ViewCtx ctx{canvas_, frame, hits_, motion_, pal};
    mask::ui::RenderShellChrome(ctx, shellState_, lastLayout_);
    mask::ui::RenderCanvas(ctx, canvasState_, lastLayout_.canvasBody);
    mask::ui::RenderShellOverlays(ctx, shellState_, lastLayout_);

    (void)canvas_.EndFrame(true);

    // Track whether live telemetry or loupe requires continuous animation frames.
    const bool triggersChanged = (frame.triggersActivated != lastObservedTriggers_);
    lastObservedTriggers_  = frame.triggersActivated;
    lastObservedInstances_ = frame.activeInstances;
    lastFrameTelemetryActive_ = (frame.activeInstances > 0U) || triggersChanged;

    EnsureAnimTimer(hwnd);
}

// =====================================================================================
//  Timers (0% Idle CPU Gating)
// =====================================================================================

void App::EnsureAnimTimer(HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return;
    }
    const bool visible = !hiddenToTray_ && !IsIconic(hwnd);
    const bool active  = visible && windowFocused_ &&
        (motion_.NeedsFrame() || IsLoupeActive() || lastFrameTelemetryActive_ ||
         textEdit_.active || eyedropperActive_);

    if (active && !animTimerActive_) {
        animTimerActive_ = (SetTimer(hwnd, kAnimTimerId, kAnimIntervalMs, nullptr) != 0);
    } else if (!active && animTimerActive_) {
        KillTimer(hwnd, kAnimTimerId);
        animTimerActive_ = false;
    }
}

void App::UpdateUiTimerCadence(HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return;
    }
    const UINT wantMs = (hiddenToTray_ || IsIconic(hwnd))
        ? 0U
        : ((windowFocused_ || !model_.settings.lowResourceWhenUnfocused)
            ? kUiFocusedIntervalMs
            : kUiBackgroundIntervalMs);
    if (wantMs == uiTimerMs_) {
        return;
    }
    if (uiTimerMs_ != 0U) {
        KillTimer(hwnd, kUiTimerId);
    }
    uiTimerMs_ = wantMs;
    if (wantMs != 0U) {
        (void)SetTimer(hwnd, kUiTimerId, wantMs, nullptr);
    }
}

void App::OnAnimTimer(HWND hwnd) noexcept {
    if (hiddenToTray_ || IsIconic(hwnd) || !windowFocused_) {
        KillTimer(hwnd, kAnimTimerId);
        animTimerActive_ = false;
        return;
    }
    const bool wantsFrame = motion_.NeedsFrame() || IsLoupeActive() || lastFrameTelemetryActive_ ||
                            textEdit_.active || eyedropperActive_;
    if (!wantsFrame) {
        KillTimer(hwnd, kAnimTimerId);
        animTimerActive_ = false;
        return;
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

void App::OnUiTimer(HWND hwnd) noexcept {
    bool needsPaint = false;

    if (occludedSkip_ && !canvas_.IsOccluded()) {
        occludedSkip_ = false;
        needsPaint = true;
    }
    if (runActive_ || clicks_.sent + keys_.sent > 0U) { // The delivery result keeps settling for a moment after a flow ends
        const mask::ui::DeliveryLane clicks = clicks_;
        const mask::ui::DeliveryLane keys = keys_;
        RefreshDeliveryCounts();
        needsPaint = needsPaint || clicks != clicks_ || keys != keys_;
    }

    const bool pausedNow = sharedState_.automationPaused.load(std::memory_order_acquire);
    if (pausedNow != lastObservedPaused_) {
        lastObservedPaused_ = pausedNow;
        UpdateTrayTooltip(hwnd);
        needsPaint = true;
    }

    const uint64_t trigs = sharedState_.graphTelemetry.triggerActivations.load(std::memory_order_relaxed);
    const uint32_t insts = sharedState_.graphTelemetry.activeInstances.load(std::memory_order_relaxed);
    if (trigs != lastObservedTriggers_ || insts != lastObservedInstances_) {
        needsPaint = true;
    }

    if (!toastText_.empty() && toastStartTick_ != 0ULL &&
        (GetTickCount64() - toastStartTick_) >= kToastLifetimeMs) {
        toastText_.clear();
        toastStartTick_ = 0ULL;
        needsPaint = true;
    }

    // Debounced atomic autosave for dirty graph banks + view state.
    const ULONGLONG now = GetTickCount64();
    if (graphSavePending_ && graphLastChangeTick_ != 0ULL &&
        (now - graphLastChangeTick_) >= model_.settings.autosaveDelayMs) {
        (void)SaveAllBanksAndSettings();
    }

    if (model_.outputState == OutputState::NotResponding &&
        autoReconnectAttempts_ < 3 &&
        now >= nextAutoReconnectTick_ &&
        !outputWorkerBusy_.load(std::memory_order_acquire)) {
        ++autoReconnectAttempts_;
        nextAutoReconnectTick_ = now + 4000ULL;
        StartOutputWorker();
    }

    if (needsPaint && !hiddenToTray_ && !IsIconic(hwnd)) {
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void App::SaveCurrentWindowBounds(HWND hwnd) noexcept {
    if (hwnd == nullptr || IsIconic(hwnd) || IsZoomed(hwnd)) {
        return;
    }
    RECT wr{};
    if (GetWindowRect(hwnd, &wr)) {
        model_.settings.windowX = wr.left;
        model_.settings.windowY = wr.top;
        model_.settings.windowW = wr.right - wr.left;
        model_.settings.windowH = wr.bottom - wr.top;
    }
}

// =====================================================================================
//  Cross-Thread Mailboxes (Command Approval + Runtime Bridge Notifications)
// =====================================================================================

void App::QueueCommandApproval(uint8_t slotIdx, uint16_t stepIdx, bool isShell, const wchar_t* text) noexcept {
    PendingCommandApproval item{};
    item.slotIdx = slotIdx;
    item.stepIdx = stepIdx;
    item.isShell = isShell;
    if (text != nullptr) {
        wcsncpy_s(item.text, text, _TRUNCATE);
    }

    AcquireSRWLockExclusive(&approvalLock_);
    if (approvalCount_ < approvalQueue_.size()) {
        approvalQueue_[approvalTail_] = item;
        approvalTail_ = (approvalTail_ + 1U) % approvalQueue_.size();
        ++approvalCount_;
    }
    ReleaseSRWLockExclusive(&approvalLock_);

    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        PostMessageW(hwnd_, WM_APP_APPROVE_IMPORTED_CMD, 0, 0);
    }
}

void App::ProcessPendingCommandApprovals(HWND hwnd) noexcept {
    if (commandApprovalDialogActive_) {
        return;
    }
    commandApprovalDialogActive_ = true;

    for (;;) {
        PendingCommandApproval item{};
        bool hasItem = false;
        AcquireSRWLockExclusive(&approvalLock_);
        if (approvalCount_ > 0U) {
            item = approvalQueue_[approvalHead_];
            approvalHead_ = (approvalHead_ + 1U) % approvalQueue_.size();
            --approvalCount_;
            hasItem = true;
        }
        ReleaseSRWLockExclusive(&approvalLock_);
        if (!hasItem) {
            break;
        }

        if (!model_.settings.promptUntrustedCommands) {
            seqEngine_.ResolveCommandApproval(item.slotIdx, true);
            continue;
        }

        wchar_t body[768]{};
        swprintf_s(
            body,
            L"An imported flow wants to run an unverified %ls:\n\n%ls\n\nAllow and mark trusted?",
            item.isShell ? L"command" : L"application",
            item.text[0] != L'\0' ? item.text : L"(empty)"
        );
        const int res = MessageBoxW(
            hwnd,
            body,
            L"Mask Security Check",
            MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_TOPMOST
        );
        seqEngine_.ResolveCommandApproval(item.slotIdx, res == IDYES);
    }

    commandApprovalDialogActive_ = false;
}

void App::QueueBridgeUiNotification(
    const mask::runtime::RuntimeBridgeCommand& cmd,
    const char* resolvedText
) noexcept {
    PendingBridgeUiMsg msg{};
    msg.kind          = cmd.kind;
    msg.ruleIndex     = cmd.ruleIndex;
    msg.resourceIndex = cmd.resourceIndex;
    if (resolvedText != nullptr) {
        strncpy_s(msg.text, resolvedText, _TRUNCATE);
    }

    AcquireSRWLockExclusive(&bridgeUiLock_);
    if (bridgeUiCount_ < bridgeUiQueue_.size()) {
        bridgeUiQueue_[bridgeUiTail_] = msg;
        bridgeUiTail_ = (bridgeUiTail_ + 1U) % bridgeUiQueue_.size();
        ++bridgeUiCount_;
    }
    ReleaseSRWLockExclusive(&bridgeUiLock_);

    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        PostMessageW(hwnd_, WM_APP_BRIDGE_NOTIFY, 0, 0);
    }
}

void App::ProcessPendingBridgeNotifications(HWND hwnd) noexcept {
    for (;;) {
        PendingBridgeUiMsg item{};
        bool hasItem = false;
        AcquireSRWLockExclusive(&bridgeUiLock_);
        if (bridgeUiCount_ > 0U) {
            item = bridgeUiQueue_[bridgeUiHead_];
            bridgeUiHead_ = (bridgeUiHead_ + 1U) % bridgeUiQueue_.size();
            --bridgeUiCount_;
            hasItem = true;
        }
        ReleaseSRWLockExclusive(&bridgeUiLock_);
        if (!hasItem) {
            break;
        }

        switch (item.kind) {
            case mask::runtime::RuntimeBridgeKind::SwitchProfile: {
                const std::string target(item.text);
                for (size_t i = 0U; i < banks_.size(); ++i) {
                    if (banks_[i].Data().bank.name == target) {
                        SwitchToBank(hwnd, static_cast<int>(i));
                        break;
                    }
                }
                break;
            }
            case mask::runtime::RuntimeBridgeKind::RadialMenu:
                OpenRadialForRuleIndex(hwnd, static_cast<int32_t>(item.ruleIndex));
                break;
            case mask::runtime::RuntimeBridgeKind::FeedbackAudio:
                PlayFeedbackTone(true);
                break;
            case mask::runtime::RuntimeBridgeKind::FeedbackToast: {
                const std::wstring wtext = mask::rules::Utf8ToWide(item.text);
                ShowToast(hwnd, wtext.empty() ? L"Flow triggered" : wtext.c_str());
                break;
            }
            default:
                break;
        }
    }
}

void App::OpenRadialForRuleIndex(HWND hwnd, int32_t ruleIdx) noexcept {
    (void)hwnd;
    if (ruleIdx < 0 || static_cast<size_t>(ruleIdx) >= compileResult_.profile.rules.size()) {
        return;
    }
    const auto& rule = compileResult_.profile.rules[static_cast<size_t>(ruleIdx)];
    for (const auto& act : rule.actions) {
        if (act.kind == mask::rules::ActionNodeKind::RadialMenu && !act.radialMenu.slices.empty()) {
            std::vector<mask::ui::RadialSliceView> views;
            views.reserve(act.radialMenu.slices.size());
            for (const auto& sl : act.radialMenu.slices) {
                views.push_back(mask::ui::MakeRadialSliceView(sl));
            }
            POINT pt{};
            GetCursorPos(&pt);
            if (radialOverlay_.ShowAt(pt.x, pt.y, views) && hwnd_ != nullptr && !radialTimerActive_) {
                radialTimerActive_ = (SetTimer(hwnd_, kRadialTickTimerId, 16U, nullptr) != 0);
            }
            break;
        }
    }
}

} // namespace mask::app
