// MacroRuntime core: SSE2 template-SAD kernels with CPUID dispatch, lifecycle, the legacy
// 64-slot deadline engine, aux timed releases and PRNG/jitter math.
// Compiled-rule routing, chain execution and self-tests live in macro_runtime_*.cpp.

#include "macro_runtime_internal.hpp"

namespace mask::runtime {

// =====================================================================================
//  Template SAD Kernels (SSE2 + CPUID Dispatch to AVX2)
// =====================================================================================

uint32_t ComputeTemplateSad16x16Sse2(const uint8_t* a, const uint8_t* b) noexcept {
    if (a == nullptr || b == nullptr) {
        return 0U;
    }
    __m128i acc = _mm_setzero_si128();
    for (size_t offset = 0U; offset < 256U; offset += 16U) {
        const __m128i va = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + offset));
        const __m128i vb = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + offset));
        acc = _mm_add_epi64(acc, _mm_sad_epu8(va, vb));
    }
    const __m128i sum1 = _mm_add_epi64(acc, _mm_srli_si128(acc, 8));
    return static_cast<uint32_t>(_mm_cvtsi128_si64(sum1));
}

uint32_t ComputeTemplateSad32x32Sse2(const uint8_t* a, const uint8_t* b) noexcept {
    if (a == nullptr || b == nullptr) {
        return 0U;
    }
    __m128i acc = _mm_setzero_si128();
    for (size_t offset = 0U; offset < 1024U; offset += 16U) {
        const __m128i va = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + offset));
        const __m128i vb = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + offset));
        acc = _mm_add_epi64(acc, _mm_sad_epu8(va, vb));
    }
    const __m128i sum1 = _mm_add_epi64(acc, _mm_srli_si128(acc, 8));
    return static_cast<uint32_t>(_mm_cvtsi128_si64(sum1));
}

uint32_t ComputeTemplateSad16x16(const uint8_t* a, const uint8_t* b) noexcept {
    static const bool s_hasAvx2 = DetectAvx2Support();
    return s_hasAvx2
        ? ComputeTemplateSad16x16Avx2(a, b)
        : ComputeTemplateSad16x16Sse2(a, b);
}

uint32_t ComputeTemplateSad32x32(const uint8_t* a, const uint8_t* b) noexcept {
    static const bool s_hasAvx2 = DetectAvx2Support();
    return s_hasAvx2
        ? ComputeTemplateSad32x32Avx2(a, b)
        : ComputeTemplateSad32x32Sse2(a, b);
}

// =====================================================================================
//  MacroRuntime Lifecycle & Legacy Slot Engine
// =====================================================================================

MacroRuntime::MacroRuntime(
    mask::core::EngineSharedState& sharedState,
    mask::timing::TimingEngine& timingEngine,
    mask::input::InputDispatcher& dispatcher
) noexcept
    : sharedState_(sharedState)
    , timingEngine_(timingEngine)
    , dispatcher_(dispatcher) {
    DetectCpuCapabilities();
    unsigned int aux = 0;
    const uint64_t seed = __rdtscp(&aux) ^ reinterpret_cast<uintptr_t>(this);
    prngState_ = (seed != 0ULL) ? seed : 0x9E3779B97F4A7C15ULL;
    minPulseFloorTsc_ = timingEngine_.NanosecondsToTsc(mask::core::kMinimumPulseFloorNs);
    monitors_[0] = MonitorBounds{0, 0, 1920, 1080};
    monitorCount_ = 1U;
    ResetArena();
}

void MacroRuntime::ResetArena() noexcept {
    minPulseFloorTsc_ = timingEngine_.NanosecondsToTsc(mask::core::kMinimumPulseFloorNs);
    arena_.nextDeadlineTsc.fill(kNoDeadline);
    arena_.dwellDurationTsc.fill(0);
    arena_.recoveryDurationTsc.fill(0);
    arena_.phase.fill(mask::core::SlotPhase::IDLE);
    arena_.triggerVk.fill(0);
    arena_.outputVk.fill(0);
    arena_.activeDispatchedVk.fill(0);
    arena_.activeDispatchedIsMouse.fill(0);
    arena_.mode.fill(0);
    arena_.isMouse.fill(0);
    arena_.mouseDeltaX.fill(0);
    arena_.mouseDeltaY.fill(0);
    arena_.targetRepeatCount.fill(1);
    arena_.remainingRepeats.fill(0);
    arena_.sequenceStepIndex.fill(0);
    arena_.sequenceStepCount.fill(4);
    arena_.humanizePct.fill(0);
    arena_.socdAssertedVk.fill(0);
    arena_.configuredMask = 0;
    arena_.activeMask = 0;
    arena_.toggleMask = 0;
    auxTimedReleases_.fill(AuxTimedRelease{});
    auxTimedActiveMask_ = 0U;

    ResetCompiledRuntimeState(false);
}

void MacroRuntime::SetComplexSeqTriggerCallback(ComplexSeqTriggerCallback cb) noexcept {
    complexSeqTriggerCallback_.store(cb, std::memory_order_release);
}

void MacroRuntime::DetectCpuCapabilities() noexcept {
    hasAvx2Bmi2_ = DetectAvx2Bmi2Support();
}

bool MacroRuntime::ConfigureSlot(const mask::core::MacroConfig& cfg) noexcept {
    const size_t slot = cfg.slotIndex;
    if (slot >= mask::core::kMaxMacroSlots) {
        return false;
    }

    const uint64_t bit = (1ULL << slot);
    const bool wasConfigured = (arena_.configuredMask & bit) != 0ULL;
    const bool nowConfigured = cfg.enabled && cfg.triggerVk != 0;
    const uint8_t newMode = static_cast<uint8_t>((std::min<unsigned>)(cfg.mode, 4U));
    const bool isSocd = static_cast<mask::core::MacroMode>(newMode) == mask::core::MacroMode::SocdPair;

    const bool updateInPlace =
        wasConfigured && nowConfigured && !isSocd &&
        arena_.mode[slot] == newMode &&
        arena_.triggerVk[slot] == static_cast<uint16_t>(cfg.triggerVk & 0xFFU);

    if (!updateInPlace) {
        StopAndReleaseSlot(slot);
        ReleaseSocdSlot(slot);
    }

    if (!nowConfigured) {
        arena_.configuredMask &= ~bit;
        arena_.humanizePct[slot] = 0;
        return true;
    }

    const uint16_t outVk = static_cast<uint16_t>(cfg.outputVk & 0xFFU);
    arena_.dwellDurationTsc[slot]    = timingEngine_.NanosecondsToTsc(mask::core::ClampPressNs(cfg.dwellDurationNs));
    arena_.recoveryDurationTsc[slot] = timingEngine_.NanosecondsToTsc(mask::core::ClampReleaseNs(cfg.recoveryDurationNs));
    arena_.triggerVk[slot]           = static_cast<uint16_t>(cfg.triggerVk & 0xFFU);
    arena_.outputVk[slot]            = outVk;
    arena_.mode[slot]                = newMode;
    arena_.isMouse[slot]             = mask::input::InputDispatcher::IsMouseVirtualKey(outVk) ? 1U : 0U;
    arena_.mouseDeltaX[slot]         = cfg.mouseDeltaX;
    arena_.mouseDeltaY[slot]         = cfg.mouseDeltaY;
    arena_.targetRepeatCount[slot]   = (std::max<uint32_t>)(cfg.repeatCount, 1U);
    arena_.sequenceStepCount[slot]   = std::clamp<uint8_t>(cfg.stepCount, 1U, static_cast<uint8_t>(mask::core::kMaxSequenceSteps));
    arena_.humanizePct[slot]         = (std::min<uint8_t>)(mask::core::HumanizePercent(cfg), uint8_t{50});

    for (size_t s = 0; s < mask::core::kMaxSequenceSteps; ++s) {
        const auto& stepCfg = cfg.steps[s];
        auto& step = arena_.sequenceSteps[slot][s];
        const uint16_t stepVk = static_cast<uint16_t>(stepCfg.outputVk & 0xFFU);
        step.dwellTsc    = timingEngine_.NanosecondsToTsc(mask::core::ClampPressNs(stepCfg.dwellDurationNs));
        step.recoveryTsc = timingEngine_.NanosecondsToTsc(mask::core::ClampReleaseNs(stepCfg.recoveryDurationNs));
        step.outputVk    = stepVk;
        step.isMouse     = mask::input::InputDispatcher::IsMouseVirtualKey(stepVk) ? 1U : 0U;
        step.enabled     = stepCfg.enabled ? 1U : 0U;
    }

    if (updateInPlace) {
        if ((arena_.activeMask & bit) != 0ULL && arena_.nextDeadlineTsc[slot] >= kNoDeadline) {
            arena_.nextDeadlineTsc[slot] = mask::timing::TimingEngine::ReadTsc();
        }
        arena_.remainingRepeats[slot] = (std::min)(arena_.remainingRepeats[slot], arena_.targetRepeatCount[slot]);
        if (arena_.sequenceStepIndex[slot] >= arena_.sequenceStepCount[slot]) {
            arena_.sequenceStepIndex[slot] = 0;
        }
    } else {
        arena_.remainingRepeats[slot]  = 0;
        arena_.sequenceStepIndex[slot] = 0;
    }

    arena_.configuredMask |= bit;
    return true;
}

void MacroRuntime::ProcessPendingQueues(uint64_t currentTsc) noexcept {
    SyncSnapshotAtTickBoundary();

    if (sharedState_.flushAllRequested.exchange(false, std::memory_order_acq_rel)) {
        AbortAllActiveSlots();
    }

    mask::core::MacroConfig cmd{};
    while (sharedState_.uiCommandQueue.try_pop(cmd)) {
        ConfigureSlot(cmd);
    }

    bool paused = sharedState_.automationPaused.load(std::memory_order_relaxed);
    const bool capturingBind = (sharedState_.captureBindTarget.load(std::memory_order_relaxed) != 0U);
    const bool suppressed = TriggersSuppressed();

    if (suppressed && !wasSuppressed_) {
        ReleaseTriggerFollowingSlots();
        AbortCompiledChainsAndPrimitives();
    }
    wasSuppressed_ = suppressed;

    const uint16_t pauseVk   = sharedState_.globalPauseVk.load(std::memory_order_relaxed);
    const uint16_t stopAllVk = sharedState_.globalStopAllVk.load(std::memory_order_relaxed);
    mask::core::InputTriggerEvent ev{};
    while (sharedState_.inputEventQueue.try_pop(ev)) {
        ++totalHookEventsProcessed_;

        if (pauseVk != 0U && !capturingBind && ev.isDown && ev.vkCode == pauseVk) {
            const bool newPaused = !sharedState_.automationPaused.load(std::memory_order_relaxed);
            sharedState_.automationPaused.store(newPaused, std::memory_order_release);
            if (newPaused) {
                AbortAllActiveSlots();
            } else {
                sharedState_.safeStopReason.store(0U, std::memory_order_release);
            }
            paused = newPaused;
            continue;
        }

        if (stopAllVk != 0U && !capturingBind && ev.isDown && ev.vkCode == stopAllVk) {
            AbortAllActiveSlots();
            continue;
        }

        if (paused || suppressed) {
            continue;
        }

        if (arena_.configuredMask != 0ULL) {
            HandleTriggerTransition(ev, currentTsc);
        }
        if (activeSnap_ != nullptr) {
            HandleCompiledInputEvent(ev, currentTsc);
        }
    }

    mask::core::AuxOutputCommand auxCmd{};
    size_t auxProcessed = 0;
    while (auxProcessed < kMaxAuxBatchPerPass && sharedState_.auxOutputQueue.try_pop(auxCmd)) {
        ++auxProcessed;
        const auto action = static_cast<mask::core::AuxActionKind>(auxCmd.kind);
        if (paused && action != mask::core::AuxActionKind::KeyUp) {
            continue;
        }
        ExecuteAuxOutputCommand(auxCmd, currentTsc);
    }
    if (auxProcessed == kMaxAuxBatchPerPass && !sharedState_.auxOutputQueue.empty()) {
        mask::input::WakeEngine();
    }
}

void MacroRuntime::EvaluateAndExecute(uint64_t currentTsc) noexcept {
    SyncSnapshotAtTickBoundary();

    if (auxTimedActiveMask_ != 0U) {
        ProcessAuxTimedReleases(currentTsc);
    }
    ProcessTimedGamepadReleases(currentTsc);

    if (sharedState_.automationPaused.load(std::memory_order_relaxed)) [[unlikely]] {
        return;
    }

    if (arena_.configuredMask != 0ULL) {
        SyncHoldTriggerStates(currentTsc, !TriggersSuppressed());
    }

    if (arena_.activeMask != 0ULL) {
        const uint64_t expiredMask = hasAvx2Bmi2_
            ? EvaluateExpiredMaskAvx2Bmi2(currentTsc)
            : EvaluateExpiredMaskSse2(currentTsc);

        uint64_t workMask = expiredMask & arena_.activeMask;
        while (workMask != 0ULL) {
            const uint64_t slotIdx = NextSetBitIndex(workMask);
            workMask &= (workMask - 1ULL);
            AdvanceSlotStateMachine(static_cast<size_t>(slotIdx), currentTsc);
        }
    }

    if (activeSnap_ != nullptr) {
        EvaluateCompiledRuntime(currentTsc);
    }
}

uint64_t MacroRuntime::GetEarliestActiveDeadlineTsc() const noexcept {
    uint64_t mask = arena_.activeMask;
    uint64_t earliest = (std::numeric_limits<uint64_t>::max)();
    while (mask != 0ULL) {
        const uint64_t idx = NextSetBitIndex(mask);
        mask &= (mask - 1ULL);
        const uint64_t d = arena_.nextDeadlineTsc[static_cast<size_t>(idx)];
        if (d < kNoDeadline && d < earliest) {
            earliest = d;
        }
    }
    uint32_t auxMask = auxTimedActiveMask_;
    while (auxMask != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, auxMask);
        auxMask &= (auxMask - 1U);
        const uint64_t d = auxTimedReleases_[idx].releaseDeadlineTsc;
        if (d < kNoDeadline && d < earliest) {
            earliest = d;
        }
    }
    const uint64_t compiledEarliest = GetNextCompiledDeadlineTsc();
    if (compiledEarliest < earliest) {
        earliest = compiledEarliest;
    }
    return earliest;
}

void MacroRuntime::TriggerMacroSlot(uint8_t slotIndex, uint64_t currentTsc) noexcept {
    const size_t slot = static_cast<size_t>(slotIndex);
    if (slot >= mask::core::kMaxMacroSlots) {
        return;
    }
    const uint64_t slotBit = (1ULL << slot);
    if ((arena_.configuredMask & slotBit) == 0ULL) {
        return;
    }

    const bool isActive = (arena_.activeMask & slotBit) != 0ULL;
    const auto mode = static_cast<mask::core::MacroMode>(arena_.mode[slot]);
    switch (mode) {
        case mask::core::MacroMode::HoldToLoop:
            if (!isActive) {
                StartSlot(slot, currentTsc);
            } else {
                StopAndReleaseSlot(slot);
            }
            break;

        case mask::core::MacroMode::InfiniteToggleLoop:
            if ((arena_.toggleMask & slotBit) != 0ULL) {
                arena_.toggleMask &= ~slotBit;
                if (arena_.phase[slot] != mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE) {
                    StopAndReleaseSlot(slot);
                }
            } else if (!isActive) {
                arena_.toggleMask |= slotBit;
                StartSlot(slot, currentTsc);
            }
            break;

        case mask::core::MacroMode::RepeatNTimes:
            if (isActive) {
                StopAndReleaseSlot(slot);
            } else {
                arena_.remainingRepeats[slot] = arena_.targetRepeatCount[slot];
                StartSlot(slot, currentTsc);
            }
            break;

        case mask::core::MacroMode::Sequence:
            if ((arena_.toggleMask & slotBit) != 0ULL) {
                arena_.toggleMask &= ~slotBit;
                if (arena_.phase[slot] != mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE) {
                    StopAndReleaseSlot(slot);
                }
            } else if (!isActive) {
                arena_.toggleMask |= slotBit;
                arena_.sequenceStepIndex[slot] = 0;
                StartSlot(slot, currentTsc);
            }
            break;

        case mask::core::MacroMode::SocdPair:
        default:
            break;
    }
}

uint32_t MacroRuntime::GetActiveSlotCount() const noexcept {
    return PopCount64(arena_.activeMask) + PopCount64(static_cast<uint64_t>(activeChainMask_));
}

uint32_t MacroRuntime::GetConfiguredSlotCount() const noexcept {
    return PopCount64(arena_.configuredMask);
}

void MacroRuntime::AbortAllActiveSlots() noexcept {
    uint64_t mask = arena_.activeMask;
    while (mask != 0ULL) {
        const size_t slot = static_cast<size_t>(NextSetBitIndex(mask));
        mask &= (mask - 1ULL);
        StopAndReleaseSlot(slot);
    }
    arena_.toggleMask = 0ULL;

    uint64_t configured = arena_.configuredMask;
    while (configured != 0ULL) {
        const size_t slot = static_cast<size_t>(NextSetBitIndex(configured));
        configured &= (configured - 1ULL);
        ReleaseSocdSlot(slot);
    }

    AbortCompiledChainsAndPrimitives();
    ReleaseAllAuxTimedReleases();
}

void MacroRuntime::ExecuteAuxOutputCommand(const mask::core::AuxOutputCommand& cmd, uint64_t currentTsc) noexcept {
    switch (static_cast<mask::core::AuxActionKind>(cmd.kind)) {
        case mask::core::AuxActionKind::KeyDown:
            if (cmd.vk != 0U) {
                dispatcher_.DispatchKeyTransition(cmd.vk, true);
            }
            break;

        case mask::core::AuxActionKind::KeyUp:
            if (cmd.vk != 0U) {
                CancelAuxTimedReleaseForVk(cmd.vk);
                dispatcher_.DispatchKeyTransition(cmd.vk, false);
            }
            break;

        case mask::core::AuxActionKind::KeyClick:
            if (cmd.vk != 0U) {
                dispatcher_.DispatchKeyTransition(cmd.vk, true);
                if (!mask::input::InputDispatcher::IsWheelVirtualKey(cmd.vk)) {
                    const uint32_t holdMs = (cmd.holdMs != 0U) ? cmd.holdMs : 15U;
                    const uint64_t holdTsc = timingEngine_.NanosecondsToTsc(
                        static_cast<uint64_t>(holdMs) * 1'000'000ULL);
                    ScheduleAuxTimedRelease(cmd.vk, currentTsc + holdTsc);
                }
            }
            break;

        case mask::core::AuxActionKind::MouseMoveRel:
            dispatcher_.DispatchMouseMoveUncoalesced(cmd.argX, cmd.argY);
            break;

        case mask::core::AuxActionKind::MouseMoveAbs:
            dispatcher_.DispatchAbsoluteCursorMove(cmd.argX, cmd.argY);
            break;

        case mask::core::AuxActionKind::MouseScroll:
            dispatcher_.DispatchScrollWheel(cmd.argX, cmd.argY);
            break;

        case mask::core::AuxActionKind::SetLayer: {
            const uint8_t layer = (cmd.auxIndex < mask::core::kMaxLayers)
                ? cmd.auxIndex
                : static_cast<uint8_t>(mask::core::kMaxLayers - 1U);
            sharedState_.activeRemapLayer.store(layer, std::memory_order_release);
            setLayerMask_ = (layer == 0U) ? 1U : ((1U << layer) | 1U);
            RecomputeLayerStackMask();
            break;
        }

        case mask::core::AuxActionKind::ToggleUnlock: {
            const bool cur = sharedState_.remapUnlocked.load(std::memory_order_relaxed);
            sharedState_.remapUnlocked.store(!cur, std::memory_order_release);
            break;
        }

        case mask::core::AuxActionKind::TriggerMacroSlot:
            TriggerMacroSlot(cmd.auxIndex, currentTsc);
            break;

        case mask::core::AuxActionKind::TriggerComplexSeq:
            if (const ComplexSeqTriggerCallback cb = complexSeqTriggerCallback_.load(std::memory_order_acquire)) {
                cb(cmd.auxIndex);
            }
            break;

        default:
            break;
    }
}

void MacroRuntime::ScheduleAuxTimedRelease(uint16_t vk, uint64_t releaseDeadlineTsc) noexcept {
    uint32_t active = auxTimedActiveMask_;
    while (active != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, active);
        active &= (active - 1U);
        if (auxTimedReleases_[idx].vk == vk) {
            auxTimedReleases_[idx].releaseDeadlineTsc = releaseDeadlineTsc;
            return;
        }
    }

    size_t targetIdx = kMaxAuxTimedReleases;
    for (size_t i = 0; i < kMaxAuxTimedReleases; ++i) {
        if (((auxTimedActiveMask_ >> i) & 1U) == 0U) {
            targetIdx = i;
            break;
        }
    }

    if (targetIdx == kMaxAuxTimedReleases) {
        targetIdx = 0;
        uint64_t earliest = auxTimedReleases_[0].releaseDeadlineTsc;
        for (size_t i = 1; i < kMaxAuxTimedReleases; ++i) {
            if (auxTimedReleases_[i].releaseDeadlineTsc < earliest) {
                earliest = auxTimedReleases_[i].releaseDeadlineTsc;
                targetIdx = i;
            }
        }
        if (auxTimedReleases_[targetIdx].active && auxTimedReleases_[targetIdx].vk != 0U) {
            dispatcher_.DispatchKeyTransition(auxTimedReleases_[targetIdx].vk, false);
        }
    }

    auto& entry = auxTimedReleases_[targetIdx];
    entry.releaseDeadlineTsc = releaseDeadlineTsc;
    entry.vk = vk;
    entry.active = true;
    auxTimedActiveMask_ |= static_cast<uint16_t>(1U << targetIdx);
}

void MacroRuntime::CancelAuxTimedReleaseForVk(uint16_t vk) noexcept {
    uint32_t active = auxTimedActiveMask_;
    while (active != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, active);
        active &= (active - 1U);
        auto& entry = auxTimedReleases_[idx];
        if (entry.vk == vk) {
            entry.active = false;
            entry.vk = 0;
            entry.releaseDeadlineTsc = 0;
            auxTimedActiveMask_ &= static_cast<uint16_t>(~(1U << idx));
        }
    }
}

void MacroRuntime::ProcessAuxTimedReleases(uint64_t currentTsc) noexcept {
    uint32_t active = auxTimedActiveMask_;
    while (active != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, active);
        active &= (active - 1U);
        auto& entry = auxTimedReleases_[idx];
        if (entry.active && currentTsc >= entry.releaseDeadlineTsc) {
            const uint16_t vk = entry.vk;
            entry.active = false;
            entry.vk = 0;
            entry.releaseDeadlineTsc = 0;
            auxTimedActiveMask_ &= static_cast<uint16_t>(~(1U << idx));
            if (vk != 0U) {
                dispatcher_.DispatchKeyTransition(vk, false);
            }
        }
    }
}

void MacroRuntime::ReleaseAllAuxTimedReleases() noexcept {
    uint32_t active = auxTimedActiveMask_;
    while (active != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, active);
        active &= (active - 1U);
        auto& entry = auxTimedReleases_[idx];
        if (entry.active && entry.vk != 0U) {
            dispatcher_.DispatchKeyTransition(entry.vk, false);
        }
        entry.active = false;
        entry.vk = 0;
        entry.releaseDeadlineTsc = 0;
    }
    auxTimedActiveMask_ = 0U;
}

bool MacroRuntime::TriggersSuppressed() const noexcept {
    return sharedState_.captureBindTarget.load(std::memory_order_relaxed) != 0U ||
           sharedState_.suppressTriggers.load(std::memory_order_relaxed);
}

bool MacroRuntime::IsPhysicallyHeld(uint16_t vk) const noexcept {
    return sharedState_.physicalKeyState[vk & 0xFFU].load(std::memory_order_relaxed) != 0U;
}

uint64_t MacroRuntime::NextDeadline(uint64_t previousTargetTsc, uint64_t nowTsc, uint64_t durationTsc) noexcept {
    if (previousTargetTsc < kNoDeadline && previousTargetTsc <= nowTsc) {
        const uint64_t ideal = previousTargetTsc + durationTsc;
        if (ideal > nowTsc) {
            return ideal;
        }
    }
    return nowTsc + durationTsc;
}

uint64_t MacroRuntime::EvaluateExpiredMaskAvx2Bmi2(uint64_t currentTsc) const noexcept {
    return EvaluateExpiredMaskAvx2Bmi2Impl(arena_.nextDeadlineTsc.data(), arena_.activeMask, currentTsc);
}

uint64_t MacroRuntime::EvaluateExpiredMaskSse2(uint64_t currentTsc) const noexcept {
    return EvaluateExpiredMaskSse2Impl(arena_.nextDeadlineTsc.data(), arena_.activeMask, currentTsc);
}

uint64_t MacroRuntime::NextSetBitIndex(uint64_t mask) noexcept {
    unsigned long index = 0;
    return _BitScanForward64(&index, mask) ? static_cast<uint64_t>(index) : 64ULL;
}

void MacroRuntime::HandleTriggerTransition(const mask::core::InputTriggerEvent& ev, uint64_t currentTsc) noexcept {
    uint64_t mask = arena_.configuredMask;
    while (mask != 0ULL) {
        const size_t slot = static_cast<size_t>(NextSetBitIndex(mask));
        mask &= (mask - 1ULL);

        const auto mode = static_cast<mask::core::MacroMode>(arena_.mode[slot]);

        if (mode == mask::core::MacroMode::SocdPair) {
            if (ev.vkCode == arena_.triggerVk[slot] || ev.vkCode == arena_.outputVk[slot]) {
                ResolveSocdLastInputPriority(slot, ev.vkCode, ev.isDown);
            }
            continue;
        }

        if (arena_.triggerVk[slot] != ev.vkCode) {
            continue;
        }

        const uint64_t slotBit = (1ULL << slot);
        const bool isActive = (arena_.activeMask & slotBit) != 0ULL;

        switch (mode) {
            case mask::core::MacroMode::HoldToLoop:
                if (ev.isDown) {
                    if (!isActive) {
                        StartSlot(slot, currentTsc);
                    }
                } else {
                    StopAndReleaseSlot(slot);
                }
                break;

            case mask::core::MacroMode::InfiniteToggleLoop:
                if (ev.isDown) {
                    if ((arena_.toggleMask & slotBit) != 0ULL) {
                        arena_.toggleMask &= ~slotBit;
                        if (arena_.phase[slot] != mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE) {
                            StopAndReleaseSlot(slot);
                        }
                    } else if (!isActive) {
                        arena_.toggleMask |= slotBit;
                        StartSlot(slot, currentTsc);
                    }
                }
                break;

            case mask::core::MacroMode::RepeatNTimes:
                if (ev.isDown) {
                    if (isActive) {
                        StopAndReleaseSlot(slot);
                    } else {
                        arena_.remainingRepeats[slot] = arena_.targetRepeatCount[slot];
                        StartSlot(slot, currentTsc);
                    }
                }
                break;

            case mask::core::MacroMode::Sequence:
                if (ev.isDown) {
                    if ((arena_.toggleMask & slotBit) != 0ULL) {
                        arena_.toggleMask &= ~slotBit;
                        if (arena_.phase[slot] != mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE) {
                            StopAndReleaseSlot(slot);
                        }
                    } else if (!isActive) {
                        arena_.toggleMask |= slotBit;
                        arena_.sequenceStepIndex[slot] = 0;
                        StartSlot(slot, currentTsc);
                    }
                }
                break;

            default:
                break;
        }
    }
}

void MacroRuntime::ResolveSocdLastInputPriority(size_t slot, uint16_t changedVk, bool isDown) noexcept {
    const uint16_t primaryVk  = arena_.triggerVk[slot];
    const uint16_t opposingVk = arena_.outputVk[slot];
    if (primaryVk == 0U || opposingVk == 0U || primaryVk == opposingVk) {
        return;
    }
    const uint16_t otherVk = (changedVk == primaryVk) ? opposingVk : primaryVk;

    uint16_t desiredVk = 0;
    if (isDown) {
        desiredVk = changedVk;
    } else if (IsPhysicallyHeld(otherVk)) {
        desiredVk = otherVk;
    }

    const uint16_t assertedVk = arena_.socdAssertedVk[slot];
    if (desiredVk == assertedVk) {
        return;
    }
    dispatcher_.DispatchSeamlessSwap(assertedVk, desiredVk);
    arena_.socdAssertedVk[slot] = desiredVk;
}

void MacroRuntime::ReleaseTriggerFollowingSlots() noexcept {
    uint64_t mask = arena_.configuredMask;
    while (mask != 0ULL) {
        const size_t slot = static_cast<size_t>(NextSetBitIndex(mask));
        mask &= (mask - 1ULL);
        const auto mode = static_cast<mask::core::MacroMode>(arena_.mode[slot]);
        if (mode == mask::core::MacroMode::SocdPair) {
            ReleaseSocdSlot(slot);
        } else if (mode == mask::core::MacroMode::HoldToLoop) {
            StopAndReleaseSlot(slot);
        }
    }
}

void MacroRuntime::ReleaseSocdSlot(size_t slot) noexcept {
    const uint16_t assertedVk = arena_.socdAssertedVk[slot];
    if (assertedVk != 0U) {
        dispatcher_.DispatchKeyTransition(assertedVk, false);
        arena_.socdAssertedVk[slot] = 0;
    }
}

void MacroRuntime::SyncHoldTriggerStates(uint64_t currentTsc, bool allowStart) noexcept {
    uint64_t mask = arena_.configuredMask;
    while (mask != 0ULL) {
        const size_t slot = static_cast<size_t>(NextSetBitIndex(mask));
        mask &= (mask - 1ULL);

        const auto mode = static_cast<mask::core::MacroMode>(arena_.mode[slot]);
        if (mode == mask::core::MacroMode::SocdPair) {
            const uint16_t assertedVk = arena_.socdAssertedVk[slot];
            if (assertedVk != 0U && !IsPhysicallyHeld(assertedVk)) {
                ResolveSocdLastInputPriority(slot, assertedVk, false);
            }
            continue;
        }
        if (mode != mask::core::MacroMode::HoldToLoop) {
            continue;
        }
        const uint16_t trigVk = arena_.triggerVk[slot];
        if (trigVk == 0U) {
            continue;
        }
        const uint64_t slotBit = (1ULL << slot);
        const bool isActive = (arena_.activeMask & slotBit) != 0ULL;

        if (IsPhysicallyHeld(trigVk)) {
            if (!isActive && allowStart) {
                StartSlot(slot, currentTsc);
            }
        } else if (isActive) {
            if (arena_.phase[slot] != mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE) {
                StopAndReleaseSlot(slot);
            }
        }
    }
}

void MacroRuntime::AdvanceSlotStateMachine(size_t slot, uint64_t currentTsc) noexcept {
    const uint64_t targetTsc = arena_.nextDeadlineTsc[slot];
    if (targetTsc < kNoDeadline) {
        timingEngine_.RecordJitterSampleTsc(targetTsc, currentTsc);
    }

    const uint64_t slotBit = (1ULL << slot);
    const auto mode = static_cast<mask::core::MacroMode>(arena_.mode[slot]);
    const bool toggledOn = (arena_.toggleMask & slotBit) != 0ULL;

    switch (arena_.phase[slot]) {
        case mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE: {
            bool shouldStop = false;
            if (mode == mask::core::MacroMode::InfiniteToggleLoop || mode == mask::core::MacroMode::Sequence) {
                shouldStop = !toggledOn;
            } else if (mode == mask::core::MacroMode::HoldToLoop) {
                shouldStop = !IsPhysicallyHeld(arena_.triggerVk[slot]);
            }
            if (shouldStop) {
                StopAndReleaseSlot(slot);
                return;
            }

            if (mode == mask::core::MacroMode::Sequence) {
                const uint8_t count = (std::max<uint8_t>)(1U, arena_.sequenceStepCount[slot]);
                const uint8_t stepIdx = static_cast<uint8_t>(arena_.sequenceStepIndex[slot] % count);
                const uint64_t gapTsc = arena_.sequenceSteps[slot][stepIdx].recoveryTsc;
                if (gapTsc == 0ULL) {
                    arena_.sequenceStepIndex[slot] = static_cast<uint8_t>((stepIdx + 1U) % count);
                    EnterPressPhase(slot, targetTsc, currentTsc, true);
                    return;
                }
                ReleaseSlotOutput(slot);
                const uint64_t jitteredGapTsc = ApplyHumanizeJitterTsc(gapTsc, arena_.humanizePct[slot]);
                arena_.phase[slot] = mask::core::SlotPhase::PHASE_2_RECOVERY_WAIT;
                arena_.nextDeadlineTsc[slot] = NextDeadline(targetTsc, currentTsc, jitteredGapTsc);
                return;
            }

            ReleaseSlotOutput(slot);
            const uint64_t recoveryTsc = arena_.recoveryDurationTsc[slot];
            const uint64_t jitteredRecoveryTsc = ApplyHumanizeJitterTsc(recoveryTsc, arena_.humanizePct[slot]);
            arena_.phase[slot] = mask::core::SlotPhase::PHASE_2_RECOVERY_WAIT;
            arena_.nextDeadlineTsc[slot] = NextDeadline(targetTsc, currentTsc, jitteredRecoveryTsc);
            return;
        }

        case mask::core::SlotPhase::PHASE_2_RECOVERY_WAIT: {
            bool keepRunning = false;
            switch (mode) {
                case mask::core::MacroMode::HoldToLoop:
                    keepRunning = IsPhysicallyHeld(arena_.triggerVk[slot]);
                    break;
                case mask::core::MacroMode::InfiniteToggleLoop:
                    keepRunning = toggledOn;
                    break;
                case mask::core::MacroMode::RepeatNTimes:
                    if (arena_.remainingRepeats[slot] > 1U) {
                        --arena_.remainingRepeats[slot];
                        keepRunning = true;
                    } else {
                        arena_.remainingRepeats[slot] = 0U;
                    }
                    break;
                case mask::core::MacroMode::Sequence:
                    keepRunning = toggledOn;
                    if (keepRunning) {
                        const uint8_t count = (std::max<uint8_t>)(1U, arena_.sequenceStepCount[slot]);
                        arena_.sequenceStepIndex[slot] = static_cast<uint8_t>((arena_.sequenceStepIndex[slot] + 1U) % count);
                    }
                    break;
                default:
                    break;
            }

            if (keepRunning) {
                EnterPressPhase(slot, targetTsc, currentTsc, false);
            } else {
                StopAndReleaseSlot(slot);
            }
            return;
        }

        default:
            StopAndReleaseSlot(slot);
            return;
    }
}

void MacroRuntime::StartSlot(size_t slot, uint64_t currentTsc) noexcept {
    arena_.activeMask |= (1ULL << slot);
    EnterPressPhase(slot, kNoDeadline, currentTsc, false);
}

void MacroRuntime::EnterPressPhase(size_t slot, uint64_t previousTargetTsc, uint64_t currentTsc, bool seamless) noexcept {
    const auto mode = static_cast<mask::core::MacroMode>(arena_.mode[slot]);

    uint16_t outVk = arena_.outputVk[slot];
    uint8_t  outIsMouse = arena_.isMouse[slot];
    uint64_t dwellTsc = arena_.dwellDurationTsc[slot];

    if (mode == mask::core::MacroMode::Sequence) {
        const uint8_t count = (std::max<uint8_t>)(1U, arena_.sequenceStepCount[slot]);
        const auto& step = arena_.sequenceSteps[slot][arena_.sequenceStepIndex[slot] % count];
        outVk      = step.outputVk;
        outIsMouse = step.isMouse;
        dwellTsc   = step.dwellTsc;
    }

    const int32_t dx = arena_.mouseDeltaX[slot];
    const int32_t dy = arena_.mouseDeltaY[slot];
    const uint16_t heldVk = seamless ? arena_.activeDispatchedVk[slot] : uint16_t{0};

    if (mask::input::InputDispatcher::IsWheelVirtualKey(outVk)) {
        if (arena_.activeDispatchedVk[slot] != 0U) {
            ReleaseSlotOutput(slot);
        }
        dispatcher_.DispatchMouseButtonTransition(outVk, true, dx, dy);
        arena_.activeDispatchedVk[slot]      = 0;
        arena_.activeDispatchedIsMouse[slot] = 0;
    } else if (heldVk != 0U) {
        dispatcher_.DispatchSeamlessSwap(heldVk, outVk);
        dispatcher_.DispatchMouseMoveUncoalesced(dx, dy);
        arena_.activeDispatchedVk[slot]      = outVk;
        arena_.activeDispatchedIsMouse[slot] = outIsMouse;
    } else if (outVk != 0U && outIsMouse != 0U) {
        dispatcher_.DispatchMouseButtonTransition(outVk, true, dx, dy);
        arena_.activeDispatchedVk[slot]      = outVk;
        arena_.activeDispatchedIsMouse[slot] = outIsMouse;
    } else {
        if (outVk != 0U) {
            dispatcher_.DispatchKeyTransition(outVk, true);
        }
        dispatcher_.DispatchMouseMoveUncoalesced(dx, dy);
        arena_.activeDispatchedVk[slot]      = outVk;
        arena_.activeDispatchedIsMouse[slot] = (outVk != 0U) ? outIsMouse : uint8_t{0};
    }

    const uint64_t jitteredDwellTsc = ApplyHumanizeJitterTsc(dwellTsc, arena_.humanizePct[slot]);
    arena_.phase[slot] = mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE;
    arena_.nextDeadlineTsc[slot] = NextDeadline(previousTargetTsc, currentTsc, jitteredDwellTsc);
}

void MacroRuntime::ReleaseSlotOutput(size_t slot) noexcept {
    const uint16_t outVk = arena_.activeDispatchedVk[slot];
    if (outVk == 0U) {
        return;
    }
    if (arena_.activeDispatchedIsMouse[slot] != 0U) {
        if (!mask::input::InputDispatcher::IsWheelVirtualKey(outVk)) {
            dispatcher_.DispatchMouseButtonTransition(outVk, false);
        }
    } else {
        dispatcher_.DispatchKeyTransition(outVk, false);
    }
    arena_.activeDispatchedVk[slot]      = 0;
    arena_.activeDispatchedIsMouse[slot] = 0;
}

void MacroRuntime::StopAndReleaseSlot(size_t slot) noexcept {
    ReleaseSlotOutput(slot);
    const uint64_t bit = (1ULL << slot);
    arena_.activeMask &= ~bit;
    arena_.toggleMask &= ~bit;
    arena_.phase[slot] = mask::core::SlotPhase::IDLE;
    arena_.nextDeadlineTsc[slot] = kNoDeadline;
}

// =====================================================================================
//  PRNG & Uniform / Irwin-Hall Gaussian Jitter
// =====================================================================================

uint64_t MacroRuntime::NextRandomU64() noexcept {
    uint64_t x = prngState_;
    if (x == 0ULL) [[unlikely]] {
        x = 0x9E3779B97F4A7C15ULL;
    }
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    prngState_ = x;
    return x * 0x2545F4914F6CDD1DULL;
}

uint64_t MacroRuntime::ApplyHumanizeJitterTsc(uint64_t baseTsc, uint8_t pct) noexcept {
    if (pct == 0U || baseTsc == 0ULL) {
        return baseTsc;
    }
    const uint64_t p = static_cast<uint64_t>((std::min<uint8_t>)(pct, uint8_t{50}));
    const uint64_t q = baseTsc / 100ULL;
    const uint64_t r = baseTsc % 100ULL;
    const uint64_t minMul = 100ULL - p;
    const uint64_t maxMul = 100ULL + p;

    uint64_t minTsc = q * minMul + (r * minMul) / 100ULL;
    const uint64_t maxHiPart = (r * maxMul) / 100ULL;
    uint64_t maxTsc = (std::numeric_limits<uint64_t>::max)();
    if (q <= ((std::numeric_limits<uint64_t>::max)() - maxHiPart) / maxMul) {
        maxTsc = q * maxMul + maxHiPart;
    }

    if (minTsc < minPulseFloorTsc_) {
        minTsc = minPulseFloorTsc_;
    }
    if (maxTsc < minTsc) {
        maxTsc = minTsc;
    }

    const uint64_t span = (maxTsc - minTsc) + 1ULL;
    if (span <= 1ULL) {
        return minTsc;
    }
    uint64_t offset = 0ULL;
    (void)_umul128(NextRandomU64(), span, &offset);
    return minTsc + offset;
}

uint64_t MacroRuntime::ApplyJitterAndSpeedTsc(
    uint64_t rawNs,
    float speedScale,
    mask::rules::JitterMode jitterMode,
    uint8_t jitterPct
) noexcept {
    if (rawNs == 0ULL) {
        return 0ULL;
    }
    const float clampedScale = std::clamp(speedScale, 0.25f, 4.0f);
    const double scaledNsD = static_cast<double>(rawNs) / static_cast<double>(clampedScale);
    const uint64_t scaledNs = (scaledNsD > 0.0) ? static_cast<uint64_t>(std::llround(scaledNsD)) : 0ULL;
    const uint64_t baseTsc = timingEngine_.NanosecondsToTsc(scaledNs);
    if (baseTsc == 0ULL || jitterPct == 0U || jitterMode == mask::rules::JitterMode::Exact) {
        return baseTsc;
    }
    if (jitterMode == mask::rules::JitterMode::Uniform) {
        return ApplyHumanizeJitterTsc(baseTsc, jitterPct);
    }

    // Gaussian +-pct%: 12-term Irwin-Hall bell-curve approximation using two xorshift64* draws
    // (12 uniform 10-bit chunks in [0..1023], sigma = 1023, 3-sigma bound = +-3069 -> +-pct%).
    const uint64_t r1 = NextRandomU64();
    const uint64_t r2 = NextRandomU64();
    int64_t sum = 0;
    for (int i = 0; i < 6; ++i) {
        sum += static_cast<int64_t>((r1 >> (i * 10)) & 0x3FFULL);
        sum += static_cast<int64_t>((r2 >> (i * 10)) & 0x3FFULL);
    }
    constexpr int64_t kMean       = 6138; // 12 * 1023 / 2
    constexpr int64_t kThreeSigma = 3069; // 3 * 1023
    const int64_t centered = std::clamp<int64_t>(sum - kMean, -kThreeSigma, kThreeSigma);

    const uint64_t p = static_cast<uint64_t>((std::min<uint8_t>)(jitterPct, uint8_t{50}));
    const uint64_t maxDeltaTsc = (baseTsc / 100ULL) * p + ((baseTsc % 100ULL) * p) / 100ULL;
    uint64_t magHigh = 0ULL;
    const uint64_t magLow = _umul128(maxDeltaTsc, static_cast<uint64_t>(centered >= 0 ? centered : -centered), &magHigh);
    uint64_t rem = 0ULL;
    const uint64_t deltaTsc = _udiv128(magHigh, magLow, static_cast<uint64_t>(kThreeSigma), &rem);

    if (centered >= 0) {
        return baseTsc + deltaTsc;
    }
    return (baseTsc > deltaTsc) ? (baseTsc - deltaTsc) : 0ULL;
}

} // namespace mask::runtime
