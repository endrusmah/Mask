// PixelTriggerEngine worker thread: wait/tick scheduling, per-frame capture dispatch,
// slot/ROI evaluation, aux-output action dispatch and live preview publication.
// Split from pixel_trigger_engine.cpp: the real-time loop and its action helpers.

#include "pixel_trigger_internal.hpp"
#include "core/timing_engine.hpp"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace mask::triggers {

using namespace pixel_internal;

namespace {

constexpr uint64_t kDueSpinUs = 700ULL;

void PushAuxCommandToShared(
    mask::core::EngineSharedState& sharedState,
    const mask::core::AuxOutputCommand& cmd
) noexcept {
    if (sharedState.auxOutputQueue.try_push(cmd)) {
        mask::input::WakeEngine();
    }
}

void ReleaseHeldKeySlot(mask::core::EngineSharedState& sharedState, TriggerRuntime& rt) noexcept {
    if (!rt.isHoldingKey) {
        return;
    }
    if (rt.heldVk != 0U) {
        mask::core::AuxOutputCommand cmd{};
        cmd.timestampTsc = mask::timing::TimingEngine::ReadTsc();
        cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp);
        cmd.vk           = rt.heldVk;
        PushAuxCommandToShared(sharedState, cmd);
    }
    rt.isHoldingKey = false;
    rt.heldVk       = 0U;
}

void ReleaseAllHeldKeySlots(
    mask::core::EngineSharedState& sharedState,
    std::array<TriggerRuntime, mask::core::kMaxColorTriggers>& runtime
) noexcept {
    for (auto& rt : runtime) {
        ReleaseHeldKeySlot(sharedState, rt);
        rt.delayPending      = false;
        rt.firedWhileMatched = false;
        rt.reanchorPending   = false;
    }
}

[[nodiscard]] bool DispatchTriggerActionSlot(
    mask::core::EngineSharedState& sharedState,
    const mask::core::ColorTriggerConfig& cfg,
    TriggerRuntime& rt
) noexcept {
    mask::core::AuxOutputCommand cmd{};
    cmd.timestampTsc = mask::timing::TimingEngine::ReadTsc();

    const auto kind = static_cast<mask::core::ColorTriggerActionKind>(cfg.actionKind);
    switch (kind) {
        case mask::core::ColorTriggerActionKind::ClickKey: {
            const uint16_t vk = static_cast<uint16_t>(cfg.actionVk & 0xFFU);
            if (vk == 0U) {
                return false;
            }
            cmd.kind   = static_cast<uint8_t>(mask::core::AuxActionKind::KeyClick);
            cmd.vk     = vk;
            cmd.holdMs = cfg.holdMs;
            PushAuxCommandToShared(sharedState, cmd);
            return true;
        }
        case mask::core::ColorTriggerActionKind::HoldKey: {
            const uint16_t vk = static_cast<uint16_t>(cfg.actionVk & 0xFFU);
            if (vk == 0U || rt.isHoldingKey) {
                return false;
            }
            cmd.kind = static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown);
            cmd.vk   = vk;
            PushAuxCommandToShared(sharedState, cmd);
            rt.isHoldingKey = true;
            rt.heldVk       = vk;
            return true;
        }
        case mask::core::ColorTriggerActionKind::RunMacroSlot: {
            cmd.kind     = static_cast<uint8_t>(mask::core::AuxActionKind::TriggerMacroSlot);
            cmd.auxIndex = static_cast<uint8_t>(cfg.linkedIndex % mask::core::kMaxMacroSlots);
            PushAuxCommandToShared(sharedState, cmd);
            return true;
        }
        case mask::core::ColorTriggerActionKind::RunComplexSeq: {
            cmd.kind     = static_cast<uint8_t>(mask::core::AuxActionKind::TriggerComplexSeq);
            cmd.auxIndex = static_cast<uint8_t>(cfg.linkedIndex % mask::core::kMaxComplexSequences);
            PushAuxCommandToShared(sharedState, cmd);
            return true;
        }
        default:
            return false;
    }
}

} // namespace

// =====================================================================================
//  Worker Thread Loop (Legacy Slots + Schema v3 CompiledScreenRoi Sensors)
// =====================================================================================

void PixelTriggerEngine::SignalWake() noexcept {
    if (wakeEvent_ != nullptr) {
        SetEvent(wakeEvent_);
    }
}

void PixelTriggerEngine::PublishPreview(const ColorTriggerPreviewSnapshot& snap) noexcept {
    const uint64_t seq = previewSeq_.load(std::memory_order_relaxed);
    previewSeq_.store(seq + 1ULL, std::memory_order_release);
    std::atomic_signal_fence(std::memory_order_acq_rel);
    previewSnapshot_ = snap;
    std::atomic_signal_fence(std::memory_order_acq_rel);
    previewSeq_.store(seq + 2ULL, std::memory_order_release);
}

DWORD WINAPI PixelTriggerEngine::WorkerThreadProc(LPVOID param) noexcept {
    (void)SetThreadDescription(GetCurrentThread(), L"Mask screen");
    auto* self = static_cast<PixelTriggerEngine*>(param);
    if (self != nullptr) {
        self->WorkerLoop();
    }
    return 0;
}

void PixelTriggerEngine::WaitForNextTick(HANDLE waitTimer, uint32_t intervalUs) noexcept {
    if (stopRequested_.load(std::memory_order_acquire)) {
        return;
    }
    if (waitTimer != nullptr) {
        LARGE_INTEGER dueTime{};
        dueTime.QuadPart = -static_cast<LONGLONG>(intervalUs) * 10LL;
        if (SetWaitableTimer(waitTimer, &dueTime, 0, nullptr, nullptr, FALSE) != FALSE) {
            HANDLE handles[2] = { wakeEvent_, waitTimer };
            WaitForMultipleObjects(2U, handles, FALSE, INFINITE);
            return;
        }
    }
    const DWORD ms = (std::max<DWORD>)(1U, static_cast<DWORD>((intervalUs + 999U) / 1000U));
    WaitForSingleObject(wakeEvent_, ms);
}

void PixelTriggerEngine::WorkerLoop() noexcept {
    HANDLE waitTimer = CreateWaitableTimerExW(
        nullptr,
        nullptr,
        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
        TIMER_ALL_ACCESS
    );
    if (waitTimer == nullptr) {
        waitTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }

    std::array<DxgiDesktopCapture, kMaxMonitors> captures{};
    GdiRoiCapture      gdi{};

    std::array<MonitorInfoEntry, kMaxMonitors> monitors{};
    int monitorCount = EnumerateMonitors(monitors);
    uint64_t lastMonitorRefreshUs = QueryMonotonicUs();

    std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers> localConfigs{};
    auto runtimePtr = std::make_unique<std::array<TriggerRuntime, mask::core::kMaxColorTriggers>>();
    if (!runtimePtr) {
        if (waitTimer != nullptr) {
            CloseHandle(waitTimer);
        }
        return;
    }
    auto& runtime = *runtimePtr;
    uint64_t observedConfigVersion = ~0ULL;

    mask::runtime::CompiledSnapshotHolder* observedHolder = nullptr;
    std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> localSnapshot{};
    uint64_t observedSnapshotGen = 0ULL;
    std::vector<CompiledRoiRuntime> roiRuntimes{};
    std::array<uint64_t, 4> prevPublishedRoiBits{};
    bool hasPublishedRoiBits = false;

    mask::runtime::CompiledScreenRoi localPreviewDirectRoi{};
    uint64_t observedPreviewDirectVersion = ~0ULL;
    CompiledRoiRuntime previewDirectRuntime_{};

    enum class TargetKind : uint8_t {
        LegacySlot    = 0,
        CompiledRoi   = 1,
        DirectPreview = 2
    };
    struct MonitorTargetJob {
        TargetKind  kind{TargetKind::LegacySlot};
        size_t      index{0};
        int32_t     patchLeft{0};
        int32_t     patchTop{0};
        int32_t     patchW{1};
        int32_t     patchH{1};
        bool        needGdi{false};
        bool        reused{false};
        bool        dxgiBatchQueued{false};
        PixelPatch* patchPtr{nullptr};
        const PixelPatch* sharedCapture{nullptr};
        uint64_t*   lastGdiSeedUsPtr{nullptr};
    };
    std::vector<MonitorTargetJob> monJobs;
    monJobs.reserve(mask::runtime::kMaxScreenRoiSensors + mask::core::kMaxColorTriggers + 1);
    std::vector<DxgiDesktopCapture::RoiCopyRequest> batchReqs;
    batchReqs.reserve(monJobs.capacity());
    std::array<std::vector<DxgiDesktopCapture::RoiCopyRequest>, kMaxMonitors> watched; // every area looked at
    for (auto& areas : watched) areas.reserve(monJobs.capacity());

    struct CompiledRoiDispatchInfo {
        bool    armed{false};
        bool    needsCapture{false};
        bool    isPreviewTarget{false};
        bool    isContinuousHold{false};
        uint8_t monIdx{0};
        int32_t screenX{0};
        int32_t screenY{0};
        uint64_t ruleCooldownUs{0};
    };
    // Only touch the active prefix. Each entry is initialized below.
    std::array<CompiledRoiDispatchInfo, mask::runtime::kMaxScreenRoiSensors> roiDispatch{};

    mask::timing::TimingEngine::KeepCurrentThreadFullSpeed();
    DWORD mmcssTask     = 0U;
    HANDLE mmcssHandle  = nullptr;
    bool threadElevated = false;
    auto setLowLatencyThread = [&](bool on) noexcept {
        if (on == threadElevated) {
            return;
        }
        if (on) {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
            mmcssHandle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcssTask);
            if (mmcssHandle == nullptr) {
                mmcssHandle = AvSetMmThreadCharacteristicsW(L"Games", &mmcssTask);
            }
            if (mmcssHandle != nullptr) {
                AvSetMmThreadPriority(mmcssHandle, AVRT_PRIORITY_CRITICAL);
            }
            threadElevated = true;
        } else {
            if (mmcssHandle != nullptr) {
                AvRevertMmThreadCharacteristics(mmcssHandle);
                mmcssHandle = nullptr;
            }
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
            threadElevated = false;
        }
    };

    auto fireSlot = [&](const mask::core::ColorTriggerConfig& cfg, TriggerRuntime& rt) noexcept -> bool {
        return DispatchTriggerActionSlot(sharedState_, cfg, rt);
    };
    auto releaseSlot = [&](TriggerRuntime& rt) noexcept {
        ReleaseHeldKeySlot(sharedState_, rt);
    };

    while (!stopRequested_.load(std::memory_order_acquire)) {
        // 1. Sync legacy 8-slot config updates
        const uint64_t currentVersion = configVersion_.load(std::memory_order_acquire);
        if (currentVersion != observedConfigVersion) {
            const auto prevConfigs = localConfigs;
            AcquireSRWLockShared(&configLock_);
            localConfigs = configs_;
            observedConfigVersion = configVersion_.load(std::memory_order_relaxed);
            ReleaseSRWLockShared(&configLock_);

            for (size_t i = 0; i < mask::core::kMaxColorTriggers; ++i) {
                const auto& oldC = prevConfigs[i];
                const auto& c    = localConfigs[i];
                auto& rt         = runtime[i];
                if (rt.isHoldingKey) {
                    const bool stillHoldSameKey =
                        c.inUse && c.enabled &&
                        c.actionKind == static_cast<uint8_t>(mask::core::ColorTriggerActionKind::HoldKey) &&
                        static_cast<uint16_t>(c.actionVk & 0xFFU) == rt.heldVk;
                    if (!stillHoldSameKey) {
                        ReleaseHeldKeySlot(sharedState_, rt);
                    }
                }
                const bool sampleChanged =
                    oldC.mode != c.mode ||
                    oldC.actionKind != c.actionKind ||
                    oldC.monitorIndex != c.monitorIndex ||
                    oldC.sampleX != c.sampleX ||
                    oldC.sampleY != c.sampleY ||
                    oldC.sampleRadius != c.sampleRadius ||
                    mask::core::GetTriggerMatchRule(oldC) != mask::core::GetTriggerMatchRule(c);
                if (sampleChanged) {
                    rt.vision.Reset();
                    rt.cachedPatch.valid    = false;
                    rt.cachedPatch.fromDxgi = false;
                    rt.delayPending         = false;
                    rt.firedWhileMatched    = false;
                    rt.reanchorPending      = false;
                }
                if (!c.inUse || !c.enabled) {
                    rt.delayPending      = false;
                    rt.firedWhileMatched = false;
                    rt.reanchorPending   = false;
                    rt.vision.Reset();
                    rt.wasArmed          = false;
                }
                if (!c.inUse) {
                    rt.triggersFired  = 0ULL;
                    rt.toggleArmed    = false;
                    rt.lastPipelineUs = 0U;
                    rt.avgPipelineUs  = 0U;
                }
            }
        }

        // 2. Sync Schema v3 CompiledRuleSnapshot from CompiledSnapshotHolder
        mask::runtime::CompiledSnapshotHolder* holder = snapshotHolder_.load(std::memory_order_acquire);
        if (holder != observedHolder) {
            observedHolder      = holder;
            observedSnapshotGen = 0ULL;
            localSnapshot.reset();
            roiRuntimes.clear();
            prevPublishedRoiBits.fill(0ULL);
            hasPublishedRoiBits = false;
        }
        if (holder != nullptr) {
            const uint64_t pubGen = holder->PublishedGeneration();
            if (pubGen != observedSnapshotGen) {
                localSnapshot       = holder->AcquireSnapshot();
                observedSnapshotGen = (localSnapshot != nullptr) ? localSnapshot->generation : pubGen;
                const size_t nRois  = (localSnapshot != nullptr)
                    ? (std::min)(localSnapshot->screenRois.size(), mask::runtime::kMaxScreenRoiSensors)
                    : 0U;
                roiRuntimes.assign(nRois, CompiledRoiRuntime{});
                prevPublishedRoiBits.fill(0ULL);
                hasPublishedRoiBits = false;
            }
        }

        if (resetRequested_.exchange(false, std::memory_order_acq_rel)) {
            ReleaseAllHeldKeySlots(sharedState_, runtime);
            for (auto& rt : runtime) {
                rt.toggleArmed     = false;
                rt.prevArmKeyDown  = false;
                rt.wasArmed        = false;
                rt.cooldownUntilUs = 0ULL;
                rt.vision.Reset();
            }
            for (auto& rts : roiRuntimes) {
                rts.consecutiveMatches = 0U;
                rts.publishedMatched   = false;
                rts.reanchorPending    = false;
                rts.reactionPending    = false;
                rts.vision.Reset();
                rts.cachedDecision = false;
            }
            previewDirectRuntime_.consecutiveMatches = 0U;
            previewDirectRuntime_.publishedMatched   = false;
            previewDirectRuntime_.reanchorPending    = false;
            previewDirectRuntime_.reactionPending    = false;
            previewDirectRuntime_.vision.Reset();
            if (holder != nullptr) {
                holder->ClearScreenRoiStates();
            }
            prevPublishedRoiBits.fill(0ULL);
            hasPublishedRoiBits = false;
        }

        const bool previewOn       = previewActive_.load(std::memory_order_acquire);
        const auto previewMode     = static_cast<PreviewMode>(previewMode_.load(std::memory_order_acquire));
        const uint8_t previewSlot  = previewSlotIndex_.load(std::memory_order_acquire);
        const uint32_t previewCond = previewCondIndex_.load(std::memory_order_acquire);
        const bool isDirectPreview = previewOn && (previewMode == PreviewMode::DirectRoi);
        const bool paused          = sharedState_.automationPaused.load(std::memory_order_acquire) ||
                                     !sharedState_.engineRunning.load(std::memory_order_acquire);
        const bool suppressed      = sharedState_.suppressTriggers.load(std::memory_order_acquire);

        if (isDirectPreview) {
            const uint64_t curDirectVer = previewDirectVersion_.load(std::memory_order_acquire);
            if (curDirectVer != observedPreviewDirectVersion) {
                const auto prevRoi = localPreviewDirectRoi;
                AcquireSRWLockShared(&previewDirectLock_);
                localPreviewDirectRoi = previewDirectRoi_;
                observedPreviewDirectVersion = previewDirectVersion_.load(std::memory_order_relaxed);
                ReleaseSRWLockShared(&previewDirectLock_);

                const bool roiChanged =
                    prevRoi.colorSpace != localPreviewDirectRoi.colorSpace ||
                    prevRoi.matchMode != localPreviewDirectRoi.matchMode ||
                    prevRoi.matchRule != localPreviewDirectRoi.matchRule ||
                    prevRoi.anchor != localPreviewDirectRoi.anchor ||
                    prevRoi.offsetX != localPreviewDirectRoi.offsetX ||
                    prevRoi.offsetY != localPreviewDirectRoi.offsetY ||
                    prevRoi.radiusPx != localPreviewDirectRoi.radiusPx ||
                    prevRoi.monitorIndex != localPreviewDirectRoi.monitorIndex ||
                    prevRoi.templateSize != localPreviewDirectRoi.templateSize;
                if (roiChanged) {
                    previewDirectRuntime_.vision.Reset();
                    previewDirectRuntime_.consecutiveMatches  = 0U;
                    previewDirectRuntime_.publishedMatched    = false;
                    previewDirectRuntime_.reanchorPending     = false;
                    previewDirectRuntime_.reactionPending     = false;
                    previewDirectRuntime_.cachedPatch.valid   = false;
                    previewDirectRuntime_.cachedPatch.fromDxgi = false;
                }
            }
        } else if (previewDirectRuntime_.vision.hasBaseline ||
                   previewDirectRuntime_.publishedMatched ||
                   previewDirectRuntime_.reactionPending) {
            previewDirectRuntime_.vision.Reset();
            previewDirectRuntime_.consecutiveMatches = 0U;
            previewDirectRuntime_.publishedMatched   = false;
            previewDirectRuntime_.reanchorPending    = false;
            previewDirectRuntime_.reactionPending    = false;
        }

        if (paused) {
            ReleaseAllHeldKeySlots(sharedState_, runtime);
            if (holder != nullptr && hasPublishedRoiBits) {
                holder->ClearScreenRoiStates();
                prevPublishedRoiBits.fill(0ULL);
                hasPublishedRoiBits = false;
            }
        }

        bool anyLegacyEnabled = false;
        for (size_t i = 0; i < mask::core::kMaxColorTriggers; ++i) {
            if (localConfigs[i].inUse && localConfigs[i].enabled) {
                anyLegacyEnabled = true;
                break;
            }
        }

        uint32_t previewTargetRoiIdx = mask::runtime::kInvalidIndex;
        if (previewOn && previewMode == PreviewMode::CompiledCondition && localSnapshot != nullptr) {
            if (previewCond < localSnapshot->conditions.size() &&
                localSnapshot->conditions[previewCond].kind == mask::rules::ConditionKind::ScreenRoi) {
                const uint32_t rIdx = localSnapshot->conditions[previewCond].screenRoiIndex;
                if (rIdx < roiRuntimes.size()) {
                    previewTargetRoiIdx = rIdx;
                }
            }
        }

        bool anyCompiledRoiEnabled = false;
        if (localSnapshot != nullptr && !roiRuntimes.empty()) {
            for (size_t r = 0U; r < roiRuntimes.size(); ++r) {
                const auto& roi = localSnapshot->screenRois[r];
                const auto* ownerRule = (roi.ruleIndex != mask::runtime::kInvalidIndex)
                    ? localSnapshot->GetRule(roi.ruleIndex)
                    : nullptr;
                if (ownerRule == nullptr || ownerRule->enabled) {
                    anyCompiledRoiEnabled = true;
                    break;
                }
            }
        }

        // Zero-CPU idle park when no enabled ScreenRoi / legacy slot AND preview is off
        if ((!anyLegacyEnabled && !anyCompiledRoiEnabled && !previewOn) || (paused && !previewOn)) {
            setLowLatencyThread(false);
            for (auto& capture : captures) capture.Shutdown();
            for (auto& rt : runtime) {
                rt.cachedPatch.valid    = false;
                rt.cachedPatch.fromDxgi = false;
            }
            for (auto& rts : roiRuntimes) {
                rts.cachedPatch.valid    = false;
                rts.cachedPatch.fromDxgi = false;
                rts.consecutiveMatches   = 0U;
                rts.publishedMatched     = false;
                rts.reactionPending      = false;
            }
            previewDirectRuntime_.cachedPatch.valid    = false;
            previewDirectRuntime_.cachedPatch.fromDxgi = false;
            previewDirectRuntime_.consecutiveMatches   = 0U;
            previewDirectRuntime_.publishedMatched     = false;
            previewDirectRuntime_.reactionPending      = false;
            if (holder != nullptr && hasPublishedRoiBits) {
                holder->ClearScreenRoiStates();
                prevPublishedRoiBits.fill(0ULL);
                hasPublishedRoiBits = false;
            }
            WaitForSingleObject(wakeEvent_, INFINITE);
            lastMonitorRefreshUs = 0ULL;
            continue;
        }

        const uint64_t nowUs = QueryMonotonicUs();
        if (lastMonitorRefreshUs == 0ULL || (nowUs - lastMonitorRefreshUs) >= 2'000'000ULL) {
            const auto previous = monitors;
            monitorCount = EnumerateMonitors(monitors);
            for (size_t i = 0; i < captures.size(); ++i) {
                const auto& a = previous[i];
                const auto& b = monitors[i];
                if (i >= static_cast<size_t>(monitorCount) || a.left != b.left || a.top != b.top ||
                    a.width != b.width || a.height != b.height || std::wcscmp(a.name, b.name) != 0)
                    captures[i].Shutdown();
            }
            lastMonitorRefreshUs = nowUs;
        }

        std::array<bool, mask::core::kMaxColorTriggers> slotArmed{};
        std::array<bool, mask::core::kMaxColorTriggers> slotNeedsCapture{};
        std::array<int32_t, mask::core::kMaxColorTriggers> slotScreenX{};
        std::array<int32_t, mask::core::kMaxColorTriggers> slotScreenY{};
        std::array<uint8_t, mask::core::kMaxColorTriggers> slotMonIdx{};
        std::array<bool, kMaxMonitors> monitorNeeded{};

        bool anyArmed     = false;
        bool anyDelaySoon = false;
        for (size_t i = 0; i < mask::core::kMaxColorTriggers; ++i) {
            const auto& cfg = localConfigs[i];
            auto& rt        = runtime[i];

            const uint8_t mIdx = (cfg.monitorIndex < static_cast<uint8_t>(monitorCount))
                ? cfg.monitorIndex : 0U;
            slotMonIdx[i] = mIdx;
            if ((cfg.inUse && cfg.enabled) || (previewOn && i == previewSlot))
                ResolveSampleCoords(cfg, monitors[mIdx], slotScreenX[i], slotScreenY[i]);

            bool armed = false;
            if (cfg.inUse && cfg.enabled && !paused) {
                if (cfg.armMode == 0U) {
                    armed = true;
                } else if (cfg.armMode == 1U) {
                    const uint8_t armVk = static_cast<uint8_t>(cfg.armVk & 0xFFU);
                    armed = (armVk != 0U) &&
                            (sharedState_.physicalKeyState[armVk].load(std::memory_order_acquire) != 0U);
                } else if (cfg.armMode == 2U) {
                    const uint8_t armVk = static_cast<uint8_t>(cfg.armVk & 0xFFU);
                    const bool armDown  = (armVk != 0U) &&
                                          (sharedState_.physicalKeyState[armVk].load(std::memory_order_acquire) != 0U);
                    if (armDown && !rt.prevArmKeyDown && !suppressed) {
                        rt.toggleArmed = !rt.toggleArmed;
                    }
                    rt.prevArmKeyDown = armDown;
                    armed             = (armVk != 0U) && rt.toggleArmed;
                }
            } else {
                rt.prevArmKeyDown = false;
            }

            slotArmed[i] = armed;
            if (armed) {
                anyArmed = true;
                if (rt.delayPending && rt.delayFireAtUs <= nowUs + 2'000ULL) {
                    anyDelaySoon = true;
                }
            } else {
                ReleaseHeldKeySlot(sharedState_, rt);
                rt.delayPending      = false;
                rt.firedWhileMatched = false;
                rt.reanchorPending   = false;
                rt.wasArmed          = false;
                rt.vision.Reset();
            }

            const bool isPreviewTarget =
                previewOn && (previewMode == PreviewMode::LegacySlot) && (i == static_cast<size_t>(previewSlot));
            if (armed || isPreviewTarget) {
                slotNeedsCapture[i] = true;
                monitorNeeded[mIdx] = true;
            }
        }

        // Prepare Schema v3 CompiledScreenRoi coordinates & capture needs
        const size_t nRois = roiRuntimes.size();
        bool needCursorPos = isDirectPreview &&
                             (localPreviewDirectRoi.anchor == mask::rules::RoiAnchor::CursorRelative);
        if (!needCursorPos && localSnapshot != nullptr) {
            for (size_t r = 0U; r < nRois; ++r) {
                if (localSnapshot->screenRois[r].anchor == mask::rules::RoiAnchor::CursorRelative) {
                    needCursorPos = true;
                    break;
                }
            }
        }
        POINT cursorPt{};
        const bool hasCursorPos = needCursorPos && (GetCursorPos(&cursorPt) != FALSE);

        if (localSnapshot != nullptr) {
            for (size_t r = 0U; r < nRois; ++r) {
                const auto& roi       = localSnapshot->screenRois[r];
                const auto* ownerRule = (roi.ruleIndex != mask::runtime::kInvalidIndex)
                    ? localSnapshot->GetRule(roi.ruleIndex)
                    : nullptr;
                const bool ruleEnabled = (ownerRule == nullptr) || ownerRule->enabled;
                bool armed             = ruleEnabled && !paused;
                if (roi.matchMode == mask::rules::RoiMatchMode::ColorChange &&
                    ownerRule != nullptr &&
                    ownerRule->triggerMode == mask::rules::TriggerMode::Hold &&
                    ownerRule->triggerVk != 0U) {
                    armed = ruleEnabled && !paused &&
                            (sharedState_.physicalKeyState[ownerRule->triggerVk & 0xFFU].load(std::memory_order_acquire) != 0U);
                }
                const bool isPrev      = (r == static_cast<size_t>(previewTargetRoiIdx));
                auto& info             = roiDispatch[r];
                info = {};
                info.armed             = armed;
                info.isPreviewTarget   = isPrev;
                if (ownerRule != nullptr) {
                    info.isContinuousHold =
                        ownerRule->hasHoldWhileHeldAction ||
                        ownerRule->hasMomentaryLayerAction ||
                        ownerRule->hasHeldGamepadAction;
                    info.ruleCooldownUs = ownerRule->cooldownNs / 1000ULL;
                }
                ResolveCompiledRoiCoords(
                    roi,
                    monitors.data(),
                    monitorCount,
                    static_cast<int32_t>(cursorPt.x),
                    static_cast<int32_t>(cursorPt.y),
                    hasCursorPos,
                    info.screenX,
                    info.screenY,
                    info.monIdx
                );
                if (armed) {
                    anyArmed = true;
                    if (roiRuntimes[r].reactionPending &&
                        roiRuntimes[r].reactionFireAtUs <= nowUs + 4'000ULL) {
                        anyDelaySoon = true;
                    }
                } else {
                    roiRuntimes[r].consecutiveMatches = 0U;
                    roiRuntimes[r].publishedMatched   = false;
                    roiRuntimes[r].reanchorPending    = false;
                    roiRuntimes[r].reactionPending    = false;
                    roiRuntimes[r].vision.Reset();
                    roiRuntimes[r].cachedDecision = false;
                }
                if (armed || isPrev) {
                    info.needsCapture          = true;
                    monitorNeeded[info.monIdx] = true;
                }
            }
        }

        int32_t directScreenX = 0;
        int32_t directScreenY = 0;
        uint8_t directMonIdx  = 0U;
        if (isDirectPreview) {
            ResolveCompiledRoiCoords(
                localPreviewDirectRoi,
                monitors.data(),
                monitorCount,
                static_cast<int32_t>(cursorPt.x),
                static_cast<int32_t>(cursorPt.y),
                hasCursorPos,
                directScreenX,
                directScreenY,
                directMonIdx
            );
            monitorNeeded[directMonIdx] = true;
            if (previewDirectRuntime_.reactionPending &&
                previewDirectRuntime_.reactionFireAtUs <= nowUs + 4'000ULL) {
                anyDelaySoon = true;
            }
        }

        setLowLatencyThread(anyArmed && !paused);

        int neededMonitorCount = 0;
        for (int m = 0; m < monitorCount; ++m) {
            if (monitorNeeded[static_cast<size_t>(m)]) {
                ++neededMonitorCount;
            }
        }

        // Tells the engine which conditions match, if that changed. Runs as soon as one monitor's conditions are
        // decided: the press goes out before the next monitor, the preview and giving the frame back.
        const auto publishRois = [&]() noexcept {
            if (holder == nullptr || localSnapshot == nullptr || roiRuntimes.empty()) return;
            std::array<uint64_t, 4> matchedBits{};
            if (!paused && !suppressed) {
                for (size_t r = 0U; r < nRois; ++r) {
                    if (roiRuntimes[r].publishedMatched) {
                        const uint32_t roiIdx = localSnapshot->screenRois[r].roiIndex;
                        if (roiIdx < mask::runtime::kMaxScreenRoiSensors) {
                            matchedBits[roiIdx >> 6U] |= (1ULL << (roiIdx & 63U));
                        }
                    }
                }
            }
            if (!hasPublishedRoiBits || matchedBits != prevPublishedRoiBits) {
                const mask::input::EngineBorrow borrow;
                holder->PublishScreenRoiStates(localSnapshot->generation, matchedBits.data(), matchedBits.size());
                prevPublishedRoiBits = matchedBits;
                hasPublishedRoiBits  = true;
                mask::input::WakeEngine();
            }
        };

        const bool useBlockingDxgi = (anyArmed && !paused && neededMonitorCount == 1 && !anyDelaySoon);
        bool dxgiBlockedThisPass   = false;
        std::array<size_t, kMaxMonitors> heldFrames;
        heldFrames.fill(kMaxMonitors);

        for (int m = 0; m < monitorCount; ++m) {
            const size_t mu = static_cast<size_t>(m);
            if (!monitorNeeded[mu]) {
                continue;
            }

            const auto& mon              = monitors[mu];
            auto& dxgi = captures[mu];
            const uint32_t dxgiTimeoutMs = useBlockingDxgi ? 4U : 0U;
            size_t dxgiSlotIdx           = kMaxMonitors;
            const auto status            = dxgi.AcquireMonitorFrame(mon, nowUs, dxgiTimeoutMs, dxgiSlotIdx);
            const uint64_t tMonStartUs   = QueryMonotonicUs();

            if (status == DxgiDesktopCapture::AcquireStatus::AccessLost) {
                lastMonitorRefreshUs = 0ULL;
            }
            if (dxgiTimeoutMs > 0U &&
                (status == DxgiDesktopCapture::AcquireStatus::FrameReady ||
                 status == DxgiDesktopCapture::AcquireStatus::WaitTimeout)) {
                dxgiBlockedThisPass = true;
            }

            const int32_t monRight = mon.left + mon.width;
            const int32_t monBot   = mon.top + mon.height;

            monJobs.clear();
            batchReqs.clear();
            watched[mu].clear();

            auto computeCompiledPatchBounds = [&](
                const mask::runtime::CompiledScreenRoi& roi,
                int32_t sx,
                int32_t sy,
                bool isPreviewTarget,
                int32_t& outLeft,
                int32_t& outTop,
                int32_t& outW,
                int32_t& outH
            ) noexcept {
                int32_t reqSpan = 1;
                if (roi.matchMode == mask::rules::RoiMatchMode::TemplateSad) {
                    const int32_t tplSpan = (roi.templateSize == 32U) ? 32 : 16;
                    const int32_t half    = tplSpan / 2;
                    reqSpan = tplSpan;
                    outLeft = std::clamp(sx - half, mon.left, (std::max)(mon.left, monRight - reqSpan));
                    outTop  = std::clamp(sy - half, mon.top,  (std::max)(mon.top,  monBot - reqSpan));
                } else {
                    const int32_t rad        = static_cast<int32_t>(std::min<uint8_t>(roi.radiusPx, static_cast<uint8_t>(kMaxZoneRadius)));
                    const int32_t needRadius = isPreviewTarget ? (std::max)(rad, kMaxLoupeRadius) : rad;
                    reqSpan = std::clamp<int32_t>(needRadius * 2 + 1, 1, kPatchSize);
                    outLeft = std::clamp(sx - needRadius, mon.left, (std::max)(mon.left, monRight - reqSpan));
                    outTop  = std::clamp(sy - needRadius, mon.top,  (std::max)(mon.top,  monBot - reqSpan));
                }
                outW = std::clamp(monRight - outLeft, 1, reqSpan);
                outH = std::clamp(monBot - outTop,    1, reqSpan);
            };

            auto enqueueTargetJob = [&](
                TargetKind kind,
                size_t idx,
                int32_t pLeft,
                int32_t pTop,
                int32_t pW,
                int32_t pH,
                PixelPatch& targetPatch,
                uint64_t& lastGdiSeedUs
            ) noexcept {
                MonitorTargetJob job{};
                job.kind             = kind;
                job.index            = idx;
                job.patchLeft        = pLeft;
                job.patchTop         = pTop;
                job.patchW           = pW;
                job.patchH           = pH;
                job.patchPtr         = &targetPatch;
                job.lastGdiSeedUsPtr = &lastGdiSeedUs;

                const bool cacheMatches =
                    targetPatch.valid &&
                    targetPatch.monitorIndex == static_cast<uint8_t>(m) &&
                    targetPatch.originScreenX == pLeft &&
                    targetPatch.originScreenY == pTop &&
                    targetPatch.width == pW &&
                    targetPatch.height == pH;

                if (status == DxgiDesktopCapture::AcquireStatus::FrameReady) {
                    if ((!dxgi.LastFrameHadPixelChange(dxgiSlotIdx) ||
                         !dxgi.DoesRectIntersectDirty(dxgiSlotIdx, pLeft, pTop, pW, pH)) &&
                        cacheMatches && targetPatch.valid && targetPatch.fromDxgi) {
                        job.reused = true;
                    } else {
                        job.dxgiBatchQueued = true;
                    }
                } else if (status == DxgiDesktopCapture::AcquireStatus::WaitTimeout) {
                    job.reused = cacheMatches && targetPatch.fromDxgi;
                    if (!job.reused) {
                        job.needGdi = true;
                    }
                } else {
                    job.needGdi = true;
                }

                // Common case: several rules target the same crosshair (or sit inside a larger patch).
                // Limit lookup cost on profiles with many unrelated targets.
                if (job.dxgiBatchQueued) {
                    const size_t limit = (std::min<size_t>)(monJobs.size(), 8);
                    for (size_t i = 0; i < limit; ++i) {
                        const auto& prev = monJobs[i];
                        if (!prev.dxgiBatchQueued || prev.sharedCapture != nullptr ||
                            prev.needGdi != job.needGdi) continue;
                        if (pLeft >= prev.patchLeft &&
                            pTop  >= prev.patchTop &&
                            pLeft + pW <= prev.patchLeft + prev.patchW &&
                            pTop  + pH <= prev.patchTop  + prev.patchH) {
                            job.sharedCapture = prev.patchPtr;
                            break;
                        }
                    }
                    if (!job.sharedCapture) {
                        batchReqs.push_back(DxgiDesktopCapture::RoiCopyRequest{
                            pLeft, pTop, pW, pH, static_cast<uint8_t>(m), &targetPatch
                        });
                    }
                }
                monJobs.push_back(job);
                watched[mu].push_back({pLeft, pTop, pW, pH, static_cast<uint8_t>(m), nullptr});
            };

            // 1. Collect capture jobs on this monitor
            for (size_t i = 0; i < mask::core::kMaxColorTriggers; ++i) {
                if (!slotNeedsCapture[i] || slotMonIdx[i] != static_cast<uint8_t>(m)) {
                    continue;
                }
                const auto& cfg            = localConfigs[i];
                auto& rt                   = runtime[i];
                const bool isPreviewTarget =
                    previewOn && (previewMode == PreviewMode::LegacySlot) && (i == static_cast<size_t>(previewSlot));
                const int32_t sx         = slotScreenX[i];
                const int32_t sy         = slotScreenY[i];
                const int32_t rad        = static_cast<int32_t>(
                    std::min<uint8_t>(cfg.sampleRadius, static_cast<uint8_t>(kMaxLoupeRadius)));
                const int32_t needRadius = isPreviewTarget ? kMaxLoupeRadius : rad;
                const int32_t reqSpan    = std::clamp<int32_t>(needRadius * 2 + 1, 1, kPatchSize);
                const int32_t patchLeft  = std::clamp(sx - needRadius, mon.left, (std::max)(mon.left, monRight - reqSpan));
                const int32_t patchTop   = std::clamp(sy - needRadius, mon.top,  (std::max)(mon.top,  monBot - reqSpan));
                const int32_t patchW     = std::clamp(monRight - patchLeft, 1, reqSpan);
                const int32_t patchH     = std::clamp(monBot - patchTop,    1, reqSpan);
                enqueueTargetJob(TargetKind::LegacySlot, i, patchLeft, patchTop, patchW, patchH,
                                 rt.cachedPatch, rt.lastGdiSeedUs);
            }

            if (localSnapshot != nullptr) {
                for (size_t r = 0U; r < nRois; ++r) {
                    const auto& info = roiDispatch[r];
                    if (!info.needsCapture || info.monIdx != static_cast<uint8_t>(m)) {
                        continue;
                    }
                    int32_t pL = 0, pT = 0, pW = 1, pH = 1;
                    computeCompiledPatchBounds(localSnapshot->screenRois[r], info.screenX, info.screenY,
                                               info.isPreviewTarget, pL, pT, pW, pH);
                    enqueueTargetJob(TargetKind::CompiledRoi, r, pL, pT, pW, pH,
                                     roiRuntimes[r].cachedPatch, roiRuntimes[r].lastGdiSeedUs);
                }
            }

            if (isDirectPreview && directMonIdx == static_cast<uint8_t>(m)) {
                int32_t pL = 0, pT = 0, pW = 1, pH = 1;
                computeCompiledPatchBounds(localPreviewDirectRoi, directScreenX, directScreenY,
                                           true, pL, pT, pW, pH);
                enqueueTargetJob(TargetKind::DirectPreview, 0U, pL, pT, pW, pH,
                                 previewDirectRuntime_.cachedPatch, previewDirectRuntime_.lastGdiSeedUs);
            }

            // 2. Batched DXGI atlas copy + immediate ReleaseAcquiredFrame BEFORE CPU analysis
            if (status == DxgiDesktopCapture::AcquireStatus::FrameReady) {
                bool batchOk = true;
                if (!batchReqs.empty()) {
                    batchOk = dxgi.CopyRoiBatchFromAcquiredFrame(
                        dxgiSlotIdx, batchReqs.data(), batchReqs.size()
                    );
                }
                heldFrames[mu] = dxgiSlotIdx; // given back after the press: that call can take tens of microseconds
                if (!batchOk) {
                    for (auto& job : monJobs) {
                        if (job.dxgiBatchQueued) {
                            job.needGdi = true;
                        }
                    }
                }
            }

            // 3. Rate-limited GDI fallback (if DXGI slot alive & awaiting first frame, max 1/33ms per ROI)
            const bool dxgiWaitingFirstFrame =
                dxgi.IsSlotAlive(dxgiSlotIdx) && !dxgi.HasEverReceivedFrame(dxgiSlotIdx);
            const uint64_t gdiCheckUs = dxgiWaitingFirstFrame ? QueryMonotonicUs() : tMonStartUs;
            batchReqs.clear();
            for (const auto& job : monJobs) {
                if (!job.needGdi || job.sharedCapture) {
                    continue;
                }
                PixelPatch& tp = *job.patchPtr;
                if (dxgiWaitingFirstFrame &&
                    *job.lastGdiSeedUsPtr != 0ULL &&
                    (gdiCheckUs - *job.lastGdiSeedUsPtr) < 33'000ULL) {
                    const bool cacheMatches =
                        tp.valid &&
                        tp.monitorIndex == static_cast<uint8_t>(m) &&
                        tp.originScreenX == job.patchLeft &&
                        tp.originScreenY == job.patchTop &&
                        tp.width == job.patchW &&
                        tp.height == job.patchH;
                    if (!cacheMatches) {
                        tp.valid    = false;
                        tp.fromDxgi = false;
                    }
                    continue;
                }

                *job.lastGdiSeedUsPtr = gdiCheckUs;
                batchReqs.push_back({job.patchLeft, job.patchTop, job.patchW, job.patchH,
                                     static_cast<uint8_t>(m), &tp});
            }
            if (!batchReqs.empty()) (void)CaptureGdiBatch(gdi, batchReqs.data(), batchReqs.size());

            // 4. CPU color / template evaluation
            const uint64_t shownUs = (status == DxgiDesktopCapture::AcquireStatus::FrameReady)
                ? dxgi.FrameShownUs(dxgiSlotIdx) : 0ULL;
            for (const auto& job : monJobs) {
                if (job.sharedCapture) {
                    // The root job was captured earlier in this pass. Copy only this
                    // job's sub-region so later anchor changes and WaitTimeout reuses stay safe.
                    const auto& src = *job.sharedCapture;
                    auto& dst = *job.patchPtr;
                    dst.valid    = src.valid;
                    dst.fromDxgi = src.fromDxgi;
                    if (src.valid) {
                        const int32_t offX  = job.patchLeft - src.originScreenX;
                        const int32_t offY  = job.patchTop  - src.originScreenY;
                        const int32_t copyW = job.patchW;
                        const int32_t copyH = job.patchH;
                        if (offX >= 0 && offY >= 0 &&
                            offX + copyW <= src.width &&
                            offY + copyH <= src.height) {
                            dst.originScreenX = job.patchLeft;
                            dst.originScreenY = job.patchTop;
                            dst.monitorIndex  = src.monitorIndex;
                            dst.width         = copyW;
                            dst.height        = copyH;
                            if (copyW == 1 && copyH == 1) {
                                dst.pixels[0] = src.pixels[static_cast<size_t>(offY * kPatchSize + offX)];
                            } else if (offX == 0 && copyW == kPatchSize) {
                                std::memcpy(
                                    dst.pixels,
                                    src.pixels + static_cast<size_t>(offY * kPatchSize),
                                    static_cast<size_t>(copyH) * static_cast<size_t>(kPatchSize) * sizeof(uint32_t)
                                );
                            } else {
                                for (int32_t row = 0; row < copyH; ++row) {
                                    std::memcpy(
                                        dst.pixels + static_cast<size_t>(row * kPatchSize),
                                        src.pixels + static_cast<size_t>((offY + row) * kPatchSize + offX),
                                        static_cast<size_t>(copyW) * sizeof(uint32_t)
                                    );
                                }
                            }
                        } else {
                            dst.valid = false;
                        }
                    }
                }
                const uint64_t evalUs = QueryMonotonicUs();
                if (job.kind == TargetKind::LegacySlot) {
                    const size_t i             = job.index;
                    const auto& cfg            = localConfigs[i];
                    auto& rt                   = runtime[i];
                    const bool isPreviewTarget =
                        previewOn && (previewMode == PreviewMode::LegacySlot) && (i == static_cast<size_t>(previewSlot));
                    (void)EvaluateTriggerSlot(
                        cfg,
                        rt,
                        rt.cachedPatch,
                        slotScreenX[i],
                        slotScreenY[i],
                        slotArmed[i],
                        suppressed,
                        evalUs,
                        isPreviewTarget ? rt.lastLoupeMask : nullptr,
                        fireSlot,
                        releaseSlot
                    );
                    if (status == DxgiDesktopCapture::AcquireStatus::FrameReady || !rt.cachedPatch.fromDxgi) {
                        const uint64_t pipeUs64 = QueryMonotonicUs() - tMonStartUs;
                        const uint32_t pipeUs   = static_cast<uint32_t>((std::min<uint64_t>)(999'999ULL, pipeUs64));
                        rt.lastPipelineUs = pipeUs;
                        rt.avgPipelineUs  = (rt.avgPipelineUs == 0U) ? pipeUs : ((rt.avgPipelineUs * 7U + pipeUs) / 8U);
                    }
                } else if (job.kind == TargetKind::CompiledRoi) {
                    const size_t r    = job.index;
                    const auto& info  = roiDispatch[r];
                    const auto& roi   = localSnapshot->screenRois[r];
                    auto& rts         = roiRuntimes[r];
                    // A clean DXGI rectangle or timeout needs no new scan once
                    // persistence has settled. Keep delayed/reanchored rules live.
                    if (job.reused && rts.cachedDecision && !info.isPreviewTarget &&
                        info.armed && !suppressed && !rts.reactionPending && !rts.reanchorPending &&
                        rts.decisionX == info.screenX && rts.decisionY == info.screenY &&
                        roi.matchMode != mask::rules::RoiMatchMode::ColorChange &&
                        (!rts.lastResult.matched || rts.publishedMatched)) continue;
                    rts.cachedDecision = info.armed && !suppressed && rts.cachedPatch.valid && !info.isPreviewTarget;
                    rts.decisionX = info.screenX;
                    rts.decisionY = info.screenY;
                    rts.frameUs   = shownUs;
                    EvaluateCompiledRoiSlot(
                        roi,
                        localSnapshot.get(),
                        nullptr,
                        rts,
                        rts.cachedPatch,
                        info.screenX,
                        info.screenY,
                        info.armed,
                        suppressed,
                        info.isContinuousHold,
                        info.ruleCooldownUs,
                        evalUs,
                        info.isPreviewTarget ? rts.lastLoupeMask : nullptr
                    );
                    if (status == DxgiDesktopCapture::AcquireStatus::FrameReady || !rts.cachedPatch.fromDxgi) {
                        const uint64_t pipeUs64 = QueryMonotonicUs() - tMonStartUs;
                        const uint32_t pipeUs   = static_cast<uint32_t>((std::min<uint64_t>)(999'999ULL, pipeUs64));
                        rts.lastPipelineUs = pipeUs;
                        rts.avgPipelineUs  = (rts.avgPipelineUs == 0U) ? pipeUs : ((rts.avgPipelineUs * 7U + pipeUs) / 8U);
                    }
                } else {
                    publishRois(); // the preview's own check is always the last job
                    EvaluateCompiledRoiSlot(
                        localPreviewDirectRoi,
                        localSnapshot.get(),
                        nullptr,
                        previewDirectRuntime_,
                        previewDirectRuntime_.cachedPatch,
                        directScreenX,
                        directScreenY,
                        true,
                        false,
                        false,
                        0ULL,
                        evalUs,
                        previewDirectRuntime_.lastLoupeMask
                    );
                    if (status == DxgiDesktopCapture::AcquireStatus::FrameReady ||
                        !previewDirectRuntime_.cachedPatch.fromDxgi) {
                        const uint64_t pipeUs64 = QueryMonotonicUs() - tMonStartUs;
                        const uint32_t pipeUs   = static_cast<uint32_t>((std::min<uint64_t>)(999'999ULL, pipeUs64));
                        previewDirectRuntime_.lastPipelineUs = pipeUs;
                        previewDirectRuntime_.avgPipelineUs  = (previewDirectRuntime_.avgPipelineUs == 0U)
                            ? pipeUs : ((previewDirectRuntime_.avgPipelineUs * 7U + pipeUs) / 8U);
                    }
                }
            }
            publishRois();
        }

        publishRois(); // also when no monitor was looked at
        for (size_t m = 0U; m < kMaxMonitors; ++m) {
            if (heldFrames[m] >= kMaxMonitors) continue;
            captures[m].ExpectChange(heldFrames[m], watched[m].data(), watched[m].size());
            captures[m].ReleaseAcquiredFrame(heldFrames[m]);
        }

        // Publish 15x15 live preview snapshot via lock-free seqlock
        if (previewOn) {
            ColorTriggerPreviewSnapshot snap{};
            if (previewMode == PreviewMode::DirectRoi) {
                if (previewDirectRuntime_.cachedPatch.valid) {
                    FillLoupeFromPatch(
                        previewDirectRuntime_.cachedPatch,
                        directScreenX,
                        directScreenY,
                        snap.loupePixels
                    );
                    std::memcpy(
                        snap.loupeMatchMask,
                        previewDirectRuntime_.lastLoupeMask,
                        sizeof(snap.loupeMatchMask)
                    );
                }
                snap.sampledR       = previewDirectRuntime_.lastResult.sampledR;
                snap.sampledG       = previewDirectRuntime_.lastResult.sampledG;
                snap.sampledB       = previewDirectRuntime_.lastResult.sampledB;
                snap.colorDelta     = previewDirectRuntime_.lastResult.delta;
                snap.sampleX        = directScreenX;
                snap.sampleY        = directScreenY;
                snap.lastPipelineUs = previewDirectRuntime_.lastPipelineUs;
                snap.avgPipelineUs  = previewDirectRuntime_.avgPipelineUs;
                snap.isMatched      = previewDirectRuntime_.publishedMatched;
                snap.isArmed        = true;
                snap.usingDxgi      = previewDirectRuntime_.cachedPatch.valid && previewDirectRuntime_.cachedPatch.fromDxgi;
                snap.isAtomic1x1    = (localPreviewDirectRoi.radiusPx == 0U &&
                                       localPreviewDirectRoi.matchMode != mask::rules::RoiMatchMode::TemplateSad);
                snap.triggersFired  = previewDirectRuntime_.triggersFired;
                PublishPreview(snap);
            } else if (previewMode == PreviewMode::CompiledCondition &&
                localSnapshot != nullptr &&
                previewTargetRoiIdx < roiRuntimes.size()) {
                const auto& rts  = roiRuntimes[previewTargetRoiIdx];
                const auto& info = roiDispatch[previewTargetRoiIdx];
                const auto& roi  = localSnapshot->screenRois[previewTargetRoiIdx];
                if (rts.cachedPatch.valid) {
                    FillLoupeFromPatch(rts.cachedPatch, info.screenX, info.screenY, snap.loupePixels);
                    std::memcpy(snap.loupeMatchMask, rts.lastLoupeMask, sizeof(snap.loupeMatchMask));
                }
                snap.sampledR       = rts.lastResult.sampledR;
                snap.sampledG       = rts.lastResult.sampledG;
                snap.sampledB       = rts.lastResult.sampledB;
                snap.colorDelta     = rts.lastResult.delta;
                snap.sampleX        = info.screenX;
                snap.sampleY        = info.screenY;
                snap.lastPipelineUs = rts.lastPipelineUs;
                snap.avgPipelineUs  = rts.avgPipelineUs;
                snap.isMatched      = rts.publishedMatched;
                snap.isArmed        = info.armed && !suppressed;
                snap.usingDxgi      = rts.cachedPatch.valid && rts.cachedPatch.fromDxgi;
                snap.isAtomic1x1    = (roi.radiusPx == 0U &&
                                       roi.matchMode != mask::rules::RoiMatchMode::TemplateSad);
                snap.triggersFired  = rts.triggersFired;
                PublishPreview(snap);
            } else if (previewMode == PreviewMode::LegacySlot) {
                const size_t pIdx = static_cast<size_t>(previewSlot);
                const auto& rt    = runtime[pIdx];
                if (rt.cachedPatch.valid) {
                    FillLoupeFromPatch(rt.cachedPatch, slotScreenX[pIdx], slotScreenY[pIdx], snap.loupePixels);
                    std::memcpy(snap.loupeMatchMask, rt.lastLoupeMask, sizeof(snap.loupeMatchMask));
                }
                snap.sampledR       = rt.lastResult.sampledR;
                snap.sampledG       = rt.lastResult.sampledG;
                snap.sampledB       = rt.lastResult.sampledB;
                snap.colorDelta     = rt.lastResult.delta;
                snap.sampleX        = slotScreenX[pIdx];
                snap.sampleY        = slotScreenY[pIdx];
                snap.lastPipelineUs = rt.lastPipelineUs;
                snap.avgPipelineUs  = rt.avgPipelineUs;
                snap.isMatched      = rt.lastResult.matched;
                snap.isArmed        = slotArmed[pIdx];
                snap.usingDxgi      = rt.cachedPatch.valid && rt.cachedPatch.fromDxgi;
                snap.isAtomic1x1    = (localConfigs[pIdx].sampleRadius == 0U);
                snap.triggersFired  = rt.triggersFired;
                PublishPreview(snap);
            }
        }

        if (dxgiBlockedThisPass) {
            continue;
        }
        uint32_t waitUs = 16'000U;
        if (anyArmed && !paused) {
            if (sharedState_.spinPolicy.load(std::memory_order_relaxed) == 1U) {
                // A single DXGI source already blocks on its next frame.
                // In fallback/multi-monitor mode avoid a full millisecond
                // of extra latency after every nonblocking acquisition.
                waitUs = anyDelaySoon ? 50U : 100U;
            } else if (anyDelaySoon) {
                waitUs = 100U;
            } else if (neededMonitorCount > 1) {
                const uint32_t cfgUs = sharedState_.armedPollIntervalUs.load(std::memory_order_relaxed);
                waitUs = std::clamp(cfgUs, 250U, 1'000U);
            } else {
                const uint32_t cfgUs = sharedState_.armedPollIntervalUs.load(std::memory_order_relaxed);
                waitUs = std::clamp(cfgUs, 500U, 16'000U);
            }
        } else if ((anyLegacyEnabled || anyCompiledRoiEnabled) && !paused && !previewOn) {
            waitUs = 4'000U;
        }
        // A delayed press is due soon: a timer can be half a millisecond late, so stay awake for the last stretch.
        if (anyDelaySoon) {
            uint64_t dueUs = ~0ULL;
            for (const auto& rts : roiRuntimes) {
                if (rts.reactionPending) dueUs = (std::min)(dueUs, rts.reactionFireAtUs);
            }
            const uint64_t fromUs = QueryMonotonicUs();
            if (dueUs != ~0ULL && dueUs <= fromUs + kDueSpinUs) {
                while (QueryMonotonicUs() < dueUs && !stopRequested_.load(std::memory_order_relaxed)) _mm_pause();
                continue;
            }
            // Until then look for new frames at the usual pace, but wake early enough for that stretch.
            if (dueUs != ~0ULL) waitUs = static_cast<uint32_t>((std::min<uint64_t>)(waitUs, dueUs - fromUs - kDueSpinUs));
        }
        WaitForNextTick(waitTimer, waitUs);
    }

    setLowLatencyThread(false);

    ReleaseAllHeldKeySlots(sharedState_, runtime);
    if (observedHolder != nullptr) {
        observedHolder->ClearScreenRoiStates();
    }
    for (auto& capture : captures) capture.Shutdown();
    gdi.Shutdown();
    if (waitTimer != nullptr) {
        CloseHandle(waitTimer);
    }
}

} // namespace mask::triggers
