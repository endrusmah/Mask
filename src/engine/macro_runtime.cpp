#include "engine/macro_runtime.hpp"

#include <emmintrin.h> // Baseline x64 SSE2 only (zero AVX2 / BMI1 / POPCNT instructions)
#include <intrin.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace mask::runtime {

namespace {

[[nodiscard]] inline uint32_t PopCount64(uint64_t x) noexcept {
    x -= (x >> 1) & 0x5555555555555555ULL;
    x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
    x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
    return static_cast<uint32_t>((x * 0x0101010101010101ULL) >> 56);
}

[[nodiscard]] bool DetectAvx2Support() noexcept {
    int cpuInfo[4]{0, 0, 0, 0};
    __cpuid(cpuInfo, 0);
    const int maxLeaf = cpuInfo[0];

    bool osUsesXSaveXRestor = false;
    if (maxLeaf >= 1) {
        __cpuid(cpuInfo, 1);
        osUsesXSaveXRestor = (cpuInfo[2] & (1 << 27)) != 0; // OSXSAVE
        const bool avxSupported = (cpuInfo[2] & (1 << 28)) != 0;
        if (osUsesXSaveXRestor && avxSupported) {
            const unsigned long long xcrFeatureMask = _xgetbv(_XCR_XFEATURE_ENABLED_MASK);
            osUsesXSaveXRestor = ((xcrFeatureMask & 0x6ULL) == 0x6ULL);
        }
    }

    if (maxLeaf >= 7 && osUsesXSaveXRestor) {
        __cpuidex(cpuInfo, 7, 0);
        return (cpuInfo[1] & (1 << 5)) != 0; // EBX bit 5: AVX2
    }
    return false;
}

[[nodiscard]] bool DetectAvx2Bmi2Support() noexcept {
    int cpuInfo[4]{0, 0, 0, 0};
    __cpuid(cpuInfo, 0);
    const int maxLeaf = cpuInfo[0];

    bool osUsesXSaveXRestor = false;
    if (maxLeaf >= 1) {
        __cpuid(cpuInfo, 1);
        osUsesXSaveXRestor = (cpuInfo[2] & (1 << 27)) != 0;
        const bool avxSupported = (cpuInfo[2] & (1 << 28)) != 0;
        if (osUsesXSaveXRestor && avxSupported) {
            const unsigned long long xcrFeatureMask = _xgetbv(_XCR_XFEATURE_ENABLED_MASK);
            osUsesXSaveXRestor = ((xcrFeatureMask & 0x6ULL) == 0x6ULL);
        }
    }

    if (maxLeaf >= 7 && osUsesXSaveXRestor) {
        __cpuidex(cpuInfo, 7, 0);
        const bool hasAvx2 = (cpuInfo[1] & (1 << 5)) != 0; // EBX bit 5: AVX2
        const bool hasBmi2 = (cpuInfo[1] & (1 << 8)) != 0; // EBX bit 8: BMI2
        const bool hasBmi1 = (cpuInfo[1] & (1 << 3)) != 0; // EBX bit 3: BMI1
        return (hasAvx2 && hasBmi2 && hasBmi1);
    }
    return false;
}

/**
 * @brief SSE2 baseline evaluator across active 2-slot pairs for CPUs without AVX2.
 */
[[nodiscard]] uint64_t EvaluateExpiredMaskSse2Impl(
    const uint64_t* deadlines,
    uint64_t activeMask,
    uint64_t currentTsc
) noexcept {
    if (activeMask == 0ULL || deadlines == nullptr) {
        return 0ULL;
    }

    const __m128i vSignFlip   = _mm_set1_epi64x(static_cast<long long>(0x8000000080000000ULL));
    const __m128i vNowFlipped = _mm_xor_si128(
        _mm_set1_epi64x(static_cast<long long>(currentTsc)),
        vSignFlip);

    auto evalPair = [&](size_t pair) noexcept -> uint64_t {
        const __m128i vDead        = _mm_loadu_si128(reinterpret_cast<const __m128i*>(deadlines + (pair * 2)));
        const __m128i vDeadFlipped = _mm_xor_si128(vDead, vSignFlip);

        const __m128i cmp32        = _mm_cmpgt_epi32(vDeadFlipped, vNowFlipped);
        const __m128i eq32         = _mm_cmpeq_epi32(vDeadFlipped, vNowFlipped);
        const __m128i cmpLow       = _mm_shuffle_epi32(cmp32, _MM_SHUFFLE(2, 2, 0, 0));
        const __m128i cmpHi        = _mm_shuffle_epi32(cmp32, _MM_SHUFFLE(3, 3, 1, 1));
        const __m128i eqHi         = _mm_shuffle_epi32(eq32, _MM_SHUFFLE(3, 3, 1, 1));
        const __m128i deadGtNow64  = _mm_or_si128(cmpHi, _mm_and_si128(eqHi, cmpLow));

        const uint32_t gtMask2 = static_cast<uint32_t>(_mm_movemask_pd(_mm_castsi128_pd(deadGtNow64))) & 0x3U;
        const uint32_t geMask2 = (~gtMask2) & 0x3U;
        return static_cast<uint64_t>(geMask2) << (pair * 2);
    };

    if ((activeMask >> 2) == 0ULL) {
        return evalPair(0) & activeMask;
    }

    uint64_t expiredMask = 0ULL;
    for (size_t pair = 0; pair < 32; ++pair) {
        if (((activeMask >> (pair * 2)) & 0x3ULL) == 0ULL) {
            continue;
        }
        expiredMask |= evalPair(pair);
    }

    return expiredMask & activeMask;
}

[[nodiscard]] bool EvalCompareDouble(double lhs, mask::rules::CompareOp op, double rhs) noexcept {
    switch (op) {
        case mask::rules::CompareOp::Eq: return lhs == rhs;
        case mask::rules::CompareOp::Ne: return lhs != rhs;
        case mask::rules::CompareOp::Gt: return lhs > rhs;
        case mask::rules::CompareOp::Ge: return lhs >= rhs;
        case mask::rules::CompareOp::Lt: return lhs < rhs;
        case mask::rules::CompareOp::Le: return lhs <= rhs;
        default: return false;
    }
}

[[nodiscard]] bool EvalCompareInt64(int64_t lhs, mask::rules::CompareOp op, int64_t rhs) noexcept {
    switch (op) {
        case mask::rules::CompareOp::Eq: return lhs == rhs;
        case mask::rules::CompareOp::Ne: return lhs != rhs;
        case mask::rules::CompareOp::Gt: return lhs > rhs;
        case mask::rules::CompareOp::Ge: return lhs >= rhs;
        case mask::rules::CompareOp::Lt: return lhs < rhs;
        case mask::rules::CompareOp::Le: return lhs <= rhs;
        default: return false;
    }
}

struct Point2d {
    double x{0.0};
    double y{0.0};
};

[[nodiscard]] Point2d EvalDeCasteljau(
    const mask::rules::Point2f* pts,
    uint32_t count,
    double t
) noexcept {
    if (pts == nullptr || count == 0U) {
        return Point2d{};
    }
    if (count == 1U) {
        return Point2d{static_cast<double>(pts[0].x), static_cast<double>(pts[0].y)};
    }
    constexpr size_t kMaxStackPts = 32U;
    const size_t n = (std::min<size_t>)(count, kMaxStackPts);
    Point2d buf[kMaxStackPts]{};
    for (size_t i = 0U; i < n; ++i) {
        buf[i].x = static_cast<double>(pts[i].x);
        buf[i].y = static_cast<double>(pts[i].y);
    }
    const double u = 1.0 - t;
    for (size_t r = 1U; r < n; ++r) {
        for (size_t i = 0U; i < n - r; ++i) {
            buf[i].x = u * buf[i].x + t * buf[i + 1U].x;
            buf[i].y = u * buf[i].y + t * buf[i + 1U].y;
        }
    }
    return buf[0];
}

[[nodiscard]] int16_t FloatAxisToInt16(float val) noexcept {
    const float clamped = std::clamp(val, -1.0f, 1.0f);
    if (clamped >= 0.0f) {
        return static_cast<int16_t>(std::llround(static_cast<double>(clamped) * 32767.0));
    }
    return static_cast<int16_t>(std::llround(static_cast<double>(clamped) * 32768.0));
}

[[nodiscard]] uint8_t FloatTriggerToUint8(float val) noexcept {
    const float clamped = std::clamp(val, 0.0f, 1.0f);
    return static_cast<uint8_t>(std::llround(static_cast<double>(clamped) * 255.0));
}

} // namespace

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

// =====================================================================================
//  Schema v3 Snapshot Binding & Compiled State Management
// =====================================================================================

void MacroRuntime::SetSnapshotHolder(CompiledSnapshotHolder* holder) noexcept {
    snapshotHolder_ = holder;
    SyncSnapshotAtTickBoundary();
}

void MacroRuntime::SetCompiledSnapshot(std::shared_ptr<const CompiledRuleSnapshot> snapshot) noexcept {
    ownedSnapshot_ = std::move(snapshot);
    activeSnap_    = ownedSnapshot_.get();
    const uint64_t newGen = (activeSnap_ != nullptr) ? activeSnap_->generation : 0ULL;
    if (newGen != cachedSnapshotGen_) {
        cachedSnapshotGen_ = newGen;
        ResetCompiledRuntimeState(true);
    }
}

void MacroRuntime::SyncSnapshotAtTickBoundary() noexcept {
    if (snapshotHolder_ == nullptr) {
        return;
    }
    const uint64_t pubGen = snapshotHolder_->PublishedGeneration();
    if (pubGen != cachedSnapshotGen_) {
        ownedSnapshot_     = snapshotHolder_->AcquireSnapshot();
        activeSnap_        = ownedSnapshot_.get();
        cachedSnapshotGen_ = pubGen;
        ResetCompiledRuntimeState(true);
    }
}

void MacroRuntime::SetScreenRoiMatched(uint32_t roiIndex, bool matched) noexcept {
    if (roiIndex < kMaxScreenRoiSensors) {
        const size_t w = roiIndex >> 6U;
        const uint64_t bit = 1ULL << (roiIndex & 63U);
        if (matched) {
            localScreenRoiBits_[w] |= bit;
        } else {
            localScreenRoiBits_[w] &= ~bit;
        }
    }
    if (snapshotHolder_ != nullptr && activeSnap_ != nullptr) {
        snapshotHolder_->SetScreenRoiMatched(activeSnap_->generation, roiIndex, matched);
    }
}

void MacroRuntime::SetMonitorRects(const MonitorBounds* monitors, size_t count) noexcept {
    if (monitors == nullptr || count == 0U) {
        return;
    }
    const size_t n = (std::min<size_t>)(count, monitors_.size());
    for (size_t i = 0U; i < n; ++i) {
        monitors_[i] = monitors[i];
    }
    monitorCount_ = n;
}

void MacroRuntime::SetBridgeCallback(RuntimeBridgeCallback cb) noexcept {
    bridgeCallback_.store(cb, std::memory_order_release);
}

bool MacroRuntime::PopBridgeCommand(RuntimeBridgeCommand& outCmd) noexcept {
    return bridgeQueue_.try_pop(outCmd);
}

uint8_t MacroRuntime::GetHighestActiveLayer() const noexcept {
    unsigned long highest = 0;
    if (layerStackMask_ != 0U && _BitScanReverse(&highest, layerStackMask_)) {
        return static_cast<uint8_t>(highest);
    }
    return 0U;
}

int64_t MacroRuntime::GetVarValue(uint16_t slot) const noexcept {
    return (slot < kMaxVarSlots) ? vars_[slot] : 0LL;
}

bool MacroRuntime::IsCooldownReady(uint16_t slot, uint64_t currentTsc) const noexcept {
    return (slot >= kMaxCooldownSlots) || (currentTsc >= cooldownExpireTsc_[slot]);
}

uint32_t MacroRuntime::GetActiveChainCount() const noexcept {
    return PopCount64(static_cast<uint64_t>(activeChainMask_));
}

uint64_t MacroRuntime::GetNextCompiledDeadlineTsc() const noexcept {
    uint64_t earliest = (std::numeric_limits<uint64_t>::max)();
    uint32_t cmask = activeChainMask_;
    while (cmask != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, cmask);
        cmask &= (cmask - 1U);
        const uint64_t d = chainPool_[idx].nextDeadlineTsc;
        if (d < kNoDeadline && d < earliest) {
            earliest = d;
        }
    }
    for (const auto& td : tapDanceStates_) {
        if (td.active && td.deadlineTsc < kNoDeadline && td.deadlineTsc < earliest) {
            earliest = td.deadlineTsc;
        }
    }
    for (const auto& bk : bufferedChordKeys_) {
        if (bk.active && bk.deadlineTsc < kNoDeadline && bk.deadlineTsc < earliest) {
            earliest = bk.deadlineTsc;
        }
    }
    for (const auto& gp : gamepadTimedReleases_) {
        if (gp.active && gp.releaseDeadlineTsc < kNoDeadline && gp.releaseDeadlineTsc < earliest) {
            earliest = gp.releaseDeadlineTsc;
        }
    }
    return earliest;
}

void MacroRuntime::ResetCompiledRuntimeState(bool preserveVarsAndToggles) noexcept {
    AbortCompiledChainsAndPrimitives();
    ruleCooldownExpireTsc_.fill(0ULL);
    rulePendingQueueCount_.fill(0U);
    alwaysActivePrevCondBits_.fill(0ULL);
    localScreenRoiBits_.fill(0ULL);
    audioPersistenceStartTsc_.fill(0ULL);
    if (!preserveVarsAndToggles) {
        vars_.fill(0LL);
        cooldownExpireTsc_.fill(0ULL);
        ruleToggleBits_.fill(0ULL);
        setLayerMask_     = 1U;
        toggleLayerMask_  = 0U;
        RecomputeLayerStackMask();
    }
}

void MacroRuntime::RecomputeLayerStackMask() noexcept {
    layerStackMask_ = 1U | setLayerMask_ | toggleLayerMask_ | momentaryLayerMask_ | oneShotLayerMask_;
    sharedState_.activeLayerMask.store(layerStackMask_, std::memory_order_release);
    sharedState_.activeRemapLayer.store(GetHighestActiveLayer(), std::memory_order_release);
}

void MacroRuntime::AcquireMomentaryLayer(ChainInstance& inst, uint8_t layer) noexcept {
    if (layer >= mask::core::kMaxLayers) {
        return;
    }
    const uint32_t bit = 1U << layer;
    if ((inst.heldMomentaryLayerMask & bit) == 0U) {
        inst.heldMomentaryLayerMask |= bit;
        if (momentaryHoldCounts_[layer] < 255U) {
            ++momentaryHoldCounts_[layer];
        }
        momentaryLayerMask_ |= bit;
        RecomputeLayerStackMask();
    }
}

void MacroRuntime::ReleaseInstanceResources(ChainInstance& inst) noexcept {
    if (inst.activePulseVk != 0U) {
        dispatcher_.DispatchKeyTransition(inst.activePulseVk, false);
        inst.activePulseVk = 0U;
    }
    for (size_t w = 0U; w < 4U; ++w) {
        uint64_t bits = inst.heldVkBits[w];
        while (bits != 0ULL) {
            const uint32_t bitIdx = static_cast<uint32_t>(NextSetBitIndex(bits));
            bits &= (bits - 1ULL);
            const uint16_t vk = static_cast<uint16_t>((w << 6U) | bitIdx);
            if (vk != 0U) {
                dispatcher_.DispatchKeyTransition(vk, false);
            }
        }
        inst.heldVkBits[w] = 0ULL;
    }
    if (inst.heldMomentaryLayerMask != 0U) {
        uint32_t mm = inst.heldMomentaryLayerMask;
        while (mm != 0U) {
            unsigned long layer = 0;
            _BitScanForward(&layer, mm);
            mm &= (mm - 1U);
            if (momentaryHoldCounts_[layer] > 0U) {
                --momentaryHoldCounts_[layer];
                if (momentaryHoldCounts_[layer] == 0U) {
                    momentaryLayerMask_ &= ~(1U << layer);
                }
            }
        }
        inst.heldMomentaryLayerMask = 0U;
        RecomputeLayerStackMask();
    }
    if (inst.heldGamepadButtons != 0U || inst.heldGamepadTargetsMask != 0U) {
        gpButtons_ &= static_cast<uint16_t>(~inst.heldGamepadButtons);
        if (inst.heldGamepadTargetsMask & (1U << 1)) gpLx_ = 0;
        if (inst.heldGamepadTargetsMask & (1U << 2)) gpLy_ = 0;
        if (inst.heldGamepadTargetsMask & (1U << 3)) gpRx_ = 0;
        if (inst.heldGamepadTargetsMask & (1U << 4)) gpRy_ = 0;
        if (inst.heldGamepadTargetsMask & (1U << 5)) gpLt_ = 0;
        if (inst.heldGamepadTargetsMask & (1U << 6)) gpRt_ = 0;
        inst.heldGamepadButtons     = 0U;
        inst.heldGamepadTargetsMask = 0U;
        PushGamepadReport(sharedState_.simulateOnly.load(std::memory_order_relaxed));
    }
}

void MacroRuntime::StopAndReleaseChainInstance(size_t idx) noexcept {
    if (idx >= kMaxConcurrentChains) {
        return;
    }
    auto& inst = chainPool_[idx];
    if (!inst.active) {
        return;
    }
    ReleaseInstanceResources(inst);
    inst.active          = false;
    inst.phase           = ChainPhase::Idle;
    inst.nextDeadlineTsc = kNoDeadline;
    inst.loopDepth       = 0U;
    activeChainMask_ &= ~(1U << idx);
}

void MacroRuntime::AbortCompiledChainsAndPrimitives() noexcept {
    uint32_t cmask = activeChainMask_;
    while (cmask != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, cmask);
        cmask &= (cmask - 1U);
        StopAndReleaseChainInstance(idx);
    }
    for (size_t i = 0U; i < kMaxTrackedSocdPairs; ++i) {
        ReleaseCompiledSocdPair(i);
    }
    tapDanceStates_.fill(TapDanceKeyState{});
    chordStates_.fill(ChordRuntimeState{});
    bufferedChordKeys_.fill(BufferedChordKey{});
    for (size_t w = 0U; w < 4U; ++w) {
        uint64_t bits = chordFallbackPressedVkBits_[w];
        while (bits != 0ULL) {
            const uint32_t bitIdx = static_cast<uint32_t>(NextSetBitIndex(bits));
            bits &= (bits - 1ULL);
            const uint16_t vk = static_cast<uint16_t>((w << 6U) | bitIdx);
            if (vk != 0U) {
                dispatcher_.DispatchKeyTransition(vk, false);
            }
        }
        chordFallbackPressedVkBits_[w] = 0ULL;
    }
    gamepadTimedReleases_.fill(GamepadTimedRelease{});
    rulePendingQueueCount_.fill(0U);
    momentaryHoldCounts_.fill(0U);
    momentaryLayerMask_     = 0U;
    oneShotLayerMask_       = 0U;
    oneShotArmedOnThisDown_ = false;
    oneShotTriggerVk_       = 0U;
    RecomputeLayerStackMask();

    if (gpButtons_ != 0U || gpLt_ != 0U || gpRt_ != 0U ||
        gpLx_ != 0 || gpLy_ != 0 || gpRx_ != 0 || gpRy_ != 0) {
        gpButtons_ = 0U;
        gpLt_ = 0U;
        gpRt_ = 0U;
        gpLx_ = 0;
        gpLy_ = 0;
        gpRx_ = 0;
        gpRy_ = 0;
        PushGamepadReport(sharedState_.simulateOnly.load(std::memory_order_relaxed));
    }
}

bool MacroRuntime::IsLocalScreenRoiMatched(uint32_t roiIndex) const noexcept {
    if (roiIndex >= kMaxScreenRoiSensors) {
        return false;
    }
    return ((localScreenRoiBits_[roiIndex >> 6U] >> (roiIndex & 63U)) & 1ULL) != 0ULL;
}

bool MacroRuntime::EvaluateCompiledCondition(uint32_t condIdx, uint64_t currentTsc) noexcept {
    if (activeSnap_ == nullptr || condIdx >= activeSnap_->conditions.size()) {
        return false;
    }
    const auto& c = activeSnap_->conditions[condIdx];
    bool raw = false;

    switch (c.kind) {
        case mask::rules::ConditionKind::ScreenRoi: {
            if (snapshotHolder_ != nullptr &&
                snapshotHolder_->IsScreenRoiMatched(activeSnap_->generation, c.screenRoiIndex)) {
                raw = true;
            } else {
                raw = IsLocalScreenRoiMatched(c.screenRoiIndex);
            }
            break;
        }

        case mask::rules::ConditionKind::AudioPeak: {
            const size_t band = (static_cast<size_t>(c.audioBand) < 4U)
                ? static_cast<size_t>(c.audioBand) : 0U;
            const int32_t peakDbX100 = sharedState_.audioPeakDbX100[band].load(std::memory_order_acquire);
            const int32_t threshX100 = static_cast<int32_t>(std::llround(static_cast<double>(c.audioThresholdDb) * 100.0));
            const bool above = (peakDbX100 >= threshX100);
            if (c.audioPersistenceMs == 0U || c.audioSensorSlot >= kMaxAudioSensors) {
                raw = above;
            } else if (!above) {
                audioPersistenceStartTsc_[c.audioSensorSlot] = 0ULL;
                raw = false;
            } else {
                uint64_t& startTsc = audioPersistenceStartTsc_[c.audioSensorSlot];
                if (startTsc == 0ULL) {
                    startTsc = currentTsc;
                }
                const uint64_t reqTsc = timingEngine_.NanosecondsToTsc(
                    static_cast<uint64_t>(c.audioPersistenceMs) * 1'000'000ULL);
                raw = (currentTsc >= startTsc) && ((currentTsc - startTsc) >= reqTsc);
            }
            break;
        }

        case mask::rules::ConditionKind::StateCheck: {
            switch (c.stateKind) {
                case mask::rules::StateCheckKind::KeyHeld:
                    raw = IsPhysicallyHeld(c.vkCode);
                    break;
                case mask::rules::StateCheckKind::LayerIs:
                    raw = (c.layerId < mask::core::kMaxLayers) &&
                          ((layerStackMask_ & (1U << c.layerId)) != 0U);
                    break;
                case mask::rules::StateCheckKind::VarCompare: {
                    const int64_t curVal = c.isBuiltinUnlocked
                        ? (sharedState_.remapUnlocked.load(std::memory_order_acquire) ? 1LL : 0LL)
                        : ((c.varSlot < kMaxVarSlots) ? vars_[c.varSlot] : 0LL);
                    raw = c.compareValIsExactInt
                        ? EvalCompareInt64(curVal, c.compareOp, c.compareValInt)
                        : EvalCompareDouble(static_cast<double>(curVal), c.compareOp, c.compareVal);
                    break;
                }
                case mask::rules::StateCheckKind::CooldownReady:
                    raw = (c.cooldownSlot >= kMaxCooldownSlots) ||
                          (currentTsc >= cooldownExpireTsc_[c.cooldownSlot]);
                    break;
                case mask::rules::StateCheckKind::RandomChance: {
                    uint64_t roll = 0ULL;
                    (void)_umul128(NextRandomU64(), 100ULL, &roll);
                    raw = (static_cast<double>(roll) < c.compareVal);
                    break;
                }
            }
            break;
        }
    }

    return c.invert ? !raw : raw;
}

bool MacroRuntime::EvaluateRuleEntryConditions(
    const CompiledRule& rule,
    uint64_t currentTsc,
    bool& outSkipFirstAction
) noexcept {
    outSkipFirstAction = false;
    if (rule.conditionCount == 0U || activeSnap_ == nullptr) {
        return true;
    }

    const bool isAnd = (rule.conditionOp == mask::rules::ConditionGroupOp::And);
    bool anyPassed = false;
    bool allPassed = true;
    bool hasBlockFail = false;
    bool hasSkipNextFail = false;

    for (uint32_t i = 0U; i < rule.conditionCount; ++i) {
        const uint32_t cIdx = rule.firstConditionIdx + i;
        if (cIdx >= activeSnap_->conditions.size()) {
            continue;
        }
        const bool pass = EvaluateCompiledCondition(cIdx, currentTsc);
        if (pass) {
            anyPassed = true;
        } else {
            allPassed = false;
            if (activeSnap_->conditions[cIdx].onFail == mask::rules::ConditionFailPolicy::SkipNextNode) {
                hasSkipNextFail = true;
            } else {
                hasBlockFail = true;
            }
        }
    }

    if (isAnd) {
        if (allPassed) {
            return true;
        }
        if (!hasBlockFail && hasSkipNextFail && rule.actionCount > 1U) {
            outSkipFirstAction = true;
            return true;
        }
        return false;
    }

    if (anyPassed) {
        return true;
    }
    if (!hasBlockFail && hasSkipNextFail && rule.actionCount > 1U) {
        outSkipFirstAction = true;
        return true;
    }
    return false;
}

// =====================================================================================
//  Compiled Input Routing: OSL -> SOCD -> Chord -> Tap-Hold/Multi-Tap -> Standard
// =====================================================================================

void MacroRuntime::HandleCompiledInputEvent(const mask::core::InputTriggerEvent& ev, uint64_t currentTsc) noexcept {
    if (activeSnap_ == nullptr || ev.vkCode == 0U) {
        return;
    }
    const uint64_t eventTsc = (ev.timestampTsc != 0ULL && ev.timestampTsc <= currentTsc)
        ? ev.timestampTsc
        : currentTsc;

    const uint32_t preEventOneShot = oneShotLayerMask_;
    oneShotArmedOnThisDown_ = false;

    // 1. SOCD Cleaning
    const bool consumedBySocd = HandleCompiledSocdTransition(ev.vkCode, ev.isDown);

    // 2. Chords / Combos
    if (!consumedBySocd) {
        if (!HandleCompiledChordTransition(ev.vkCode, ev.isDown, eventTsc, currentTsc)) {
            ProcessKeyAfterChordCheck(ev.vkCode, ev.isDown, eventTsc, currentTsc, false);
        }
    }

    // 3. Consume armed One-Shot Layer after the next key press is evaluated
    if (ev.isDown && preEventOneShot != 0U && !oneShotArmedOnThisDown_ && ev.vkCode != oneShotTriggerVk_) {
        oneShotLayerMask_ &= ~preEventOneShot;
        oneShotTriggerVk_ = 0U;
        RecomputeLayerStackMask();
    }
}

void MacroRuntime::EvaluateCompiledRuntime(uint64_t currentTsc) noexcept {
    if (activeSnap_ == nullptr) {
        return;
    }
    ExpirePendingChordKeys(currentTsc);
    ExpireTapDanceStates(currentTsc);
    SyncCompiledSocdStates();
    EvaluateAlwaysActiveRules(currentTsc);
    SyncCompiledHoldChains(currentTsc);

    uint32_t cmask = activeChainMask_;
    while (cmask != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, cmask);
        cmask &= (cmask - 1U);
        auto& inst = chainPool_[idx];
        if (inst.active && inst.nextDeadlineTsc != kNoDeadline && currentTsc >= inst.nextDeadlineTsc) {
            AdvanceChainInstance(idx, currentTsc);
        }
    }
}

bool MacroRuntime::HandleCompiledSocdTransition(uint16_t vk, bool isDown) noexcept {
    if (activeSnap_ == nullptr || activeSnap_->socdPairs.empty()) {
        return false;
    }
    bool anyMatched = false;
    const size_t limit = (std::min)(activeSnap_->socdPairs.size(), kMaxTrackedSocdPairs);
    for (size_t i = 0U; i < limit; ++i) {
        const auto& sp = activeSnap_->socdPairs[i];
        if ((sp.layerGateMask & layerStackMask_) == 0U) {
            continue;
        }
        if (vk != sp.primaryVk && vk != sp.opposingVk) {
            continue;
        }
        anyMatched = true;
        auto& st = socdStates_[i];
        const bool primaryHeld  = (vk == sp.primaryVk) ? isDown : IsPhysicallyHeld(sp.primaryVk);
        const bool opposingHeld = (vk == sp.opposingVk) ? isDown : IsPhysicallyHeld(sp.opposingVk);

        if (isDown) {
            st.lastPressedVk = vk;
            if (st.firstPressedVk == 0U) {
                st.firstPressedVk = vk;
            }
        } else {
            if (st.firstPressedVk == vk) {
                st.firstPressedVk = (vk == sp.primaryVk && opposingHeld) ? sp.opposingVk
                    : ((vk == sp.opposingVk && primaryHeld) ? sp.primaryVk : 0U);
            }
        }

        uint16_t desiredVk = 0U;
        if (primaryHeld && opposingHeld) {
            switch (sp.socdMode) {
                case mask::rules::SocdMode::LastInput:
                    desiredVk = (st.lastPressedVk == sp.primaryVk || st.lastPressedVk == sp.opposingVk)
                        ? st.lastPressedVk : vk;
                    break;
                case mask::rules::SocdMode::FirstInput:
                    desiredVk = (st.firstPressedVk == sp.primaryVk || st.firstPressedVk == sp.opposingVk)
                        ? st.firstPressedVk : sp.primaryVk;
                    break;
                case mask::rules::SocdMode::Neutral:
                    desiredVk = 0U;
                    break;
                case mask::rules::SocdMode::AbsolutePrimary:
                    desiredVk = sp.primaryVk;
                    break;
            }
        } else if (primaryHeld) {
            desiredVk = sp.primaryVk;
        } else if (opposingHeld) {
            desiredVk = sp.opposingVk;
        } else {
            desiredVk = 0U;
            st.firstPressedVk = 0U;
        }

        if (desiredVk != st.assertedVk) {
            dispatcher_.DispatchSeamlessSwap(st.assertedVk, desiredVk);
            st.assertedVk = desiredVk;
            PushInspectorTelemetry(vk, isDown, static_cast<int32_t>(sp.ruleIndex), 0ULL,
                                   timingEngine_.ReadTsc(),
                                   static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                   "SOCD Output");
        }
    }
    return anyMatched;
}

void MacroRuntime::SyncCompiledSocdStates() noexcept {
    if (activeSnap_ == nullptr) {
        return;
    }
    const size_t limit = (std::min)(activeSnap_->socdPairs.size(), kMaxTrackedSocdPairs);
    for (size_t i = 0U; i < limit; ++i) {
        const auto& sp = activeSnap_->socdPairs[i];
        auto& st = socdStates_[i];
        if (st.assertedVk != 0U && (sp.layerGateMask & layerStackMask_) == 0U) {
            ReleaseCompiledSocdPair(i);
        }
    }
}

void MacroRuntime::ReleaseCompiledSocdPair(size_t idx) noexcept {
    if (idx >= kMaxTrackedSocdPairs) {
        return;
    }
    auto& st = socdStates_[idx];
    if (st.assertedVk != 0U) {
        dispatcher_.DispatchKeyTransition(st.assertedVk, false);
        st.assertedVk = 0U;
    }
    st.lastPressedVk  = 0U;
    st.firstPressedVk = 0U;
}

bool MacroRuntime::HandleCompiledChordTransition(
    uint16_t vk,
    bool isDown,
    uint64_t eventTsc,
    uint64_t currentTsc
) noexcept {
    if (activeSnap_ == nullptr || activeSnap_->chords.empty()) {
        return false;
    }

    const size_t chordLimit = (std::min)(activeSnap_->chords.size(), kMaxTrackedChords);
    bool belongsToAnyActiveLayerChord = false;
    bool anyChordSuppresses = false;
    bool wasAnyChordActive = false;

    for (size_t ci = 0U; ci < chordLimit; ++ci) {
        const auto& ch = activeSnap_->chords[ci];
        if ((ch.layerGateMask & layerStackMask_) == 0U) {
            continue;
        }
        int keyPos = -1;
        for (uint32_t k = 0U; k < ch.keyCount && k < 31U; ++k) {
            if (activeSnap_->chordTriggerVks[ch.keyStartIdx + k] == vk) {
                keyPos = static_cast<int>(k);
                break;
            }
        }
        if (keyPos < 0) {
            continue;
        }
        belongsToAnyActiveLayerChord = true;
        if (ch.suppressTrigger) {
            anyChordSuppresses = true;
            if (chordStates_[ci].active) {
                wasAnyChordActive = true;
            }
        }

        auto& cs = chordStates_[ci];
        const uint32_t keyBit  = 1U << static_cast<uint32_t>(keyPos);
        const uint32_t fullMask = (ch.keyCount >= 31U) ? 0x7FFFFFFFU : ((1U << ch.keyCount) - 1U);

        if (isDown) {
            if (!cs.pending && !cs.active) {
                cs.pending           = true;
                cs.heldBitMask       = keyBit;
                cs.windowStartTsc    = eventTsc;
                cs.windowDeadlineTsc = eventTsc + timingEngine_.NanosecondsToTsc(
                    static_cast<uint64_t>(ch.chordWindowMs) * 1'000'000ULL);
            } else {
                if (cs.pending && eventTsc > cs.windowDeadlineTsc) {
                    // Previous window expired; restart from this key
                    cs.heldBitMask       = keyBit;
                    cs.windowStartTsc    = eventTsc;
                    cs.windowDeadlineTsc = eventTsc + timingEngine_.NanosecondsToTsc(
                        static_cast<uint64_t>(ch.chordWindowMs) * 1'000'000ULL);
                } else {
                    cs.heldBitMask |= keyBit;
                }
            }

            if (cs.pending && (cs.heldBitMask & fullMask) == fullMask && eventTsc <= cs.windowDeadlineTsc) {
                // Chord matched! Suppress any buffered individual keys of this chord.
                for (uint32_t k = 0U; k < ch.keyCount; ++k) {
                    const uint16_t cvk = activeSnap_->chordTriggerVks[ch.keyStartIdx + k];
                    for (auto& bk : bufferedChordKeys_) {
                        if (bk.active && bk.vk == cvk) {
                            bk = BufferedChordKey{};
                        }
                    }
                }
                cs.pending           = false;
                cs.active            = true;
                cs.windowDeadlineTsc = kNoDeadline;

                const auto* rule = activeSnap_->GetRule(ch.ruleIndex);
                const bool isHold = (rule != nullptr) &&
                    (rule->hasHoldWhileHeldAction || rule->hasMomentaryLayerAction || rule->releaseToAbort);
                TriggerRuleChain(ch.ruleIndex, vk, isHold, false, static_cast<uint8_t>(ci), eventTsc, currentTsc);
                PushInspectorTelemetry(vk, true, static_cast<int32_t>(ch.ruleIndex), eventTsc, currentTsc,
                                       static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                       "Chord Fired");
                return true;
            }
        } else {
            cs.heldBitMask &= ~keyBit;
            if (cs.active) {
                // Release held chord chain if any chord key releases
                uint32_t cmask = activeChainMask_;
                while (cmask != 0U) {
                    unsigned long idx = 0;
                    _BitScanForward(&idx, cmask);
                    cmask &= (cmask - 1U);
                    if (chainPool_[idx].active &&
                        chainPool_[idx].chordIndex == static_cast<uint8_t>(ci) &&
                        chainPool_[idx].triggeredByHold) {
                        StopAndReleaseChainInstance(idx);
                    }
                }
                if (cs.heldBitMask == 0U) {
                    cs.active = false;
                }
            } else if (cs.pending) {
                if (cs.heldBitMask == 0U) {
                    cs.pending           = false;
                    cs.windowDeadlineTsc = kNoDeadline;
                }
            }
        }
    }

    if (!belongsToAnyActiveLayerChord) {
        return false;
    }

    if (anyChordSuppresses) {
        if (isDown) {
            uint64_t earliestDead = kNoDeadline;
            for (size_t ci = 0U; ci < chordLimit; ++ci) {
                const auto& ch = activeSnap_->chords[ci];
                if (!chordStates_[ci].pending || !ch.suppressTrigger) {
                    continue;
                }
                for (uint32_t k = 0U; k < ch.keyCount; ++k) {
                    if (activeSnap_->chordTriggerVks[ch.keyStartIdx + k] == vk) {
                        if (chordStates_[ci].windowDeadlineTsc < earliestDead) {
                            earliestDead = chordStates_[ci].windowDeadlineTsc;
                        }
                        break;
                    }
                }
            }
            for (auto& bk : bufferedChordKeys_) {
                if (!bk.active) {
                    bk.active        = true;
                    bk.releasedEarly = false;
                    bk.vk            = vk;
                    bk.downTsc       = eventTsc;
                    bk.releaseTsc    = 0ULL;
                    bk.deadlineTsc   = earliestDead;
                    return true;
                }
            }
        } else {
            for (auto& bk : bufferedChordKeys_) {
                if (bk.active && bk.vk == vk) {
                    bk.releasedEarly = true;
                    bk.releaseTsc    = eventTsc;
                    FlushBufferedChordKey(bk, currentTsc);
                    return true;
                }
            }
            // Key was already part of an active fired chord -> suppress its release too
            if (wasAnyChordActive) {
                return true;
            }
            return false;
        }
    }

    return false;
}

void MacroRuntime::ExpirePendingChordKeys(uint64_t currentTsc) noexcept {
    if (activeSnap_ == nullptr) {
        return;
    }
    const size_t chordLimit = (std::min)(activeSnap_->chords.size(), kMaxTrackedChords);
    for (size_t ci = 0U; ci < chordLimit; ++ci) {
        if (chordStates_[ci].pending && currentTsc >= chordStates_[ci].windowDeadlineTsc) {
            chordStates_[ci].pending           = false;
            chordStates_[ci].windowDeadlineTsc = kNoDeadline;
        }
    }
    for (auto& bk : bufferedChordKeys_) {
        if (bk.active && currentTsc >= bk.deadlineTsc) {
            FlushBufferedChordKey(bk, currentTsc);
        }
    }
}

void MacroRuntime::FlushBufferedChordKey(BufferedChordKey& bk, uint64_t currentTsc) noexcept {
    const BufferedChordKey copy = bk;
    bk = BufferedChordKey{};
    if (copy.vk == 0U) {
        return;
    }
    ProcessKeyAfterChordCheck(copy.vk, true, copy.downTsc, currentTsc, true);
    if (copy.releasedEarly) {
        ProcessKeyAfterChordCheck(copy.vk, false, copy.releaseTsc, currentTsc, true);
    }
}

void MacroRuntime::ProcessKeyAfterChordCheck(
    uint16_t vk,
    bool isDown,
    uint64_t eventTsc,
    uint64_t currentTsc,
    bool fromChordFallback
) noexcept {
    // Notify any active TapHold keys about other key transitions (permissiveHold / holdOnOtherKey)
    NotifyTapHoldOtherKey(vk, isDown, eventTsc, currentTsc);

    if (HasTapDanceOrTapHoldForVk(vk)) {
        ProcessTapDanceTransition(vk, isDown, eventTsc, currentTsc);
        return;
    }
    ProcessStandardRuleTrigger(vk, isDown, eventTsc, currentTsc, fromChordFallback);
}

bool MacroRuntime::HasTapDanceOrTapHoldForVk(uint16_t vk) const noexcept {
    if (activeSnap_ == nullptr || vk == 0U) {
        return false;
    }
    for (const auto& th : activeSnap_->tapHolds) {
        if (th.vkCode == vk && (th.layerGateMask & layerStackMask_) != 0U) {
            return true;
        }
    }
    for (const auto& mt : activeSnap_->multiTaps) {
        if (mt.vkCode == vk &&
            mt.mode != mask::rules::TriggerMode::Tap &&
            (mt.layerGateMask & layerStackMask_) != 0U) {
            return true;
        }
    }
    return false;
}

void MacroRuntime::NotifyTapHoldOtherKey(
    uint16_t otherVk,
    bool otherIsDown,
    uint64_t eventTsc,
    uint64_t currentTsc
) noexcept {
    if (activeSnap_ == nullptr || otherVk == 0U) {
        return;
    }
    const size_t word = (otherVk & 0xFFU) >> 6U;
    const uint64_t bit = 1ULL << (otherVk & 63U);

    for (auto& td : tapDanceStates_) {
        if (!td.active || td.vk == otherVk || td.phase != TapDancePhase::DecidingTapOrHold) {
            continue;
        }
        if (otherIsDown) {
            if (td.holdOnOtherKey && td.tapHoldRuleIdx != kInvalidIndex) {
                td.phase               = TapDancePhase::ActiveHoldResolved;
                td.resolvedHoldRuleIdx = td.tapHoldRuleIdx;
                td.deadlineTsc         = kNoDeadline;
                TriggerRuleChain(td.tapHoldRuleIdx, td.vk, true, false, 0xFFU, eventTsc, currentTsc);
                PushInspectorTelemetry(td.vk, true, static_cast<int32_t>(td.tapHoldRuleIdx), eventTsc, currentTsc,
                                       static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                       "TapHold->Hold(OtherDown)");
            } else {
                td.pressedWhileDecidingBits[word] |= bit;
            }
        } else {
            if (td.permissiveHold &&
                (td.pressedWhileDecidingBits[word] & bit) != 0ULL &&
                td.tapHoldRuleIdx != kInvalidIndex) {
                td.phase               = TapDancePhase::ActiveHoldResolved;
                td.resolvedHoldRuleIdx = td.tapHoldRuleIdx;
                td.deadlineTsc         = kNoDeadline;
                TriggerRuleChain(td.tapHoldRuleIdx, td.vk, true, false, 0xFFU, eventTsc, currentTsc);
                PushInspectorTelemetry(td.vk, true, static_cast<int32_t>(td.tapHoldRuleIdx), eventTsc, currentTsc,
                                       static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                       "TapHold->Hold(Permissive)");
            }
        }
    }
}

void MacroRuntime::ProcessTapDanceTransition(
    uint16_t vk,
    bool isDown,
    uint64_t eventTsc,
    uint64_t currentTsc
) noexcept {
    if (activeSnap_ == nullptr) {
        return;
    }

    auto findBestRole = [&](mask::rules::TriggerMode mode) noexcept -> const CompiledRule* {
        const CompiledRule* best = nullptr;
        uint8_t bestRank = 0U;
        uint8_t bestPrio = 0U;
        for (const auto& r : activeSnap_->rules) {
            if (!r.enabled || r.triggerVk != vk || r.triggerMode != mode) {
                continue;
            }
            if ((r.layerGateMask & layerStackMask_) == 0U) {
                continue;
            }
            const uint8_t rank = r.EffectiveLayerRank(layerStackMask_);
            const uint8_t prio = static_cast<uint8_t>(r.priority);
            if (best == nullptr || rank > bestRank || (rank == bestRank && prio > bestPrio)) {
                best     = &r;
                bestRank = rank;
                bestPrio = prio;
            }
        }
        return best;
    };

    const CompiledRule* tapHoldRule    = findBestRole(mask::rules::TriggerMode::TapHold);
    const CompiledRule* doubleTapRule  = findBestRole(mask::rules::TriggerMode::DoubleTap);
    const CompiledRule* tripleTapRule  = findBestRole(mask::rules::TriggerMode::TripleTap);
    const CompiledRule* tapThenHoldRule = findBestRole(mask::rules::TriggerMode::TapThenHold);

    TapDanceKeyState* td = nullptr;
    TapDanceKeyState* freeTd = nullptr;
    for (auto& entry : tapDanceStates_) {
        if (entry.active && entry.vk == vk) {
            td = &entry;
            break;
        }
        if (!entry.active && freeTd == nullptr) {
            freeTd = &entry;
        }
    }
    if (td == nullptr) {
        if (!isDown || freeTd == nullptr) {
            return;
        }
        td = freeTd;
        *td = TapDanceKeyState{};
        td->active = true;
        td->vk     = vk;
    }

    const uint32_t termMs = (tapHoldRule != nullptr) ? tapHoldRule->tappingTermMs
        : (doubleTapRule != nullptr) ? doubleTapRule->tappingTermMs
        : (tapThenHoldRule != nullptr) ? tapThenHoldRule->tappingTermMs
        : (tripleTapRule != nullptr ? tripleTapRule->tappingTermMs : 200U);
    td->tappingTermMs = termMs;
    const uint64_t termTsc = timingEngine_.NanosecondsToTsc(static_cast<uint64_t>(termMs) * 1'000'000ULL);

    if (isDown) {
        if (td->phase == TapDancePhase::Idle) {
            if (tapHoldRule != nullptr) {
                td->phase           = TapDancePhase::DecidingTapOrHold;
                td->tapCount        = 0U;
                td->pressStartTsc   = eventTsc;
                td->deadlineTsc     = eventTsc + termTsc;
                td->permissiveHold  = tapHoldRule->permissiveHold;
                td->holdOnOtherKey  = tapHoldRule->holdOnOtherKey;
                td->suppressTrigger = tapHoldRule->suppressTrigger;
                td->tapHoldRuleIdx  = tapHoldRule->ruleIndex;
                td->pressedWhileDecidingBits.fill(0ULL);
            } else {
                td->phase       = TapDancePhase::WaitingNextTap;
                td->tapCount    = 1U;
                td->deadlineTsc = kNoDeadline; // window starts on Up
            }
            return;
        }

        if (td->phase == TapDancePhase::WaitingNextTap) {
            ++td->tapCount;
            if (td->tapCount == 2U) {
                if (tapThenHoldRule != nullptr) {
                    td->phase          = TapDancePhase::DecidingTapThenHold;
                    td->tapHoldRuleIdx = tapThenHoldRule->ruleIndex;
                    td->deadlineTsc    = eventTsc + timingEngine_.NanosecondsToTsc(
                        static_cast<uint64_t>(tapThenHoldRule->tappingTermMs) * 1'000'000ULL);
                    return;
                }
                if (tripleTapRule == nullptr && doubleTapRule != nullptr) {
                    const bool isHold = doubleTapRule->hasHoldWhileHeldAction ||
                                        doubleTapRule->hasMomentaryLayerAction ||
                                        doubleTapRule->releaseToAbort;
                    TriggerRuleChain(doubleTapRule->ruleIndex, vk, isHold, false, 0xFFU, eventTsc, currentTsc);
                    PushInspectorTelemetry(vk, true, static_cast<int32_t>(doubleTapRule->ruleIndex), eventTsc, currentTsc,
                                           static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                           "MultiTap->2x");
                    if (isHold) {
                        td->phase               = TapDancePhase::ActiveHoldResolved;
                        td->resolvedHoldRuleIdx = doubleTapRule->ruleIndex;
                        td->deadlineTsc         = kNoDeadline;
                    } else {
                        *td = TapDanceKeyState{};
                    }
                    return;
                }
                td->deadlineTsc = kNoDeadline;
                return;
            }
            if (td->tapCount >= 3U) {
                if (tripleTapRule != nullptr) {
                    const bool isHold = tripleTapRule->hasHoldWhileHeldAction ||
                                        tripleTapRule->hasMomentaryLayerAction ||
                                        tripleTapRule->releaseToAbort;
                    TriggerRuleChain(tripleTapRule->ruleIndex, vk, isHold, false, 0xFFU, eventTsc, currentTsc);
                    PushInspectorTelemetry(vk, true, static_cast<int32_t>(tripleTapRule->ruleIndex), eventTsc, currentTsc,
                                           static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                           "MultiTap->3x");
                    if (isHold) {
                        td->phase               = TapDancePhase::ActiveHoldResolved;
                        td->resolvedHoldRuleIdx = tripleTapRule->ruleIndex;
                        td->deadlineTsc         = kNoDeadline;
                    } else {
                        *td = TapDanceKeyState{};
                    }
                    return;
                }
                ResolveTapCountDispatch(vk, td->tapCount, currentTsc);
                *td = TapDanceKeyState{};
            }
        }
    } else {
        if (td->phase == TapDancePhase::ActiveHoldResolved) {
            uint32_t cmask = activeChainMask_;
            while (cmask != 0U) {
                unsigned long idx = 0;
                _BitScanForward(&idx, cmask);
                cmask &= (cmask - 1U);
                if (chainPool_[idx].active &&
                    chainPool_[idx].triggerVk == vk &&
                    chainPool_[idx].triggeredByHold) {
                    StopAndReleaseChainInstance(idx);
                }
            }
            *td = TapDanceKeyState{};
            return;
        }

        if (td->phase == TapDancePhase::DecidingTapOrHold) {
            td->tapCount = 1U;
            if (doubleTapRule == nullptr && tripleTapRule == nullptr && tapThenHoldRule == nullptr) {
                ResolveTapCountDispatch(vk, 1U, currentTsc);
                *td = TapDanceKeyState{};
            } else {
                td->phase       = TapDancePhase::WaitingNextTap;
                td->deadlineTsc = eventTsc + termTsc;
            }
            return;
        }

        if (td->phase == TapDancePhase::DecidingTapThenHold) {
            if (tripleTapRule == nullptr && doubleTapRule != nullptr) {
                TriggerRuleChain(doubleTapRule->ruleIndex, vk, false, false, 0xFFU, eventTsc, currentTsc);
                PushInspectorTelemetry(vk, false, static_cast<int32_t>(doubleTapRule->ruleIndex), eventTsc, currentTsc,
                                       static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                       "MultiTap->2x");
                *td = TapDanceKeyState{};
            } else {
                td->phase       = TapDancePhase::WaitingNextTap;
                td->deadlineTsc = eventTsc + termTsc;
            }
            return;
        }

        if (td->phase == TapDancePhase::WaitingNextTap) {
            td->deadlineTsc = eventTsc + termTsc;
        }
    }
}

void MacroRuntime::ExpireTapDanceStates(uint64_t currentTsc) noexcept {
    if (activeSnap_ == nullptr) {
        return;
    }
    for (auto& td : tapDanceStates_) {
        if (!td.active || td.deadlineTsc == kNoDeadline || currentTsc < td.deadlineTsc) {
            continue;
        }
        if (td.phase == TapDancePhase::DecidingTapOrHold) {
            if (td.tapHoldRuleIdx != kInvalidIndex) {
                td.phase               = TapDancePhase::ActiveHoldResolved;
                td.resolvedHoldRuleIdx = td.tapHoldRuleIdx;
                td.deadlineTsc         = kNoDeadline;
                TriggerRuleChain(td.tapHoldRuleIdx, td.vk, true, false, 0xFFU, currentTsc, currentTsc);
                PushInspectorTelemetry(td.vk, true, static_cast<int32_t>(td.tapHoldRuleIdx), currentTsc, currentTsc,
                                       static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                       "TapHold->Hold(Term)");
            } else {
                td = TapDanceKeyState{};
            }
        } else if (td.phase == TapDancePhase::DecidingTapThenHold) {
            if (td.tapHoldRuleIdx != kInvalidIndex) {
                td.phase               = TapDancePhase::ActiveHoldResolved;
                td.resolvedHoldRuleIdx = td.tapHoldRuleIdx;
                td.deadlineTsc         = kNoDeadline;
                TriggerRuleChain(td.tapHoldRuleIdx, td.vk, true, false, 0xFFU, currentTsc, currentTsc);
                PushInspectorTelemetry(td.vk, true, static_cast<int32_t>(td.tapHoldRuleIdx), currentTsc, currentTsc,
                                       static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                       "MultiTap->TapThenHold");
            } else {
                td = TapDanceKeyState{};
            }
        } else if (td.phase == TapDancePhase::WaitingNextTap) {
            const uint16_t vk = td.vk;
            const uint8_t cnt = td.tapCount;
            td = TapDanceKeyState{};
            ResolveTapCountDispatch(vk, cnt, currentTsc);
        }
    }
}

void MacroRuntime::ResolveTapCountDispatch(uint16_t vk, uint8_t tapCount, uint64_t currentTsc) noexcept {
    if (activeSnap_ == nullptr || vk == 0U) {
        return;
    }
    mask::rules::TriggerMode targetMode = mask::rules::TriggerMode::Tap;
    if (tapCount == 2U) {
        targetMode = mask::rules::TriggerMode::DoubleTap;
    } else if (tapCount >= 3U) {
        targetMode = mask::rules::TriggerMode::TripleTap;
    }

    auto findBest = [&](mask::rules::TriggerMode mode) noexcept -> const CompiledRule* {
        const CompiledRule* best = nullptr;
        uint8_t bestRank = 0U;
        uint8_t bestPrio = 0U;
        for (const auto& r : activeSnap_->rules) {
            if (!r.enabled || r.triggerVk != vk || r.triggerMode != mode) {
                continue;
            }
            if ((r.layerGateMask & layerStackMask_) == 0U) {
                continue;
            }
            const uint8_t rank = r.EffectiveLayerRank(layerStackMask_);
            const uint8_t prio = static_cast<uint8_t>(r.priority);
            if (best == nullptr || rank > bestRank || (rank == bestRank && prio > bestPrio)) {
                best     = &r;
                bestRank = rank;
                bestPrio = prio;
            }
        }
        return best;
    };

    const CompiledRule* match = findBest(targetMode);
    if (match == nullptr && targetMode != mask::rules::TriggerMode::Tap) {
        match = findBest(mask::rules::TriggerMode::Tap);
    }

    if (match != nullptr) {
        TriggerRuleChain(match->ruleIndex, vk, false, false, 0xFFU, currentTsc, currentTsc);
        PushInspectorTelemetry(vk, true, static_cast<int32_t>(match->ruleIndex), currentTsc, currentTsc,
                               static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                               (tapCount == 1U) ? "Tap->1x" : ((tapCount == 2U) ? "MultiTap->2x" : "MultiTap->3x"));
        return;
    }

    // Fallback when TapHold suppressed physical key and no separate Tap rule exists
    const CompiledRule* th = findBest(mask::rules::TriggerMode::TapHold);
    if (th != nullptr && th->suppressTrigger) {
        dispatcher_.DispatchKeyTransition(vk, true);
        const uint64_t tapHoldTsc = timingEngine_.NanosecondsToTsc(5'000'000ULL);
        ScheduleAuxTimedRelease(vk, currentTsc + tapHoldTsc);
        PushInspectorTelemetry(vk, true, static_cast<int32_t>(th->ruleIndex), currentTsc, currentTsc,
                               static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                               "TapHold->TapPassthrough");
    }
}

uint32_t MacroRuntime::FindBestMatchingStandardRule(
    uint16_t vk,
    uint64_t currentTsc,
    bool& outSkipFirstAction
) noexcept {
    outSkipFirstAction = false;
    if (activeSnap_ == nullptr || vk == 0U) {
        return kInvalidIndex;
    }

    uint32_t bestIdx     = kInvalidIndex;
    uint8_t  bestRank    = 0U;
    uint8_t  bestPrio    = 0U;
    bool     bestSkipOne = false;

    for (const auto& r : activeSnap_->rules) {
        if (!r.enabled || r.triggerVk != vk) {
            continue;
        }
        if (r.triggerMode != mask::rules::TriggerMode::Hold &&
            r.triggerMode != mask::rules::TriggerMode::Toggle &&
            r.triggerMode != mask::rules::TriggerMode::Tap) {
            continue;
        }
        if ((r.layerGateMask & layerStackMask_) == 0U) {
            continue;
        }

        bool skipFirst = false;
        if (!EvaluateRuleEntryConditions(r, currentTsc, skipFirst)) {
            continue;
        }

        const uint8_t rank = r.EffectiveLayerRank(layerStackMask_);
        const uint8_t prio = static_cast<uint8_t>(r.priority);
        if (bestIdx == kInvalidIndex || rank > bestRank || (rank == bestRank && prio > bestPrio)) {
            bestIdx     = r.ruleIndex;
            bestRank    = rank;
            bestPrio    = prio;
            bestSkipOne = skipFirst;
        }
    }

    outSkipFirstAction = bestSkipOne;
    return bestIdx;
}

void MacroRuntime::ProcessStandardRuleTrigger(
    uint16_t vk,
    bool isDown,
    uint64_t eventTsc,
    uint64_t currentTsc,
    bool rawFallbackAllowed
) noexcept {
    if (activeSnap_ == nullptr || vk == 0U) {
        return;
    }

    if (isDown) {
        bool skipFirst = false;
        const uint32_t ruleIdx = FindBestMatchingStandardRule(vk, currentTsc, skipFirst);
        if (ruleIdx == kInvalidIndex) {
            if (rawFallbackAllowed) {
                const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
                chordFallbackPressedVkBits_[b >> 6U] |= (1ULL << (b & 63U));
                dispatcher_.DispatchKeyTransition(vk, true);
            }
            return;
        }
        const auto& rule = activeSnap_->rules[ruleIdx];
        if (rule.triggerMode == mask::rules::TriggerMode::Toggle) {
            const size_t w = (ruleIdx < kMaxCompiledTrackedRules) ? (ruleIdx >> 6U) : 0U;
            const uint64_t bit = (ruleIdx < kMaxCompiledTrackedRules) ? (1ULL << (ruleIdx & 63U)) : 0ULL;
            if ((ruleToggleBits_[w] & bit) != 0ULL) {
                ruleToggleBits_[w] &= ~bit;
                uint32_t cmask = activeChainMask_;
                while (cmask != 0U) {
                    unsigned long idx = 0;
                    _BitScanForward(&idx, cmask);
                    cmask &= (cmask - 1U);
                    if (chainPool_[idx].active && chainPool_[idx].ruleIndex == ruleIdx) {
                        StopAndReleaseChainInstance(idx);
                    }
                }
                PushInspectorTelemetry(vk, true, static_cast<int32_t>(ruleIdx), eventTsc, currentTsc,
                                       0xFFU, "Toggle->OFF");
                return;
            }
            ruleToggleBits_[w] |= bit;
            TriggerRuleChain(ruleIdx, vk, false, false, 0xFFU, eventTsc, currentTsc, skipFirst);
            PushInspectorTelemetry(vk, true, static_cast<int32_t>(ruleIdx), eventTsc, currentTsc,
                                   0xFFU, "Toggle->ON");
            return;
        }

        const bool isHold = (rule.triggerMode == mask::rules::TriggerMode::Hold) &&
                            !mask::input::InputDispatcher::IsWheelVirtualKey(vk);
        TriggerRuleChain(ruleIdx, vk, isHold, false, 0xFFU, eventTsc, currentTsc, skipFirst);
        PushInspectorTelemetry(vk, true, static_cast<int32_t>(ruleIdx), eventTsc, currentTsc,
                               0xFFU, "Rule Matched");
    } else {
        bool stoppedAny = false;
        uint32_t cmask = activeChainMask_;
        while (cmask != 0U) {
            unsigned long idx = 0;
            _BitScanForward(&idx, cmask);
            cmask &= (cmask - 1U);
            auto& inst = chainPool_[idx];
            if (!inst.active || inst.triggerVk != vk) {
                continue;
            }
            const auto* r = activeSnap_->GetRule(inst.ruleIndex);
            const bool abortOnRel = inst.triggeredByHold || (r != nullptr && r->releaseToAbort);
            if (abortOnRel) {
                StopAndReleaseChainInstance(idx);
                stoppedAny = true;
            }
        }
        const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
        const uint64_t fbBit = 1ULL << (b & 63U);
        const bool wasChordFallbackHeld = (chordFallbackPressedVkBits_[b >> 6U] & fbBit) != 0ULL;
        if ((rawFallbackAllowed || wasChordFallbackHeld) && !stoppedAny) {
            chordFallbackPressedVkBits_[b >> 6U] &= ~fbBit;
            dispatcher_.DispatchKeyTransition(vk, false);
        }
    }
}

void MacroRuntime::EvaluateAlwaysActiveRules(uint64_t currentTsc) noexcept {
    if (activeSnap_ == nullptr) {
        return;
    }
    const size_t limit = (std::min)(activeSnap_->rules.size(), kMaxCompiledTrackedRules);
    for (size_t i = 0U; i < limit; ++i) {
        const auto& r = activeSnap_->rules[i];
        if (!r.enabled || r.triggerMode != mask::rules::TriggerMode::AlwaysActive) {
            continue;
        }
        const size_t w = i >> 6U;
        const uint64_t bit = 1ULL << (i & 63U);
        const bool prevActive = (alwaysActivePrevCondBits_[w] & bit) != 0ULL;

        const bool layerOk = (r.layerGateMask & layerStackMask_) != 0U;
        bool skipFirst = false;
        const bool condOk = layerOk && EvaluateRuleEntryConditions(r, currentTsc, skipFirst);

        if (condOk) {
            alwaysActivePrevCondBits_[w] |= bit;
            const bool isContinuousHold = r.hasHoldWhileHeldAction || r.hasMomentaryLayerAction || r.hasHeldGamepadAction;
            if (!prevActive || (r.cooldownNs > 0ULL && !isContinuousHold)) {
                bool alreadyRunning = false;
                uint32_t cmask = activeChainMask_;
                while (cmask != 0U) {
                    unsigned long idx = 0;
                    _BitScanForward(&idx, cmask);
                    cmask &= (cmask - 1U);
                    if (chainPool_[idx].active && chainPool_[idx].ruleIndex == r.ruleIndex) {
                        alreadyRunning = true;
                        break;
                    }
                }
                if (!alreadyRunning || r.concurrency != mask::rules::ConcurrencyPolicy::Ignore) {
                    TriggerRuleChain(r.ruleIndex, 0U, isContinuousHold, true, 0xFFU, currentTsc, currentTsc, skipFirst);
                    PushInspectorTelemetry(0U, true, static_cast<int32_t>(r.ruleIndex), currentTsc, currentTsc,
                                           0xFFU, "AlwaysActive Trigger");
                }
            }
        } else if (prevActive) {
            alwaysActivePrevCondBits_[w] &= ~bit;
            uint32_t cmask = activeChainMask_;
            while (cmask != 0U) {
                unsigned long idx = 0;
                _BitScanForward(&idx, cmask);
                cmask &= (cmask - 1U);
                if (chainPool_[idx].active &&
                    chainPool_[idx].ruleIndex == r.ruleIndex &&
                    chainPool_[idx].triggeredByAlwaysActive &&
                    (chainPool_[idx].triggeredByHold || r.releaseToAbort)) {
                    StopAndReleaseChainInstance(idx);
                }
            }
        }
    }
}

void MacroRuntime::SyncCompiledHoldChains(uint64_t /*currentTsc*/) noexcept {
    // Hold release is driven deterministically via InputTriggerEvent Up edges and
    // AlwaysActive condition transitions; AbortAllActiveSlots handles global flush/pause.
}

// =====================================================================================
//  Chain Execution, Concurrency Policies, Loops, Conditionals, Bezier & Bridge
// =====================================================================================

void MacroRuntime::TriggerRuleChain(
    uint32_t ruleIndex,
    uint16_t triggerVk,
    bool triggeredByHold,
    bool triggeredByAlwaysActive,
    uint8_t chordIndex,
    uint64_t /*eventTsc*/,
    uint64_t currentTsc,
    bool skipFirstAction
) noexcept {
    if (activeSnap_ == nullptr || ruleIndex >= activeSnap_->rules.size()) {
        return;
    }
    const auto& rule = activeSnap_->rules[ruleIndex];

    // Rule-level cooldown check
    if (rule.cooldownNs > 0ULL && ruleIndex < kMaxCompiledTrackedRules) {
        if (currentTsc < ruleCooldownExpireTsc_[ruleIndex]) {
            return;
        }
    }

    // Check existing active instances for this ruleIndex
    uint32_t existingMask = 0U;
    uint32_t cmask = activeChainMask_;
    while (cmask != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, cmask);
        cmask &= (cmask - 1U);
        if (chainPool_[idx].active && chainPool_[idx].ruleIndex == ruleIndex) {
            existingMask |= (1U << idx);
        }
    }

    if (existingMask != 0U) {
        switch (rule.concurrency) {
            case mask::rules::ConcurrencyPolicy::Ignore:
                return;

            case mask::rules::ConcurrencyPolicy::Restart: {
                uint32_t em = existingMask;
                while (em != 0U) {
                    unsigned long idx = 0;
                    _BitScanForward(&idx, em);
                    em &= (em - 1U);
                    StopAndReleaseChainInstance(idx);
                }
                break;
            }

            case mask::rules::ConcurrencyPolicy::Queue:
                if (ruleIndex < kMaxCompiledTrackedRules && rulePendingQueueCount_[ruleIndex] < 16U) {
                    ++rulePendingQueueCount_[ruleIndex];
                }
                return;

            case mask::rules::ConcurrencyPolicy::Cancel: {
                uint32_t em = existingMask;
                while (em != 0U) {
                    unsigned long idx = 0;
                    _BitScanForward(&idx, em);
                    em &= (em - 1U);
                    StopAndReleaseChainInstance(idx);
                }
                if (ruleIndex < kMaxCompiledTrackedRules) {
                    rulePendingQueueCount_[ruleIndex] = 0U;
                }
                return;
            }

            case mask::rules::ConcurrencyPolicy::Parallel:
                break;
        }
    }

    if (rule.cooldownNs > 0ULL && ruleIndex < kMaxCompiledTrackedRules) {
        ruleCooldownExpireTsc_[ruleIndex] = currentTsc + timingEngine_.NanosecondsToTsc(rule.cooldownNs);
    }

    LaunchChainInstance(
        ruleIndex,
        triggerVk,
        triggeredByHold,
        triggeredByAlwaysActive,
        chordIndex,
        currentTsc,
        skipFirstAction);
}

void MacroRuntime::LaunchChainInstance(
    uint32_t ruleIndex,
    uint16_t triggerVk,
    bool triggeredByHold,
    bool triggeredByAlwaysActive,
    uint8_t chordIndex,
    uint64_t currentTsc,
    bool skipFirstAction
) noexcept {
    if (activeSnap_ == nullptr || ruleIndex >= activeSnap_->rules.size()) {
        return;
    }
    const uint32_t freeMask = ~activeChainMask_;
    if (freeMask == 0U) {
        return;
    }
    unsigned long slotIdx = 0;
    _BitScanForward(&slotIdx, freeMask);
    if (slotIdx >= kMaxConcurrentChains) {
        return;
    }

    const auto& rule = activeSnap_->rules[ruleIndex];
    if (rule.feedback == mask::rules::FeedbackMode::AudioTick) {
        EmitBridgeCommand(RuntimeBridgeKind::FeedbackAudio, rule, CompiledAction{}, kInvalidIndex);
    } else if (rule.feedback == mask::rules::FeedbackMode::Toast) {
        EmitBridgeCommand(RuntimeBridgeKind::FeedbackToast, rule, CompiledAction{}, kInvalidIndex);
    }

    auto& inst = chainPool_[slotIdx];
    inst = ChainInstance{};
    inst.active                  = true;
    inst.phase                   = ChainPhase::Idle;
    inst.ruleIndex               = ruleIndex;
    inst.pc                      = rule.firstActionIdx + (skipFirstAction ? 1U : 0U);
    inst.triggerVk               = triggerVk;
    inst.triggerMode             = rule.triggerMode;
    inst.triggeredByHold         = triggeredByHold;
    inst.triggeredByAlwaysActive = triggeredByAlwaysActive;
    inst.chordIndex              = chordIndex;
    inst.nextDeadlineTsc         = currentTsc;
    inst.previousTargetTsc       = kNoDeadline;
    activeChainMask_ |= (1U << slotIdx);

    BeginActionStep(inst, kNoDeadline, currentTsc);
}

void MacroRuntime::AdvanceChainInstance(size_t idx, uint64_t currentTsc) noexcept {
    if (idx >= kMaxConcurrentChains || activeSnap_ == nullptr) {
        return;
    }
    auto& inst = chainPool_[idx];
    if (!inst.active || inst.ruleIndex >= activeSnap_->rules.size()) {
        StopAndReleaseChainInstance(idx);
        return;
    }
    const auto& rule = activeSnap_->rules[inst.ruleIndex];
    const uint32_t ruleEnd = rule.firstActionIdx + rule.actionCount;

    switch (inst.phase) {
        case ChainPhase::ActionDwell: {
            if (inst.activePulseVk != 0U) {
                dispatcher_.DispatchKeyTransition(inst.activePulseVk, false);
                inst.activePulseVk = 0U;
            }
            const auto& act = activeSnap_->actions[inst.pc];
            const uint64_t upTsc = ApplyJitterAndSpeedTsc(
                act.upNs,
                rule.speedScale,
                static_cast<mask::rules::JitterMode>(act.effectiveJitterMode),
                act.effectiveJitterPct);
            inst.phase           = ChainPhase::ActionRecovery;
            inst.nextDeadlineTsc = NextDeadline(inst.nextDeadlineTsc, currentTsc, upTsc);
            return;
        }

        case ChainPhase::ActionRecovery:
            ++inst.pc;
            BeginActionStep(inst, inst.nextDeadlineTsc, currentTsc);
            return;

        case ChainPhase::RepeatDwell: {
            if (inst.activePulseVk != 0U) {
                dispatcher_.DispatchKeyTransition(inst.activePulseVk, false);
                inst.activePulseVk = 0U;
            }
            const auto& act = activeSnap_->actions[inst.pc];
            const uint64_t upTsc = ApplyJitterAndSpeedTsc(
                act.upNs,
                rule.speedScale,
                static_cast<mask::rules::JitterMode>(act.effectiveJitterMode),
                act.effectiveJitterPct);
            inst.phase           = ChainPhase::RepeatRecovery;
            inst.nextDeadlineTsc = NextDeadline(inst.nextDeadlineTsc, currentTsc, upTsc);
            return;
        }

        case ChainPhase::RepeatRecovery: {
            const auto& act = activeSnap_->actions[inst.pc];
            bool keepRepeating = true;
            if (act.repeatCount > 0U) {
                if (inst.repeatRemaining > 1U) {
                    --inst.repeatRemaining;
                } else {
                    inst.repeatRemaining = 0U;
                    keepRepeating = false;
                }
            }
            if (!keepRepeating) {
                ++inst.pc;
                BeginActionStep(inst, inst.nextDeadlineTsc, currentTsc);
                return;
            }
            if (act.vkCode != 0U) {
                if (mask::input::InputDispatcher::IsMouseVirtualKey(act.vkCode)) {
                    dispatcher_.DispatchMouseButtonTransition(act.vkCode, true, act.deltaX, act.deltaY);
                } else {
                    dispatcher_.DispatchKeyTransition(act.vkCode, true);
                    if (act.deltaX != 0 || act.deltaY != 0) {
                        dispatcher_.DispatchMouseMoveUncoalesced(act.deltaX, act.deltaY);
                    }
                }
                if (!mask::input::InputDispatcher::IsWheelVirtualKey(act.vkCode)) {
                    inst.activePulseVk = act.vkCode;
                }
            } else if (act.deltaX != 0 || act.deltaY != 0) {
                dispatcher_.DispatchMouseMoveUncoalesced(act.deltaX, act.deltaY);
            }
            const uint64_t downTsc = ApplyJitterAndSpeedTsc(
                act.downNs,
                rule.speedScale,
                static_cast<mask::rules::JitterMode>(act.effectiveJitterMode),
                act.effectiveJitterPct);
            inst.phase           = ChainPhase::RepeatDwell;
            inst.nextDeadlineTsc = NextDeadline(inst.nextDeadlineTsc, currentTsc, downTsc);
            return;
        }

        case ChainPhase::PointerBezier: {
            const auto& act = activeSnap_->actions[inst.pc];
            StepBezierPointerAction(inst, act, currentTsc);
            return;
        }

        case ChainPhase::PointerFixedWait:
        case ChainPhase::WaitTimer:
            ++inst.pc;
            BeginActionStep(inst, inst.nextDeadlineTsc, currentTsc);
            return;

        case ChainPhase::WaitCondition: {
            const auto& act = activeSnap_->actions[inst.pc];
            const bool condMet = (act.conditionIndex != kInvalidIndex)
                ? EvaluateCompiledCondition(act.conditionIndex, currentTsc)
                : true;
            const bool timedOut = (inst.waitTimeoutTsc < kNoDeadline) && (currentTsc >= inst.waitTimeoutTsc);
            if (condMet || timedOut) {
                ++inst.pc;
                BeginActionStep(inst, currentTsc, currentTsc);
            } else {
                inst.nextDeadlineTsc = currentTsc + timingEngine_.NanosecondsToTsc(2'000'000ULL);
            }
            return;
        }

        case ChainPhase::HoldingUntilRelease:
            // Stays active until trigger releases or AbortAllActiveSlots runs
            return;

        default:
            if (inst.pc >= ruleEnd) {
                StopAndReleaseChainInstance(idx);
            } else {
                BeginActionStep(inst, currentTsc, currentTsc);
            }
            return;
    }
}

void MacroRuntime::BeginActionStep(
    ChainInstance& inst,
    uint64_t previousTargetTsc,
    uint64_t currentTsc
) noexcept {
    if (activeSnap_ == nullptr || inst.ruleIndex >= activeSnap_->rules.size()) {
        return;
    }
    const auto& rule = activeSnap_->rules[inst.ruleIndex];
    const uint32_t ruleEnd = rule.firstActionIdx + rule.actionCount;

    for (size_t immediateCount = 0U; immediateCount < kMaxImmediateStepsPerTick; ++immediateCount) {
        if (inst.pc >= ruleEnd) {
            if (inst.triggeredByHold &&
                (inst.heldVkBits[0] | inst.heldVkBits[1] | inst.heldVkBits[2] | inst.heldVkBits[3] |
                 inst.heldMomentaryLayerMask | inst.heldGamepadButtons | inst.heldGamepadTargetsMask) != 0ULL) {
                inst.phase           = ChainPhase::HoldingUntilRelease;
                inst.nextDeadlineTsc = kNoDeadline;
                return;
            }
            const uint32_t finishedRuleIdx = inst.ruleIndex;
            const uint16_t trigVk = inst.triggerVk;
            const size_t poolIdx = static_cast<size_t>(&inst - chainPool_.data());
            StopAndReleaseChainInstance(poolIdx);

            // Launch queued follow-up if ConcurrencyPolicy::Queue had pending count
            if (finishedRuleIdx < kMaxCompiledTrackedRules && rulePendingQueueCount_[finishedRuleIdx] > 0U) {
                --rulePendingQueueCount_[finishedRuleIdx];
                LaunchChainInstance(finishedRuleIdx, trigVk, false, false, 0xFFU, currentTsc, false);
            }
            return;
        }

        const auto& act = activeSnap_->actions[inst.pc];
        switch (act.kind) {
            case mask::rules::ActionNodeKind::KeyAction: {
                const auto mode = static_cast<mask::rules::KeyActionMode>(act.subMode);
                if (mode == mask::rules::KeyActionMode::Tap) {
                    if (act.vkCode != 0U) {
                        dispatcher_.DispatchKeyTransition(act.vkCode, true);
                        if (!mask::input::InputDispatcher::IsWheelVirtualKey(act.vkCode)) {
                            inst.activePulseVk = act.vkCode;
                        }
                    }
                    const uint64_t downTsc = ApplyJitterAndSpeedTsc(
                        act.downNs,
                        rule.speedScale,
                        static_cast<mask::rules::JitterMode>(act.effectiveJitterMode),
                        act.effectiveJitterPct);
                    inst.phase           = ChainPhase::ActionDwell;
                    inst.nextDeadlineTsc = NextDeadline(previousTargetTsc, currentTsc, downTsc);
                    return;
                }
                if (mode == mask::rules::KeyActionMode::HoldWhileHeld) {
                    if (act.vkCode != 0U) {
                        dispatcher_.DispatchKeyTransition(act.vkCode, true);
                        if (!mask::input::InputDispatcher::IsWheelVirtualKey(act.vkCode)) {
                            const uint16_t b = static_cast<uint16_t>(act.vkCode & 0xFFU);
                            inst.heldVkBits[b >> 6U] |= (1ULL << (b & 63U));
                        }
                    }
                    ++inst.pc;
                    break;
                }
                if (mode == mask::rules::KeyActionMode::DownOnly) {
                    if (act.vkCode != 0U) {
                        dispatcher_.DispatchKeyTransition(act.vkCode, true);
                    }
                    ++inst.pc;
                    break;
                }
                if (mode == mask::rules::KeyActionMode::UpOnly) {
                    if (act.vkCode != 0U) {
                        dispatcher_.DispatchKeyTransition(act.vkCode, false);
                        const uint16_t b = static_cast<uint16_t>(act.vkCode & 0xFFU);
                        inst.heldVkBits[b >> 6U] &= ~(1ULL << (b & 63U));
                    }
                    ++inst.pc;
                    break;
                }
                ++inst.pc;
                break;
            }

            case mask::rules::ActionNodeKind::RepeatOutput: {
                inst.repeatRemaining = act.repeatCount;
                if (act.vkCode != 0U) {
                    if (mask::input::InputDispatcher::IsMouseVirtualKey(act.vkCode)) {
                        dispatcher_.DispatchMouseButtonTransition(act.vkCode, true, act.deltaX, act.deltaY);
                    } else {
                        dispatcher_.DispatchKeyTransition(act.vkCode, true);
                        if (act.deltaX != 0 || act.deltaY != 0) {
                            dispatcher_.DispatchMouseMoveUncoalesced(act.deltaX, act.deltaY);
                        }
                    }
                    if (!mask::input::InputDispatcher::IsWheelVirtualKey(act.vkCode)) {
                        inst.activePulseVk = act.vkCode;
                    }
                } else if (act.deltaX != 0 || act.deltaY != 0) {
                    dispatcher_.DispatchMouseMoveUncoalesced(act.deltaX, act.deltaY);
                }
                const uint64_t downTsc = ApplyJitterAndSpeedTsc(
                    act.downNs,
                    rule.speedScale,
                    static_cast<mask::rules::JitterMode>(act.effectiveJitterMode),
                    act.effectiveJitterPct);
                inst.phase           = ChainPhase::RepeatDwell;
                inst.nextDeadlineTsc = NextDeadline(previousTargetTsc, currentTsc, downTsc);
                return;
            }

            case mask::rules::ActionNodeKind::PointerDelta: {
                const auto pmode = static_cast<mask::rules::PointerDeltaMode>(act.subMode);
                const uint64_t durTsc = ApplyJitterAndSpeedTsc(
                    act.durationNs,
                    rule.speedScale,
                    mask::rules::JitterMode::Exact,
                    0U);
                if (pmode == mask::rules::PointerDeltaMode::RelativeBezier) {
                    const mask::rules::Point2f* pts = (act.curvePointCount > 0U &&
                        act.curvePointStart + act.curvePointCount <= activeSnap_->curvePoints.size())
                        ? (activeSnap_->curvePoints.data() + act.curvePointStart)
                        : nullptr;
                    const Point2d p0 = EvalDeCasteljau(pts, act.curvePointCount, 0.0);
                    inst.prevCurveX  = p0.x;
                    inst.prevCurveY  = p0.y;
                    inst.fracAccumX  = 0.0;
                    inst.fracAccumY  = 0.0;

                    auto sampleVar = [this](float maxPx) noexcept -> double {
                        if (maxPx <= 0.0f) return 0.0;
                        const double u = static_cast<double>(NextRandomU64() >> 11) * (1.0 / 9007199254740992.0);
                        return (u * 2.0 - 1.0) * static_cast<double>(maxPx);
                    };
                    inst.varOffsetX        = sampleVar(act.variancePx[0]);
                    inst.varOffsetY        = sampleVar(act.variancePx[1]);
                    inst.actionStartTsc    = currentTsc;
                    inst.actionDurationTsc = durTsc;
                    inst.phase             = ChainPhase::PointerBezier;
                    if (durTsc == 0ULL) {
                        StepBezierPointerAction(inst, act, currentTsc);
                        // StepBezierPointerAction advances pc when done; continue loop
                        break;
                    }
                    StepBezierPointerAction(inst, act, currentTsc);
                    if (inst.phase == ChainPhase::PointerBezier) {
                        return;
                    }
                    break;
                }
                if (pmode == mask::rules::PointerDeltaMode::AbsoluteMove) {
                    dispatcher_.DispatchAbsoluteCursorMove(act.deltaX, act.deltaY);
                } else if (pmode == mask::rules::PointerDeltaMode::Scroll) {
                    dispatcher_.DispatchScrollWheel(act.auxParamA, act.auxParamB);
                }
                if (durTsc > 0ULL) {
                    inst.phase           = ChainPhase::PointerFixedWait;
                    inst.nextDeadlineTsc = NextDeadline(previousTargetTsc, currentTsc, durTsc);
                    return;
                }
                ++inst.pc;
                break;
            }

            case mask::rules::ActionNodeKind::Wait: {
                if (act.flagA) {
                    const bool condMet = (act.conditionIndex != kInvalidIndex)
                        ? EvaluateCompiledCondition(act.conditionIndex, currentTsc)
                        : true;
                    if (condMet) {
                        ++inst.pc;
                        break;
                    }
                    inst.phase = ChainPhase::WaitCondition;
                    inst.waitTimeoutTsc = (act.auxParamA > 0)
                        ? (currentTsc + timingEngine_.NanosecondsToTsc(static_cast<uint64_t>(act.auxParamA) * 1'000'000ULL))
                        : kNoDeadline;
                    inst.nextDeadlineTsc = currentTsc + timingEngine_.NanosecondsToTsc(2'000'000ULL);
                    return;
                }
                const uint64_t waitTsc = ApplyJitterAndSpeedTsc(
                    act.durationNs,
                    rule.speedScale,
                    static_cast<mask::rules::JitterMode>(act.effectiveJitterMode),
                    act.effectiveJitterPct);
                if (waitTsc == 0ULL) {
                    ++inst.pc;
                    break;
                }
                inst.phase           = ChainPhase::WaitTimer;
                inst.nextDeadlineTsc = NextDeadline(previousTargetTsc, currentTsc, waitTsc);
                return;
            }

            case mask::rules::ActionNodeKind::LoopStart: {
                bool enter = true;
                if (act.flagA && inst.triggerVk != 0U && !IsPhysicallyHeld(inst.triggerVk)) {
                    enter = false;
                }
                if (enter && act.flagB && act.conditionIndex != kInvalidIndex) {
                    enter = EvaluateCompiledCondition(act.conditionIndex, currentTsc);
                }
                if (!enter || inst.loopDepth >= kMaxLoopDepth) {
                    const uint32_t endIdx = (act.jumpTargetA != kInvalidIndex) ? act.jumpTargetA : ruleEnd;
                    inst.pc = (endIdx < ruleEnd) ? (endIdx + 1U) : ruleEnd;
                    break;
                }
                auto& frame = inst.loopStack[inst.loopDepth++];
                frame.loopStartActionIdx  = inst.pc;
                frame.remainingIterations = act.repeatCount;
                frame.infinite            = (act.repeatCount == 0U);
                frame.whileHeld           = act.flagA;
                frame.hasWhileCondition   = act.flagB;
                frame.whileConditionIdx   = act.conditionIndex;
                ++inst.pc;
                break;
            }

            case mask::rules::ActionNodeKind::LoopEnd: {
                if (inst.loopDepth == 0U) {
                    ++inst.pc;
                    break;
                }
                auto& frame = inst.loopStack[inst.loopDepth - 1U];
                bool cont = true;
                if (frame.whileHeld && inst.triggerVk != 0U && !IsPhysicallyHeld(inst.triggerVk)) {
                    cont = false;
                }
                if (cont && frame.hasWhileCondition && frame.whileConditionIdx != kInvalidIndex) {
                    cont = EvaluateCompiledCondition(frame.whileConditionIdx, currentTsc);
                }
                if (cont && !frame.infinite) {
                    if (frame.remainingIterations > 1U) {
                        --frame.remainingIterations;
                    } else {
                        cont = false;
                    }
                }
                if (cont) {
                    inst.pc = frame.loopStartActionIdx + 1U;
                } else {
                    --inst.loopDepth;
                    ++inst.pc;
                }
                break;
            }

            case mask::rules::ActionNodeKind::IfCheck: {
                const bool condTrue = (act.conditionIndex != kInvalidIndex)
                    ? EvaluateCompiledCondition(act.conditionIndex, currentTsc)
                    : false;
                if (condTrue) {
                    ++inst.pc;
                } else {
                    const uint32_t target = (act.jumpTargetA != kInvalidIndex) ? act.jumpTargetA : ruleEnd;
                    inst.pc = (target < ruleEnd) ? (target + 1U) : ruleEnd;
                }
                break;
            }

            case mask::rules::ActionNodeKind::ElseBranch: {
                const uint32_t target = (act.jumpTargetA != kInvalidIndex) ? act.jumpTargetA : ruleEnd;
                inst.pc = (target < ruleEnd) ? (target + 1U) : ruleEnd;
                break;
            }

            case mask::rules::ActionNodeKind::EndIf:
                ++inst.pc;
                break;

            case mask::rules::ActionNodeKind::LayerAction: {
                const auto lmode = static_cast<mask::rules::LayerActionMode>(act.subMode);
                const uint8_t target = act.targetLayer;
                if (target < mask::core::kMaxLayers) {
                    const uint32_t bit = 1U << target;
                    switch (lmode) {
                        case mask::rules::LayerActionMode::Momentary:
                            AcquireMomentaryLayer(inst, target);
                            break;
                        case mask::rules::LayerActionMode::Toggle:
                            toggleLayerMask_ ^= bit;
                            RecomputeLayerStackMask();
                            break;
                        case mask::rules::LayerActionMode::OneShot:
                            oneShotLayerMask_       |= bit;
                            oneShotArmedOnThisDown_  = true;
                            oneShotTriggerVk_        = inst.triggerVk;
                            RecomputeLayerStackMask();
                            break;
                        case mask::rules::LayerActionMode::Set:
                            setLayerMask_ = (target == 0U) ? 1U : (bit | 1U);
                            RecomputeLayerStackMask();
                            break;
                    }
                }
                ++inst.pc;
                break;
            }

            case mask::rules::ActionNodeKind::SetVar: {
                const auto op = static_cast<mask::rules::SetVarOp>(act.subMode);
                if (act.varSlot < kMaxVarSlots) {
                    int64_t& v = vars_[act.varSlot];
                    switch (op) {
                        case mask::rules::SetVarOp::Set:    v = act.varValueInt; break;
                        case mask::rules::SetVarOp::Inc:    v += act.varValueInt; break;
                        case mask::rules::SetVarOp::Dec:    v -= act.varValueInt; break;
                        case mask::rules::SetVarOp::Toggle: v = (v == 0LL) ? 1LL : 0LL; break;
                    }
                    if (act.isBuiltinUnlockedVar) {
                        sharedState_.remapUnlocked.store(v != 0LL, std::memory_order_release);
                    }
                } else if (act.isBuiltinUnlockedVar) {
                    const bool cur = sharedState_.remapUnlocked.load(std::memory_order_relaxed);
                    bool nextVal = cur;
                    if (op == mask::rules::SetVarOp::Set) nextVal = (act.varValueInt != 0LL);
                    else if (op == mask::rules::SetVarOp::Toggle) nextVal = !cur;
                    sharedState_.remapUnlocked.store(nextVal, std::memory_order_release);
                }
                ++inst.pc;
                break;
            }

            case mask::rules::ActionNodeKind::StartCooldown: {
                if (act.cooldownSlot < kMaxCooldownSlots) {
                    const uint64_t durTsc = timingEngine_.NanosecondsToTsc(act.durationNs);
                    cooldownExpireTsc_[act.cooldownSlot] = currentTsc + durTsc;
                }
                ++inst.pc;
                break;
            }

            case mask::rules::ActionNodeKind::GamepadOutput: {
                ApplyGamepadAction(&inst, act, currentTsc);
                ++inst.pc;
                break;
            }

            case mask::rules::ActionNodeKind::RadialMenu: {
                sharedState_.radialMenuVisible.store(true, std::memory_order_release);
                EmitBridgeCommand(RuntimeBridgeKind::RadialMenu, rule, act, inst.pc);
                ++inst.pc;
                break;
            }

            case mask::rules::ActionNodeKind::WarpToMonitor: {
                if (act.auxParamA >= 0 && static_cast<size_t>(act.auxParamA) < monitorCount_) {
                    const auto& m = monitors_[static_cast<size_t>(act.auxParamA)];
                    const int32_t cx = m.left + (m.right - m.left) / 2;
                    const int32_t cy = m.top + (m.bottom - m.top) / 2;
                    dispatcher_.DispatchAbsoluteCursorMove(cx, cy);
                }
                EmitBridgeCommand(RuntimeBridgeKind::WarpToMonitor, rule, act, inst.pc);
                ++inst.pc;
                break;
            }

            case mask::rules::ActionNodeKind::SwitchProfile:
                EmitBridgeCommand(RuntimeBridgeKind::SwitchProfile, rule, act, inst.pc);
                ++inst.pc;
                break;

            case mask::rules::ActionNodeKind::LaunchProgram:
                EmitBridgeCommand(RuntimeBridgeKind::LaunchProgram, rule, act, inst.pc);
                ++inst.pc;
                break;

            case mask::rules::ActionNodeKind::RunCommand:
                EmitBridgeCommand(RuntimeBridgeKind::RunCommand, rule, act, inst.pc);
                ++inst.pc;
                break;
        }
        previousTargetTsc = currentTsc;
    }

    // Immediate step budget reached for this tick: yield cleanly to next tick
    inst.phase           = ChainPhase::WaitTimer;
    inst.nextDeadlineTsc = currentTsc;
}

void MacroRuntime::StepBezierPointerAction(
    ChainInstance& inst,
    const CompiledAction& act,
    uint64_t currentTsc
) noexcept {
    const mask::rules::Point2f* pts = (act.curvePointCount > 0U &&
        act.curvePointStart + act.curvePointCount <= activeSnap_->curvePoints.size())
        ? (activeSnap_->curvePoints.data() + act.curvePointStart)
        : nullptr;

    double u = 1.0;
    if (inst.actionDurationTsc > 0ULL) {
        const uint64_t elapsed = (currentTsc >= inst.actionStartTsc) ? (currentTsc - inst.actionStartTsc) : 0ULL;
        u = static_cast<double>(elapsed) / static_cast<double>(inst.actionDurationTsc);
        if (u > 1.0) {
            u = 1.0;
        }
    }
    const bool done = (u >= 1.0);

    double t = u;
    if (!done && act.smoothing > 0.0f) {
        const double smooth = u * u * (3.0 - 2.0 * u);
        t = u + (smooth - u) * static_cast<double>(act.smoothing);
    }

    const Point2d curvePt = EvalDeCasteljau(pts, act.curvePointCount, t);
    const double curX = curvePt.x + t * inst.varOffsetX;
    const double curY = curvePt.y + t * inst.varOffsetY;

    const double rawDx = (curX - inst.prevCurveX) + inst.fracAccumX;
    const double rawDy = (curY - inst.prevCurveY) + inst.fracAccumY;

    const int32_t emitDx = done ? static_cast<int32_t>(std::llround(rawDx)) : static_cast<int32_t>(std::trunc(rawDx));
    const int32_t emitDy = done ? static_cast<int32_t>(std::llround(rawDy)) : static_cast<int32_t>(std::trunc(rawDy));

    inst.fracAccumX = rawDx - static_cast<double>(emitDx);
    inst.fracAccumY = rawDy - static_cast<double>(emitDy);
    inst.prevCurveX = curX;
    inst.prevCurveY = curY;

    if (emitDx != 0 || emitDy != 0) {
        dispatcher_.DispatchMouseMoveUncoalesced(emitDx, emitDy);
    }

    if (done) {
        ++inst.pc;
        inst.phase = ChainPhase::Idle;
        if (inst.actionDurationTsc > 0ULL) {
            BeginActionStep(inst, currentTsc, currentTsc);
        }
    } else {
        const uint64_t minStep = timingEngine_.NanosecondsToTsc(500'000ULL);
        const uint64_t maxStep = timingEngine_.NanosecondsToTsc(2'000'000ULL);
        const uint64_t stepTsc = std::clamp<uint64_t>(inst.actionDurationTsc / 16ULL, minStep, maxStep);
        const uint64_t endTsc  = inst.actionStartTsc + inst.actionDurationTsc;
        const uint64_t nextTsc = currentTsc + stepTsc;
        inst.phase           = ChainPhase::PointerBezier;
        inst.nextDeadlineTsc = (nextTsc < endTsc) ? nextTsc : endTsc;
    }
}

void MacroRuntime::ApplyGamepadAction(
    ChainInstance* inst,
    const CompiledAction& act,
    uint64_t currentTsc
) noexcept {
    const auto target = static_cast<mask::rules::GamepadOutputTarget>(act.subMode);
    const uint16_t btnMask = static_cast<uint16_t>(act.auxParamA & 0xFFFF);

    switch (target) {
        case mask::rules::GamepadOutputTarget::Button:
            if (act.floatVal >= 0.0f) {
                gpButtons_ |= btnMask;
            } else {
                gpButtons_ &= static_cast<uint16_t>(~btnMask);
            }
            if (inst != nullptr && act.flagA) {
                inst->heldGamepadButtons     |= btnMask;
                inst->heldGamepadTargetsMask |= 1U;
            }
            break;
        case mask::rules::GamepadOutputTarget::LeftStickX:
            gpLx_ = FloatAxisToInt16(act.floatVal);
            if (inst != nullptr && act.flagA) inst->heldGamepadTargetsMask |= (1U << 1);
            break;
        case mask::rules::GamepadOutputTarget::LeftStickY:
            gpLy_ = FloatAxisToInt16(act.floatVal);
            if (inst != nullptr && act.flagA) inst->heldGamepadTargetsMask |= (1U << 2);
            break;
        case mask::rules::GamepadOutputTarget::RightStickX:
            gpRx_ = FloatAxisToInt16(act.floatVal);
            if (inst != nullptr && act.flagA) inst->heldGamepadTargetsMask |= (1U << 3);
            break;
        case mask::rules::GamepadOutputTarget::RightStickY:
            gpRy_ = FloatAxisToInt16(act.floatVal);
            if (inst != nullptr && act.flagA) inst->heldGamepadTargetsMask |= (1U << 4);
            break;
        case mask::rules::GamepadOutputTarget::LeftTrigger:
            gpLt_ = FloatTriggerToUint8(act.floatVal);
            if (inst != nullptr && act.flagA) inst->heldGamepadTargetsMask |= (1U << 5);
            break;
        case mask::rules::GamepadOutputTarget::RightTrigger:
            gpRt_ = FloatTriggerToUint8(act.floatVal);
            if (inst != nullptr && act.flagA) inst->heldGamepadTargetsMask |= (1U << 6);
            break;
    }

    PushGamepadReport(sharedState_.simulateOnly.load(std::memory_order_relaxed));

    if (!act.flagA && act.durationNs > 0ULL) {
        const uint64_t relTsc = currentTsc + timingEngine_.NanosecondsToTsc(act.durationNs);
        for (auto& gtr : gamepadTimedReleases_) {
            if (!gtr.active) {
                gtr.active             = true;
                gtr.target             = target;
                gtr.buttonMask         = btnMask;
                gtr.releaseDeadlineTsc = relTsc;
                break;
            }
        }
    }
}

void MacroRuntime::ProcessTimedGamepadReleases(uint64_t currentTsc) noexcept {
    bool changed = false;
    for (auto& gtr : gamepadTimedReleases_) {
        if (!gtr.active || currentTsc < gtr.releaseDeadlineTsc) {
            continue;
        }
        switch (gtr.target) {
            case mask::rules::GamepadOutputTarget::Button:
                gpButtons_ &= static_cast<uint16_t>(~gtr.buttonMask);
                break;
            case mask::rules::GamepadOutputTarget::LeftStickX:   gpLx_ = 0; break;
            case mask::rules::GamepadOutputTarget::LeftStickY:   gpLy_ = 0; break;
            case mask::rules::GamepadOutputTarget::RightStickX:  gpRx_ = 0; break;
            case mask::rules::GamepadOutputTarget::RightStickY:  gpRy_ = 0; break;
            case mask::rules::GamepadOutputTarget::LeftTrigger:  gpLt_ = 0; break;
            case mask::rules::GamepadOutputTarget::RightTrigger: gpRt_ = 0; break;
        }
        gtr.active = false;
        changed = true;
    }
    if (changed) {
        PushGamepadReport(sharedState_.simulateOnly.load(std::memory_order_relaxed));
    }
}

void MacroRuntime::PushGamepadReport(bool simulated) noexcept {
    if (dispatcher_.IsBatchQueueMode()) {
        const auto item = mask::core::OutputBatchItem::MakeGamepad(
            gpButtons_, gpLt_, gpRt_, gpLx_, gpLy_, gpRx_, gpRy_,
            timingEngine_.ReadTsc(), 0ULL, -1, 0U, simulated);
        if (sharedState_.outputBatchQueue.try_push(item)) {
            if (dispatcher_.GetAutoWake()) {
                mask::input::WakeOutput();
            }
        } else {
            mask::input::WakeOutput();
        }
    } else if (!simulated) {
        (void)mask::bridge::HIDMaestroHost::Instance().SubmitGamepadHardware(
            gpButtons_, gpLt_, gpRt_, gpLx_, gpLy_, gpRx_, gpRy_);
    }
}

void MacroRuntime::EmitBridgeCommand(
    RuntimeBridgeKind kind,
    const CompiledRule& rule,
    const CompiledAction& act,
    uint32_t actionIdx
) noexcept {
    RuntimeBridgeCommand cmd{};
    cmd.kind            = kind;
    cmd.untrustedImport = act.flagA;
    cmd.ruleIndex       = rule.ruleIndex;
    cmd.actionIndex     = actionIdx;
    cmd.monitorIdx      = act.auxParamA;
    cmd.snapshotGen     = (activeSnap_ != nullptr) ? activeSnap_->generation : 0ULL;
    cmd.profileIdRef    = act.profileIdRef;
    cmd.resourceIndex   = (kind == RuntimeBridgeKind::RadialMenu) ? act.radialMenuIndex : act.commandIndex;

    (void)bridgeQueue_.try_push(cmd);
    if (const auto cb = bridgeCallback_.load(std::memory_order_acquire)) {
        cb(cmd);
    }
}

void MacroRuntime::PushInspectorTelemetry(
    uint16_t rawVk,
    bool isDown,
    int32_t matchedRuleIdx,
    uint64_t eventTsc,
    uint64_t currentTsc,
    uint8_t outputKind,
    const char* summaryAscii
) noexcept {
    if (!sharedState_.inspectorEnabled.load(std::memory_order_acquire)) {
        return;
    }
    mask::core::InspectorEvent ev{};
    ev.timestampTsc   = currentTsc;
    ev.matchedRuleIdx = matchedRuleIdx;
    ev.rawVk          = rawVk;
    ev.isDown         = isDown;
    ev.activeLayer    = GetHighestActiveLayer();
    ev.outputKind     = outputKind;
    ev.simulated      = sharedState_.simulateOnly.load(std::memory_order_relaxed);
    if (eventTsc > 0ULL && currentTsc >= eventTsc) {
        ev.latencyUs = static_cast<float>(timingEngine_.TscToNanoseconds(currentTsc - eventTsc)) / 1000.0f;
    }
    if (activeSnap_ != nullptr && matchedRuleIdx >= 0 &&
        static_cast<uint32_t>(matchedRuleIdx) < activeSnap_->rules.size()) {
        const auto nameSv = activeSnap_->GetString(activeSnap_->rules[static_cast<size_t>(matchedRuleIdx)].nameRef);
        if (!nameSv.empty()) {
            char buf[48]{};
            const size_t n = (std::min<size_t>)(47U, nameSv.size());
            std::memcpy(buf, nameSv.data(), n);
            buf[n] = '\0';
            ev.SetSummaryAscii(buf);
            sharedState_.TryPushInspectorEvent(ev);
            return;
        }
    }
    ev.SetSummaryAscii(summaryAscii);
    sharedState_.TryPushInspectorEvent(ev);
}

// =====================================================================================
//  Self-Tests: SIMD Equivalence + Comprehensive Schema v3 Rule Runtime Verification
// =====================================================================================

bool MacroRuntime::RunSimdEquivalenceSelfTest() noexcept {
    const bool hasAvx2 = DetectAvx2Bmi2Support();

    auto scalarEval = [](const uint64_t* deadlines, uint64_t activeMask, uint64_t currentTsc) noexcept -> uint64_t {
        uint64_t expected = 0ULL;
        for (size_t i = 0; i < mask::core::kMaxMacroSlots; ++i) {
            if (((activeMask >> i) & 1ULL) != 0ULL && currentTsc >= deadlines[i]) {
                expected |= (1ULL << i);
            }
        }
        return expected;
    };

    auto verifyCase = [&](const uint64_t* deadlines, uint64_t activeMask, uint64_t currentTsc) noexcept -> bool {
        const uint64_t expected = scalarEval(deadlines, activeMask, currentTsc);
        const uint64_t sse2Res  = EvaluateExpiredMaskSse2Impl(deadlines, activeMask, currentTsc);
        if (sse2Res != expected) {
            return false;
        }
        if (hasAvx2) {
            const uint64_t avx2Res = EvaluateExpiredMaskAvx2Bmi2Impl(deadlines, activeMask, currentTsc);
            if (avx2Res != expected || avx2Res != sse2Res) {
                return false;
            }
        }
        return true;
    };

    alignas(64) std::array<uint64_t, mask::core::kMaxMacroSlots> deadlines{};
    constexpr uint64_t kEdgeValues[] = {
        0ULL, 1ULL, 2ULL, 0x7FFFFFFFULL, 0x80000000ULL, 0x80000001ULL,
        0xFFFFFFFFULL, 0x100000000ULL, 0x180000000ULL,
        0x7FFFFFFF7FFFFFFFULL, 0x7FFFFFFF80000000ULL, 0x7FFFFFFFFFFFFFFFULL,
        0x8000000000000000ULL, 0x8000000000000001ULL, 0x8000000080000000ULL,
        0xFFFFFFFFFFFFFFFEULL, 0xFFFFFFFFFFFFFFFFULL
    };
    constexpr uint64_t kEdgeMasks[] = {
        0ULL, 1ULL, 0x3ULL, 0xFULL, 0x10ULL, 0x8000000000000000ULL,
        0x5555555555555555ULL, 0xAAAAAAAAAAAAAAAAULL, 0xFFFFFFFFFFFFFFFFULL
    };

    for (const uint64_t now : kEdgeValues) {
        for (size_t i = 0; i < mask::core::kMaxMacroSlots; ++i) {
            deadlines[i] = kEdgeValues[i % std::size(kEdgeValues)];
        }
        for (const uint64_t activeMask : kEdgeMasks) {
            if (!verifyCase(deadlines.data(), activeMask, now)) {
                return false;
            }
        }
        for (size_t bit = 0; bit < mask::core::kMaxMacroSlots; ++bit) {
            if (!verifyCase(deadlines.data(), 1ULL << bit, now)) {
                return false;
            }
        }
    }

    for (size_t i = 0; i < mask::core::kMaxMacroSlots; ++i) {
        const uint64_t hi = 0x1234567800000000ULL;
        const uint64_t lo = (i & 1U) ? 0x80000005ULL : 0x7FFFFFFFULL;
        deadlines[i] = hi | lo;
    }
    if (!verifyCase(deadlines.data(), 0xFFFFFFFFFFFFFFFFULL, 0x1234567880000000ULL) ||
        !verifyCase(deadlines.data(), 0xFFFFFFFFFFFFFFFFULL, 0x123456787FFFFFFFULL)) {
        return false;
    }

    uint64_t rng = 0xD1B54A32D192ED03ULL;
    auto nextRng = [&rng]() noexcept -> uint64_t {
        rng ^= rng >> 12;
        rng ^= rng << 25;
        rng ^= rng >> 27;
        return rng * 0x2545F4914F6CDD1DULL;
    };

    for (int trial = 0; trial < 256; ++trial) {
        const uint64_t activeMask = nextRng();
        const uint64_t baseTsc = (trial & 1) ? (nextRng() & 0x0000FFFFFFFFFFFFULL) : nextRng();
        for (size_t i = 0; i < mask::core::kMaxMacroSlots; ++i) {
            const uint64_t r = nextRng();
            switch (r & 3ULL) {
                case 0ULL: deadlines[i] = baseTsc - (r % 1024ULL); break;
                case 1ULL: deadlines[i] = baseTsc + (r % 1024ULL); break;
                case 2ULL: deadlines[i] = kNoDeadline; break;
                default:   deadlines[i] = r; break;
            }
        }
        if (!verifyCase(deadlines.data(), activeMask, baseTsc)) {
            return false;
        }
    }

    // Template SAD 16x16 & 32x32 AVX2 == SSE2 == Scalar exact equivalence
    alignas(32) std::array<uint8_t, 1024> tplA{};
    alignas(32) std::array<uint8_t, 1024> tplB{};
    for (int trial = 0; trial < 32; ++trial) {
        uint32_t expected16 = 0U;
        uint32_t expected32 = 0U;
        for (size_t i = 0U; i < 1024U; ++i) {
            const uint8_t va = static_cast<uint8_t>(nextRng() & 0xFFU);
            const uint8_t vb = static_cast<uint8_t>(nextRng() & 0xFFU);
            tplA[i] = va;
            tplB[i] = vb;
            const uint32_t diff = (va > vb) ? static_cast<uint32_t>(va - vb) : static_cast<uint32_t>(vb - va);
            if (i < 256U) expected16 += diff;
            expected32 += diff;
        }
        const uint32_t sse16  = ComputeTemplateSad16x16Sse2(tplA.data(), tplB.data());
        const uint32_t sse32  = ComputeTemplateSad32x32Sse2(tplA.data(), tplB.data());
        const uint32_t disp16 = ComputeTemplateSad16x16(tplA.data(), tplB.data());
        const uint32_t disp32 = ComputeTemplateSad32x32(tplA.data(), tplB.data());
        if (sse16 != expected16 || sse32 != expected32 || disp16 != expected16 || disp32 != expected32) {
            return false;
        }
        if (DetectAvx2Support()) {
            if (ComputeTemplateSad16x16Avx2(tplA.data(), tplB.data()) != expected16 ||
                ComputeTemplateSad32x32Avx2(tplA.data(), tplB.data()) != expected32) {
                return false;
            }
        }
    }

    return true;
}

bool MacroRuntime::RunRuleRuntimeSelfTest() noexcept {
    using namespace mask::rules;
    using namespace mask::core;

    auto makeSharedAndRuntime = [](
        std::unique_ptr<EngineSharedState>& outState,
        std::unique_ptr<mask::timing::TimingEngine>& outTiming,
        std::unique_ptr<mask::input::InputDispatcher>& outDisp,
        std::unique_ptr<MacroRuntime>& outRt
    ) {
        outState  = std::make_unique<EngineSharedState>();
        outTiming = std::make_unique<mask::timing::TimingEngine>();
        outState->benchDryRunOutput.store(true, std::memory_order_release);
        outState->inspectorEnabled.store(true, std::memory_order_release);
        outDisp   = std::make_unique<mask::input::InputDispatcher>(*outState, true);
        outRt     = std::make_unique<MacroRuntime>(*outState, *outTiming, *outDisp);
    };

    auto pushKey = [](EngineSharedState& s, uint16_t vk, bool down, uint64_t tsc) {
        s.physicalKeyState[vk & 0xFFU].store(down ? 1U : 0U, std::memory_order_release);
        (void)s.inputEventQueue.try_push(InputTriggerEvent{tsc, vk, down, {}});
    };

    auto drainBatch = [](EngineSharedState& s, std::vector<OutputBatchItem>& out) {
        OutputBatchItem item{};
        while (s.outputBatchQueue.try_pop(item)) {
            out.push_back(item);
        }
    };

    auto hasHidKey = [](const std::vector<OutputBatchItem>& items, uint8_t hidCode, uint8_t modBit = 0U) -> bool {
        for (const auto& it : items) {
            if (!it.IsKeyboard()) continue;
            if (modBit != 0U && (it.modifiersMask & modBit) != 0U) return true;
            for (uint8_t i = 0U; i < it.keyCount; ++i) {
                if (it.hidKeyCodes[i] == hidCode) return true;
            }
        }
        return false;
    };

    auto fail = [](const char* msg) noexcept -> bool {
        std::printf("  [RunRuleRuntimeSelfTest FAIL] %s\n", msg);
        return false;
    };

    // ---- 1. RuleCompiler Global Base inheritance + override + layers + ScreenRoi ----
    {
        RuleWorkspace ws{};
        ws.globalBase.layers.push_back(LayerDef{1U, "Nav", 0xA855F7U, MouseCurveConfig{true, 2.0f, 0.2f, 1.0f, 1.0f}, GamepadProfileConfig{}});
        RuleChain g1 = CreateRuleFromTemplate(TemplateKind::SimpleRemap);
        g1.id = "global_override";
        g1.enabled = true;
        g1.trigger.vkCode = 'Q';
        g1.actions[0].keyAction.vkCode = '1';

        RuleChain g2 = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
        g2.id = "global_trig";
        g2.enabled = true;
        g2.conditions.nodes[0].screenRoi.templateSize = 16U;
        g2.conditions.nodes[0].screenRoi.templatePixels.assign(256U, 0x5AU);
        ws.globalBase.rules = {g1, g2};

        auto& prof = ws.profiles[0];
        prof.inheritsGlobal = true;
        RuleChain ov = g1;
        ov.actions[0].keyAction.vkCode = '2'; // override global_override
        prof.rules = {ov};

        const auto snap = RuleCompiler::CompileWorkspace(ws);
        if (!snap || snap->rules.size() != 2U || snap->rules[0].remapPrimaryTargetVk != '2' ||
            !snap->HasAnyScreenRois() || snap->templates16x16.size() != 1U ||
            snap->layerMouseCurves[1].sensMultiplier != 2.0f ||
            !snap->IsVkWatched('Q') || !snap->IsVkSuppressed('Q')) {
            return fail("1. compile workspace");
        }
    }

    // ---- 2. Tap-Hold (Permissive Hold & Tap) + Multi-Tap (1x/2x/3x/TapThenHold) ----
    {
        std::unique_ptr<EngineSharedState> st;
        std::unique_ptr<mask::timing::TimingEngine> te;
        std::unique_ptr<mask::input::InputDispatcher> disp;
        std::unique_ptr<MacroRuntime> rt;
        makeSharedAndRuntime(st, te, disp, rt);

        RuleProfile prof{};
        prof.EnsureBaseLayer();

        // VK_CAPITAL: Tap -> Esc, TapHold -> LCtrl (permissiveHold = true, tappingTerm = 200ms)
        RuleChain rTap{};
        rTap.enabled = true;
        rTap.trigger.vkCode = VK_CAPITAL;
        rTap.trigger.mode = TriggerMode::Tap;
        ActionNode aEsc{}; aEsc.kind = ActionNodeKind::KeyAction;
        aEsc.keyAction.mode = KeyActionMode::Tap; aEsc.keyAction.vkCode = VK_ESCAPE; aEsc.keyAction.downMs = 5.0;
        rTap.actions.push_back(aEsc);

        RuleChain rHold{};
        rHold.enabled = true;
        rHold.settings.suppressTrigger = true;
        rHold.trigger.vkCode = VK_CAPITAL;
        rHold.trigger.mode = TriggerMode::TapHold;
        rHold.trigger.tappingTermMs = 200U;
        rHold.trigger.permissiveHold = true;
        ActionNode aCtrl{}; aCtrl.kind = ActionNodeKind::KeyAction;
        aCtrl.keyAction.mode = KeyActionMode::HoldWhileHeld; aCtrl.keyAction.vkCode = VK_LCONTROL;
        rHold.actions.push_back(aCtrl);

        // 'G': 1x -> '1', 2x -> '2', 3x -> '3', TapThenHold -> LShift
        auto makeMulti = [](TriggerMode m, uint16_t outVk, KeyActionMode km) {
            RuleChain rc{};
            rc.enabled = true;
            rc.trigger.vkCode = 'G';
            rc.trigger.mode = m;
            rc.trigger.tappingTermMs = 200U;
            ActionNode an{}; an.kind = ActionNodeKind::KeyAction;
            an.keyAction.mode = km; an.keyAction.vkCode = outVk; an.keyAction.downMs = 5.0;
            rc.actions.push_back(an);
            return rc;
        };
        prof.rules = {
            rTap, rHold,
            makeMulti(TriggerMode::Tap, '1', KeyActionMode::Tap),
            makeMulti(TriggerMode::DoubleTap, '2', KeyActionMode::Tap),
            makeMulti(TriggerMode::TripleTap, '3', KeyActionMode::Tap),
            makeMulti(TriggerMode::TapThenHold, VK_LSHIFT, KeyActionMode::HoldWhileHeld)
        };

        CompiledSnapshotHolder holder;
        holder.PublishSnapshot(RuleCompiler::Compile(prof), st.get());
        rt->SetSnapshotHolder(&holder);

        const uint64_t ms = te->NanosecondsToTsc(1'000'000ULL);
        uint64_t t = 10'000'000'000ULL;
        std::vector<OutputBatchItem> out;

        // 2a. Quick Tap of CapsLock (<200ms) -> Esc
        pushKey(*st, VK_CAPITAL, true, t);
        rt->ProcessPendingQueues(t);
        t += 40ULL * ms;
        pushKey(*st, VK_CAPITAL, false, t);
        rt->ProcessPendingQueues(t);
        rt->EvaluateAndExecute(t);
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey(VK_ESCAPE))) return fail("2a. tap Esc");
        out.clear();

        // 2b. Permissive Hold: CapsLock Down, 'J' Down, 'J' Up before 200ms -> LCtrl fires!
        t += 300ULL * ms;
        pushKey(*st, VK_CAPITAL, true, t);
        rt->ProcessPendingQueues(t);
        t += 20ULL * ms;
        pushKey(*st, 'J', true, t);
        rt->ProcessPendingQueues(t);
        t += 20ULL * ms;
        pushKey(*st, 'J', false, t);
        rt->ProcessPendingQueues(t);
        drainBatch(*st, out);
        if (!hasHidKey(out, 0U, mask::bridge::hm::Mod_LeftControl)) return fail("2b. permissiveHold LCtrl");
        out.clear();
        t += 20ULL * ms;
        pushKey(*st, VK_CAPITAL, false, t);
        rt->ProcessPendingQueues(t);
        drainBatch(*st, out);
        out.clear();

        // 2c. Multi-Tap 1x -> '1' after tappingTerm expires
        t += 300ULL * ms;
        pushKey(*st, 'G', true, t); rt->ProcessPendingQueues(t);
        t += 20ULL * ms;
        pushKey(*st, 'G', false, t); rt->ProcessPendingQueues(t);
        t += 210ULL * ms;
        rt->EvaluateAndExecute(t);
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey('1'))) return fail("2c. multiTap 1x");
        out.clear();

        // 2d. Multi-Tap 2x -> '2' after tappingTerm expires
        t += 100ULL * ms;
        pushKey(*st, 'G', true, t); rt->ProcessPendingQueues(t);
        t += 20ULL * ms;
        pushKey(*st, 'G', false, t); rt->ProcessPendingQueues(t);
        t += 40ULL * ms;
        pushKey(*st, 'G', true, t); rt->ProcessPendingQueues(t);
        t += 20ULL * ms;
        pushKey(*st, 'G', false, t); rt->ProcessPendingQueues(t);
        t += 210ULL * ms;
        rt->EvaluateAndExecute(t);
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey('2'))) return fail("2d. multiTap 2x");
        out.clear();

        // 2e. Multi-Tap 3x -> '3' immediately on 3rd tap
        t += 100ULL * ms;
        for (int k = 0; k < 3; ++k) {
            pushKey(*st, 'G', true, t); rt->ProcessPendingQueues(t); t += 20ULL * ms;
            pushKey(*st, 'G', false, t); rt->ProcessPendingQueues(t); t += 30ULL * ms;
        }
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey('3'))) return fail("2e. multiTap 3x");
        out.clear();

        // 2f. Tap-Then-Hold -> LShift after 2nd press held past 200ms
        t += 300ULL * ms;
        pushKey(*st, 'G', true, t); rt->ProcessPendingQueues(t); t += 20ULL * ms;
        pushKey(*st, 'G', false, t); rt->ProcessPendingQueues(t); t += 30ULL * ms;
        pushKey(*st, 'G', true, t); rt->ProcessPendingQueues(t);
        t += 210ULL * ms;
        rt->EvaluateAndExecute(t);
        drainBatch(*st, out);
        if (!hasHidKey(out, 0U, mask::bridge::hm::Mod_LeftShift)) return fail("2f. tapThenHold LShift");
        out.clear();
        pushKey(*st, 'G', false, t + 10ULL * ms);
        rt->ProcessPendingQueues(t + 10ULL * ms);
    }

    // ---- 3. Chord (suppress individual + fire combo) & SOCD (all 4 modes) ----
    {
        std::unique_ptr<EngineSharedState> st;
        std::unique_ptr<mask::timing::TimingEngine> te;
        std::unique_ptr<mask::input::InputDispatcher> disp;
        std::unique_ptr<MacroRuntime> rt;
        makeSharedAndRuntime(st, te, disp, rt);

        RuleProfile prof{};
        prof.EnsureBaseLayer();

        RuleChain chord{};
        chord.enabled = true;
        chord.settings.suppressTrigger = true;
        chord.trigger.vkCode = 'J';
        chord.trigger.AddSecondaryCode('K');
        chord.trigger.mode = TriggerMode::Chord;
        chord.trigger.chordWindowMs = 25U;
        ActionNode aSpace{}; aSpace.kind = ActionNodeKind::KeyAction;
        aSpace.keyAction.mode = KeyActionMode::Tap; aSpace.keyAction.vkCode = VK_SPACE; aSpace.keyAction.downMs = 5.0;
        chord.actions.push_back(aSpace);

        auto makeSocd = [](uint16_t a, uint16_t b, SocdMode sm) {
            RuleChain s{};
            s.enabled = true;
            s.settings.suppressTrigger = true;
            s.trigger.vkCode = a;
            s.trigger.AddSecondaryCode(b);
            s.trigger.mode = TriggerMode::Socd;
            s.trigger.socdMode = sm;
            return s;
        };

        prof.rules = {
            chord,
            makeSocd('A', 'D', SocdMode::LastInput),
            makeSocd('Q', 'E', SocdMode::FirstInput),
            makeSocd('Z', 'X', SocdMode::Neutral),
            makeSocd('U', 'O', SocdMode::AbsolutePrimary)
        };
        rt->SetCompiledSnapshot(RuleCompiler::Compile(prof));

        const uint64_t ms = te->NanosecondsToTsc(1'000'000ULL);
        uint64_t t = 20'000'000'000ULL;
        std::vector<OutputBatchItem> out;

        // Chord within 25ms -> Space fires, J & K suppressed!
        pushKey(*st, 'J', true, t); rt->ProcessPendingQueues(t);
        t += 10ULL * ms;
        pushKey(*st, 'K', true, t); rt->ProcessPendingQueues(t);
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey(VK_SPACE)) ||
            hasHidKey(out, mask::bridge::hm::VkToHMKey('J')) ||
            hasHidKey(out, mask::bridge::hm::VkToHMKey('K'))) {
            return fail("3a. chord fire+suppress");
        }
        out.clear();
        pushKey(*st, 'J', false, t + 5ULL * ms);
        pushKey(*st, 'K', false, t + 5ULL * ms);
        rt->ProcessPendingQueues(t + 5ULL * ms);
        rt->EvaluateAndExecute(t + 10ULL * ms);
        rt->EvaluateAndExecute(t + 10ULL * ms);
        drainBatch(*st, out);
        out.clear();

        // Single J without K -> flushes individual 'J' after release/window
        t += 100ULL * ms;
        pushKey(*st, 'J', true, t); rt->ProcessPendingQueues(t);
        t += 30ULL * ms;
        rt->EvaluateAndExecute(t);
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey('J')) ||
            hasHidKey(out, mask::bridge::hm::VkToHMKey(VK_SPACE))) {
            return fail("3b. chord single flush");
        }
        pushKey(*st, 'J', false, t + 5ULL * ms);
        rt->ProcessPendingQueues(t + 5ULL * ms);
        out.clear();

        // SOCD LastInput ('A' + 'D') -> 'D' wins when both held; releasing 'D' swaps back to 'A'
        t += 100ULL * ms;
        pushKey(*st, 'A', true, t); rt->ProcessPendingQueues(t);
        pushKey(*st, 'D', true, t + ms); rt->ProcessPendingQueues(t + ms);
        drainBatch(*st, out);
        if (out.empty() || !out.back().IsKeyboard() || out.back().keyCount != 1U ||
            out.back().hidKeyCodes[0] != mask::bridge::hm::VkToHMKey('D')) {
            return fail("3c. socd lastInput");
        }
        out.clear();
        pushKey(*st, 'D', false, t + 2ULL * ms); rt->ProcessPendingQueues(t + 2ULL * ms);
        drainBatch(*st, out);
        if (out.empty() || out.back().keyCount != 1U ||
            out.back().hidKeyCodes[0] != mask::bridge::hm::VkToHMKey('A')) {
            return fail("3c. socd lastInput release swap");
        }
        pushKey(*st, 'A', false, t + 3ULL * ms); rt->ProcessPendingQueues(t + 3ULL * ms);
        drainBatch(*st, out);
        out.clear();

        // SOCD FirstInput ('Q' + 'E') -> 'Q' stays asserted when 'E' pressed
        pushKey(*st, 'Q', true, t); rt->ProcessPendingQueues(t);
        pushKey(*st, 'E', true, t + ms); rt->ProcessPendingQueues(t + ms);
        drainBatch(*st, out);
        if (out.empty() || out.back().keyCount != 1U ||
            out.back().hidKeyCodes[0] != mask::bridge::hm::VkToHMKey('Q')) {
            return fail("3d. socd firstInput");
        }
        pushKey(*st, 'Q', false, t + 2ULL * ms);
        pushKey(*st, 'E', false, t + 3ULL * ms);
        rt->ProcessPendingQueues(t + 3ULL * ms);
        drainBatch(*st, out);
        out.clear();

        // SOCD Neutral ('Z' + 'X') -> 0 keys asserted when both held
        pushKey(*st, 'Z', true, t); rt->ProcessPendingQueues(t);
        pushKey(*st, 'X', true, t + ms); rt->ProcessPendingQueues(t + ms);
        drainBatch(*st, out);
        if (out.empty() || out.back().keyCount != 0U) {
            return fail("3e. socd neutral");
        }
        pushKey(*st, 'Z', false, t + 2ULL * ms);
        pushKey(*st, 'X', false, t + 3ULL * ms);
        rt->ProcessPendingQueues(t + 3ULL * ms);
        drainBatch(*st, out);
        out.clear();

        // SOCD AbsolutePrimary ('U' + 'O') -> 'U' wins even if 'O' pressed first
        pushKey(*st, 'O', true, t); rt->ProcessPendingQueues(t);
        pushKey(*st, 'U', true, t + ms); rt->ProcessPendingQueues(t + ms);
        drainBatch(*st, out);
        if (out.empty() || out.back().keyCount != 1U ||
            out.back().hidKeyCodes[0] != mask::bridge::hm::VkToHMKey('U')) {
            return fail("3f. socd absPrimary");
        }
        pushKey(*st, 'U', false, t + 2ULL * ms);
        pushKey(*st, 'O', false, t + 3ULL * ms);
        rt->ProcessPendingQueues(t + 3ULL * ms);
        rt->AbortAllActiveSlots();
    }

    // ---- 4. 16-Layer Stack (MO / TG / OSL + Stacked Fallback) + Priority + Concurrency ----
    {
        std::unique_ptr<EngineSharedState> st;
        std::unique_ptr<mask::timing::TimingEngine> te;
        std::unique_ptr<mask::input::InputDispatcher> disp;
        std::unique_ptr<MacroRuntime> rt;
        makeSharedAndRuntime(st, te, disp, rt);

        RuleProfile prof{};
        for (uint8_t l = 0U; l < 16U; ++l) {
            prof.layers.push_back(LayerDef{l, "L" + std::to_string(l), 0x38BDF8U, {}, {}});
        }

        // Layer actions: F1 = MO(5), F2 = TG(10), F3 = OSL(15)
        auto makeLayerRule = [](uint16_t vk, TriggerMode tm, LayerActionMode lm, uint8_t target) {
            RuleChain rc{};
            rc.enabled = true;
            rc.trigger.vkCode = vk;
            rc.trigger.mode = tm;
            ActionNode an{}; an.kind = ActionNodeKind::LayerAction;
            an.layerAction.mode = lm; an.layerAction.targetLayer = target;
            rc.actions.push_back(an);
            return rc;
        };

        auto makeKeyOnLayer = [](uint16_t srcVk, uint16_t outVk, uint32_t gateMask, ChainPriority prio, ConcurrencyPolicy cp) {
            RuleChain rc{};
            rc.enabled = true;
            rc.settings.layerGateMask = gateMask;
            rc.settings.priority = prio;
            rc.settings.concurrency = cp;
            rc.trigger.vkCode = srcVk;
            rc.trigger.mode = TriggerMode::Tap;
            ActionNode an{}; an.kind = ActionNodeKind::KeyAction;
            an.keyAction.mode = KeyActionMode::Tap; an.keyAction.vkCode = outVk; an.keyAction.downMs = 20.0;
            rc.actions.push_back(an);
            return rc;
        };

        prof.rules = {
            makeLayerRule(VK_F1, TriggerMode::Hold, LayerActionMode::Momentary, 5U),
            makeLayerRule(VK_F2, TriggerMode::Tap,  LayerActionMode::Toggle, 10U),
            makeLayerRule(VK_F3, TriggerMode::Tap,  LayerActionMode::OneShot, 15U),
            makeKeyOnLayer('B', '1', 0xFFFFFFFFU, ChainPriority::Low, ConcurrencyPolicy::Ignore),
            makeKeyOnLayer('B', '2', 1U << 5U,    ChainPriority::Normal, ConcurrencyPolicy::Ignore),
            makeKeyOnLayer('B', '3', 1U << 10U,   ChainPriority::Normal, ConcurrencyPolicy::Ignore),
            makeKeyOnLayer('B', '4', 1U << 15U,   ChainPriority::Normal, ConcurrencyPolicy::Ignore),
            // Priority tie-breaking + Concurrency Parallel on 'P'
            makeKeyOnLayer('P', '5', 0xFFFFFFFFU, ChainPriority::Low, ConcurrencyPolicy::Ignore),
            makeKeyOnLayer('P', '6', 0xFFFFFFFFU, ChainPriority::Realtime, ConcurrencyPolicy::Parallel)
        };

        rt->SetCompiledSnapshot(RuleCompiler::Compile(prof));
        const uint64_t ms = te->NanosecondsToTsc(1'000'000ULL);
        uint64_t t = 30'000'000'000ULL;
        std::vector<OutputBatchItem> out;

        // Base layer -> 'B' outputs '1'
        pushKey(*st, 'B', true, t); rt->ProcessPendingQueues(t);
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey('1'))) return fail("4a. base layer");
        pushKey(*st, 'B', false, t + ms); rt->ProcessPendingQueues(t + ms);
        rt->AbortAllActiveSlots();
        out.clear();

        // Hold MO(5) -> 'B' outputs '2' (layer 5 overrides base)
        t += 50ULL * ms;
        pushKey(*st, VK_F1, true, t); rt->ProcessPendingQueues(t);
        if ((rt->GetLayerStackMask() & (1U << 5U)) == 0U) return fail("4b. MO5 mask");
        pushKey(*st, 'B', true, t + ms); rt->ProcessPendingQueues(t + ms);
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey('2'))) return fail("4b. MO5 key");
        out.clear();

        // Toggle TG(10) while MO(5) held -> Layer 10 > Layer 5 -> outputs '3'
        pushKey(*st, VK_F2, true, t + 2ULL * ms); rt->ProcessPendingQueues(t + 2ULL * ms);
        pushKey(*st, VK_F2, false, t + 3ULL * ms); rt->ProcessPendingQueues(t + 3ULL * ms);
        if ((rt->GetLayerStackMask() & (1U << 10U)) == 0U) return fail("4c. TG10 mask");
        pushKey(*st, 'B', true, t + 4ULL * ms); rt->ProcessPendingQueues(t + 4ULL * ms);
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey('3'))) return fail("4c. TG10 key");
        out.clear();

        // Arm OSL(15) -> Layer 15 > Layer 10 -> next 'B' outputs '4', then OSL auto-clears!
        pushKey(*st, VK_F3, true, t + 5ULL * ms); rt->ProcessPendingQueues(t + 5ULL * ms);
        pushKey(*st, VK_F3, false, t + 6ULL * ms); rt->ProcessPendingQueues(t + 6ULL * ms);
        if ((rt->GetLayerStackMask() & (1U << 15U)) == 0U) return fail("4d. OSL15 mask");
        pushKey(*st, 'B', true, t + 7ULL * ms); rt->ProcessPendingQueues(t + 7ULL * ms);
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey('4'))) return fail("4d. OSL15 key");
        if ((rt->GetLayerStackMask() & (1U << 15U)) != 0U) return fail("4d. OSL15 clear"); // One-shot consumed!
        out.clear();

        // Release MO(5) and toggle off TG(10)
        pushKey(*st, VK_F1, false, t + 8ULL * ms);
        pushKey(*st, VK_F2, true, t + 9ULL * ms);
        rt->ProcessPendingQueues(t + 9ULL * ms);
        if (rt->GetLayerStackMask() != 1U) return fail("4e. layer cleanup");

        // Priority tie-breaking ('6' Realtime beats '5' Low) & Concurrency Parallel (3 instances)
        rt->AbortAllActiveSlots();
        out.clear();
        for (int p = 0; p < 3; ++p) {
            pushKey(*st, 'P', true, t + (10ULL + p) * ms);
            rt->ProcessPendingQueues(t + (10ULL + p) * ms);
            pushKey(*st, 'P', false, t + (10ULL + p) * ms + 100ULL);
            rt->ProcessPendingQueues(t + (10ULL + p) * ms + 100ULL);
        }
        if (rt->GetActiveChainCount() != 3U) return fail("4f. parallel count");
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey('6')) ||
            hasHidKey(out, mask::bridge::hm::VkToHMKey('5'))) {
            return fail("4f. priority winner");
        }
    }

    // ---- 5. Concurrency (Ignore/Restart/Queue/Cancel) + Vars + Cooldowns + Loops + If/Else ----
    {
        std::unique_ptr<EngineSharedState> st;
        std::unique_ptr<mask::timing::TimingEngine> te;
        std::unique_ptr<mask::input::InputDispatcher> disp;
        std::unique_ptr<MacroRuntime> rt;
        makeSharedAndRuntime(st, te, disp, rt);

        RuleProfile prof{};
        prof.EnsureBaseLayer();

        // Rule 0: Loop(2) { Loop(3) { Inc var "cnt" by 1 } }, If (cnt == 6) { StartCooldown("cd", 100ms); SetVar("ok", 1) } Else { SetVar("ok", 99) }
        RuleChain flow{};
        flow.enabled = true;
        flow.trigger.vkCode = 'V';
        flow.trigger.mode = TriggerMode::Tap;

        ActionNode l1{}; l1.kind = ActionNodeKind::LoopStart; l1.loopStart.count = 2U;
        ActionNode l2{}; l2.kind = ActionNodeKind::LoopStart; l2.loopStart.count = 3U;
        ActionNode inc{}; inc.kind = ActionNodeKind::SetVar; inc.setVar.name = "cnt"; inc.setVar.op = SetVarOp::Inc; inc.setVar.value = 1.0;
        ActionNode le{}; le.kind = ActionNodeKind::LoopEnd;

        ActionNode ifc{}; ifc.kind = ActionNodeKind::IfCheck;
        ifc.ifCheck.condition.kind = ConditionKind::StateCheck;
        ifc.ifCheck.condition.stateCheck.kind = StateCheckKind::VarCompare;
        ifc.ifCheck.condition.stateCheck.varName = "cnt";
        ifc.ifCheck.condition.stateCheck.compareOp = CompareOp::Eq;
        ifc.ifCheck.condition.stateCheck.compareVal = 6.0;

        ActionNode scd{}; scd.kind = ActionNodeKind::StartCooldown; scd.startCooldown.name = "cd"; scd.startCooldown.durationMs = 100U;
        ActionNode ok1{}; ok1.kind = ActionNodeKind::SetVar; ok1.setVar.name = "ok"; ok1.setVar.op = SetVarOp::Set; ok1.setVar.value = 1.0;
        ActionNode els{}; els.kind = ActionNodeKind::ElseBranch;
        ActionNode ok99{}; ok99.kind = ActionNodeKind::SetVar; ok99.setVar.name = "ok"; ok99.setVar.op = SetVarOp::Set; ok99.setVar.value = 99.0;
        ActionNode eif{}; eif.kind = ActionNodeKind::EndIf;

        // Plus LaunchProgram bridge emission test
        ActionNode lp{}; lp.kind = ActionNodeKind::LaunchProgram; lp.command.commandText = "calc.exe"; lp.command.untrustedImport = true;

        flow.actions = {l1, l2, inc, le, le, ifc, scd, ok1, els, ok99, eif, lp};

        auto makeConcRule = [](uint16_t vk, ConcurrencyPolicy cp) {
            RuleChain rc{};
            rc.enabled = true;
            rc.settings.concurrency = cp;
            rc.trigger.vkCode = vk;
            rc.trigger.mode = TriggerMode::Tap;
            ActionNode ka{}; ka.kind = ActionNodeKind::KeyAction;
            ka.keyAction.mode = KeyActionMode::Tap; ka.keyAction.vkCode = 'X'; ka.keyAction.downMs = 20.0;
            ActionNode incQ{}; incQ.kind = ActionNodeKind::SetVar;
            incQ.setVar.name = "qruns"; incQ.setVar.op = SetVarOp::Inc; incQ.setVar.value = 1.0;
            rc.actions = {incQ, ka};
            return rc;
        };

        prof.rules = {
            flow,
            makeConcRule('C', ConcurrencyPolicy::Cancel),
            makeConcRule('R', ConcurrencyPolicy::Restart),
            makeConcRule('W', ConcurrencyPolicy::Queue),
            makeConcRule('I', ConcurrencyPolicy::Ignore)
        };
        const auto snap = RuleCompiler::Compile(prof);
        rt->SetCompiledSnapshot(snap);

        const uint64_t ms = te->NanosecondsToTsc(1'000'000ULL);
        uint64_t t = 40'000'000'000ULL;

        pushKey(*st, 'V', true, t); rt->ProcessPendingQueues(t);
        const uint16_t cntSlot = snap->FindVarSlot("cnt");
        const uint16_t okSlot  = snap->FindVarSlot("ok");
        const uint16_t cdSlot  = snap->FindCooldownSlot("cd");
        const uint16_t qSlot   = snap->FindVarSlot("qruns");
        if (cntSlot == kInvalidSlot || okSlot == kInvalidSlot || cdSlot == kInvalidSlot || qSlot == kInvalidSlot) {
            return fail("5a. var/cd slots");
        }
        if (rt->GetVarValue(cntSlot) != 6LL || rt->GetVarValue(okSlot) != 1LL ||
            rt->IsCooldownReady(cdSlot, t + 50ULL * ms) || !rt->IsCooldownReady(cdSlot, t + 110ULL * ms)) {
            return fail("5b. loop/if/cooldown");
        }
        RuntimeBridgeCommand bcmd{};
        if (!rt->PopBridgeCommand(bcmd) || bcmd.kind != RuntimeBridgeKind::LaunchProgram || !bcmd.untrustedImport) {
            return fail("5c. bridge cmd");
        }

        // Concurrency: Cancel stops active instance; Queue queues 2nd run and fires it on completion
        pushKey(*st, 'C', true, t); rt->ProcessPendingQueues(t);
        if (rt->GetActiveChainCount() != 1U) return fail("5d. cancel start");
        pushKey(*st, 'C', true, t + ms); rt->ProcessPendingQueues(t + ms);
        if (rt->GetActiveChainCount() != 0U) return fail("5d. cancel stop"); // Cancelled!

        const int64_t qBefore = rt->GetVarValue(qSlot);
        pushKey(*st, 'W', true, t); rt->ProcessPendingQueues(t);
        pushKey(*st, 'W', true, t + ms); rt->ProcessPendingQueues(t + ms);
        if (rt->GetVarValue(qSlot) != qBefore + 1LL) return fail("5e. queue 1");
        rt->EvaluateAndExecute(t + 25ULL * ms); // ActionDwell -> ActionRecovery
        rt->EvaluateAndExecute(t + 25ULL * ms); // ActionRecovery -> finishes & launches queued 2nd run
        if (rt->GetVarValue(qSlot) != qBefore + 2LL) return fail("5e. queue 2");

        // Ignore & Restart smoke
        pushKey(*st, 'I', true, t); rt->ProcessPendingQueues(t);
        pushKey(*st, 'I', true, t + ms); rt->ProcessPendingQueues(t + ms);
        if (rt->GetVarValue(qSlot) != qBefore + 3LL) return fail("5f. ignore");
        rt->AbortAllActiveSlots();
        pushKey(*st, 'R', true, t); rt->ProcessPendingQueues(t);
        pushKey(*st, 'R', true, t + ms); rt->ProcessPendingQueues(t + ms);
        if (rt->GetVarValue(qSlot) != qBefore + 5LL || rt->GetActiveChainCount() != 1U) return fail("5g. restart");
    }

    // ---- 6. Gaussian vs Uniform Jitter Variance + Bezier Delta Accuracy ----
    {
        std::unique_ptr<EngineSharedState> st;
        std::unique_ptr<mask::timing::TimingEngine> te;
        std::unique_ptr<mask::input::InputDispatcher> disp;
        std::unique_ptr<MacroRuntime> rt;
        makeSharedAndRuntime(st, te, disp, rt);

        const uint64_t baseNs = 10'000'000ULL; // 10 ms
        const uint64_t baseTsc = te->NanosecondsToTsc(baseNs);
        double sumSqUniform = 0.0;
        double sumSqGauss   = 0.0;
        constexpr int kSamples = 1024;
        for (int i = 0; i < kSamples; ++i) {
            const uint64_t u = rt->ApplyJitterAndSpeedTsc(baseNs, 1.0f, JitterMode::Uniform, 30U);
            const uint64_t g = rt->ApplyJitterAndSpeedTsc(baseNs, 1.0f, JitterMode::Gaussian, 30U);
            const double du = static_cast<double>(u) - static_cast<double>(baseTsc);
            const double dg = static_cast<double>(g) - static_cast<double>(baseTsc);
            sumSqUniform += du * du;
            sumSqGauss   += dg * dg;
        }
        // Uniform variance = (0.3^2)/3 = 0.03 * base^2; Gaussian (3-sigma = 0.3 -> sigma=0.1) = 0.01 * base^2
        if (!(sumSqGauss < sumSqUniform * 0.6)) {
            return fail("6a. gaussian variance");
        }

        // Bezier multi-point de Casteljau total displacement exactness
        RuleProfile prof{};
        prof.EnsureBaseLayer();
        RuleChain bez{};
        bez.enabled = true;
        bez.trigger.vkCode = 'M';
        bez.trigger.mode = TriggerMode::Tap;
        ActionNode pd{};
        pd.kind = ActionNodeKind::PointerDelta;
        pd.pointerDelta.mode = PointerDeltaMode::RelativeBezier;
        pd.pointerDelta.curve = {{0.0f, 0.0f}, {33.0f, -19.0f}, {71.0f, 42.0f}, {127.0f, -63.0f}};
        pd.pointerDelta.durationMs = 16.0;
        pd.pointerDelta.smoothing  = 0.5f;
        pd.pointerDelta.variancePx[0] = 0.0f;
        pd.pointerDelta.variancePx[1] = 0.0f;
        bez.actions.push_back(pd);
        prof.rules.push_back(bez);

        rt->SetCompiledSnapshot(RuleCompiler::Compile(prof));
        const uint64_t ms = te->NanosecondsToTsc(1'000'000ULL);
        uint64_t t = 50'000'000'000ULL;
        pushKey(*st, 'M', true, t); rt->ProcessPendingQueues(t);
        for (int step = 1; step <= 20; ++step) {
            t += ms;
            rt->EvaluateAndExecute(t);
        }

        std::vector<OutputBatchItem> out;
        drainBatch(*st, out);
        int64_t sumDx = 0;
        int64_t sumDy = 0;
        for (const auto& it : out) {
            if (it.IsMouse()) {
                sumDx += it.dx;
                sumDy += it.dy;
            }
        }
        if (sumDx != 127LL || sumDy != -63LL) {
            return fail("6b. bezier accuracy");
        }

        // Verify Live Inspector Ring received telemetry events when enabled
        std::array<InspectorEvent, 16> insp{};
        const size_t inspCnt = st->inspectorRing.CopyRecent(insp.data(), insp.size());
        if (inspCnt == 0U) {
            return fail("6c. inspector ring");
        }

        // Verify chain-level jitter is ignored and only node-local jitterOverride takes effect
        RuleProfile jProf{};
        jProf.EnsureBaseLayer();
        RuleChain jRule{};
        jRule.enabled = true;
        jRule.trigger.vkCode = 'J';
        jRule.trigger.mode = TriggerMode::Tap;
        jRule.settings.jitter = JitterConfig{JitterMode::Uniform, 40U}; // deprecated chain-level jitter

        ActionNode aLocal{};
        aLocal.kind = ActionNodeKind::KeyAction;
        aLocal.keyAction.mode = KeyActionMode::Tap;
        aLocal.keyAction.vkCode = '1';
        aLocal.keyAction.downMs = 10.0;
        aLocal.keyAction.jitterOverride = JitterConfig{JitterMode::Gaussian, 25U};

        ActionNode aPlain{};
        aPlain.kind = ActionNodeKind::KeyAction;
        aPlain.keyAction.mode = KeyActionMode::Tap;
        aPlain.keyAction.vkCode = '2';
        aPlain.keyAction.downMs = 10.0;

        jRule.actions = {aLocal, aPlain};
        jProf.rules.push_back(jRule);

        const auto jSnap = RuleCompiler::Compile(jProf);
        if (!jSnap || jSnap->rules.size() != 1U || jSnap->actions.size() != 2U) {
            return fail("6d. local-only jitter compile");
        }
        const auto& cr = jSnap->rules[0];
        const auto& ca0 = jSnap->actions[0];
        const auto& ca1 = jSnap->actions[1];
        if (cr.jitterMode != JitterMode::Exact || cr.jitterPct != 0U ||
            !ca0.hasJitterOverride ||
            ca0.effectiveJitterMode != static_cast<uint8_t>(JitterMode::Gaussian) ||
            ca0.effectiveJitterPct != 25U ||
            ca1.hasJitterOverride ||
            ca1.effectiveJitterMode != static_cast<uint8_t>(JitterMode::Exact) ||
            ca1.effectiveJitterPct != 0U) {
            return fail("6d. local-only jitter override");
        }
    }

    return true;
}

} // namespace mask::runtime
