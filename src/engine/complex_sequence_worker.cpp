// ComplexSequenceEngine worker thread: timing helpers, trigger cache, held-key bookkeeping,
// async Launch App / Run Command dispatch, bridge commands, conditions and step execution.
// Split from complex_sequence_engine.cpp: the real-time loop and its helpers share one TU.

#include "complex_sequence_internal.hpp"

namespace mask::workflows {

using namespace sequence_internal;

namespace {

[[nodiscard]] uint64_t CountTrailingZeros64(uint64_t mask) noexcept {
    unsigned long idx = 0;
    _BitScanForward64(&idx, mask);
    return static_cast<uint64_t>(idx);
}

[[nodiscard]] uint64_t NextXorShift64Star(uint64_t& state) noexcept {
    uint64_t x = state;
    if (x == 0ULL) {
        x = 0x9E3779B97F4A7C15ULL;
    }
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

[[nodiscard]] uint32_t ApplyHumanizeMs(uint32_t baseMs, uint8_t humanizePct, uint64_t& rngState) noexcept {
    if (baseMs == 0U || humanizePct == 0U) {
        return baseMs;
    }
    const uint32_t pct        = (humanizePct > 50U) ? 50U : static_cast<uint32_t>(humanizePct);
    const uint64_t span       = (static_cast<uint64_t>(baseMs) * pct) / 100ULL;
    if (span == 0ULL) {
        return baseMs;
    }
    const uint64_t range      = span * 2ULL + 1ULL;
    const uint64_t offset     = NextXorShift64Star(rngState) % range;
    const int64_t signedDelta = static_cast<int64_t>(offset) - static_cast<int64_t>(span);
    const int64_t adjusted    = static_cast<int64_t>(baseMs) + signedDelta;
    if (adjusted < 1) {
        return 1U;
    }
    if (adjusted > static_cast<int64_t>((std::numeric_limits<uint32_t>::max)())) {
        return (std::numeric_limits<uint32_t>::max)();
    }
    return static_cast<uint32_t>(adjusted);
}

struct AsyncLaunchSlot {
    std::atomic<bool> inUse{false};
    bool              isCommand{false};
    wchar_t           text[512]{};
};

[[nodiscard]] std::array<AsyncLaunchSlot, 16>& GetAsyncLaunchPool() noexcept {
    static std::array<AsyncLaunchSlot, 16> pool{};
    return pool;
}

[[nodiscard]] uint64_t HashBridgeCommand(
    uint32_t ruleIndex,
    uint32_t actionIndex,
    bool isShellCmd,
    const wchar_t* text
) noexcept {
    uint64_t h = 14695981039346656037ULL;
    auto mixByte = [&h](uint8_t b) noexcept {
        h ^= static_cast<uint64_t>(b);
        h *= 1099511628211ULL;
    };
    for (int i = 0; i < 4; ++i) mixByte(static_cast<uint8_t>((ruleIndex >> (i * 8)) & 0xFFU));
    for (int i = 0; i < 4; ++i) mixByte(static_cast<uint8_t>((actionIndex >> (i * 8)) & 0xFFU));
    mixByte(isShellCmd ? 1U : 0U);
    if (text != nullptr) {
        for (size_t i = 0; text[i] != L'\0' && i < 511U; ++i) {
            const uint16_t ch = static_cast<uint16_t>(text[i]);
            mixByte(static_cast<uint8_t>(ch & 0xFFU));
            mixByte(static_cast<uint8_t>((ch >> 8U) & 0xFFU));
        }
    }
    return (h != 0ULL) ? h : 1ULL;
}

void CopyUtf8ToWideCapped(std::string_view utf8, wchar_t* dst, size_t dstCap) noexcept {
    if (dst == nullptr || dstCap == 0U) {
        return;
    }
    dst[0] = L'\0';
    if (utf8.empty()) {
        return;
    }
    const int n = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), dst, static_cast<int>(dstCap - 1U));
    if (n > 0) {
        dst[static_cast<size_t>(n)] = L'\0';
    }
}

DWORD WINAPI AsyncLaunchWorker(LPVOID param) noexcept {
    auto* slot = static_cast<AsyncLaunchSlot*>(param);
    if (slot == nullptr) {
        return 0;
    }

    wchar_t localText[512]{};
    std::memcpy(localText, slot->text, sizeof(localText));
    localText[std::size(localText) - 1] = L'\0';
    const bool isCmd = slot->isCommand;
    slot->inUse.store(false, std::memory_order_release);

    if (localText[0] == L'\0') {
        return 0;
    }

    if (isCmd) {
        wchar_t cmdLine[544]{};
        if (std::swprintf(cmdLine, std::size(cmdLine), L"cmd.exe /C %ls", localText) > 0) {
            STARTUPINFOW si{};
            si.cb          = sizeof(si);
            si.dwFlags     = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi{};
            if (CreateProcessW(
                    nullptr,
                    cmdLine,
                    nullptr,
                    nullptr,
                    FALSE,
                    CREATE_NO_WINDOW,
                    nullptr,
                    nullptr,
                    &si,
                    &pi) != FALSE) {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
        }
    } else {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        ShellExecuteW(nullptr, L"open", localText, nullptr, nullptr, SW_SHOWNORMAL);
        if (SUCCEEDED(hr)) {
            CoUninitialize();
        }
    }
    return 0;
}

} // namespace

DWORD WINAPI ComplexSequenceEngine::ThreadEntry(LPVOID param) noexcept {
    (void)SetThreadDescription(GetCurrentThread(), L"Mask sequences");
    auto* self = static_cast<ComplexSequenceEngine*>(param);
    if (self != nullptr) {
        self->WorkerLoop();
    }
    return 0;
}

void ComplexSequenceEngine::SignalWake() const noexcept {
    if (wakeEvent_ != nullptr) {
        SetEvent(wakeEvent_);
    }
}

uint64_t ComplexSequenceEngine::NowQpc() noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return static_cast<uint64_t>(now.QuadPart);
}

uint64_t ComplexSequenceEngine::NowTsc() noexcept {
    return mask::timing::TimingEngine::ReadTsc();
}

uint64_t ComplexSequenceEngine::MsToQpc(uint64_t ms) const noexcept {
    if (ms == 0ULL) {
        return 0ULL;
    }
    const uint64_t wholeSec = ms / 1000ULL;
    const uint64_t remMs    = ms % 1000ULL;
    return (wholeSec * qpcFreqHz_) + ((remMs * qpcFreqHz_) / 1000ULL);
}

uint64_t ComplexSequenceEngine::QpcDeltaToNs(uint64_t deltaQpc) const noexcept {
    if (deltaQpc == 0ULL || qpcFreqHz_ == 0ULL) {
        return 0ULL;
    }
    constexpr uint64_t kNsPerSec  = 1'000'000'000ULL;
    constexpr uint64_t kMaxWaitNs = 3'600ULL * kNsPerSec;
    uint64_t high = 0;
    const uint64_t low = _umul128(deltaQpc, kNsPerSec, &high);
    if (high >= qpcFreqHz_) {
        return kMaxWaitNs;
    }
    uint64_t rem = 0;
    const uint64_t ns = _udiv128(high, low, qpcFreqHz_, &rem);
    if (ns == 0ULL) {
        return 1ULL;
    }
    return (std::min)(ns, kMaxWaitNs);
}

void ComplexSequenceEngine::PublishTriggerCache(
    size_t index,
    const mask::core::ComplexSequenceConfig& cfg
) noexcept {
    cachedTriggerVk_[index].store(cfg.triggerVk, std::memory_order_relaxed);
    const uint8_t activeBit = (cfg.enabled && cfg.inUse && cfg.stepCount > 0U) ? 1U : 0U;
    const uint8_t meta      = static_cast<uint8_t>(activeBit | ((cfg.triggerMode & 0x03U) << 1));
    cachedTriggerMeta_[index].store(meta, std::memory_order_release);
}

void ComplexSequenceEngine::PushAuxCommand(const mask::core::AuxOutputCommand& cmd) noexcept {
    if (sharedState_.auxOutputQueue.try_push(cmd)) {
        mask::input::WakeEngine();
    }
}

bool ComplexSequenceEngine::IsKeyHeldByOtherSequence(size_t ignoreIndex, uint16_t vk) const noexcept {
    const size_t word  = static_cast<size_t>((vk & 0xFFU) >> 6);
    const uint64_t bit = 1ULL << (vk & 63U);
    for (size_t i = 0; i < mask::core::kMaxComplexSequences; ++i) {
        if (i == ignoreIndex || !runtime_[i].active) {
            continue;
        }
        if ((runtime_[i].heldVkBits[word] & bit) != 0ULL) {
            return true;
        }
    }
    return false;
}

void ComplexSequenceEngine::ReleaseSequenceHeldKeys(size_t index) noexcept {
    auto& rt             = runtime_[index];
    bool pushedAny       = false;
    const uint64_t nowTs = NowTsc();
    for (size_t w = 0; w < 4; ++w) {
        uint64_t bits     = rt.heldVkBits[w];
        rt.heldVkBits[w]  = 0ULL;
        while (bits != 0ULL) {
            const uint64_t bitIdx = CountTrailingZeros64(bits);
            bits &= (bits - 1ULL);
            const uint16_t vk = static_cast<uint16_t>((w << 6) | bitIdx);
            if (vk != 0U && !IsKeyHeldByOtherSequence(index, vk)) {
                mask::core::AuxOutputCommand cmd{};
                cmd.timestampTsc = nowTs;
                cmd.vk           = vk;
                cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp);
                if (sharedState_.auxOutputQueue.try_push(cmd)) {
                    pushedAny = true;
                }
            }
        }
    }
    if (pushedAny) {
        mask::input::WakeEngine();
    }
}

void ComplexSequenceEngine::StopSequenceSlot(size_t index) noexcept {
    auto& rt                     = runtime_[index];
    rt.active                    = false;
    rt.toggleLatched             = false;
    rt.manualOneShot             = false;
    rt.waitingForTimer           = false;
    rt.waitingForColor           = false;
    rt.waitingForCommandApproval = false;
    rt.approvalPromptSent        = false;
    rt.approvalPendingStep       = 0U;
    rt.currentStep               = 0U;
    rt.waitDeadlineQpc           = 0ULL;
    rt.phaseAnchorQpc            = 0ULL;
    rt.nextColorPollQpc          = 0ULL;
    rt.colorTimeoutQpc           = 0ULL;
    rt.loopDepth                 = 0U;
    waitingApprovalTelemetry_[index].store(false, std::memory_order_release);
    pendingApprovalDecision_[index].store(kApprovalDecisionNone, std::memory_order_release);
    ReleaseSequenceHeldKeys(index);
    currentStepIndices_[index].store(0U, std::memory_order_release);
}

void ComplexSequenceEngine::AbortAllWorker() noexcept {
    for (size_t i = 0; i < mask::core::kMaxComplexSequences; ++i) {
        if (runtime_[i].active ||
            (runtime_[i].heldVkBits[0] | runtime_[i].heldVkBits[1] |
             runtime_[i].heldVkBits[2] | runtime_[i].heldVkBits[3]) != 0ULL) {
            StopSequenceSlot(i);
        } else {
            runtime_[i].toggleLatched             = false;
            runtime_[i].manualOneShot             = false;
            runtime_[i].waitingForCommandApproval = false;
            runtime_[i].approvalPromptSent        = false;
            runtime_[i].approvalPendingStep       = 0U;
            waitingApprovalTelemetry_[i].store(false, std::memory_order_release);
            pendingApprovalDecision_[i].store(kApprovalDecisionNone, std::memory_order_release);
        }
        runtime_[i].lastSeenToggleEdges = toggleEdgeCounts_[i].load(std::memory_order_acquire);
    }
    activeSequenceBitmask_.store(0U, std::memory_order_release);
    AcquireSRWLockExclusive(&bridgeTrustLock_);
    for (size_t i = 0; i < kMaxBridgeApprovals; ++i) {
        bridgeApprovals_[i] = BridgeApprovalSlot{};
        bridgeApprovalDecision_[i].store(kApprovalDecisionNone, std::memory_order_release);
        bridgeWaitingTelemetry_[i].store(false, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&bridgeTrustLock_);
}

void ComplexSequenceEngine::StartSequenceSlot(size_t index, bool manualOneShot) noexcept {
    if (!workerConfigs_) {
        return;
    }
    const auto& cfg = (*workerConfigs_)[index];
    if (!cfg.enabled || !cfg.inUse || cfg.stepCount == 0U) {
        return;
    }
    auto& rt = runtime_[index];
    if (rt.active) {
        ReleaseSequenceHeldKeys(index);
    }
    rt.active                    = true;
    rt.manualOneShot             = manualOneShot;
    rt.waitingForTimer           = false;
    rt.waitingForColor           = false;
    rt.waitingForCommandApproval = false;
    rt.approvalPromptSent        = false;
    rt.approvalPendingStep       = 0U;
    rt.currentStep               = 0U;
    rt.waitDeadlineQpc           = 0ULL;
    rt.phaseAnchorQpc            = NowQpc();
    rt.nextColorPollQpc          = 0ULL;
    rt.colorTimeoutQpc           = 0ULL;
    rt.loopDepth                 = 0U;
    waitingApprovalTelemetry_[index].store(false, std::memory_order_release);
    pendingApprovalDecision_[index].store(kApprovalDecisionNone, std::memory_order_release);
    currentStepIndices_[index].store(0U, std::memory_order_release);
}

void ComplexSequenceEngine::SyncDirtyConfigs() noexcept {
    const uint16_t dirty = configDirtyMask_.exchange(0U, std::memory_order_acq_rel);
    if (dirty == 0U || !configs_ || !workerConfigs_) {
        return;
    }
    AcquireSRWLockShared(&configLock_);
    for (size_t i = 0; i < mask::core::kMaxComplexSequences; ++i) {
        if ((dirty & static_cast<uint16_t>(1U << i)) != 0U) {
            (*workerConfigs_)[i] = (*configs_)[i];
        }
    }
    ReleaseSRWLockShared(&configLock_);

    for (size_t i = 0; i < mask::core::kMaxComplexSequences; ++i) {
        if ((dirty & static_cast<uint16_t>(1U << i)) != 0U) {
            const auto& cfg = (*workerConfigs_)[i];
            if (runtime_[i].active && (!cfg.enabled || !cfg.inUse || cfg.stepCount == 0U)) {
                StopSequenceSlot(i);
            } else if (runtime_[i].active && runtime_[i].currentStep >= cfg.stepCount) {
                StopSequenceSlot(i);
            }
        }
    }
}

void ComplexSequenceEngine::DispatchAsyncLaunch(const wchar_t* text, bool isCommand) noexcept {
    if (text == nullptr || text[0] == L'\0') {
        return;
    }
    if (dryRunLaunchesForTest_) {
        ++testLaunchCount_;
        testLastLaunchWasCmd_ = isCommand;
        wcsncpy_s(testLastLaunchText_, std::size(testLastLaunchText_), text, _TRUNCATE);
        return;
    }
    auto& pool = GetAsyncLaunchPool();
    for (size_t i = 0; i < pool.size(); ++i) {
        bool expected = false;
        if (pool[i].inUse.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            pool[i].isCommand = isCommand;
            wcsncpy_s(pool[i].text, std::size(pool[i].text), text, _TRUNCATE);
            if (QueueUserWorkItem(&AsyncLaunchWorker, &pool[i], WT_EXECUTEDEFAULT) == FALSE) {
                pool[i].inUse.store(false, std::memory_order_release);
            }
            return;
        }
    }
}

std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> ComplexSequenceEngine::AcquireActiveSnapshot() noexcept {
    mask::runtime::CompiledSnapshotHolder* holder = nullptr;
    std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> copy;
    AcquireSRWLockShared(&snapLock_);
    holder = snapshotHolder_;
    copy   = activeSnapshot_;
    ReleaseSRWLockShared(&snapLock_);

    if (holder != nullptr) {
        const uint64_t pubGen = holder->PublishedGeneration();
        if (pubGen != cachedSnapshotGen_.load(std::memory_order_acquire)) {
            auto acquired = holder->AcquireSnapshot();
            AcquireSRWLockExclusive(&snapLock_);
            if (snapshotHolder_ == holder) {
                activeSnapshot_ = acquired;
                copy            = std::move(acquired);
                cachedSnapshotGen_.store(pubGen, std::memory_order_release);
            }
            ReleaseSRWLockExclusive(&snapLock_);
        }
    }
    return copy;
}

bool ComplexSequenceEngine::IsBridgeCommandTrusted(uint64_t cmdHash) const noexcept {
    if (cmdHash == 0ULL) {
        return false;
    }
    bool found = false;
    AcquireSRWLockShared(&bridgeTrustLock_);
    for (const uint64_t h : trustedBridgeHashes_) {
        if (h == cmdHash) {
            found = true;
            break;
        }
    }
    ReleaseSRWLockShared(&bridgeTrustLock_);
    return found;
}

void ComplexSequenceEngine::MarkBridgeCommandTrusted(uint64_t cmdHash) noexcept {
    if (cmdHash == 0ULL) {
        return;
    }
    AcquireSRWLockExclusive(&bridgeTrustLock_);
    for (const uint64_t h : trustedBridgeHashes_) {
        if (h == cmdHash) {
            ReleaseSRWLockExclusive(&bridgeTrustLock_);
            return;
        }
    }
    trustedBridgeHashes_[trustedBridgeWriteIdx_ % kMaxTrustedBridgeCommands] = cmdHash;
    trustedBridgeWriteIdx_ = (trustedBridgeWriteIdx_ + 1U) % kMaxTrustedBridgeCommands;
    ReleaseSRWLockExclusive(&bridgeTrustLock_);
}

void ComplexSequenceEngine::ProcessBridgeCommands() noexcept {
    // 1. Resolve any completed CommandApprovalFn user decisions for queued compiled commands.
    for (size_t i = 0U; i < kMaxBridgeApprovals; ++i) {
        const uint8_t dec = bridgeApprovalDecision_[i].load(std::memory_order_acquire);
        if (dec == kApprovalDecisionNone) {
            continue;
        }
        bool shouldLaunch  = false;
        bool isShell       = false;
        wchar_t localCmd[512]{};

        AcquireSRWLockExclusive(&bridgeTrustLock_);
        auto& slot = bridgeApprovals_[i];
        if (slot.active) {
            if (dec == kApprovalDecisionAllow) {
                shouldLaunch = true;
                isShell      = slot.isShellCommand;
                wcsncpy_s(localCmd, std::size(localCmd), slot.commandText, _TRUNCATE);
            }
            slot = BridgeApprovalSlot{};
        }
        bridgeApprovalDecision_[i].store(kApprovalDecisionNone, std::memory_order_release);
        bridgeWaitingTelemetry_[i].store(false, std::memory_order_release);
        ReleaseSRWLockExclusive(&bridgeTrustLock_);

        if (shouldLaunch && localCmd[0] != L'\0') {
            DispatchAsyncLaunch(localCmd, isShell);
        }
    }

    // 2. Drain lock-free RuntimeBridgeCommand queue without blocking MacroRuntime real-time thread.
    mask::runtime::RuntimeBridgeCommand cmd{};
    while (bridgeCommandQueue_.try_pop(cmd)) {
        const auto snap = AcquireActiveSnapshot();

        if (cmd.kind == mask::runtime::RuntimeBridgeKind::LaunchProgram ||
            cmd.kind == mask::runtime::RuntimeBridgeKind::RunCommand) {
            if (!snap || cmd.resourceIndex >= snap->commands.size()) {
                continue;
            }
            const auto& cc = snap->commands[cmd.resourceIndex];
            if (cmd.snapshotGen != 0ULL && snap->generation != cmd.snapshotGen &&
                (cc.ruleIndex != cmd.ruleIndex || cc.actionIndex != cmd.actionIndex)) {
                continue;
            }

            const std::string_view cmdUtf8 = snap->GetString(cc.commandTextRef);
            wchar_t wCmd[512]{};
            CopyUtf8ToWideCapped(cmdUtf8, wCmd, std::size(wCmd));
            if (wCmd[0] == L'\0') {
                continue;
            }

            const bool untrusted = cmd.untrustedImport || cc.untrustedImport;
            const uint64_t cmdHash = HashBridgeCommand(
                cmd.ruleIndex, cmd.actionIndex, cc.isShellCommand, wCmd);

            if (untrusted && !IsBridgeCommandTrusted(cmdHash)) {
                const CommandApprovalFn cb = commandApprovalCb_.load(std::memory_order_acquire);
                if (cb == nullptr) {
                    // Fail closed when untrusted import has no approval handler registered.
                    continue;
                }

                uint8_t approvalSlotId = 0xFFU;
                const uint16_t stepIdx = static_cast<uint16_t>(cmd.actionIndex & 0xFFFFU);
                AcquireSRWLockExclusive(&bridgeTrustLock_);
                for (size_t k = 0U; k < kMaxBridgeApprovals; ++k) {
                    if (!bridgeApprovals_[k].active) {
                        auto& slot          = bridgeApprovals_[k];
                        slot.active         = true;
                        slot.isShellCommand = cc.isShellCommand;
                        slot.commandHash    = cmdHash;
                        slot.stepIndex      = stepIdx;
                        wcsncpy_s(slot.commandText, std::size(slot.commandText), wCmd, _TRUNCATE);
                        bridgeApprovalDecision_[k].store(kApprovalDecisionNone, std::memory_order_release);
                        bridgeWaitingTelemetry_[k].store(true, std::memory_order_release);
                        approvalSlotId = static_cast<uint8_t>(kBridgeApprovalSlotBase + k);
                        break;
                    }
                }
                ReleaseSRWLockExclusive(&bridgeTrustLock_);

                if (approvalSlotId != 0xFFU) {
                    cb(approvalSlotId, stepIdx, cc.isShellCommand, wCmd);
                }
            } else {
                DispatchAsyncLaunch(wCmd, cc.isShellCommand);
            }
            continue;
        }

        if (const BridgeNotifyFn notify = bridgeNotifyCb_.load(std::memory_order_acquire)) {
            char resolvedBuf[128]{};
            if (snap && !cmd.profileIdRef.Empty()) {
                const std::string_view sv = snap->GetString(cmd.profileIdRef);
                const size_t n = std::min(sv.size(), sizeof(resolvedBuf) - 1U);
                if (n > 0U) {
                    std::memcpy(resolvedBuf, sv.data(), n);
                }
                resolvedBuf[n] = '\0';
            }
            notify(cmd, resolvedBuf);
        }
    }
}

void ComplexSequenceEngine::ProcessPendingTriggers() noexcept {
    const bool paused = sharedState_.automationPaused.load(std::memory_order_acquire) ||
                        sharedState_.flushAllRequested.load(std::memory_order_acquire);
    const bool abortNow = abortRequested_.exchange(false, std::memory_order_acq_rel);
    if (abortNow || paused) {
        pendingStartMask_.store(0U, std::memory_order_release);
        pendingManualTriggerMask_.store(0U, std::memory_order_release);
        AbortAllWorker();
        return;
    }

    if (!workerConfigs_) {
        return;
    }

    const uint16_t startMask  = pendingStartMask_.exchange(0U, std::memory_order_acq_rel);
    const uint16_t manualMask = pendingManualTriggerMask_.exchange(0U, std::memory_order_acq_rel);

    for (size_t i = 0; i < mask::core::kMaxComplexSequences; ++i) {
        const auto& cfg    = (*workerConfigs_)[i];
        auto& rt           = runtime_[i];
        const uint16_t bit = static_cast<uint16_t>(1U << i);

        if (!cfg.enabled || !cfg.inUse || cfg.stepCount == 0U) {
            rt.lastSeenToggleEdges = toggleEdgeCounts_[i].load(std::memory_order_acquire);
            if (rt.active) {
                StopSequenceSlot(i);
            }
            continue;
        }

        const uint32_t edges = toggleEdgeCounts_[i].load(std::memory_order_acquire);
        if (edges != rt.lastSeenToggleEdges) {
            const uint32_t delta   = edges - rt.lastSeenToggleEdges;
            rt.lastSeenToggleEdges = edges;
            if (cfg.triggerMode == 1U && (delta & 1U) != 0U) {
                if (rt.active && rt.toggleLatched) {
                    StopSequenceSlot(i);
                } else {
                    rt.toggleLatched = true;
                    StartSequenceSlot(i, false);
                }
            }
        }

        if ((startMask & bit) != 0U && cfg.triggerMode == 0U) {
            StartSequenceSlot(i, false);
        }

        if (cfg.triggerMode == 2U) {
            const bool held = heldTriggerState_[i].load(std::memory_order_acquire) != 0U;
            if (held && !rt.active) {
                StartSequenceSlot(i, false);
            } else if (!held && rt.active && !rt.manualOneShot) {
                StopSequenceSlot(i);
            }
        }

        if ((manualMask & bit) != 0U) {
            if (cfg.triggerMode == 1U) {
                if (rt.active && rt.toggleLatched) {
                    StopSequenceSlot(i);
                } else {
                    rt.toggleLatched = true;
                    StartSequenceSlot(i, false);
                }
            } else if (cfg.triggerMode == 2U) {
                StartSequenceSlot(i, true);
            } else {
                StartSequenceSlot(i, false);
            }
        }
    }
}

bool ComplexSequenceEngine::EvaluateCondition(
    const mask::core::ComplexStep& step,
    SequenceRuntimeState& rt
) const noexcept {
    bool matched = false;
    switch (mask::core::GetStepConditionKind(step)) {
        case mask::core::ComplexConditionKind::KeyHeld: {
            const uint16_t vk = static_cast<uint16_t>(step.vk & 0xFFU);
            if (vk != 0U) {
                const bool phys  = sharedState_.physicalKeyState[vk].load(std::memory_order_acquire) != 0U;
                const bool synth = sharedState_.syntheticHeldState[vk].load(std::memory_order_relaxed) != 0U;
                matched = phys || (!synth && (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0);
            }
            break;
        }
        case mask::core::ComplexConditionKind::ColorMatches: {
            const PixelSampleFn sampler = pixelSampler_.load(std::memory_order_acquire);
            if (sampler != nullptr) {
                uint8_t r = 0U, g = 0U, b = 0U;
                if (sampler(step.x, step.y, r, g, b)) {
                    const int dr  = static_cast<int>(r) - static_cast<int>(step.r);
                    const int dg  = static_cast<int>(g) - static_cast<int>(step.g);
                    const int db  = static_cast<int>(b) - static_cast<int>(step.b);
                    const int tol = static_cast<int>(step.tolerance);
                    matched = (dr >= -tol && dr <= tol) &&
                              (dg >= -tol && dg <= tol) &&
                              (db >= -tol && db <= tol);
                }
            }
            break;
        }
        case mask::core::ComplexConditionKind::LayerIs: {
            matched = ((sharedState_.activeRemapLayer.load(std::memory_order_acquire) & 3U) ==
                       (step.param & 3U));
            break;
        }
        case mask::core::ComplexConditionKind::UnlockStateIs: {
            const bool unlocked = sharedState_.remapUnlocked.load(std::memory_order_acquire);
            matched = (step.param != 0U) ? !unlocked : unlocked;
            break;
        }
        case mask::core::ComplexConditionKind::MacroActive: {
            const uint32_t slotIdx = step.param % static_cast<uint32_t>(mask::core::kMaxMacroSlots);
            const auto snap        = sharedState_.ReadTelemetry();
            matched = (((snap.activeSlotBitmask | snap.toggledSlotBitmask) & (1ULL << slotIdx)) != 0ULL);
            break;
        }
        case mask::core::ComplexConditionKind::RandomChance: {
            const uint32_t pct = (std::min)(step.param, 100U);
            if (pct >= 100U) {
                matched = true;
            } else if (pct == 0U) {
                matched = false;
            } else {
                matched = (NextXorShift64Star(rt.rngState) % 100ULL) < static_cast<uint64_t>(pct);
            }
            break;
        }
        default:
            matched = false;
            break;
    }
    if (mask::core::IsStepConditionNegated(step)) {
        matched = !matched;
    }
    return matched;
}

uint16_t ComplexSequenceEngine::FindConditionalJumpTarget(
    const mask::core::ComplexSequenceConfig& cfg,
    uint16_t fromStep,
    bool stopAtElse
) noexcept {
    uint32_t depth = 0U;
    for (uint16_t i = fromStep; i < cfg.stepCount; ++i) {
        const auto k = static_cast<mask::core::ComplexStepKind>(cfg.steps[i].kind);
        if (k == mask::core::ComplexStepKind::IfCheck) {
            ++depth;
        } else if (k == mask::core::ComplexStepKind::ElseBranch) {
            if (stopAtElse && depth == 0U) {
                return static_cast<uint16_t>(i + 1U);
            }
        } else if (k == mask::core::ComplexStepKind::EndIf) {
            if (depth == 0U) {
                return static_cast<uint16_t>(i + 1U);
            }
            --depth;
        }
    }
    return cfg.stepCount;
}

uint64_t ComplexSequenceEngine::AdvanceSequence(size_t index, uint64_t nowQpc) noexcept {
    if (!workerConfigs_) {
        return 0ULL;
    }
    auto& cfg = (*workerConfigs_)[index];
    auto& rt  = runtime_[index];
    if (!rt.active) {
        return 0ULL;
    }

    uint32_t stepsThisTick = 0U;
    while (rt.active && stepsThisTick < kMaxImmediateStepsPerTick) {
        if (rt.waitingForCommandApproval) {
            const uint8_t decision = pendingApprovalDecision_[index].exchange(
                kApprovalDecisionNone, std::memory_order_acq_rel);
            if (decision == kApprovalDecisionAllow) {
                mask::core::SetSequenceUntrustedImport(cfg, false);
                rt.waitingForCommandApproval = false;
                rt.approvalPendingStep       = 0U;
                rt.approvalPromptSent        = false;
                waitingApprovalTelemetry_[index].store(false, std::memory_order_release);
                rt.phaseAnchorQpc = nowQpc;
            } else if (decision == kApprovalDecisionDeny) {
                rt.waitingForCommandApproval = false;
                rt.approvalPendingStep       = 0U;
                rt.approvalPromptSent        = false;
                waitingApprovalTelemetry_[index].store(false, std::memory_order_release);
                rt.phaseAnchorQpc = nowQpc;
                ++rt.currentStep;
                continue;
            } else if (!mask::core::IsSequenceUntrustedImport(cfg)) {
                rt.waitingForCommandApproval = false;
                rt.approvalPendingStep       = 0U;
                rt.approvalPromptSent        = false;
                waitingApprovalTelemetry_[index].store(false, std::memory_order_release);
                rt.phaseAnchorQpc = nowQpc;
            } else {
                return 0ULL;
            }
        }

        if (rt.waitingForTimer) {
            if (nowQpc < rt.waitDeadlineQpc) {
                return rt.waitDeadlineQpc;
            }
            const uint64_t deadline = rt.waitDeadlineQpc;
            rt.waitingForTimer      = false;
            rt.waitDeadlineQpc      = 0ULL;
            rt.phaseAnchorQpc       = (nowQpc - deadline <= MsToQpc(50ULL)) ? deadline : nowQpc;
            ++rt.currentStep;
        }

        if (rt.waitingForColor) {
            if (rt.currentStep >= cfg.stepCount) {
                rt.waitingForColor  = false;
                rt.colorTimeoutQpc  = 0ULL;
                rt.nextColorPollQpc = 0ULL;
                rt.phaseAnchorQpc   = nowQpc;
            } else {
                if (rt.colorTimeoutQpc != 0ULL && nowQpc >= rt.colorTimeoutQpc) {
                    rt.waitingForColor  = false;
                    rt.colorTimeoutQpc  = 0ULL;
                    rt.nextColorPollQpc = 0ULL;
                    rt.phaseAnchorQpc   = nowQpc;
                    ++rt.currentStep;
                } else if (nowQpc < rt.nextColorPollQpc) {
                    return (rt.colorTimeoutQpc != 0ULL && rt.colorTimeoutQpc < rt.nextColorPollQpc)
                        ? rt.colorTimeoutQpc
                        : rt.nextColorPollQpc;
                } else {
                    const PixelSampleFn sampler = pixelSampler_.load(std::memory_order_acquire);
                    if (sampler == nullptr) {
                        rt.waitingForColor  = false;
                        rt.colorTimeoutQpc  = 0ULL;
                        rt.nextColorPollQpc = 0ULL;
                        rt.phaseAnchorQpc   = nowQpc;
                        ++rt.currentStep;
                    } else {
                        const auto& step = cfg.steps[rt.currentStep];
                        uint8_t r = 0, g = 0, b = 0;
                        bool matched = false;
                        if (sampler(step.x, step.y, r, g, b)) {
                            const int dr  = static_cast<int>(r) - static_cast<int>(step.r);
                            const int dg  = static_cast<int>(g) - static_cast<int>(step.g);
                            const int db  = static_cast<int>(b) - static_cast<int>(step.b);
                            const int tol = static_cast<int>(step.tolerance);
                            matched = (dr >= -tol && dr <= tol) &&
                                      (dg >= -tol && dg <= tol) &&
                                      (db >= -tol && db <= tol);
                        }
                        if (matched) {
                            rt.waitingForColor  = false;
                            rt.colorTimeoutQpc  = 0ULL;
                            rt.nextColorPollQpc = 0ULL;
                            rt.phaseAnchorQpc   = nowQpc;
                            ++rt.currentStep;
                        } else {
                            rt.nextColorPollQpc = nowQpc + MsToQpc(kColorPollIntervalMs);
                            return (rt.colorTimeoutQpc != 0ULL && rt.colorTimeoutQpc < rt.nextColorPollQpc)
                                ? rt.colorTimeoutQpc
                                : rt.nextColorPollQpc;
                        }
                    }
                }
            }
        }

        if (rt.currentStep >= cfg.stepCount) {
            const bool shouldLoop =
                (cfg.triggerMode == 1U && rt.toggleLatched) ||
                (cfg.triggerMode == 2U && !rt.manualOneShot &&
                 heldTriggerState_[index].load(std::memory_order_acquire) != 0U);
            if (shouldLoop) {
                rt.currentStep = 0U;
                rt.loopDepth   = 0U;
                currentStepIndices_[index].store(0U, std::memory_order_release);
                ++stepsThisTick;
                continue;
            }
            StopSequenceSlot(index);
            return 0ULL;
        }

        currentStepIndices_[index].store(rt.currentStep, std::memory_order_release);
        const auto& step = cfg.steps[rt.currentStep];
        const auto kind  = static_cast<mask::core::ComplexStepKind>(step.kind);
        ++stepsThisTick;

        switch (kind) {
        case mask::core::ComplexStepKind::KeyClick: {
            const uint16_t vk     = static_cast<uint16_t>(step.vk & 0xFFU);
            const uint32_t holdMs = (step.durationMs > 0U)
                ? ApplyHumanizeMs(step.durationMs, cfg.humanizePct, rt.rngState)
                : 0U;
            if (vk != 0U) {
                mask::core::AuxOutputCommand cmd{};
                cmd.timestampTsc = NowTsc();
                cmd.vk           = vk;
                cmd.holdMs       = holdMs;
                cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::KeyClick);
                PushAuxCommand(cmd);
            }
            if (step.durationMs > 0U) {
                const uint64_t baseQpc = (rt.phaseAnchorQpc != 0ULL) ? rt.phaseAnchorQpc : nowQpc;
                rt.waitingForTimer     = true;
                rt.waitDeadlineQpc     = baseQpc + MsToQpc(holdMs);
                return rt.waitDeadlineQpc;
            }
            ++rt.currentStep;
            break;
        }
        case mask::core::ComplexStepKind::KeyDown: {
            const uint16_t vk = static_cast<uint16_t>(step.vk & 0xFFU);
            if (vk != 0U) {
                rt.heldVkBits[vk >> 6] |= (1ULL << (vk & 63U));
                mask::core::AuxOutputCommand cmd{};
                cmd.timestampTsc = NowTsc();
                cmd.vk           = vk;
                cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown);
                PushAuxCommand(cmd);
            }
            ++rt.currentStep;
            break;
        }
        case mask::core::ComplexStepKind::KeyUp: {
            const uint16_t vk = static_cast<uint16_t>(step.vk & 0xFFU);
            if (vk != 0U) {
                rt.heldVkBits[vk >> 6] &= ~(1ULL << (vk & 63U));
                if (!IsKeyHeldByOtherSequence(index, vk)) {
                    mask::core::AuxOutputCommand cmd{};
                    cmd.timestampTsc = NowTsc();
                    cmd.vk           = vk;
                    cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp);
                    PushAuxCommand(cmd);
                }
            }
            ++rt.currentStep;
            break;
        }
        case mask::core::ComplexStepKind::MouseMoveRel: {
            mask::core::AuxOutputCommand cmd{};
            cmd.timestampTsc = NowTsc();
            cmd.argX         = step.x;
            cmd.argY         = step.y;
            cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::MouseMoveRel);
            PushAuxCommand(cmd);
            ++rt.currentStep;
            break;
        }
        case mask::core::ComplexStepKind::MouseMoveAbs: {
            mask::core::AuxOutputCommand cmd{};
            cmd.timestampTsc = NowTsc();
            cmd.argX         = step.x;
            cmd.argY         = step.y;
            cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::MouseMoveAbs);
            PushAuxCommand(cmd);
            ++rt.currentStep;
            break;
        }
        case mask::core::ComplexStepKind::MouseScroll: {
            int32_t wheelDelta = 0;
            int32_t panDelta   = 0;
            if (step.param != 0U) {
                wheelDelta = static_cast<int32_t>(step.param);
                panDelta   = step.x;
            } else if (step.y != 0) {
                wheelDelta = step.y;
                panDelta   = step.x;
            } else {
                wheelDelta = step.x;
                panDelta   = 0;
            }
            mask::core::AuxOutputCommand cmd{};
            cmd.timestampTsc = NowTsc();
            cmd.argX         = wheelDelta;
            cmd.argY         = panDelta;
            cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::MouseScroll);
            PushAuxCommand(cmd);
            ++rt.currentStep;
            break;
        }
        case mask::core::ComplexStepKind::WaitMs: {
            const uint32_t waitMs = ApplyHumanizeMs(step.durationMs, cfg.humanizePct, rt.rngState);
            if (waitMs > 0U) {
                const uint64_t baseQpc = (rt.phaseAnchorQpc != 0ULL) ? rt.phaseAnchorQpc : nowQpc;
                rt.waitingForTimer     = true;
                rt.waitDeadlineQpc     = baseQpc + MsToQpc(waitMs);
                return rt.waitDeadlineQpc;
            }
            ++rt.currentStep;
            break;
        }
        case mask::core::ComplexStepKind::WaitForColor: {
            const PixelSampleFn sampler = pixelSampler_.load(std::memory_order_acquire);
            if (sampler == nullptr) {
                ++rt.currentStep;
                break;
            }
            uint8_t r = 0, g = 0, b = 0;
            bool matched = false;
            if (sampler(step.x, step.y, r, g, b)) {
                const int dr  = static_cast<int>(r) - static_cast<int>(step.r);
                const int dg  = static_cast<int>(g) - static_cast<int>(step.g);
                const int db  = static_cast<int>(b) - static_cast<int>(step.b);
                const int tol = static_cast<int>(step.tolerance);
                matched = (dr >= -tol && dr <= tol) &&
                          (dg >= -tol && dg <= tol) &&
                          (db >= -tol && db <= tol);
            }
            if (matched) {
                ++rt.currentStep;
                break;
            }
            const uint32_t timeoutMs = (step.param > 0U) ? step.param : step.durationMs;
            rt.waitingForColor       = true;
            rt.colorTimeoutQpc       = (timeoutMs > 0U) ? (nowQpc + MsToQpc(timeoutMs)) : 0ULL;
            rt.nextColorPollQpc      = nowQpc + MsToQpc(kColorPollIntervalMs);
            return (rt.colorTimeoutQpc != 0ULL && rt.colorTimeoutQpc < rt.nextColorPollQpc)
                ? rt.colorTimeoutQpc
                : rt.nextColorPollQpc;
        }
        case mask::core::ComplexStepKind::LoopStart: {
            if (rt.loopDepth < kMaxLoopNesting) {
                auto& frame               = rt.loopStack[rt.loopDepth++];
                frame.startStep           = static_cast<uint16_t>(rt.currentStep + 1U);
                frame.remainingIterations = step.param;
                frame.infinite            = (step.param == 0U);
            }
            ++rt.currentStep;
            break;
        }
        case mask::core::ComplexStepKind::LoopEnd: {
            if (rt.loopDepth > 0U) {
                auto& frame = rt.loopStack[rt.loopDepth - 1U];
                if (frame.startStep >= cfg.stepCount) {
                    --rt.loopDepth;
                    ++rt.currentStep;
                } else if (frame.infinite) {
                    rt.currentStep = frame.startStep;
                } else if (frame.remainingIterations > 1U) {
                    --frame.remainingIterations;
                    rt.currentStep = frame.startStep;
                } else {
                    --rt.loopDepth;
                    ++rt.currentStep;
                }
            } else {
                ++rt.currentStep;
            }
            break;
        }
        case mask::core::ComplexStepKind::LaunchProgram:
        case mask::core::ComplexStepKind::RunCommand: {
            const bool isShellCmd = (kind == mask::core::ComplexStepKind::RunCommand);
            if (mask::core::IsSequenceUntrustedImport(cfg)) {
                rt.waitingForCommandApproval = true;
                rt.approvalPendingStep       = rt.currentStep;
                waitingApprovalTelemetry_[index].store(true, std::memory_order_release);
                if (!rt.approvalPromptSent) {
                    rt.approvalPromptSent = true;
                    if (const CommandApprovalFn cb = commandApprovalCb_.load(std::memory_order_acquire)) {
                        cb(static_cast<uint8_t>(index), rt.currentStep, isShellCmd, step.text);
                    }
                }
                return 0ULL;
            }
            DispatchAsyncLaunch(step.text, isShellCmd);
            ++rt.currentStep;
            break;
        }
        case mask::core::ComplexStepKind::SetLayer: {
            mask::core::AuxOutputCommand cmd{};
            cmd.timestampTsc = NowTsc();
            cmd.auxIndex     = static_cast<uint8_t>(step.param % mask::core::kMaxRemapLayers);
            cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::SetLayer);
            PushAuxCommand(cmd);
            ++rt.currentStep;
            break;
        }
        case mask::core::ComplexStepKind::ToggleMacro: {
            const uint8_t macroSlot = static_cast<uint8_t>(step.param & 0xFFU);
            if (macroSlot < mask::core::kMaxMacroSlots) {
                const ToggleMacroFn fn = toggleMacroFn_.load(std::memory_order_acquire);
                if (fn != nullptr) {
                    fn(macroSlot);
                } else {
                    mask::core::AuxOutputCommand cmd{};
                    cmd.timestampTsc = NowTsc();
                    cmd.auxIndex     = macroSlot;
                    cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::TriggerMacroSlot);
                    PushAuxCommand(cmd);
                }
            }
            ++rt.currentStep;
            break;
        }
        case mask::core::ComplexStepKind::IfCheck: {
            if (EvaluateCondition(step, rt)) {
                ++rt.currentStep;
            } else {
                rt.currentStep = FindConditionalJumpTarget(cfg, static_cast<uint16_t>(rt.currentStep + 1U), true);
            }
            break;
        }
        case mask::core::ComplexStepKind::ElseBranch: {
            rt.currentStep = FindConditionalJumpTarget(cfg, static_cast<uint16_t>(rt.currentStep + 1U), false);
            break;
        }
        case mask::core::ComplexStepKind::EndIf: {
            ++rt.currentStep;
            break;
        }
        default:
            ++rt.currentStep;
            break;
        }
    }

    if (rt.active) {
        return nowQpc + MsToQpc(1ULL);
    }
    return 0ULL;
}

void ComplexSequenceEngine::WorkerLoop() noexcept {
    if (stopRequested_.load(std::memory_order_acquire)) {
        AbortAllWorker();
        return;
    }

    mask::timing::TimingEngine seqTiming;
    seqTiming.BoostCurrentThreadRealtimePriority();
    seqTiming.SetSpinPolicy(2U); // Eco: 60..800 us adaptive spin lead, 50 us safety margin

    while (!stopRequested_.load(std::memory_order_acquire)) {
        SyncDirtyConfigs();
        ProcessPendingTriggers();
        ProcessBridgeCommands();

        if (stopRequested_.load(std::memory_order_acquire)) {
            break;
        }

        const uint64_t nowQpc    = NowQpc();
        uint16_t activeMask      = 0U;
        bool hasScheduledWake    = false;
        uint64_t earliestWakeQpc = (std::numeric_limits<uint64_t>::max)();

        for (size_t i = 0; i < mask::core::kMaxComplexSequences; ++i) {
            if (!runtime_[i].active) {
                continue;
            }
            const uint64_t nextQpc = AdvanceSequence(i, nowQpc);
            if (runtime_[i].active) {
                activeMask |= static_cast<uint16_t>(1U << i);
                if (nextQpc != 0ULL) {
                    hasScheduledWake = true;
                    if (nextQpc < earliestWakeQpc) {
                        earliestWakeQpc = nextQpc;
                    }
                }
            }
        }

        activeSequenceBitmask_.store(activeMask, std::memory_order_release);

        if (stopRequested_.load(std::memory_order_acquire)) {
            break;
        }

        // 0.00% CPU while idle or while all active sequences are parked awaiting command approval
        if (activeMask == 0U || !hasScheduledWake) {
            if (wakeEvent_ != nullptr) {
                WaitForSingleObject(wakeEvent_, INFINITE);
            } else {
                Sleep(5);
            }
            continue;
        }

        const uint64_t afterQpc = NowQpc();
        if (earliestWakeQpc > afterQpc && earliestWakeQpc != (std::numeric_limits<uint64_t>::max)()) {
            const uint64_t deltaQpc = earliestWakeQpc - afterQpc;
            const uint64_t deltaNs  = QpcDeltaToNs(deltaQpc);
            if (deltaNs > 0ULL) {
                if (wakeEvent_ != nullptr) {
                    const uint64_t nowTsc    = mask::timing::TimingEngine::ReadTsc();
                    const uint64_t targetTsc = nowTsc + seqTiming.NanosecondsToTsc(deltaNs);
                    (void)seqTiming.WaitUntilTscOrEvent(targetTsc, wakeEvent_, 50'000'000ULL);
                } else {
                    const uint64_t ms = std::clamp<uint64_t>(deltaNs / 1'000'000ULL, 1ULL, 50ULL);
                    Sleep(static_cast<DWORD>(ms));
                }
            }
        }
    }

    AbortAllWorker();
}

} // namespace mask::workflows
