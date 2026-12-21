#include "engine/parallel_rule_scheduler.hpp"
#include "engine/parallel_output_hub.hpp"
#include "input/input_pipeline.hpp"

#include <avrt.h>
#include <intrin.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace mask::runtime {

namespace {

[[nodiscard]] inline uint32_t PopCount32(uint32_t x) noexcept {
    x = x - ((x >> 1U) & 0x55555555U);
    x = (x & 0x33333333U) + ((x >> 2U) & 0x33333333U);
    x = (x + (x >> 4U)) & 0x0F0F0F0FU;
    return (x * 0x01010101U) >> 24U;
}

[[nodiscard]] inline uint32_t PopCount64(uint64_t x) noexcept {
    x -= (x >> 1ULL) & 0x5555555555555555ULL;
    x = (x & 0x3333333333333333ULL) + ((x >> 2ULL) & 0x3333333333333333ULL);
    x = (x + (x >> 4ULL)) & 0x0F0F0F0F0F0F0F0FULL;
    return static_cast<uint32_t>((x * 0x0101010101010101ULL) >> 56ULL);
}

[[nodiscard]] inline uint64_t NextSetBitIndex64(uint64_t mask) noexcept {
    unsigned long index = 0;
    return _BitScanForward64(&index, mask) ? static_cast<uint64_t>(index) : 64ULL;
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

[[nodiscard]] bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0U; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb + ('a' - 'A'));
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] uint64_t NextLegacyDeadline(uint64_t previousTargetTsc, uint64_t nowTsc, uint64_t durationTsc) noexcept {
    constexpr uint64_t kMaxDead = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
    if (previousTargetTsc < kMaxDead && previousTargetTsc <= nowTsc) {
        const uint64_t ideal = previousTargetTsc + durationTsc;
        if (ideal > nowTsc) {
            return ideal;
        }
    }
    return nowTsc + durationTsc;
}

} // namespace

// =====================================================================================
//  Construction, Destruction & Lifecycle
// =====================================================================================

ParallelRuleScheduler::ParallelRuleScheduler(
    mask::core::EngineSharedState& sharedState,
    mask::timing::TimingEngine& timingEngine,
    mask::hid::ParallelOutputHub& outputHub
) noexcept
    : sharedState_(sharedState)
    , timingEngine_(timingEngine)
    , outputHub_(outputHub) {
    unsigned int aux = 0;
    const uint64_t seed = __rdtscp(&aux) ^ reinterpret_cast<uintptr_t>(this);
    coordPrngState_ = (seed != 0ULL) ? seed : 0x9E3779B97F4A7C15ULL;
    minPulseFloorTsc_ = timingEngine_.NanosecondsToTsc(mask::core::kMinimumPulseFloorNs);
    monitors_[0] = MonitorBounds{0, 0, 1920, 1080};
    monitorCount_ = 1U;
    ResetLegacyArena();
}

ParallelRuleScheduler::~ParallelRuleScheduler() noexcept {
    Shutdown();
}

void ParallelRuleScheduler::Start() noexcept {
    bool expected = false;
    if (!started_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }

    unsigned int aux = 0;
    const uint64_t baseSeed = __rdtscp(&aux) ^ reinterpret_cast<uintptr_t>(this);

    for (size_t i = 0U; i < kMaxParallelWorkers; ++i) {
        auto& w = workers_[i];
        w.wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        w.waitTimer = CreateWaitableTimerExW(
            nullptr,
            nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
            TIMER_ALL_ACCESS
        );
        if (w.waitTimer == nullptr) {
            w.waitTimer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        }

        w.commandGen.store(0U, std::memory_order_relaxed);
        w.cancelGen.store(0U, std::memory_order_relaxed);
        w.busy.store(false, std::memory_order_relaxed);
        w.stopRequested.store(false, std::memory_order_relaxed);
        w.assignedRuleIndex.store(kInvalidIndex, std::memory_order_relaxed);
        w.assignedSourceRuleIndex.store(kInvalidIndex, std::memory_order_relaxed);
        w.assignedTriggerVk.store(0U, std::memory_order_relaxed);
        w.assignedChordIndex.store(0xFFU, std::memory_order_relaxed);
        w.assignedTriggeredByHold.store(false, std::memory_order_relaxed);
        w.assignedTriggeredByAlwaysActive.store(false, std::memory_order_relaxed);

        const uint64_t s = baseSeed ^ ((static_cast<uint64_t>(i) + 1ULL) * 0x9E3779B97F4A7C15ULL);
        w.prngState = (s != 0ULL) ? s : (static_cast<uint64_t>(i) + 1ULL);
        w.momentaryLayerMask = 0U;
        w.exclusiveMouseLockHeld = false;

        w.thread = std::thread(&ParallelRuleScheduler::WorkerThreadLoop, this, i);
    }
}

void ParallelRuleScheduler::Shutdown() noexcept {
    AbortAllWorkers();

    if (!started_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    for (auto& w : workers_) {
        w.stopRequested.store(true, std::memory_order_release);
        w.cancelGen.fetch_add(1U, std::memory_order_acq_rel);
        if (w.wakeEvent != nullptr) {
            (void)SetEvent(w.wakeEvent);
        }
    }

    for (auto& w : workers_) {
        if (w.thread.joinable()) {
            w.thread.join();
        }
        w.jobSnapshot.reset();
        if (w.waitTimer != nullptr) {
            CloseHandle(w.waitTimer);
            w.waitTimer = nullptr;
        }
        if (w.wakeEvent != nullptr) {
            CloseHandle(w.wakeEvent);
            w.wakeEvent = nullptr;
        }
        w.busy.store(false, std::memory_order_release);
    }
}

void ParallelRuleScheduler::AbortAllWorkers() noexcept {
    for (size_t i = 0U; i < kMaxParallelWorkers; ++i) {
        CancelWorkerSlot(i);
    }

    // Wait briefly for active workers to abort (<1us typical) and run ReleaseAllOwnedByWorker
    const uint64_t waitLimitTsc = mask::timing::TimingEngine::ReadTsc() +
        timingEngine_.NanosecondsToTsc(50'000'000ULL);
    while (GetActiveWorkerMask() != 0U && mask::timing::TimingEngine::ReadTsc() < waitLimitTsc) {
        _mm_pause();
    }

    // Abort coordinator cross-key primitives and legacy arena
    for (size_t i = 0U; i < kMaxTrackedSocdPairs; ++i) {
        ReleaseCompiledSocdPair(i);
    }
    tapDanceStates_.fill(TapDanceKeyState{});
    chordStates_.fill(ChordRuntimeState{});
    bufferedChordKeys_.fill(BufferedChordKey{});
    for (size_t w = 0U; w < 4U; ++w) {
        uint64_t bits = chordFallbackPressedVkBits_[w];
        while (bits != 0ULL) {
            const uint32_t bitIdx = static_cast<uint32_t>(NextSetBitIndex64(bits));
            bits &= (bits - 1ULL);
            const uint16_t vk = static_cast<uint16_t>((w << 6U) | bitIdx);
            if (vk != 0U) {
                (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, 1U, vk);
            }
        }
        chordFallbackPressedVkBits_[w] = 0ULL;
    }

    for (auto& gtr : gamepadTimedReleases_) {
        gtr = GamepadTimedRelease{};
    }
    for (auto& pq : rulePendingQueue_) {
        pq.store(false, std::memory_order_release);
    }
    holdArmedBits_.fill(0ULL);
    compositePrevActiveBits_.fill(0ULL);

    while (layerLock_.test_and_set(std::memory_order_acquire)) {
        _mm_pause();
    }
    momentaryHoldCounts_.fill(0U);
    momentaryLayerMask_     = 0U;
    oneShotLayerMask_       = 0U;
    oneShotArmedOnThisDown_ = false;
    oneShotTriggerVk_       = 0U;
    RecomputeLayerStackMaskLocked();
    layerLock_.clear(std::memory_order_release);

    // Release legacy arena slots and coordinator-owned sticky outputs
    uint64_t amask = arena_.activeMask;
    while (amask != 0ULL) {
        const size_t slot = static_cast<size_t>(NextSetBitIndex64(amask));
        amask &= (amask - 1ULL);
        StopAndReleaseLegacySlot(slot);
    }
    arena_.toggleMask = 0ULL;
    uint64_t cmask = arena_.configuredMask;
    while (cmask != 0ULL) {
        const size_t slot = static_cast<size_t>(NextSetBitIndex64(cmask));
        cmask &= (cmask - 1ULL);
        ReleaseLegacySocdSlot(slot);
    }

    ReleaseAllAuxTimedReleases();
    outputHub_.ReleaseAllOwnedByWorker(kCoordinatorWorkerId);
}

// =====================================================================================
//  Snapshot, Monitors, Sensors & Bridge
// =====================================================================================

void ParallelRuleScheduler::SetSnapshotHolder(CompiledSnapshotHolder* holder) noexcept {
    snapshotHolder_ = holder;
    SyncSnapshotAtTickBoundary();
}

void ParallelRuleScheduler::SetCompiledSnapshot(std::shared_ptr<const CompiledRuleSnapshot> snapshot) noexcept {
    ownedSnapshot_ = std::move(snapshot);
    activeSnap_    = ownedSnapshot_.get();
    const uint64_t newGen = (activeSnap_ != nullptr) ? activeSnap_->generation : 0ULL;
    if (newGen != cachedSnapshotGen_.load(std::memory_order_acquire)) {
        cachedSnapshotGen_.store(newGen, std::memory_order_release);
        ResetCompiledRuntimeState(true);
    }
}

void ParallelRuleScheduler::SyncSnapshotAtTickBoundary() noexcept {
    if (snapshotHolder_ == nullptr) {
        return;
    }
    const uint64_t pubGen = snapshotHolder_->PublishedGeneration();
    if (pubGen != cachedSnapshotGen_.load(std::memory_order_acquire)) {
        ownedSnapshot_ = snapshotHolder_->AcquireSnapshot();
        activeSnap_    = ownedSnapshot_.get();
        cachedSnapshotGen_.store(pubGen, std::memory_order_release);
        ResetCompiledRuntimeState(true);
        if (activeSnap_ != nullptr && !TriggersSuppressed()) {
            const size_t limit = (std::min)(activeSnap_->rules.size(), kMaxCompiledTrackedRules);
            for (size_t i = 0U; i < limit; ++i) {
                const auto& r = activeSnap_->rules[i];
                if (r.enabled &&
                    r.triggerMode == mask::rules::TriggerMode::Hold &&
                    RuleHasDynamicConditions(*activeSnap_, r) &&
                    r.triggerVk != 0U &&
                    IsPhysicallyHeld(r.triggerVk)) {
                    holdArmedBits_[i >> 6U] |= (1ULL << (i & 63U));
                }
            }
        }
    }
}

void ParallelRuleScheduler::SetComplexSeqTriggerCallback(ComplexSeqTriggerCallback cb) noexcept {
    complexSeqTriggerCallback_.store(cb, std::memory_order_release);
}

void ParallelRuleScheduler::SetBridgeCallback(RuntimeBridgeCallback cb) noexcept {
    bridgeCallback_.store(cb, std::memory_order_release);
}

bool ParallelRuleScheduler::PopBridgeCommand(RuntimeBridgeCommand& outCmd) noexcept {
    return bridgeQueue_.try_pop(outCmd);
}

void ParallelRuleScheduler::SetMonitorRects(const MonitorBounds* monitors, size_t count) noexcept {
    if (monitors == nullptr || count == 0U) {
        return;
    }
    const size_t n = (std::min<size_t>)(count, monitors_.size());
    AcquireSRWLockExclusive(&monitorLock_);
    for (size_t i = 0U; i < n; ++i) {
        monitors_[i] = monitors[i];
    }
    monitorCount_ = n;
    ReleaseSRWLockExclusive(&monitorLock_);
}

void ParallelRuleScheduler::SetScreenRoiMatched(uint32_t roiIndex, bool matched) noexcept {
    if (roiIndex < kMaxScreenRoiSensors) {
        const size_t w = roiIndex >> 6U;
        const uint64_t bit = 1ULL << (roiIndex & 63U);
        if (matched) {
            localScreenRoiBits_[w].fetch_or(bit, std::memory_order_acq_rel);
        } else {
            localScreenRoiBits_[w].fetch_and(~bit, std::memory_order_acq_rel);
        }
    }
    if (snapshotHolder_ != nullptr && activeSnap_ != nullptr) {
        snapshotHolder_->SetScreenRoiMatched(activeSnap_->generation, roiIndex, matched);
    }
}

// =====================================================================================
//  Live State Queries
// =====================================================================================

uint64_t ParallelRuleScheduler::GetActiveRuleMask() const noexcept {
    uint64_t mask = 0ULL;
    for (size_t i = 0U; i < kMaxParallelWorkers; ++i) {
        if (workers_[i].busy.load(std::memory_order_acquire)) {
            const uint32_t srcIdx = workers_[i].assignedSourceRuleIndex.load(std::memory_order_acquire);
            if (srcIdx < 64U) {
                mask |= (1ULL << srcIdx);
            }
        }
    }
    return mask;
}

uint32_t ParallelRuleScheduler::GetActiveWorkerMask() const noexcept {
    uint32_t mask = 0U;
    for (size_t i = 0U; i < kMaxParallelWorkers; ++i) {
        if (workers_[i].busy.load(std::memory_order_acquire)) {
            mask |= (1U << static_cast<uint32_t>(i));
        }
    }
    return mask;
}

uint32_t ParallelRuleScheduler::GetActiveWorkerCount() const noexcept {
    return PopCount32(GetActiveWorkerMask());
}

uint8_t ParallelRuleScheduler::GetHighestActiveLayer() const noexcept {
    const uint32_t mask = layerStackMask_.load(std::memory_order_acquire);
    unsigned long highest = 0;
    if (mask != 0U && _BitScanReverse(&highest, mask)) {
        return static_cast<uint8_t>(highest);
    }
    return 0U;
}

int64_t ParallelRuleScheduler::GetVarValue(uint16_t slot) const noexcept {
    return (slot < kMaxVarSlots) ? vars_[slot].load(std::memory_order_acquire) : 0LL;
}

bool ParallelRuleScheduler::IsCooldownReady(uint16_t slot, uint64_t currentTsc) const noexcept {
    return (slot >= kMaxCooldownSlots) || (currentTsc >= cooldownExpireTsc_[slot].load(std::memory_order_acquire));
}

// =====================================================================================
//  Worker Pool & Phase-Locked Execution
// =====================================================================================

void ParallelRuleScheduler::WorkerThreadLoop(size_t slotIdx) noexcept {
    auto& slot = workers_[slotIdx];
    uint32_t seenCmdGen = 0U;
    HANDLE mmcss = nullptr;
    bool boosted = false;

    while (!slot.stopRequested.load(std::memory_order_acquire)) {
        const uint32_t curCmdGen = slot.commandGen.load(std::memory_order_acquire);
        if (curCmdGen == seenCmdGen) {
            if (boosted) {
                if (slot.wakeEvent != nullptr) {
                    (void)WaitForSingleObject(slot.wakeEvent, 50U);
                } else {
                    Sleep(1U);
                }
                if (slot.stopRequested.load(std::memory_order_acquire)) {
                    break;
                }
                if (slot.commandGen.load(std::memory_order_acquire) == seenCmdGen) {
                    mask::timing::TimingEngine::RevertThreadProAudio(mmcss);
                    mmcss = nullptr;
                    (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
                    boosted = false;
                }
                continue;
            }
            if (slot.wakeEvent != nullptr) {
                (void)WaitForSingleObject(slot.wakeEvent, INFINITE);
            } else {
                Sleep(1U);
            }
            continue;
        }

        seenCmdGen = curCmdGen;
        if (!boosted) {
            mmcss = mask::timing::TimingEngine::BoostThreadToProAudio();
            boosted = true;
        }

        std::shared_ptr<const CompiledRuleSnapshot> snap = slot.jobSnapshot;
        const uint32_t ruleIdx     = slot.jobRuleIndex;
        const uint16_t trigVk      = slot.jobTriggerVk;
        bool byHold                = slot.jobTriggeredByHold;
        bool byAlways              = slot.jobTriggeredByAlwaysActive;
        bool skipFirst             = slot.jobSkipFirstAction;
        uint64_t launchTsc         = slot.jobLaunchTsc;
        const uint32_t myCancelGen = slot.jobExpectedCancelGen;

        if (snap != nullptr && !slot.stopRequested.load(std::memory_order_acquire)) {
            for (;;) {
                ExecuteRuleOnWorker(
                    slotIdx,
                    *snap,
                    ruleIdx,
                    trigVk,
                    byHold,
                    byAlways,
                    skipFirst,
                    launchTsc,
                    myCancelGen
                );

                outputHub_.ReleaseAllOwnedByWorker(static_cast<uint8_t>(slotIdx));
                slot.exclusiveMouseLockHeld = false;
                ReleaseMomentaryLayers(slot.momentaryLayerMask);

                const bool cancelled = slot.stopRequested.load(std::memory_order_acquire) ||
                                       (slot.cancelGen.load(std::memory_order_acquire) != myCancelGen);
                if (!cancelled &&
                    ruleIdx < kMaxCompiledTrackedRules &&
                    rulePendingQueue_[ruleIdx].exchange(false, std::memory_order_acq_rel)) {
                    if (!sharedState_.automationPaused.load(std::memory_order_acquire) &&
                        !TriggersSuppressed() &&
                        snap->generation == cachedSnapshotGen_.load(std::memory_order_acquire)) {
                        byHold    = false;
                        byAlways  = false;
                        skipFirst = false;
                        launchTsc = mask::timing::TimingEngine::ReadTsc();
                        continue;
                    }
                }
                break;
            }
        } else {
            outputHub_.ReleaseAllOwnedByWorker(static_cast<uint8_t>(slotIdx));
            slot.exclusiveMouseLockHeld = false;
            ReleaseMomentaryLayers(slot.momentaryLayerMask);
        }

        slot.assignedRuleIndex.store(kInvalidIndex, std::memory_order_release);
        slot.assignedSourceRuleIndex.store(kInvalidIndex, std::memory_order_release);
        slot.assignedTriggerVk.store(0U, std::memory_order_release);
        slot.assignedChordIndex.store(0xFFU, std::memory_order_release);
        slot.assignedTriggeredByHold.store(false, std::memory_order_release);
        slot.assignedTriggeredByAlwaysActive.store(false, std::memory_order_release);
        slot.jobSnapshot.reset();
        slot.busy.store(false, std::memory_order_release);
    }

    if (boosted) {
        mask::timing::TimingEngine::RevertThreadProAudio(mmcss);
        (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    }
}

bool ParallelRuleScheduler::WaitPhaseLocked(
    WorkerSlot& slot,
    uint64_t targetTsc,
    uint32_t expectedCancelGen
) const noexcept {
    for (;;) {
        if (slot.stopRequested.load(std::memory_order_acquire) ||
            slot.cancelGen.load(std::memory_order_acquire) != expectedCancelGen) {
            return false;
        }
        if (mask::timing::TimingEngine::ReadTsc() >= targetTsc) {
            return true;
        }
        if (timingEngine_.WaitUntilTscOrCancel(
                targetTsc,
                slot.waitTimer,
                slot.wakeEvent,
                &slot.cancelGen,
                expectedCancelGen)) {
            return true;
        }
    }
}

void ParallelRuleScheduler::ExecuteRuleOnWorker(
    size_t slotIdx,
    const CompiledRuleSnapshot& snap,
    uint32_t ruleIndex,
    uint16_t triggerVk,
    bool triggeredByHold,
    bool triggeredByAlwaysActive,
    bool skipFirstAction,
    uint64_t launchTsc,
    uint32_t myCancelGen
) noexcept {
    if (ruleIndex >= snap.rules.size()) {
        return;
    }
    auto& slot = workers_[slotIdx];
    const auto& rule = snap.rules[ruleIndex];
    const uint8_t workerId   = static_cast<uint8_t>(slotIdx);
    const uint8_t tier       = static_cast<uint8_t>(rule.priority);
    const int32_t ruleIdxInt = static_cast<int32_t>(ruleIndex);
    const uint32_t ruleEnd   = rule.firstActionIdx + rule.actionCount;

    const uint64_t runawayClampTsc = timingEngine_.NanosecondsToTsc(50'000'000ULL);
    uint64_t nextTargetTsc = launchTsc;
    auto advancePhaseLocked = [&](uint64_t stepTsc) noexcept -> bool {
        if (slot.stopRequested.load(std::memory_order_acquire) ||
            slot.cancelGen.load(std::memory_order_acquire) != myCancelGen) {
            return false;
        }
        if (stepTsc == 0ULL) {
            return true;
        }
        const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
        if (nowTsc > nextTargetTsc && (nowTsc - nextTargetTsc) > runawayClampTsc) {
            nextTargetTsc = nowTsc;
        }
        nextTargetTsc += stepTsc;
        return WaitPhaseLocked(slot, nextTargetTsc, myCancelGen);
    };

    if (rule.exclusiveMouseLock) {
        outputHub_.SetExclusiveMouseLock(workerId, tier, true);
        slot.exclusiveMouseLockHeld = true;
    }

    uint32_t pc = rule.firstActionIdx + (skipFirstAction ? 1U : 0U);
    std::array<CompiledLoopFrame, kMaxLoopDepth> loopStack{};
    uint8_t loopDepth = 0U;
    bool heldAnyKey     = false;
    bool heldAnyGamepad = false;

    auto isCancelled = [&]() noexcept -> bool {
        return slot.stopRequested.load(std::memory_order_acquire) ||
               slot.cancelGen.load(std::memory_order_acquire) != myCancelGen;
    };

    auto instantTap = [](const CompiledAction& a) noexcept {
        return a.vkCode && a.vkCode < 256U && !a.downNs && !a.upNs &&
               !mask::input::InputDispatcher::IsWheelVirtualKey(a.vkCode);
    };
    auto repeatInstant = [&](uint16_t vk, uint32_t count, bool checkHold) noexcept {
        const bool forever = !count;
        // Bound queued work and wait outside the compositor lock. Recheck
        // the shared depth only after using up this worker's local allowance.
        const uint64_t limit = (forever || checkHold || rule.releaseToAbort) ? 8 : 128;
        uint64_t allowance = 0;
        do {
            if (!allowance) {
                unsigned spins = 0;
                for (;;) {
                    const auto pending = outputHub_.PendingEdges(vk);
                    if (pending + 2 <= limit) {
                        allowance = (limit - pending) / 2;
                        break;
                    }
                    if (isCancelled() || !outputHub_.IsRunning()) return false;
                    if (checkHold && !IsPhysicallyHeld(triggerVk)) return true;
                    if (++spins == 256) { SwitchToThread(); spins = 0; }
                    else _mm_pause();
                }
            }
            --allowance;
            if (isCancelled()) return false;
            if (checkHold && !IsPhysicallyHeld(triggerVk)) return true;
            if (!outputHub_.TapInstant(workerId, tier, vk, ruleIdxInt)) return false;
        } while (forever || --count);
        return true;
    };

    while (pc < ruleEnd && !isCancelled()) {
        const auto& act = snap.actions[pc];

        switch (act.kind) {
            case mask::rules::ActionNodeKind::KeyAction: {
                const auto mode = static_cast<mask::rules::KeyActionMode>(act.subMode);
                if (mode == mask::rules::KeyActionMode::Tap) {
                    if (instantTap(act)) {
                        if (!outputHub_.TapInstant(workerId, tier, act.vkCode, ruleIdxInt)) return;
                        ++pc;
                        break;
                    }
                    if (act.vkCode != 0U) {
                        (void)outputHub_.SetKeyDown(workerId, tier, act.vkCode, ruleIdxInt);
                    }
                    const uint64_t downTsc = ApplyJitterAndSpeedTsc(
                        act.downNs,
                        rule.speedScale,
                        static_cast<mask::rules::JitterMode>(act.effectiveJitterMode),
                        act.effectiveJitterPct,
                        slot.prngState);
                    if (!advancePhaseLocked(downTsc)) {
                        return;
                    }
                    if (act.vkCode != 0U && !mask::input::InputDispatcher::IsWheelVirtualKey(act.vkCode)) {
                        (void)outputHub_.SetKeyUp(workerId, tier, act.vkCode, ruleIdxInt);
                    }
                    const uint64_t upTsc = ApplyJitterAndSpeedTsc(
                        act.upNs,
                        rule.speedScale,
                        static_cast<mask::rules::JitterMode>(act.effectiveJitterMode),
                        act.effectiveJitterPct,
                        slot.prngState);
                    if (!advancePhaseLocked(upTsc)) {
                        return;
                    }
                } else if (mode == mask::rules::KeyActionMode::HoldWhileHeld) {
                    if (act.vkCode != 0U) {
                        (void)outputHub_.SetKeyDown(workerId, tier, act.vkCode, ruleIdxInt);
                        if (!mask::input::InputDispatcher::IsWheelVirtualKey(act.vkCode)) {
                            heldAnyKey = true;
                        }
                    }
                } else if (mode == mask::rules::KeyActionMode::DownOnly) {
                    if (act.vkCode != 0U) {
                        (void)outputHub_.SetKeyDown(kCoordinatorWorkerId, tier, act.vkCode, ruleIdxInt);
                    }
                } else if (mode == mask::rules::KeyActionMode::UpOnly) {
                    if (act.vkCode != 0U) {
                        (void)outputHub_.SetKeyUp(workerId, tier, act.vkCode, ruleIdxInt);
                        (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, tier, act.vkCode, ruleIdxInt);
                    }
                }
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::RepeatOutput: {
                uint32_t remaining = act.repeatCount;
                const bool infinite = (act.repeatCount == 0U);
                if (instantTap(act) && !act.deltaX && !act.deltaY) {
                    const bool checkHold = infinite && triggeredByHold && !triggeredByAlwaysActive &&
                        rule.triggerMode == mask::rules::TriggerMode::Hold && triggerVk;
                    if (!repeatInstant(act.vkCode, remaining, checkHold) || (checkHold && !IsPhysicallyHeld(triggerVk))) return;
                    ++pc;
                    break;
                }
                // Convert exact pulse timings once per repeat train. Randomized
                // timing stays per edge to preserve the PRNG stream.
                const auto jitter = static_cast<mask::rules::JitterMode>(act.effectiveJitterMode);
                const bool exact = !act.effectiveJitterPct || jitter == mask::rules::JitterMode::Exact;
                auto ticks = [&](uint64_t ns) {
                    return ApplyJitterAndSpeedTsc(ns, rule.speedScale, jitter, act.effectiveJitterPct, slot.prngState);
                };
                const auto fixedDown = exact ? ticks(act.downNs) : 0ULL;
                const auto fixedUp = exact ? ticks(act.upNs) : 0ULL;
                for (;;) {
                    if (isCancelled()) {
                        return;
                    }
                    if (infinite && triggeredByHold && !triggeredByAlwaysActive &&
                        rule.triggerMode == mask::rules::TriggerMode::Hold &&
                        triggerVk != 0U && !IsPhysicallyHeld(triggerVk)) {
                        return;
                    }
                    if (act.vkCode != 0U) {
                        (void)outputHub_.SetKeyDown(workerId, tier, act.vkCode, ruleIdxInt);
                    }
                    if (act.deltaX != 0 || act.deltaY != 0) {
                        (void)outputHub_.SetMouseDelta(workerId, tier, act.deltaX, act.deltaY, 0, 0, ruleIdxInt);
                    }

                    const auto downTsc = exact ? fixedDown : ticks(act.downNs);
                    if (!advancePhaseLocked(downTsc)) {
                        return;
                    }

                    if (act.vkCode != 0U && !mask::input::InputDispatcher::IsWheelVirtualKey(act.vkCode)) {
                        (void)outputHub_.SetKeyUp(workerId, tier, act.vkCode, ruleIdxInt);
                    }

                    const auto upTsc = exact ? fixedUp : ticks(act.upNs);
                    if (!advancePhaseLocked(upTsc)) {
                        return;
                    }

                    if (!infinite) {
                        if (remaining <= 1U) {
                            break;
                        }
                        --remaining;
                    }
                }
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::PointerDelta: {
                const auto pmode = static_cast<mask::rules::PointerDeltaMode>(act.subMode);
                const uint64_t durTsc = ApplyJitterAndSpeedTsc(
                    act.durationNs,
                    rule.speedScale,
                    mask::rules::JitterMode::Exact,
                    0U,
                    slot.prngState);
                if (pmode == mask::rules::PointerDeltaMode::RelativeBezier) {
                    if (!ExecuteBezierOnWorker(slotIdx, snap, rule, act, nextTargetTsc, myCancelGen)) {
                        return;
                    }
                } else if (pmode == mask::rules::PointerDeltaMode::AbsoluteMove) {
                    (void)outputHub_.SetAbsoluteCursorMove(workerId, tier, act.deltaX, act.deltaY, ruleIdxInt);
                    if (!advancePhaseLocked(durTsc)) {
                        return;
                    }
                } else if (pmode == mask::rules::PointerDeltaMode::Scroll) {
                    (void)outputHub_.SetMouseDelta(workerId, tier, 0, 0, act.auxParamA, act.auxParamB, ruleIdxInt);
                    if (!advancePhaseLocked(durTsc)) {
                        return;
                    }
                }
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::Wait: {
                if (act.flagA) {
                    const uint64_t startWaitTsc = mask::timing::TimingEngine::ReadTsc();
                    const uint64_t timeoutTsc = (act.auxParamA > 0)
                        ? (startWaitTsc + timingEngine_.NanosecondsToTsc(static_cast<uint64_t>(act.auxParamA) * 1'000'000ULL))
                        : kNoDeadline;
                    const uint64_t pollStepTsc = timingEngine_.NanosecondsToTsc(1'000'000ULL);
                    for (;;) {
                        if (isCancelled()) {
                            return;
                        }
                        const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
                        const bool condMet = (act.conditionIndex != kInvalidIndex)
                            ? EvaluateCompiledCondition(snap, act.conditionIndex, nowTsc, slot.prngState)
                            : true;
                        if (condMet || (timeoutTsc < kNoDeadline && nowTsc >= timeoutTsc)) {
                            nextTargetTsc = nowTsc;
                            break;
                        }
                        if (!advancePhaseLocked(pollStepTsc)) {
                            return;
                        }
                    }
                } else {
                    const uint64_t waitTsc = ApplyJitterAndSpeedTsc(
                        act.durationNs,
                        rule.speedScale,
                        static_cast<mask::rules::JitterMode>(act.effectiveJitterMode),
                        act.effectiveJitterPct,
                        slot.prngState);
                    if (!advancePhaseLocked(waitTsc)) {
                        return;
                    }
                }
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::LoopStart: {
                const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
                bool enter = true;
                if (act.flagA && triggerVk != 0U && !IsPhysicallyHeld(triggerVk)) {
                    enter = false;
                }
                if (enter && act.flagB && act.conditionIndex != kInvalidIndex) {
                    enter = EvaluateCompiledCondition(snap, act.conditionIndex, nowTsc, slot.prngState);
                }
                if (!enter || loopDepth >= kMaxLoopDepth) {
                    const uint32_t endIdx = (act.jumpTargetA != kInvalidIndex) ? act.jumpTargetA : ruleEnd;
                    pc = (endIdx < ruleEnd) ? (endIdx + 1U) : ruleEnd;
                } else {
                    // Collapse a pure one-tap loop. Conditional and nested
                    // bodies retain the interpreter's control-flow checks.
                    if (!act.flagB && pc + 2U < ruleEnd && act.jumpTargetA == pc + 2U &&
                        snap.actions[pc + 2U].kind == mask::rules::ActionNodeKind::LoopEnd) {
                        const auto& tap = snap.actions[pc + 1U];
                        if (tap.kind == mask::rules::ActionNodeKind::KeyAction &&
                            tap.subMode == static_cast<uint8_t>(mask::rules::KeyActionMode::Tap) &&
                            instantTap(tap)) {
                            if (!repeatInstant(tap.vkCode, act.repeatCount, act.flagA && triggerVk)) return;
                            pc += 3U;
                            break;
                        }
                    }
                    auto& frame = loopStack[loopDepth++];
                    frame.loopStartActionIdx  = pc;
                    frame.remainingIterations = act.repeatCount;
                    frame.infinite            = (act.repeatCount == 0U);
                    frame.whileHeld           = act.flagA;
                    frame.hasWhileCondition   = act.flagB;
                    frame.whileConditionIdx   = act.conditionIndex;
                    ++pc;
                }
                break;
            }

            case mask::rules::ActionNodeKind::LoopEnd: {
                if (loopDepth == 0U) {
                    ++pc;
                    break;
                }
                auto& frame = loopStack[loopDepth - 1U];
                const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
                bool cont = !isCancelled();
                if (cont && frame.whileHeld && triggerVk != 0U && !IsPhysicallyHeld(triggerVk)) {
                    cont = false;
                }
                if (cont && frame.hasWhileCondition && frame.whileConditionIdx != kInvalidIndex) {
                    cont = EvaluateCompiledCondition(snap, frame.whileConditionIdx, nowTsc, slot.prngState);
                }
                if (cont && !frame.infinite) {
                    if (frame.remainingIterations > 1U) {
                        --frame.remainingIterations;
                    } else {
                        cont = false;
                    }
                }
                if (cont) {
                    pc = frame.loopStartActionIdx + 1U;
                } else {
                    --loopDepth;
                    ++pc;
                }
                break;
            }

            case mask::rules::ActionNodeKind::IfCheck: {
                const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
                const bool condTrue = (act.conditionIndex != kInvalidIndex)
                    ? EvaluateCompiledCondition(snap, act.conditionIndex, nowTsc, slot.prngState)
                    : false;
                if (condTrue) {
                    ++pc;
                } else {
                    const uint32_t target = (act.jumpTargetA != kInvalidIndex) ? act.jumpTargetA : ruleEnd;
                    pc = (target < ruleEnd) ? (target + 1U) : ruleEnd;
                }
                break;
            }

            case mask::rules::ActionNodeKind::ElseBranch: {
                const uint32_t target = (act.jumpTargetA != kInvalidIndex) ? act.jumpTargetA : ruleEnd;
                pc = (target < ruleEnd) ? (target + 1U) : ruleEnd;
                break;
            }

            case mask::rules::ActionNodeKind::EndIf:
                ++pc;
                break;

            case mask::rules::ActionNodeKind::LayerAction: {
                const auto lmode = static_cast<mask::rules::LayerActionMode>(act.subMode);
                const uint8_t target = act.targetLayer;
                if (target < mask::core::kMaxLayers) {
                    switch (lmode) {
                        case mask::rules::LayerActionMode::Momentary:
                            AcquireMomentaryLayer(slot.momentaryLayerMask, target);
                            break;
                        case mask::rules::LayerActionMode::Toggle:
                            ToggleLayerBit(target);
                            break;
                        case mask::rules::LayerActionMode::OneShot:
                            ArmOneShotLayer(target, triggerVk);
                            break;
                        case mask::rules::LayerActionMode::Set:
                            SetBaseLayer(target);
                            break;
                    }
                }
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::SetVar: {
                const auto op = static_cast<mask::rules::SetVarOp>(act.subMode);
                if (act.varSlot < kMaxVarSlots) {
                    auto& atom = vars_[act.varSlot];
                    int64_t newVal = 0LL;
                    switch (op) {
                        case mask::rules::SetVarOp::Set:
                            newVal = act.varValueInt;
                            atom.store(newVal, std::memory_order_release);
                            break;
                        case mask::rules::SetVarOp::Inc:
                            newVal = atom.fetch_add(act.varValueInt, std::memory_order_acq_rel) + act.varValueInt;
                            break;
                        case mask::rules::SetVarOp::Dec:
                            newVal = atom.fetch_sub(act.varValueInt, std::memory_order_acq_rel) - act.varValueInt;
                            break;
                        case mask::rules::SetVarOp::Toggle: {
                            int64_t expected = atom.load(std::memory_order_acquire);
                            do {
                                newVal = (expected == 0LL) ? 1LL : 0LL;
                            } while (!atom.compare_exchange_weak(
                                expected, newVal, std::memory_order_acq_rel, std::memory_order_acquire));
                            break;
                        }
                    }
                    if (act.isBuiltinUnlockedVar) {
                        sharedState_.remapUnlocked.store(newVal != 0LL, std::memory_order_release);
                    }
                } else if (act.isBuiltinUnlockedVar) {
                    if (op == mask::rules::SetVarOp::Set) {
                        sharedState_.remapUnlocked.store(act.varValueInt != 0LL, std::memory_order_release);
                    } else if (op == mask::rules::SetVarOp::Toggle) {
                        const bool cur = sharedState_.remapUnlocked.load(std::memory_order_acquire);
                        sharedState_.remapUnlocked.store(!cur, std::memory_order_release);
                    }
                }
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::StartCooldown: {
                if (act.cooldownSlot < kMaxCooldownSlots) {
                    const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
                    const uint64_t durTsc = timingEngine_.NanosecondsToTsc(act.durationNs);
                    cooldownExpireTsc_[act.cooldownSlot].store(nowTsc + durTsc, std::memory_order_release);
                }
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::GamepadOutput: {
                const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
                ApplyGamepadAction(workerId, tier, act, nowTsc, heldAnyGamepad);
                if (!act.flagA && act.durationNs > 0ULL) {
                    const uint64_t durTsc = timingEngine_.NanosecondsToTsc(act.durationNs);
                    if (!advancePhaseLocked(durTsc)) {
                        return;
                    }
                    (void)outputHub_.SetGamepadContribution(
                        workerId, tier, 0U, 0U, 0U, 0, 0, 0, 0, false, ruleIdxInt);
                }
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::RadialMenu: {
                sharedState_.radialMenuVisible.store(true, std::memory_order_release);
                EmitBridgeCommand(snap, RuntimeBridgeKind::RadialMenu, rule, act, pc);
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::WarpToMonitor: {
                MonitorBounds bounds{};
                bool validMon = false;
                AcquireSRWLockShared(&monitorLock_);
                if (act.auxParamA >= 0 && static_cast<size_t>(act.auxParamA) < monitorCount_) {
                    bounds = monitors_[static_cast<size_t>(act.auxParamA)];
                    validMon = true;
                }
                ReleaseSRWLockShared(&monitorLock_);
                if (validMon) {
                    const int32_t cx = bounds.left + (bounds.right - bounds.left) / 2;
                    const int32_t cy = bounds.top + (bounds.bottom - bounds.top) / 2;
                    (void)outputHub_.SetAbsoluteCursorMove(workerId, tier, cx, cy, ruleIdxInt);
                }
                EmitBridgeCommand(snap, RuntimeBridgeKind::WarpToMonitor, rule, act, pc);
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::SwitchProfile:
                EmitBridgeCommand(snap, RuntimeBridgeKind::SwitchProfile, rule, act, pc);
                ++pc;
                break;

            case mask::rules::ActionNodeKind::LaunchProgram:
                EmitBridgeCommand(snap, RuntimeBridgeKind::LaunchProgram, rule, act, pc);
                ++pc;
                break;

            case mask::rules::ActionNodeKind::RunCommand:
                EmitBridgeCommand(snap, RuntimeBridgeKind::RunCommand, rule, act, pc);
                ++pc;
                break;
        }
    }

    // Hold-until-release: park at 0% CPU until cancelled on key release / condition fall / abort
    if (!isCancelled() &&
        triggeredByHold &&
        (heldAnyKey || heldAnyGamepad || slot.momentaryLayerMask != 0U || slot.exclusiveMouseLockHeld)) {
        while (!isCancelled()) {
            if (slot.wakeEvent != nullptr) {
                (void)WaitForSingleObject(slot.wakeEvent, INFINITE);
            } else {
                Sleep(1U);
            }
        }
    }
}

bool ParallelRuleScheduler::ExecuteBezierOnWorker(
    size_t slotIdx,
    const CompiledRuleSnapshot& snap,
    const CompiledRule& rule,
    const CompiledAction& act,
    uint64_t& nextTargetTsc,
    uint32_t myCancelGen
) noexcept {
    auto& slot = workers_[slotIdx];
    const uint8_t workerId   = static_cast<uint8_t>(slotIdx);
    const uint8_t tier       = static_cast<uint8_t>(rule.priority);
    const int32_t ruleIdxInt = static_cast<int32_t>(rule.ruleIndex);

    const mask::rules::Point2f* pts = (act.curvePointCount > 0U &&
        act.curvePointStart + act.curvePointCount <= snap.curvePoints.size())
        ? (snap.curvePoints.data() + act.curvePointStart)
        : nullptr;

    const Point2d p0 = EvalDeCasteljau(pts, act.curvePointCount, 0.0);
    double prevCurveX = p0.x;
    double prevCurveY = p0.y;
    double fracAccumX = 0.0;
    double fracAccumY = 0.0;

    auto sampleVar = [&](float maxPx) noexcept -> double {
        if (maxPx <= 0.0f) return 0.0;
        const double u = static_cast<double>(NextRandomU64(slot.prngState) >> 11ULL) * (1.0 / 9007199254740992.0);
        return (u * 2.0 - 1.0) * static_cast<double>(maxPx);
    };
    const double varOffsetX = sampleVar(act.variancePx[0]);
    const double varOffsetY = sampleVar(act.variancePx[1]);

    const uint64_t durTsc = ApplyJitterAndSpeedTsc(
        act.durationNs,
        rule.speedScale,
        mask::rules::JitterMode::Exact,
        0U,
        slot.prngState);

    if (durTsc == 0ULL) {
        const Point2d pEnd = EvalDeCasteljau(pts, act.curvePointCount, 1.0);
        const double curX = pEnd.x + varOffsetX;
        const double curY = pEnd.y + varOffsetY;
        const int32_t emitDx = static_cast<int32_t>(std::llround(curX - prevCurveX));
        const int32_t emitDy = static_cast<int32_t>(std::llround(curY - prevCurveY));
        if (emitDx != 0 || emitDy != 0) {
            (void)outputHub_.SetMouseDelta(workerId, tier, emitDx, emitDy, 0, 0, ruleIdxInt);
        }
        return true;
    }

    const uint64_t runawayClampTsc = timingEngine_.NanosecondsToTsc(50'000'000ULL);
    const uint64_t nowAnchor = mask::timing::TimingEngine::ReadTsc();
    if (nowAnchor > nextTargetTsc && (nowAnchor - nextTargetTsc) > runawayClampTsc) {
        nextTargetTsc = nowAnchor;
    }

    const uint64_t startTsc = nextTargetTsc;
    const uint64_t endTsc   = startTsc + durTsc;
    const uint64_t minStep  = timingEngine_.NanosecondsToTsc(500'000ULL);
    const uint64_t maxStep  = timingEngine_.NanosecondsToTsc(2'000'000ULL);
    const uint64_t stepTsc  = std::clamp<uint64_t>(durTsc / 16ULL, minStep, maxStep);

    while (nextTargetTsc < endTsc) {
        if (slot.stopRequested.load(std::memory_order_acquire) ||
            slot.cancelGen.load(std::memory_order_acquire) != myCancelGen) {
            return false;
        }
        const uint64_t nextSlice = nextTargetTsc + stepTsc;
        nextTargetTsc = (nextSlice < endTsc) ? nextSlice : endTsc;
        if (!WaitPhaseLocked(slot, nextTargetTsc, myCancelGen)) {
            return false;
        }

        const bool done = (nextTargetTsc >= endTsc);
        double u = done ? 1.0 : (static_cast<double>(nextTargetTsc - startTsc) / static_cast<double>(durTsc));
        if (u > 1.0) u = 1.0;

        double t = u;
        if (!done && act.smoothing > 0.0f) {
            const double smooth = u * u * (3.0 - 2.0 * u);
            t = u + (smooth - u) * static_cast<double>(act.smoothing);
        }

        const Point2d curvePt = EvalDeCasteljau(pts, act.curvePointCount, t);
        const double curX = curvePt.x + t * varOffsetX;
        const double curY = curvePt.y + t * varOffsetY;

        const double rawDx = (curX - prevCurveX) + fracAccumX;
        const double rawDy = (curY - prevCurveY) + fracAccumY;

        const int32_t emitDx = done ? static_cast<int32_t>(std::llround(rawDx)) : static_cast<int32_t>(std::trunc(rawDx));
        const int32_t emitDy = done ? static_cast<int32_t>(std::llround(rawDy)) : static_cast<int32_t>(std::trunc(rawDy));

        fracAccumX = rawDx - static_cast<double>(emitDx);
        fracAccumY = rawDy - static_cast<double>(emitDy);
        prevCurveX = curX;
        prevCurveY = curY;

        if (emitDx != 0 || emitDy != 0) {
            (void)outputHub_.SetMouseDelta(workerId, tier, emitDx, emitDy, 0, 0, ruleIdxInt);
        }
    }

    return true;
}

void ParallelRuleScheduler::CancelWorkerSlot(size_t slotIdx) noexcept {
    if (slotIdx >= kMaxParallelWorkers) {
        return;
    }
    auto& w = workers_[slotIdx];
    w.cancelGen.fetch_add(1U, std::memory_order_acq_rel);
    if (w.wakeEvent != nullptr) {
        (void)SetEvent(w.wakeEvent);
    }
}

void ParallelRuleScheduler::CancelWorkersForRule(uint32_t ruleIndex, bool onlyHoldOrReleaseToAbort) noexcept {
    for (size_t i = 0U; i < kMaxParallelWorkers; ++i) {
        auto& w = workers_[i];
        if (!w.busy.load(std::memory_order_acquire)) {
            continue;
        }
        if (w.assignedRuleIndex.load(std::memory_order_acquire) != ruleIndex) {
            continue;
        }
        if (onlyHoldOrReleaseToAbort) {
            const bool byHold = w.assignedTriggeredByHold.load(std::memory_order_acquire);
            const auto* r = (activeSnap_ != nullptr) ? activeSnap_->GetRule(ruleIndex) : nullptr;
            const bool relAbort = (r != nullptr && r->releaseToAbort);
            if (!byHold && !relAbort) {
                continue;
            }
        }
        CancelWorkerSlot(i);
    }
}

void ParallelRuleScheduler::CancelWorkersForTriggerVk(uint16_t vk) noexcept {
    if (vk == 0U || activeSnap_ == nullptr) {
        return;
    }
    for (size_t i = 0U; i < kMaxParallelWorkers; ++i) {
        auto& w = workers_[i];
        if (!w.busy.load(std::memory_order_acquire)) {
            continue;
        }
        if (w.assignedTriggerVk.load(std::memory_order_acquire) != vk) {
            continue;
        }
        if (w.assignedTriggeredByAlwaysActive.load(std::memory_order_acquire)) {
            continue;
        }
        const uint32_t rIdx = w.assignedRuleIndex.load(std::memory_order_acquire);
        const auto* r = activeSnap_->GetRule(rIdx);
        const bool byHold = w.assignedTriggeredByHold.load(std::memory_order_acquire);
        const bool abortOnRel = byHold || (r != nullptr && r->releaseToAbort);
        if (abortOnRel) {
            CancelWorkerSlot(i);
        }
    }
}

void ParallelRuleScheduler::CancelWorkersForChord(uint8_t chordIdx) noexcept {
    for (size_t i = 0U; i < kMaxParallelWorkers; ++i) {
        auto& w = workers_[i];
        if (w.busy.load(std::memory_order_acquire) &&
            w.assignedChordIndex.load(std::memory_order_acquire) == chordIdx &&
            w.assignedTriggeredByHold.load(std::memory_order_acquire)) {
            CancelWorkerSlot(i);
        }
    }
}

uint32_t ParallelRuleScheduler::CountActiveWorkersForRule(uint32_t ruleIndex) const noexcept {
    uint32_t cnt = 0U;
    for (size_t i = 0U; i < kMaxParallelWorkers; ++i) {
        const auto& w = workers_[i];
        if (w.busy.load(std::memory_order_acquire) &&
            w.assignedRuleIndex.load(std::memory_order_acquire) == ruleIndex) {
            ++cnt;
        }
    }
    return cnt;
}

// =====================================================================================
//  PRNG & Uniform / Irwin-Hall Gaussian Jitter
// =====================================================================================

uint64_t ParallelRuleScheduler::NextRandomU64(uint64_t& state) noexcept {
    uint64_t x = state;
    if (x == 0ULL) [[unlikely]] {
        x = 0x9E3779B97F4A7C15ULL;
    }
    x ^= x >> 12ULL;
    x ^= x << 25ULL;
    x ^= x >> 27ULL;
    state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

uint64_t ParallelRuleScheduler::ApplyUniformJitterTsc(uint64_t baseTsc, uint8_t pct, uint64_t& rngState) const noexcept {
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
    (void)_umul128(NextRandomU64(rngState), span, &offset);
    return minTsc + offset;
}

uint64_t ParallelRuleScheduler::ApplyJitterAndSpeedTsc(
    uint64_t rawNs,
    float speedScale,
    mask::rules::JitterMode jitterMode,
    uint8_t jitterPct,
    uint64_t& rngState
) const noexcept {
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
        return ApplyUniformJitterTsc(baseTsc, jitterPct, rngState);
    }

    const uint64_t r1 = NextRandomU64(rngState);
    const uint64_t r2 = NextRandomU64(rngState);
    int64_t sum = 0;
    for (int i = 0; i < 6; ++i) {
        sum += static_cast<int64_t>((r1 >> (i * 10)) & 0x3FFULL);
        sum += static_cast<int64_t>((r2 >> (i * 10)) & 0x3FFULL);
    }
    constexpr int64_t kMean       = 6138;
    constexpr int64_t kThreeSigma = 3069;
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
//  Shared Runtime State, Layers, Conditions & App Override Matching
// =====================================================================================

void ParallelRuleScheduler::ResetCompiledRuntimeState(bool preserveVarsAndToggles) noexcept {
    AbortAllWorkers();
    ruleCooldownExpireTsc_.fill(0ULL);
    ruleToggleBits_.fill(0ULL);
    holdArmedBits_.fill(0ULL);
    compositePrevActiveBits_.fill(0ULL);
    for (auto& w : localScreenRoiBits_) {
        w.store(0ULL, std::memory_order_release);
    }
    for (auto& a : audioPersistenceStartTsc_) {
        a.store(0ULL, std::memory_order_release);
    }

    if (!preserveVarsAndToggles) {
        for (auto& v : vars_) {
            v.store(0LL, std::memory_order_release);
        }
        for (auto& c : cooldownExpireTsc_) {
            c.store(0ULL, std::memory_order_release);
        }
        while (layerLock_.test_and_set(std::memory_order_acquire)) {
            _mm_pause();
        }
        setLayerMask_    = 1U;
        toggleLayerMask_ = 0U;
        RecomputeLayerStackMaskLocked();
        layerLock_.clear(std::memory_order_release);
    }
}

void ParallelRuleScheduler::RecomputeLayerStackMaskLocked() noexcept {
    const uint32_t mask = 1U | setLayerMask_ | toggleLayerMask_ | momentaryLayerMask_ | oneShotLayerMask_;
    layerStackMask_.store(mask, std::memory_order_release);
    sharedState_.activeLayerMask.store(mask, std::memory_order_release);
    unsigned long highest = 0;
    const uint8_t topLayer = (mask != 0U && _BitScanReverse(&highest, mask))
        ? static_cast<uint8_t>(highest)
        : uint8_t{0};
    sharedState_.activeRemapLayer.store(topLayer, std::memory_order_release);
}

void ParallelRuleScheduler::AcquireMomentaryLayer(uint32_t& workerMomentaryMask, uint8_t layer) noexcept {
    if (layer >= mask::core::kMaxLayers) {
        return;
    }
    const uint32_t bit = 1U << layer;
    if ((workerMomentaryMask & bit) != 0U) {
        return;
    }
    workerMomentaryMask |= bit;

    while (layerLock_.test_and_set(std::memory_order_acquire)) {
        _mm_pause();
    }
    if (momentaryHoldCounts_[layer] < 255U) {
        ++momentaryHoldCounts_[layer];
    }
    momentaryLayerMask_ |= bit;
    RecomputeLayerStackMaskLocked();
    layerLock_.clear(std::memory_order_release);
}

void ParallelRuleScheduler::ReleaseMomentaryLayers(uint32_t& workerMomentaryMask) noexcept {
    if (workerMomentaryMask == 0U) {
        return;
    }
    uint32_t mm = workerMomentaryMask;
    workerMomentaryMask = 0U;

    while (layerLock_.test_and_set(std::memory_order_acquire)) {
        _mm_pause();
    }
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
    RecomputeLayerStackMaskLocked();
    layerLock_.clear(std::memory_order_release);
}

void ParallelRuleScheduler::ToggleLayerBit(uint8_t layer) noexcept {
    if (layer >= mask::core::kMaxLayers) {
        return;
    }
    while (layerLock_.test_and_set(std::memory_order_acquire)) {
        _mm_pause();
    }
    toggleLayerMask_ ^= (1U << layer);
    RecomputeLayerStackMaskLocked();
    layerLock_.clear(std::memory_order_release);
}

void ParallelRuleScheduler::SetBaseLayer(uint8_t layer) noexcept {
    if (layer >= mask::core::kMaxLayers) {
        return;
    }
    while (layerLock_.test_and_set(std::memory_order_acquire)) {
        _mm_pause();
    }
    setLayerMask_ = (layer == 0U) ? 1U : ((1U << layer) | 1U);
    RecomputeLayerStackMaskLocked();
    layerLock_.clear(std::memory_order_release);
}

void ParallelRuleScheduler::ArmOneShotLayer(uint8_t layer, uint16_t triggerVk) noexcept {
    if (layer >= mask::core::kMaxLayers) {
        return;
    }
    while (layerLock_.test_and_set(std::memory_order_acquire)) {
        _mm_pause();
    }
    oneShotLayerMask_       |= (1U << layer);
    oneShotArmedOnThisDown_  = true;
    oneShotTriggerVk_        = triggerVk;
    RecomputeLayerStackMaskLocked();
    layerLock_.clear(std::memory_order_release);
}

void ParallelRuleScheduler::ConsumeOneShotLayerIfArmed(uint32_t preEventOneShot, uint16_t vk) noexcept {
    if (preEventOneShot == 0U) {
        return;
    }
    while (layerLock_.test_and_set(std::memory_order_acquire)) {
        _mm_pause();
    }
    if (!oneShotArmedOnThisDown_ && vk != oneShotTriggerVk_) {
        oneShotLayerMask_ &= ~preEventOneShot;
        oneShotTriggerVk_ = 0U;
        RecomputeLayerStackMaskLocked();
    }
    layerLock_.clear(std::memory_order_release);
}

bool ParallelRuleScheduler::TriggersSuppressed() const noexcept {
    return sharedState_.captureBindTarget.load(std::memory_order_relaxed) != 0U ||
           sharedState_.suppressTriggers.load(std::memory_order_relaxed);
}

bool ParallelRuleScheduler::IsPhysicallyHeld(uint16_t vk) const noexcept {
    return sharedState_.physicalKeyState[vk & 0xFFU].load(std::memory_order_acquire) != 0U;
}

bool ParallelRuleScheduler::IsLocalScreenRoiMatched(uint32_t roiIndex) const noexcept {
    if (roiIndex >= kMaxScreenRoiSensors) {
        return false;
    }
    const uint64_t word = localScreenRoiBits_[roiIndex >> 6U].load(std::memory_order_acquire);
    return ((word >> (roiIndex & 63U)) & 1ULL) != 0ULL;
}

bool ParallelRuleScheduler::MatchesAppOverride(
    const CompiledRuleSnapshot& snap,
    const CompiledRule& rule,
    std::string_view fgExeLower
) const noexcept {
    const std::string_view req = snap.GetString(rule.appOverrideExeRef);
    if (req.empty()) {
        return true;
    }
    if (fgExeLower.empty()) {
        return false;
    }
    return EqualsIgnoreCaseAscii(req, fgExeLower);
}

bool ParallelRuleScheduler::RuleHasDynamicConditions(
    const CompiledRuleSnapshot& snap,
    const CompiledRule& rule
) noexcept {
    for (uint32_t i = 0U; i < rule.conditionCount; ++i) {
        const uint32_t cIdx = rule.firstConditionIdx + i;
        if (cIdx >= snap.conditions.size()) {
            continue;
        }
        const auto kind = snap.conditions[cIdx].kind;
        if (kind == mask::rules::ConditionKind::ScreenRoi ||
            kind == mask::rules::ConditionKind::AudioPeak ||
            kind == mask::rules::ConditionKind::StateCheck) {
            return true;
        }
    }
    return false;
}

bool ParallelRuleScheduler::EvaluateCompiledCondition(
    const CompiledRuleSnapshot& snap,
    uint32_t condIdx,
    uint64_t currentTsc,
    uint64_t& rngState
) noexcept {
    if (condIdx >= snap.conditions.size()) {
        return false;
    }
    const auto& c = snap.conditions[condIdx];
    bool raw = false;

    switch (c.kind) {
        case mask::rules::ConditionKind::ScreenRoi: {
            if (snapshotHolder_ != nullptr &&
                snapshotHolder_->IsScreenRoiMatched(snap.generation, c.screenRoiIndex)) {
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
                audioPersistenceStartTsc_[c.audioSensorSlot].store(0ULL, std::memory_order_release);
                raw = false;
            } else {
                auto& startAtom = audioPersistenceStartTsc_[c.audioSensorSlot];
                uint64_t startTsc = startAtom.load(std::memory_order_acquire);
                if (startTsc == 0ULL) {
                    uint64_t zero = 0ULL;
                    if (startAtom.compare_exchange_strong(zero, currentTsc, std::memory_order_acq_rel)) {
                        startTsc = currentTsc;
                    } else {
                        startTsc = zero;
                    }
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
                          ((layerStackMask_.load(std::memory_order_acquire) & (1U << c.layerId)) != 0U);
                    break;
                case mask::rules::StateCheckKind::VarCompare: {
                    const int64_t curVal = c.isBuiltinUnlocked
                        ? (sharedState_.remapUnlocked.load(std::memory_order_acquire) ? 1LL : 0LL)
                        : ((c.varSlot < kMaxVarSlots) ? vars_[c.varSlot].load(std::memory_order_acquire) : 0LL);
                    raw = c.compareValIsExactInt
                        ? EvalCompareInt64(curVal, c.compareOp, c.compareValInt)
                        : EvalCompareDouble(static_cast<double>(curVal), c.compareOp, c.compareVal);
                    break;
                }
                case mask::rules::StateCheckKind::CooldownReady:
                    raw = (c.cooldownSlot >= kMaxCooldownSlots) ||
                          (currentTsc >= cooldownExpireTsc_[c.cooldownSlot].load(std::memory_order_acquire));
                    break;
                case mask::rules::StateCheckKind::RandomChance: {
                    uint64_t roll = 0ULL;
                    (void)_umul128(NextRandomU64(rngState), 100ULL, &roll);
                    raw = (static_cast<double>(roll) < c.compareVal);
                    break;
                }
            }
            break;
        }
    }

    return c.invert ? !raw : raw;
}

bool ParallelRuleScheduler::EvaluateRuleEntryConditions(
    const CompiledRuleSnapshot& snap,
    const CompiledRule& rule,
    uint64_t currentTsc,
    uint64_t& rngState,
    bool& outSkipFirstAction
) noexcept {
    outSkipFirstAction = false;
    if (rule.conditionCount == 0U) {
        return true;
    }

    const bool isAnd = (rule.conditionOp == mask::rules::ConditionGroupOp::And);
    bool anyPassed = false;
    bool allPassed = true;
    bool hasBlockFail = false;
    bool hasSkipNextFail = false;

    for (uint32_t i = 0U; i < rule.conditionCount; ++i) {
        const uint32_t cIdx = rule.firstConditionIdx + i;
        if (cIdx >= snap.conditions.size()) {
            continue;
        }
        const bool pass = EvaluateCompiledCondition(snap, cIdx, currentTsc, rngState);
        if (pass) {
            anyPassed = true;
        } else {
            allPassed = false;
            if (snap.conditions[cIdx].onFail == mask::rules::ConditionFailPolicy::SkipNextNode) {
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
//  Coordinator Tick, Queues & Dynamic Timers
// =====================================================================================

void ParallelRuleScheduler::CoordinatorTick(uint64_t currentTsc) noexcept {
    ProcessPendingQueues(currentTsc);
    EvaluateDynamicAndTimers(currentTsc);
}

void ParallelRuleScheduler::ProcessPendingQueues(uint64_t currentTsc) noexcept {
    SyncSnapshotAtTickBoundary();

    if (sharedState_.flushAllRequested.exchange(false, std::memory_order_acq_rel)) {
        AbortAllWorkers();
    }

    mask::core::MacroConfig cmd{};
    while (sharedState_.uiCommandQueue.try_pop(cmd)) {
        (void)ConfigureLegacySlot(cmd);
    }

    bool paused = sharedState_.automationPaused.load(std::memory_order_acquire);
    const bool capturingBind = (sharedState_.captureBindTarget.load(std::memory_order_relaxed) != 0U);
    const bool suppressed = TriggersSuppressed();

    if (suppressed && !wasSuppressed_) {
        ReleaseLegacyTriggerFollowingSlots();
        AbortAllWorkers();
    }
    wasSuppressed_ = suppressed;

    const uint16_t pauseVk   = sharedState_.globalPauseVk.load(std::memory_order_relaxed);
    const uint16_t stopAllVk = sharedState_.globalStopAllVk.load(std::memory_order_relaxed);

    mask::core::InputTriggerEvent ev{};
    while (sharedState_.inputEventQueue.try_pop(ev)) {
        ++totalHookEventsProcessed_;

        if (pauseVk != 0U && !capturingBind && ev.isDown && ev.vkCode == pauseVk) {
            const bool newPaused = !sharedState_.automationPaused.load(std::memory_order_acquire);
            sharedState_.automationPaused.store(newPaused, std::memory_order_release);
            if (newPaused) {
                AbortAllWorkers();
            } else {
                sharedState_.safeStopReason.store(0U, std::memory_order_release);
            }
            paused = newPaused;
            continue;
        }

        if (stopAllVk != 0U && !capturingBind && ev.isDown && ev.vkCode == stopAllVk) {
            AbortAllWorkers();
            continue;
        }

        if (paused || suppressed) {
            continue;
        }

        if (arena_.configuredMask != 0ULL) {
            HandleLegacyTriggerTransition(ev, currentTsc);
        }
        if (activeSnap_ != nullptr) {
            HandleCompiledInputEvent(ev, currentTsc);
        }
    }

    mask::core::AuxOutputCommand auxCmd{};
    size_t auxProcessed = 0U;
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

void ParallelRuleScheduler::EvaluateDynamicAndTimers(uint64_t currentTsc) noexcept {
    SyncSnapshotAtTickBoundary();

    if (auxTimedActiveMask_ != 0U) {
        ProcessAuxTimedReleases(currentTsc);
    }
    ProcessTimedGamepadReleases(currentTsc);

    if (sharedState_.automationPaused.load(std::memory_order_acquire)) [[unlikely]] {
        return;
    }

    if (arena_.configuredMask != 0ULL) {
        SyncLegacyHoldTriggerStates(currentTsc, !TriggersSuppressed());
    }

    if (arena_.activeMask != 0ULL) {
        uint64_t workMask = arena_.activeMask;
        while (workMask != 0ULL) {
            const uint64_t slotIdx = NextSetBitIndex64(workMask);
            workMask &= (workMask - 1ULL);
            const size_t s = static_cast<size_t>(slotIdx);
            if (arena_.nextDeadlineTsc[s] <= currentTsc) {
                AdvanceLegacySlotStateMachine(s, currentTsc);
            }
        }
    }

    if (activeSnap_ == nullptr) {
        return;
    }

    char fgExeBuf[64]{};
    sharedState_.ReadForegroundExeLower(fgExeBuf);
    const std::string_view fgExeLower(fgExeBuf);

    ExpirePendingChordKeys(currentTsc, fgExeLower);
    ExpireTapDanceStates(currentTsc, fgExeLower);
    SyncCompiledSocdStates();
    EvaluateCompositeAndAlwaysActive(currentTsc, fgExeLower);
}

// Only continuous screen taps without requested timing can bypass
// periodic polling. Re-evaluate all gates before every new pair.
static bool IsImmediateScreenTap(const CompiledRuleSnapshot& snap, const CompiledRule& r) noexcept {
    return r.isAtomicSingleTap && !r.atomicTapDownNs && !r.cooldownNs &&
           r.concurrency != mask::rules::ConcurrencyPolicy::Ignore &&
           r.conditionCount == 1 && r.firstConditionIdx < snap.conditions.size() &&
           snap.conditions[r.firstConditionIdx].kind == mask::rules::ConditionKind::ScreenRoi &&
           !mask::input::InputDispatcher::IsWheelVirtualKey(r.atomicTapVk);
}

uint64_t ParallelRuleScheduler::GetNextCoordinatorDeadlineTsc() const noexcept {
    uint64_t earliest = (std::numeric_limits<uint64_t>::max)();

    uint64_t amask = arena_.activeMask;
    while (amask != 0ULL) {
        const size_t idx = static_cast<size_t>(NextSetBitIndex64(amask));
        amask &= (amask - 1ULL);
        const uint64_t d = arena_.nextDeadlineTsc[idx];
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

    // Check if any AlwaysActive rules or armed Hold/Toggle+ROI rules need periodic dynamic evaluation
    bool needsDynamicPoll =
        ((holdArmedBits_[0] | holdArmedBits_[1] | holdArmedBits_[2] | holdArmedBits_[3]) != 0ULL) ||
        ((ruleToggleBits_[0] | ruleToggleBits_[1] | ruleToggleBits_[2] | ruleToggleBits_[3]) != 0ULL);
    const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
    if (activeSnap_ != nullptr) {
        const size_t limit = (std::min)(activeSnap_->rules.size(), kMaxCompiledTrackedRules);
        for (size_t i = 0U; i < limit; ++i) {
            const auto& r = activeSnap_->rules[i];
            if (!r.enabled) {
                continue;
            }
            const size_t w     = i >> 6U;
            const uint64_t bit = 1ULL << (i & 63U);
            const bool isAlwaysActive = (r.triggerMode == mask::rules::TriggerMode::AlwaysActive);
            const bool holdArmed      = (holdArmedBits_[w] & bit) != 0ULL;
            const bool toggleArmed    = (ruleToggleBits_[w] & bit) != 0ULL;
            if (isAlwaysActive) {
                needsDynamicPoll = true;
            }
            if (isAlwaysActive || holdArmed || toggleArmed) {
                if ((compositePrevActiveBits_[w] & bit) && IsImmediateScreenTap(*activeSnap_, r) &&
                    sharedState_.spinPolicy.load(std::memory_order_relaxed) == 1U &&
                    !sharedState_.automationPaused.load(std::memory_order_acquire) && !TriggersSuppressed() &&
                    !HasActiveAuxTimedReleaseForVk(r.atomicTapVk)) {
                    const auto retry = outputHub_.PendingEdges(r.atomicTapVk) < 8 ?
                        nowTsc : nowTsc + timingEngine_.MicrosecondsToTsc(5);
                    earliest = (std::min)(earliest, retry);
                }
                const uint64_t cdExp = ruleCooldownExpireTsc_[i];
                if (cdExp > nowTsc && cdExp < earliest && CountActiveWorkersForRule(r.ruleIndex) == 0U) {
                    earliest = (std::min)(earliest, cdExp);
                }
            }
        }
    }
    if (needsDynamicPoll) {
        const uint64_t dynDeadline = nowTsc + timingEngine_.NanosecondsToTsc(500'000ULL);
        if (dynDeadline < earliest) {
            earliest = dynDeadline;
        }
    }

    return earliest;
}

// =====================================================================================
//  Compiled Input Routing: OSL -> SOCD -> Chord -> Tap-Hold/Multi-Tap -> Parallel Rules
// =====================================================================================

void ParallelRuleScheduler::HandleCompiledInputEvent(const mask::core::InputTriggerEvent& ev, uint64_t currentTsc) noexcept {
    if (activeSnap_ == nullptr || ev.vkCode == 0U) {
        return;
    }
    const uint64_t eventTsc = (ev.timestampTsc != 0ULL && ev.timestampTsc <= currentTsc)
        ? ev.timestampTsc
        : currentTsc;

    char fgExeBuf[64]{};
    sharedState_.ReadForegroundExeLower(fgExeBuf);
    const std::string_view fgExeLower(fgExeBuf);

    const uint32_t preEventOneShot = oneShotLayerMask_;
    oneShotArmedOnThisDown_ = false;

    const bool consumedBySocd = HandleCompiledSocdTransition(ev.vkCode, ev.isDown, fgExeLower);

    if (!consumedBySocd) {
        if (!HandleCompiledChordTransition(ev.vkCode, ev.isDown, eventTsc, currentTsc, fgExeLower)) {
            ProcessKeyAfterChordCheck(ev.vkCode, ev.isDown, eventTsc, currentTsc, false, fgExeLower);
        }
    }

    if (ev.isDown && preEventOneShot != 0U) {
        ConsumeOneShotLayerIfArmed(preEventOneShot, ev.vkCode);
    }
}

bool ParallelRuleScheduler::HandleCompiledSocdTransition(
    uint16_t vk,
    bool isDown,
    std::string_view fgExeLower
) noexcept {
    if (activeSnap_ == nullptr || activeSnap_->socdPairs.empty()) {
        return false;
    }
    const uint32_t layerMask = layerStackMask_.load(std::memory_order_acquire);
    bool anyMatched = false;
    const size_t limit = (std::min)(activeSnap_->socdPairs.size(), kMaxTrackedSocdPairs);
    for (size_t i = 0U; i < limit; ++i) {
        const auto& sp = activeSnap_->socdPairs[i];
        if ((sp.layerGateMask & layerMask) == 0U) {
            continue;
        }
        if (vk != sp.primaryVk && vk != sp.opposingVk) {
            continue;
        }
        const auto* rule = activeSnap_->GetRule(sp.ruleIndex);
        if (rule != nullptr && !MatchesAppOverride(*activeSnap_, *rule, fgExeLower)) {
            continue;
        }
        anyMatched = true;
        auto& st = socdStates_[i];
        st.priorityTier = sp.priority;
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
            (void)outputHub_.SetSeamlessSwap(
                kCoordinatorWorkerId,
                sp.priority,
                st.assertedVk,
                desiredVk,
                static_cast<int32_t>(sp.ruleIndex));
            st.assertedVk = desiredVk;
            PushInspectorTelemetry(activeSnap_, vk, isDown, static_cast<int32_t>(sp.ruleIndex), 0ULL,
                                   mask::timing::TimingEngine::ReadTsc(),
                                   static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                   "SOCD Output");
        }
    }
    return anyMatched;
}

void ParallelRuleScheduler::SyncCompiledSocdStates() noexcept {
    if (activeSnap_ == nullptr) {
        return;
    }
    const uint32_t layerMask = layerStackMask_.load(std::memory_order_acquire);
    const size_t limit = (std::min)(activeSnap_->socdPairs.size(), kMaxTrackedSocdPairs);
    for (size_t i = 0U; i < limit; ++i) {
        const auto& sp = activeSnap_->socdPairs[i];
        auto& st = socdStates_[i];
        if (st.assertedVk != 0U && (sp.layerGateMask & layerMask) == 0U) {
            ReleaseCompiledSocdPair(i);
        }
    }
}

void ParallelRuleScheduler::ReleaseCompiledSocdPair(size_t idx) noexcept {
    if (idx >= kMaxTrackedSocdPairs) {
        return;
    }
    auto& st = socdStates_[idx];
    if (st.assertedVk != 0U) {
        (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, st.priorityTier, st.assertedVk);
        st.assertedVk = 0U;
    }
    st.lastPressedVk  = 0U;
    st.firstPressedVk = 0U;
}

bool ParallelRuleScheduler::HandleCompiledChordTransition(
    uint16_t vk,
    bool isDown,
    uint64_t eventTsc,
    uint64_t currentTsc,
    std::string_view fgExeLower
) noexcept {
    if (activeSnap_ == nullptr || activeSnap_->chords.empty()) {
        return false;
    }

    const uint32_t layerMask = layerStackMask_.load(std::memory_order_acquire);
    const size_t chordLimit = (std::min)(activeSnap_->chords.size(), kMaxTrackedChords);
    bool belongsToAnyActiveLayerChord = false;
    bool anyChordSuppresses = false;
    bool wasAnyChordActive = false;

    for (size_t ci = 0U; ci < chordLimit; ++ci) {
        const auto& ch = activeSnap_->chords[ci];
        if ((ch.layerGateMask & layerMask) == 0U) {
            continue;
        }
        const auto* rule = activeSnap_->GetRule(ch.ruleIndex);
        if (rule != nullptr && !MatchesAppOverride(*activeSnap_, *rule, fgExeLower)) {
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
        const uint32_t keyBit   = 1U << static_cast<uint32_t>(keyPos);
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
                    cs.heldBitMask       = keyBit;
                    cs.windowStartTsc    = eventTsc;
                    cs.windowDeadlineTsc = eventTsc + timingEngine_.NanosecondsToTsc(
                        static_cast<uint64_t>(ch.chordWindowMs) * 1'000'000ULL);
                } else {
                    cs.heldBitMask |= keyBit;
                }
            }

            if (cs.pending && (cs.heldBitMask & fullMask) == fullMask && eventTsc <= cs.windowDeadlineTsc) {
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

                const bool isHold = (rule != nullptr) &&
                    (rule->hasHoldWhileHeldAction || rule->hasMomentaryLayerAction ||
                     rule->hasHeldGamepadAction || rule->releaseToAbort);
                TriggerRuleChain(ch.ruleIndex, vk, isHold, false, static_cast<uint8_t>(ci), eventTsc, currentTsc);
                PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(ch.ruleIndex), eventTsc, currentTsc,
                                       static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                       "Chord Fired");
                return true;
            }
        } else {
            cs.heldBitMask &= ~keyBit;
            if (cs.active) {
                CancelWorkersForChord(static_cast<uint8_t>(ci));
                if (cs.heldBitMask == 0U) {
                    cs.active = false;
                }
            } else if (cs.pending && cs.heldBitMask == 0U) {
                cs.pending           = false;
                cs.windowDeadlineTsc = kNoDeadline;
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
                    FlushBufferedChordKey(bk, currentTsc, fgExeLower);
                    return true;
                }
            }
            if (wasAnyChordActive) {
                return true;
            }
            return false;
        }
    }

    return false;
}

void ParallelRuleScheduler::ExpirePendingChordKeys(uint64_t currentTsc, std::string_view fgExeLower) noexcept {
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
            FlushBufferedChordKey(bk, currentTsc, fgExeLower);
        }
    }
}

void ParallelRuleScheduler::FlushBufferedChordKey(
    BufferedChordKey& bk,
    uint64_t currentTsc,
    std::string_view fgExeLower
) noexcept {
    const BufferedChordKey copy = bk;
    bk = BufferedChordKey{};
    if (copy.vk == 0U) {
        return;
    }
    ProcessKeyAfterChordCheck(copy.vk, true, copy.downTsc, currentTsc, true, fgExeLower);
    if (copy.releasedEarly) {
        ProcessKeyAfterChordCheck(copy.vk, false, copy.releaseTsc, currentTsc, true, fgExeLower);
    }
}

void ParallelRuleScheduler::ProcessKeyAfterChordCheck(
    uint16_t vk,
    bool isDown,
    uint64_t eventTsc,
    uint64_t currentTsc,
    bool fromChordFallback,
    std::string_view fgExeLower
) noexcept {
    NotifyTapHoldOtherKey(vk, isDown, eventTsc, currentTsc, fgExeLower);

    if (HasTapDanceOrTapHoldForVk(vk)) {
        ProcessTapDanceTransition(vk, isDown, eventTsc, currentTsc, fgExeLower);
        return;
    }
    ProcessStandardRuleTrigger(vk, isDown, eventTsc, currentTsc, fromChordFallback, fgExeLower);
}

bool ParallelRuleScheduler::HasTapDanceOrTapHoldForVk(uint16_t vk) const noexcept {
    if (activeSnap_ == nullptr || vk == 0U) {
        return false;
    }
    const uint32_t layerMask = layerStackMask_.load(std::memory_order_acquire);
    for (const auto& th : activeSnap_->tapHolds) {
        if (th.vkCode == vk && (th.layerGateMask & layerMask) != 0U) {
            return true;
        }
    }
    for (const auto& mt : activeSnap_->multiTaps) {
        if (mt.vkCode == vk &&
            mt.mode != mask::rules::TriggerMode::Tap &&
            (mt.layerGateMask & layerMask) != 0U) {
            return true;
        }
    }
    return false;
}

void ParallelRuleScheduler::NotifyTapHoldOtherKey(
    uint16_t otherVk,
    bool otherIsDown,
    uint64_t eventTsc,
    uint64_t currentTsc,
    std::string_view /*fgExeLower*/
) noexcept {
    if (activeSnap_ == nullptr || otherVk == 0U) {
        return;
    }
    const size_t word  = (otherVk & 0xFFU) >> 6U;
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
                PushInspectorTelemetry(activeSnap_, td.vk, true, static_cast<int32_t>(td.tapHoldRuleIdx), eventTsc, currentTsc,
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
                PushInspectorTelemetry(activeSnap_, td.vk, true, static_cast<int32_t>(td.tapHoldRuleIdx), eventTsc, currentTsc,
                                       static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                       "TapHold->Hold(Permissive)");
            }
        }
    }
}

void ParallelRuleScheduler::ProcessTapDanceTransition(
    uint16_t vk,
    bool isDown,
    uint64_t eventTsc,
    uint64_t currentTsc,
    std::string_view fgExeLower
) noexcept {
    if (activeSnap_ == nullptr) {
        return;
    }
    const uint32_t layerMask = layerStackMask_.load(std::memory_order_acquire);

    auto findBestRole = [&](mask::rules::TriggerMode mode) noexcept -> const CompiledRule* {
        const CompiledRule* best = nullptr;
        uint8_t bestRank = 0U;
        uint8_t bestPrio = 0U;
        for (const auto& r : activeSnap_->rules) {
            if (!r.enabled || r.triggerVk != vk || r.triggerMode != mode) {
                continue;
            }
            if ((r.layerGateMask & layerMask) == 0U || !MatchesAppOverride(*activeSnap_, r, fgExeLower)) {
                continue;
            }
            const uint8_t rank = r.EffectiveLayerRank(layerMask);
            const uint8_t prio = static_cast<uint8_t>(r.priority);
            if (best == nullptr || rank > bestRank || (rank == bestRank && prio > bestPrio)) {
                best     = &r;
                bestRank = rank;
                bestPrio = prio;
            }
        }
        return best;
    };

    const CompiledRule* tapHoldRule     = findBestRole(mask::rules::TriggerMode::TapHold);
    const CompiledRule* doubleTapRule   = findBestRole(mask::rules::TriggerMode::DoubleTap);
    const CompiledRule* tripleTapRule   = findBestRole(mask::rules::TriggerMode::TripleTap);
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
                td->deadlineTsc = kNoDeadline;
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
                                        doubleTapRule->hasHeldGamepadAction ||
                                        doubleTapRule->releaseToAbort;
                    TriggerRuleChain(doubleTapRule->ruleIndex, vk, isHold, false, 0xFFU, eventTsc, currentTsc);
                    PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(doubleTapRule->ruleIndex), eventTsc, currentTsc,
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
                                        tripleTapRule->hasHeldGamepadAction ||
                                        tripleTapRule->releaseToAbort;
                    TriggerRuleChain(tripleTapRule->ruleIndex, vk, isHold, false, 0xFFU, eventTsc, currentTsc);
                    PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(tripleTapRule->ruleIndex), eventTsc, currentTsc,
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
                ResolveTapCountDispatch(vk, td->tapCount, currentTsc, fgExeLower);
                *td = TapDanceKeyState{};
            }
        }
    } else {
        if (td->phase == TapDancePhase::ActiveHoldResolved) {
            CancelWorkersForTriggerVk(vk);
            *td = TapDanceKeyState{};
            return;
        }

        if (td->phase == TapDancePhase::DecidingTapOrHold) {
            td->tapCount = 1U;
            if (doubleTapRule == nullptr && tripleTapRule == nullptr && tapThenHoldRule == nullptr) {
                ResolveTapCountDispatch(vk, 1U, currentTsc, fgExeLower);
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
                PushInspectorTelemetry(activeSnap_, vk, false, static_cast<int32_t>(doubleTapRule->ruleIndex), eventTsc, currentTsc,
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

void ParallelRuleScheduler::ExpireTapDanceStates(uint64_t currentTsc, std::string_view fgExeLower) noexcept {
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
                PushInspectorTelemetry(activeSnap_, td.vk, true, static_cast<int32_t>(td.tapHoldRuleIdx), currentTsc, currentTsc,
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
                PushInspectorTelemetry(activeSnap_, td.vk, true, static_cast<int32_t>(td.tapHoldRuleIdx), currentTsc, currentTsc,
                                       static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                       "MultiTap->TapThenHold");
            } else {
                td = TapDanceKeyState{};
            }
        } else if (td.phase == TapDancePhase::WaitingNextTap) {
            const uint16_t vk = td.vk;
            const uint8_t cnt = td.tapCount;
            td = TapDanceKeyState{};
            ResolveTapCountDispatch(vk, cnt, currentTsc, fgExeLower);
        }
    }
}

void ParallelRuleScheduler::ResolveTapCountDispatch(
    uint16_t vk,
    uint8_t tapCount,
    uint64_t currentTsc,
    std::string_view fgExeLower
) noexcept {
    if (activeSnap_ == nullptr || vk == 0U) {
        return;
    }
    const uint32_t layerMask = layerStackMask_.load(std::memory_order_acquire);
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
            if ((r.layerGateMask & layerMask) == 0U || !MatchesAppOverride(*activeSnap_, r, fgExeLower)) {
                continue;
            }
            const uint8_t rank = r.EffectiveLayerRank(layerMask);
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
        PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(match->ruleIndex), currentTsc, currentTsc,
                               static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                               (tapCount == 1U) ? "Tap->1x" : ((tapCount == 2U) ? "MultiTap->2x" : "MultiTap->3x"));
        return;
    }

    const CompiledRule* th = findBest(mask::rules::TriggerMode::TapHold);
    if (th != nullptr && th->suppressTrigger) {
        (void)outputHub_.SetKeyDown(kCoordinatorWorkerId, 1U, vk);
        const uint64_t tapHoldTsc = timingEngine_.NanosecondsToTsc(5'000'000ULL);
        ScheduleAuxTimedRelease(vk, currentTsc + tapHoldTsc);
        PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(th->ruleIndex), currentTsc, currentTsc,
                               static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                               "TapHold->TapPassthrough");
    }
}

void ParallelRuleScheduler::ProcessStandardRuleTrigger(
    uint16_t vk,
    bool isDown,
    uint64_t eventTsc,
    uint64_t currentTsc,
    bool rawFallbackAllowed,
    std::string_view fgExeLower
) noexcept {
    if (activeSnap_ == nullptr || vk == 0U) {
        return;
    }
    const uint32_t layerMask = layerStackMask_.load(std::memory_order_acquire);

    if (isDown) {
        bool anyRuleMatched = false;

        // Fire ALL distinct matching rules on this trigger VK in parallel!
        for (const auto& rule : activeSnap_->rules) {
            if (!rule.enabled || rule.triggerVk != vk) {
                continue;
            }
            if (rule.triggerMode != mask::rules::TriggerMode::Hold &&
                rule.triggerMode != mask::rules::TriggerMode::Toggle &&
                rule.triggerMode != mask::rules::TriggerMode::Tap) {
                continue;
            }
            if ((rule.layerGateMask & layerMask) == 0U ||
                !MatchesAppOverride(*activeSnap_, rule, fgExeLower)) {
                continue;
            }

            const uint32_t ruleIdx = rule.ruleIndex;

            // Composite Hold + dynamic condition (ScreenRoi / AudioPeak / StateCheck)
            if (rule.triggerMode == mask::rules::TriggerMode::Hold &&
                RuleHasDynamicConditions(*activeSnap_, rule)) {
                anyRuleMatched = true;
                if (ruleIdx < kMaxCompiledTrackedRules) {
                    holdArmedBits_[ruleIdx >> 6U] |= (1ULL << (ruleIdx & 63U));
                }
                bool skipFirst = false;
                if (EvaluateRuleEntryConditions(*activeSnap_, rule, currentTsc, coordPrngState_, skipFirst)) {
                    if (ruleIdx < kMaxCompiledTrackedRules) {
                        compositePrevActiveBits_[ruleIdx >> 6U] |= (1ULL << (ruleIdx & 63U));
                    }
                    const bool isHold = !mask::input::InputDispatcher::IsWheelVirtualKey(vk);
                    TriggerRuleChain(ruleIdx, vk, isHold, false, 0xFFU, eventTsc, currentTsc, skipFirst);
                    PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(ruleIdx), eventTsc, currentTsc,
                                           0xFFU, "Hold+Cond Matched");
                }
                continue;
            }

            // Composite Toggle + dynamic condition (ScreenRoi / AudioPeak / StateCheck)
            if (rule.triggerMode == mask::rules::TriggerMode::Toggle &&
                RuleHasDynamicConditions(*activeSnap_, rule)) {
                anyRuleMatched = true;
                const size_t w = (ruleIdx < kMaxCompiledTrackedRules) ? (ruleIdx >> 6U) : 0U;
                const uint64_t bit = (ruleIdx < kMaxCompiledTrackedRules) ? (1ULL << (ruleIdx & 63U)) : 0ULL;
                if ((ruleToggleBits_[w] & bit) != 0ULL) {
                    ruleToggleBits_[w] &= ~bit;
                    compositePrevActiveBits_[w] &= ~bit;
                    CancelWorkersForRule(ruleIdx, false);
                    PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(ruleIdx), eventTsc, currentTsc,
                                           0xFFU, "Toggle+Cond->OFF");
                    continue;
                }
                ruleToggleBits_[w] |= bit;
                bool skipFirst = false;
                if (EvaluateRuleEntryConditions(*activeSnap_, rule, currentTsc, coordPrngState_, skipFirst)) {
                    compositePrevActiveBits_[w] |= bit;
                    const bool isContinuousHold =
                        rule.hasHoldWhileHeldAction || rule.hasMomentaryLayerAction || rule.hasHeldGamepadAction;
                    TriggerRuleChain(ruleIdx, 0U, isContinuousHold, true, 0xFFU, eventTsc, currentTsc, skipFirst);
                    PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(ruleIdx), eventTsc, currentTsc,
                                           0xFFU, "Toggle+Cond->ON");
                }
                continue;
            }

            bool skipFirst = false;
            if (!EvaluateRuleEntryConditions(*activeSnap_, rule, currentTsc, coordPrngState_, skipFirst)) {
                continue;
            }

            anyRuleMatched = true;

            if (rule.triggerMode == mask::rules::TriggerMode::Toggle) {
                const size_t w = (ruleIdx < kMaxCompiledTrackedRules) ? (ruleIdx >> 6U) : 0U;
                const uint64_t bit = (ruleIdx < kMaxCompiledTrackedRules) ? (1ULL << (ruleIdx & 63U)) : 0ULL;
                if ((ruleToggleBits_[w] & bit) != 0ULL) {
                    ruleToggleBits_[w] &= ~bit;
                    CancelWorkersForRule(ruleIdx, false);
                    PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(ruleIdx), eventTsc, currentTsc,
                                           0xFFU, "Toggle->OFF");
                    continue;
                }
                ruleToggleBits_[w] |= bit;
                TriggerRuleChain(ruleIdx, vk, false, false, 0xFFU, eventTsc, currentTsc, skipFirst);
                PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(ruleIdx), eventTsc, currentTsc,
                                       0xFFU, "Toggle->ON");
                continue;
            }

            const bool isHold = (rule.triggerMode == mask::rules::TriggerMode::Hold) &&
                                !mask::input::InputDispatcher::IsWheelVirtualKey(vk);
            TriggerRuleChain(ruleIdx, vk, isHold, false, 0xFFU, eventTsc, currentTsc, skipFirst);
            PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(ruleIdx), eventTsc, currentTsc,
                                   0xFFU, "Rule Matched");
        }

        if (!anyRuleMatched && rawFallbackAllowed) {
            const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
            chordFallbackPressedVkBits_[b >> 6U] |= (1ULL << (b & 63U));
            (void)outputHub_.SetKeyDown(kCoordinatorWorkerId, 1U, vk);
        }
    } else {
        // Clear Hold+ROI armed & composite active bits for rules on this VK
        for (const auto& rule : activeSnap_->rules) {
            if (rule.triggerVk == vk && rule.triggerMode == mask::rules::TriggerMode::Hold) {
                const uint32_t ruleIdx = rule.ruleIndex;
                if (ruleIdx < kMaxCompiledTrackedRules) {
                    const size_t w = ruleIdx >> 6U;
                    const uint64_t bit = 1ULL << (ruleIdx & 63U);
                    holdArmedBits_[w] &= ~bit;
                    compositePrevActiveBits_[w] &= ~bit;
                }
            }
        }

        bool hadActiveOnVk = false;
        for (size_t i = 0U; i < kMaxParallelWorkers; ++i) {
            if (workers_[i].busy.load(std::memory_order_acquire) &&
                workers_[i].assignedTriggerVk.load(std::memory_order_acquire) == vk) {
                hadActiveOnVk = true;
                break;
            }
        }
        CancelWorkersForTriggerVk(vk);

        const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
        const uint64_t fbBit = 1ULL << (b & 63U);
        const bool wasChordFallbackHeld = (chordFallbackPressedVkBits_[b >> 6U] & fbBit) != 0ULL;
        if ((rawFallbackAllowed || wasChordFallbackHeld) && !hadActiveOnVk) {
            chordFallbackPressedVkBits_[b >> 6U] &= ~fbBit;
            (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, 1U, vk);
        }
    }
}

void ParallelRuleScheduler::EvaluateCompositeAndAlwaysActive(
    uint64_t currentTsc,
    std::string_view fgExeLower
) noexcept {
    if (activeSnap_ == nullptr) {
        return;
    }
    const uint32_t layerMask = layerStackMask_.load(std::memory_order_acquire);
    const size_t limit = (std::min)(activeSnap_->rules.size(), kMaxCompiledTrackedRules);

    for (size_t i = 0U; i < limit; ++i) {
        const auto& r = activeSnap_->rules[i];
        if (!r.enabled) {
            continue;
        }
        const bool isAlwaysActive  = (r.triggerMode == mask::rules::TriggerMode::AlwaysActive);
        const bool isHoldDynamic   = (r.triggerMode == mask::rules::TriggerMode::Hold) &&
                                     RuleHasDynamicConditions(*activeSnap_, r);
        const bool isToggleDynamic = (r.triggerMode == mask::rules::TriggerMode::Toggle) &&
                                     RuleHasDynamicConditions(*activeSnap_, r);
        if (!isAlwaysActive && !isHoldDynamic && !isToggleDynamic) {
            continue;
        }

        const size_t w     = i >> 6U;
        const uint64_t bit = 1ULL << (i & 63U);
        const bool prevActive = (compositePrevActiveBits_[w] & bit) != 0ULL;

        if (isHoldDynamic && r.triggerVk != 0U && IsPhysicallyHeld(r.triggerVk) && !TriggersSuppressed()) {
            holdArmedBits_[w] |= bit;
        }

        const bool holdArmed = isHoldDynamic && ((holdArmedBits_[w] & bit) != 0ULL) &&
                               (r.triggerVk != 0U) && IsPhysicallyHeld(r.triggerVk);

        if (isHoldDynamic && ((holdArmedBits_[w] & bit) != 0ULL) && !holdArmed) {
            holdArmedBits_[w] &= ~bit;
        }

        const bool toggleArmed = isToggleDynamic && ((ruleToggleBits_[w] & bit) != 0ULL);

        if (ruleCooldownExpireTsc_[i] > 0ULL && currentTsc >= ruleCooldownExpireTsc_[i]) {
            ruleCooldownExpireTsc_[i] = 0ULL;
        }

        const bool layerOk = (r.layerGateMask & layerMask) != 0U;
        const bool appOk   = MatchesAppOverride(*activeSnap_, r, fgExeLower);
        bool skipFirst = false;
        const bool condNow = !TriggersSuppressed() && (isAlwaysActive || holdArmed || toggleArmed) &&
                             layerOk &&
                             appOk &&
                             EvaluateRuleEntryConditions(*activeSnap_, r, currentTsc, coordPrngState_, skipFirst);

        const bool isContinuousHold =
            r.hasHoldWhileHeldAction || r.hasMomentaryLayerAction || r.hasHeldGamepadAction;
        const uint16_t effTriggerVk = isHoldDynamic ? r.triggerVk : 0U;
        const bool effByAlways      = isAlwaysActive || isToggleDynamic;

        if (condNow) {
            compositePrevActiveBits_[w] |= bit;
            if (!prevActive) {
                // Rising edge false -> true: fire once
                TriggerRuleChain(
                    r.ruleIndex,
                    effTriggerVk,
                    isContinuousHold || (isHoldDynamic && r.releaseToAbort),
                    effByAlways,
                    0xFFU,
                    currentTsc,
                    currentTsc,
                    skipFirst);
                PushInspectorTelemetry(activeSnap_, effTriggerVk, true,
                                       static_cast<int32_t>(r.ruleIndex), currentTsc, currentTsc,
                                       0xFFU,
                                       isAlwaysActive ? "AlwaysActive Rising"
                                                      : (isToggleDynamic ? "Toggle+Cond Rising" : "Hold+Cond Rising"));
            } else {
                // Held-true completion: re-arm/fire cleanly when no worker is running & cooldown ready
                if (IsImmediateScreenTap(*activeSnap_, r) &&
                    sharedState_.spinPolicy.load(std::memory_order_relaxed) == 1U &&
                    outputHub_.PendingEdges(r.atomicTapVk) >= 8) continue;
                const bool atomicReleasePending =
                    r.isAtomicSingleTap && HasActiveAuxTimedReleaseForVk(r.atomicTapVk);
                if (!isContinuousHold &&
                    !atomicReleasePending &&
                    CountActiveWorkersForRule(r.ruleIndex) == 0U &&
                    currentTsc >= ruleCooldownExpireTsc_[i] &&
                    r.concurrency != mask::rules::ConcurrencyPolicy::Ignore) {
                    TriggerRuleChain(
                        r.ruleIndex,
                        effTriggerVk,
                        isHoldDynamic && r.releaseToAbort,
                        effByAlways,
                        0xFFU,
                        currentTsc,
                        currentTsc,
                        skipFirst);
                }
            }
        } else if (prevActive) {
            // Falling edge true -> false: cancel continuous-hold or releaseToAbort workers
            compositePrevActiveBits_[w] &= ~bit;
            if (isContinuousHold || r.releaseToAbort) {
                CancelWorkersForRule(r.ruleIndex, true);
            }
        }
    }
}

void ParallelRuleScheduler::TriggerRuleChain(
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

    if (rule.cooldownNs > 0ULL && ruleIndex < kMaxCompiledTrackedRules) {
        if (currentTsc < ruleCooldownExpireTsc_[ruleIndex]) {
            return;
        }
    }

    const uint32_t activeCount = CountActiveWorkersForRule(ruleIndex);
    if (rule.isAtomicSingleTap && !skipFirstAction && activeCount == 0U) {
        if (rule.cooldownNs > 0ULL && ruleIndex < kMaxCompiledTrackedRules) {
            ruleCooldownExpireTsc_[ruleIndex] = currentTsc + timingEngine_.NanosecondsToTsc(rule.cooldownNs);
        }
        if (!rule.atomicTapDownNs && !mask::core::kMinimumPulseFloorNs &&
            !mask::input::InputDispatcher::IsWheelVirtualKey(rule.atomicTapVk) &&
            !HasActiveAuxTimedReleaseForVk(rule.atomicTapVk)) {
            (void)outputHub_.TapInstant(kCoordinatorWorkerId, static_cast<uint8_t>(rule.priority),
                                        rule.atomicTapVk, static_cast<int32_t>(ruleIndex));
            return;
        }
        (void)outputHub_.SetKeyDown(
            kCoordinatorWorkerId,
            static_cast<uint8_t>(rule.priority),
            rule.atomicTapVk,
            static_cast<int32_t>(ruleIndex));
        if (!mask::input::InputDispatcher::IsWheelVirtualKey(rule.atomicTapVk)) {
            const uint64_t downNsEff = (rule.atomicTapDownNs > 0ULL)
                ? rule.atomicTapDownNs
                : mask::core::kMinimumPulseFloorNs;
            const uint64_t downTsc = timingEngine_.NanosecondsToTsc(downNsEff);
            ScheduleAuxTimedRelease(
                rule.atomicTapVk,
                currentTsc + downTsc,
                static_cast<uint8_t>(rule.priority));
        }
        return;
    }

    if (activeCount > 0U) {
        switch (rule.concurrency) {
            case mask::rules::ConcurrencyPolicy::Ignore:
                return;

            case mask::rules::ConcurrencyPolicy::Restart: {
                CancelWorkersForRule(ruleIndex, false);
                const uint64_t waitLimit = mask::timing::TimingEngine::ReadTsc() +
                    timingEngine_.NanosecondsToTsc(2'000'000ULL);
                while (CountActiveWorkersForRule(ruleIndex) > 0U &&
                       mask::timing::TimingEngine::ReadTsc() < waitLimit) {
                    _mm_pause();
                }
                break;
            }

            case mask::rules::ConcurrencyPolicy::Queue:
                if (ruleIndex < kMaxCompiledTrackedRules) {
                    rulePendingQueue_[ruleIndex].store(true, std::memory_order_release);
                }
                return;

            case mask::rules::ConcurrencyPolicy::Cancel:
                CancelWorkersForRule(ruleIndex, false);
                if (ruleIndex < kMaxCompiledTrackedRules) {
                    rulePendingQueue_[ruleIndex].store(false, std::memory_order_release);
                }
                return;

            case mask::rules::ConcurrencyPolicy::Parallel:
                if (activeCount >= rule.maxParallelInstances) {
                    return;
                }
                break;
        }
    }

    if (rule.cooldownNs > 0ULL && ruleIndex < kMaxCompiledTrackedRules) {
        ruleCooldownExpireTsc_[ruleIndex] = currentTsc + timingEngine_.NanosecondsToTsc(rule.cooldownNs);
    }

    LaunchOnFreeWorker(
        ruleIndex,
        triggerVk,
        triggeredByHold,
        triggeredByAlwaysActive,
        chordIndex,
        currentTsc,
        skipFirstAction);
}

void ParallelRuleScheduler::LaunchOnFreeWorker(
    uint32_t ruleIndex,
    uint16_t triggerVk,
    bool triggeredByHold,
    bool triggeredByAlwaysActive,
    uint8_t chordIndex,
    uint64_t launchTsc,
    bool skipFirstAction
) noexcept {
    if (!started_.load(std::memory_order_acquire)) {
        Start();
    }
    if (ownedSnapshot_ == nullptr || ruleIndex >= ownedSnapshot_->rules.size()) {
        return;
    }

    size_t freeIdx = kMaxParallelWorkers;
    for (size_t i = 0U; i < kMaxParallelWorkers; ++i) {
        if (!workers_[i].busy.load(std::memory_order_acquire)) {
            freeIdx = i;
            break;
        }
    }
    if (freeIdx >= kMaxParallelWorkers) {
        return;
    }

    const auto& rule = ownedSnapshot_->rules[ruleIndex];
    if (rule.feedback == mask::rules::FeedbackMode::AudioTick) {
        EmitBridgeCommand(*ownedSnapshot_, RuntimeBridgeKind::FeedbackAudio, rule, CompiledAction{}, kInvalidIndex);
    } else if (rule.feedback == mask::rules::FeedbackMode::Toast) {
        EmitBridgeCommand(*ownedSnapshot_, RuntimeBridgeKind::FeedbackToast, rule, CompiledAction{}, kInvalidIndex);
    }

    auto& w = workers_[freeIdx];
    w.busy.store(true, std::memory_order_release);
    w.assignedRuleIndex.store(ruleIndex, std::memory_order_release);
    w.assignedSourceRuleIndex.store(rule.sourceRuleIndex, std::memory_order_release);
    w.assignedTriggerVk.store(triggerVk, std::memory_order_release);
    w.assignedChordIndex.store(chordIndex, std::memory_order_release);
    w.assignedTriggeredByHold.store(triggeredByHold, std::memory_order_release);
    w.assignedTriggeredByAlwaysActive.store(triggeredByAlwaysActive, std::memory_order_release);

    w.jobSnapshot                 = ownedSnapshot_;
    w.jobLaunchTsc                = launchTsc;
    w.jobRuleIndex                = ruleIndex;
    w.jobExpectedCancelGen        = w.cancelGen.load(std::memory_order_acquire);
    w.jobTriggerVk                = triggerVk;
    w.jobChordIndex               = chordIndex;
    w.jobPriorityTier             = static_cast<uint8_t>(rule.priority);
    w.jobTriggeredByHold          = triggeredByHold;
    w.jobTriggeredByAlwaysActive = triggeredByAlwaysActive;
    w.jobSkipFirstAction          = skipFirstAction;

    w.commandGen.fetch_add(1U, std::memory_order_acq_rel);
    if (w.wakeEvent != nullptr) {
        (void)SetEvent(w.wakeEvent);
    }
}

// =====================================================================================
//  Gamepad, Aux Commands & Legacy 64-Slot Fallback
// =====================================================================================

void ParallelRuleScheduler::ApplyGamepadAction(
    uint8_t workerId,
    uint8_t priorityTier,
    const CompiledAction& act,
    uint64_t /*currentTsc*/,
    bool& inOutHeldGamepad
) noexcept {
    const auto target = static_cast<mask::rules::GamepadOutputTarget>(act.subMode);
    const uint16_t btnMask = static_cast<uint16_t>(act.auxParamA & 0xFFFF);

    uint16_t buttons = 0U;
    uint8_t  lt      = 0U;
    uint8_t  rt      = 0U;
    int16_t  lx      = 0;
    int16_t  ly      = 0;
    int16_t  rx      = 0;
    int16_t  ry      = 0;

    switch (target) {
        case mask::rules::GamepadOutputTarget::Button:
            buttons = (act.floatVal >= 0.0f) ? btnMask : uint16_t{0};
            break;
        case mask::rules::GamepadOutputTarget::LeftStickX:   lx = FloatAxisToInt16(act.floatVal); break;
        case mask::rules::GamepadOutputTarget::LeftStickY:   ly = FloatAxisToInt16(act.floatVal); break;
        case mask::rules::GamepadOutputTarget::RightStickX:  rx = FloatAxisToInt16(act.floatVal); break;
        case mask::rules::GamepadOutputTarget::RightStickY:  ry = FloatAxisToInt16(act.floatVal); break;
        case mask::rules::GamepadOutputTarget::LeftTrigger:  lt = FloatTriggerToUint8(act.floatVal); break;
        case mask::rules::GamepadOutputTarget::RightTrigger: rt = FloatTriggerToUint8(act.floatVal); break;
    }

    (void)outputHub_.SetGamepadContribution(
        workerId,
        priorityTier,
        buttons,
        lt,
        rt,
        lx,
        ly,
        rx,
        ry,
        true,
        -1);
    if (act.flagA) {
        inOutHeldGamepad = true;
    }
}

void ParallelRuleScheduler::ProcessTimedGamepadReleases(uint64_t currentTsc) noexcept {
    for (auto& gtr : gamepadTimedReleases_) {
        if (!gtr.active || currentTsc < gtr.releaseDeadlineTsc) {
            continue;
        }
        (void)outputHub_.SetGamepadContribution(
            kCoordinatorWorkerId, 1U, 0U, 0U, 0U, 0, 0, 0, 0, false, -1);
        gtr.active = false;
    }
}

void ParallelRuleScheduler::ExecuteAuxOutputCommand(const mask::core::AuxOutputCommand& cmd, uint64_t currentTsc) noexcept {
    switch (static_cast<mask::core::AuxActionKind>(cmd.kind)) {
        case mask::core::AuxActionKind::KeyDown:
            if (cmd.vk != 0U) {
                (void)outputHub_.SetKeyDown(kCoordinatorWorkerId, 1U, cmd.vk);
            }
            break;

        case mask::core::AuxActionKind::KeyUp:
            if (cmd.vk != 0U) {
                CancelAuxTimedReleaseForVk(cmd.vk);
                (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, 1U, cmd.vk);
            }
            break;

        case mask::core::AuxActionKind::KeyClick:
            if (cmd.vk != 0U) {
                (void)outputHub_.SetKeyDown(kCoordinatorWorkerId, 1U, cmd.vk);
                if (!mask::input::InputDispatcher::IsWheelVirtualKey(cmd.vk)) {
                    const uint32_t holdMs = (cmd.holdMs != 0U) ? cmd.holdMs : 15U;
                    const uint64_t holdTsc = timingEngine_.NanosecondsToTsc(
                        static_cast<uint64_t>(holdMs) * 1'000'000ULL);
                    ScheduleAuxTimedRelease(cmd.vk, currentTsc + holdTsc);
                }
            }
            break;

        case mask::core::AuxActionKind::MouseMoveRel:
            (void)outputHub_.SetMouseDelta(kCoordinatorWorkerId, 1U, cmd.argX, cmd.argY);
            break;

        case mask::core::AuxActionKind::MouseMoveAbs:
            (void)outputHub_.SetAbsoluteCursorMove(kCoordinatorWorkerId, 1U, cmd.argX, cmd.argY);
            break;

        case mask::core::AuxActionKind::MouseScroll:
            (void)outputHub_.SetMouseDelta(kCoordinatorWorkerId, 1U, 0, 0, cmd.argX, cmd.argY);
            break;

        case mask::core::AuxActionKind::SetLayer: {
            const uint8_t layer = (cmd.auxIndex < mask::core::kMaxLayers)
                ? cmd.auxIndex
                : static_cast<uint8_t>(mask::core::kMaxLayers - 1U);
            SetBaseLayer(layer);
            break;
        }

        case mask::core::AuxActionKind::ToggleUnlock: {
            const bool cur = sharedState_.remapUnlocked.load(std::memory_order_relaxed);
            sharedState_.remapUnlocked.store(!cur, std::memory_order_release);
            break;
        }

        case mask::core::AuxActionKind::TriggerMacroSlot:
            TriggerLegacyMacroSlot(cmd.auxIndex, currentTsc);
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

bool ParallelRuleScheduler::HasActiveAuxTimedReleaseForVk(uint16_t vk) const noexcept {
    if (vk == 0U) {
        return false;
    }
    uint32_t active = auxTimedActiveMask_;
    while (active != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, active);
        active &= (active - 1U);
        if (auxTimedReleases_[idx].active && auxTimedReleases_[idx].vk == vk) {
            return true;
        }
    }
    return false;
}

void ParallelRuleScheduler::ScheduleAuxTimedRelease(
    uint16_t vk,
    uint64_t releaseDeadlineTsc,
    uint8_t priorityTier
) noexcept {
    uint32_t active = auxTimedActiveMask_;
    while (active != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, active);
        active &= (active - 1U);
        if (auxTimedReleases_[idx].vk == vk) {
            if (auxTimedReleases_[idx].active &&
                auxTimedReleases_[idx].priorityTier != priorityTier &&
                vk != 0U) {
                (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, auxTimedReleases_[idx].priorityTier, vk);
            }
            auxTimedReleases_[idx].releaseDeadlineTsc = releaseDeadlineTsc;
            auxTimedReleases_[idx].priorityTier = priorityTier;
            return;
        }
    }

    size_t targetIdx = kMaxAuxTimedReleases;
    for (size_t i = 0U; i < kMaxAuxTimedReleases; ++i) {
        if (((auxTimedActiveMask_ >> i) & 1U) == 0U) {
            targetIdx = i;
            break;
        }
    }

    if (targetIdx == kMaxAuxTimedReleases) {
        targetIdx = 0U;
        uint64_t earliest = auxTimedReleases_[0].releaseDeadlineTsc;
        for (size_t i = 1U; i < kMaxAuxTimedReleases; ++i) {
            if (auxTimedReleases_[i].releaseDeadlineTsc < earliest) {
                earliest = auxTimedReleases_[i].releaseDeadlineTsc;
                targetIdx = i;
            }
        }
        if (auxTimedReleases_[targetIdx].active && auxTimedReleases_[targetIdx].vk != 0U) {
            (void)outputHub_.SetKeyUp(
                kCoordinatorWorkerId,
                auxTimedReleases_[targetIdx].priorityTier,
                auxTimedReleases_[targetIdx].vk);
        }
    }

    auto& entry = auxTimedReleases_[targetIdx];
    entry.releaseDeadlineTsc = releaseDeadlineTsc;
    entry.vk = vk;
    entry.active = true;
    entry.priorityTier = priorityTier;
    auxTimedActiveMask_ |= static_cast<uint16_t>(1U << targetIdx);
}

void ParallelRuleScheduler::CancelAuxTimedReleaseForVk(uint16_t vk) noexcept {
    uint32_t active = auxTimedActiveMask_;
    while (active != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, active);
        active &= (active - 1U);
        auto& entry = auxTimedReleases_[idx];
        if (entry.vk == vk) {
            entry.active = false;
            entry.vk = 0U;
            entry.releaseDeadlineTsc = 0ULL;
            entry.priorityTier = 1U;
            auxTimedActiveMask_ &= static_cast<uint16_t>(~(1U << idx));
        }
    }
}

void ParallelRuleScheduler::ProcessAuxTimedReleases(uint64_t currentTsc) noexcept {
    uint32_t active = auxTimedActiveMask_;
    while (active != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, active);
        active &= (active - 1U);
        auto& entry = auxTimedReleases_[idx];
        if (entry.active && currentTsc >= entry.releaseDeadlineTsc) {
            const uint16_t vk   = entry.vk;
            const uint8_t  tier = entry.priorityTier;
            entry.active = false;
            entry.vk = 0U;
            entry.releaseDeadlineTsc = 0ULL;
            entry.priorityTier = 1U;
            auxTimedActiveMask_ &= static_cast<uint16_t>(~(1U << idx));
            if (vk != 0U) {
                (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, tier, vk);
            }
        }
    }
}

void ParallelRuleScheduler::ReleaseAllAuxTimedReleases() noexcept {
    uint32_t active = auxTimedActiveMask_;
    while (active != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, active);
        active &= (active - 1U);
        auto& entry = auxTimedReleases_[idx];
        if (entry.active && entry.vk != 0U) {
            (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, entry.priorityTier, entry.vk);
        }
        entry.active = false;
        entry.vk = 0U;
        entry.releaseDeadlineTsc = 0ULL;
        entry.priorityTier = 1U;
    }
    auxTimedActiveMask_ = 0U;
}

void ParallelRuleScheduler::ResetLegacyArena() noexcept {
    minPulseFloorTsc_ = timingEngine_.NanosecondsToTsc(mask::core::kMinimumPulseFloorNs);
    arena_.nextDeadlineTsc.fill(kNoDeadline);
    arena_.dwellDurationTsc.fill(0ULL);
    arena_.recoveryDurationTsc.fill(0ULL);
    arena_.phase.fill(mask::core::SlotPhase::IDLE);
    arena_.triggerVk.fill(0U);
    arena_.outputVk.fill(0U);
    arena_.activeDispatchedVk.fill(0U);
    arena_.activeDispatchedIsMouse.fill(0U);
    arena_.mode.fill(0U);
    arena_.isMouse.fill(0U);
    arena_.mouseDeltaX.fill(0);
    arena_.mouseDeltaY.fill(0);
    arena_.targetRepeatCount.fill(1U);
    arena_.remainingRepeats.fill(0U);
    arena_.sequenceStepIndex.fill(0U);
    arena_.sequenceStepCount.fill(4U);
    arena_.humanizePct.fill(0U);
    arena_.socdAssertedVk.fill(0U);
    arena_.configuredMask = 0ULL;
    arena_.activeMask     = 0ULL;
    arena_.toggleMask     = 0ULL;
    auxTimedReleases_.fill(AuxTimedRelease{});
    auxTimedActiveMask_ = 0U;
}

bool ParallelRuleScheduler::ConfigureLegacySlot(const mask::core::MacroConfig& cfg) noexcept {
    const size_t slot = cfg.slotIndex;
    if (slot >= mask::core::kMaxMacroSlots) {
        return false;
    }
    const uint64_t bit = (1ULL << slot);
    const bool wasConfigured = (arena_.configuredMask & bit) != 0ULL;
    const bool nowConfigured = cfg.enabled && cfg.triggerVk != 0U;
    const uint8_t newMode = static_cast<uint8_t>((std::min<unsigned>)(cfg.mode, 4U));
    const bool isSocd = static_cast<mask::core::MacroMode>(newMode) == mask::core::MacroMode::SocdPair;

    const bool updateInPlace =
        wasConfigured && nowConfigured && !isSocd &&
        arena_.mode[slot] == newMode &&
        arena_.triggerVk[slot] == static_cast<uint16_t>(cfg.triggerVk & 0xFFU);

    if (!updateInPlace) {
        StopAndReleaseLegacySlot(slot);
        ReleaseLegacySocdSlot(slot);
    }

    if (!nowConfigured) {
        arena_.configuredMask &= ~bit;
        arena_.humanizePct[slot] = 0U;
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

    for (size_t s = 0U; s < mask::core::kMaxSequenceSteps; ++s) {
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
            arena_.sequenceStepIndex[slot] = 0U;
        }
    } else {
        arena_.remainingRepeats[slot]  = 0U;
        arena_.sequenceStepIndex[slot] = 0U;
    }

    arena_.configuredMask |= bit;
    return true;
}

void ParallelRuleScheduler::TriggerLegacyMacroSlot(uint8_t slotIndex, uint64_t currentTsc) noexcept {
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
            if (!isActive) StartLegacySlot(slot, currentTsc);
            else StopAndReleaseLegacySlot(slot);
            break;
        case mask::core::MacroMode::InfiniteToggleLoop:
            if ((arena_.toggleMask & slotBit) != 0ULL) {
                arena_.toggleMask &= ~slotBit;
                if (arena_.phase[slot] != mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE) {
                    StopAndReleaseLegacySlot(slot);
                }
            } else if (!isActive) {
                arena_.toggleMask |= slotBit;
                StartLegacySlot(slot, currentTsc);
            }
            break;
        case mask::core::MacroMode::RepeatNTimes:
            if (isActive) {
                StopAndReleaseLegacySlot(slot);
            } else {
                arena_.remainingRepeats[slot] = arena_.targetRepeatCount[slot];
                StartLegacySlot(slot, currentTsc);
            }
            break;
        case mask::core::MacroMode::Sequence:
            if ((arena_.toggleMask & slotBit) != 0ULL) {
                arena_.toggleMask &= ~slotBit;
                if (arena_.phase[slot] != mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE) {
                    StopAndReleaseLegacySlot(slot);
                }
            } else if (!isActive) {
                arena_.toggleMask |= slotBit;
                arena_.sequenceStepIndex[slot] = 0U;
                StartLegacySlot(slot, currentTsc);
            }
            break;
        default:
            break;
    }
}

void ParallelRuleScheduler::HandleLegacyTriggerTransition(const mask::core::InputTriggerEvent& ev, uint64_t currentTsc) noexcept {
    uint64_t mask = arena_.configuredMask;
    while (mask != 0ULL) {
        const size_t slot = static_cast<size_t>(NextSetBitIndex64(mask));
        mask &= (mask - 1ULL);
        const auto mode = static_cast<mask::core::MacroMode>(arena_.mode[slot]);
        if (mode == mask::core::MacroMode::SocdPair) {
            if (ev.vkCode == arena_.triggerVk[slot] || ev.vkCode == arena_.outputVk[slot]) {
                ResolveLegacySocd(slot, ev.vkCode, ev.isDown);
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
                    if (!isActive) StartLegacySlot(slot, currentTsc);
                } else {
                    StopAndReleaseLegacySlot(slot);
                }
                break;
            case mask::core::MacroMode::InfiniteToggleLoop:
                if (ev.isDown) {
                    if ((arena_.toggleMask & slotBit) != 0ULL) {
                        arena_.toggleMask &= ~slotBit;
                        if (arena_.phase[slot] != mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE) {
                            StopAndReleaseLegacySlot(slot);
                        }
                    } else if (!isActive) {
                        arena_.toggleMask |= slotBit;
                        StartLegacySlot(slot, currentTsc);
                    }
                }
                break;
            case mask::core::MacroMode::RepeatNTimes:
                if (ev.isDown) {
                    if (isActive) {
                        StopAndReleaseLegacySlot(slot);
                    } else {
                        arena_.remainingRepeats[slot] = arena_.targetRepeatCount[slot];
                        StartLegacySlot(slot, currentTsc);
                    }
                }
                break;
            case mask::core::MacroMode::Sequence:
                if (ev.isDown) {
                    if ((arena_.toggleMask & slotBit) != 0ULL) {
                        arena_.toggleMask &= ~slotBit;
                        if (arena_.phase[slot] != mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE) {
                            StopAndReleaseLegacySlot(slot);
                        }
                    } else if (!isActive) {
                        arena_.toggleMask |= slotBit;
                        arena_.sequenceStepIndex[slot] = 0U;
                        StartLegacySlot(slot, currentTsc);
                    }
                }
                break;
            default:
                break;
        }
    }
}

void ParallelRuleScheduler::ResolveLegacySocd(size_t slot, uint16_t changedVk, bool isDown) noexcept {
    const uint16_t primaryVk  = arena_.triggerVk[slot];
    const uint16_t opposingVk = arena_.outputVk[slot];
    if (primaryVk == 0U || opposingVk == 0U || primaryVk == opposingVk) {
        return;
    }
    const uint16_t otherVk = (changedVk == primaryVk) ? opposingVk : primaryVk;
    uint16_t desiredVk = 0U;
    if (isDown) {
        desiredVk = changedVk;
    } else if (IsPhysicallyHeld(otherVk)) {
        desiredVk = otherVk;
    }
    const uint16_t assertedVk = arena_.socdAssertedVk[slot];
    if (desiredVk == assertedVk) {
        return;
    }
    (void)outputHub_.SetSeamlessSwap(kCoordinatorWorkerId, 1U, assertedVk, desiredVk);
    arena_.socdAssertedVk[slot] = desiredVk;
}

void ParallelRuleScheduler::ReleaseLegacyTriggerFollowingSlots() noexcept {
    uint64_t mask = arena_.configuredMask;
    while (mask != 0ULL) {
        const size_t slot = static_cast<size_t>(NextSetBitIndex64(mask));
        mask &= (mask - 1ULL);
        const auto mode = static_cast<mask::core::MacroMode>(arena_.mode[slot]);
        if (mode == mask::core::MacroMode::SocdPair) {
            ReleaseLegacySocdSlot(slot);
        } else if (mode == mask::core::MacroMode::HoldToLoop) {
            StopAndReleaseLegacySlot(slot);
        }
    }
}

void ParallelRuleScheduler::ReleaseLegacySocdSlot(size_t slot) noexcept {
    const uint16_t assertedVk = arena_.socdAssertedVk[slot];
    if (assertedVk != 0U) {
        (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, 1U, assertedVk);
        arena_.socdAssertedVk[slot] = 0U;
    }
}

void ParallelRuleScheduler::SyncLegacyHoldTriggerStates(uint64_t currentTsc, bool allowStart) noexcept {
    uint64_t mask = arena_.configuredMask;
    while (mask != 0ULL) {
        const size_t slot = static_cast<size_t>(NextSetBitIndex64(mask));
        mask &= (mask - 1ULL);
        const auto mode = static_cast<mask::core::MacroMode>(arena_.mode[slot]);
        if (mode == mask::core::MacroMode::SocdPair) {
            const uint16_t assertedVk = arena_.socdAssertedVk[slot];
            if (assertedVk != 0U && !IsPhysicallyHeld(assertedVk)) {
                ResolveLegacySocd(slot, assertedVk, false);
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
                StartLegacySlot(slot, currentTsc);
            }
        } else if (isActive && arena_.phase[slot] != mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE) {
            StopAndReleaseLegacySlot(slot);
        }
    }
}

void ParallelRuleScheduler::AdvanceLegacySlotStateMachine(size_t slot, uint64_t currentTsc) noexcept {
    const uint64_t targetTsc = arena_.nextDeadlineTsc[slot];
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
                StopAndReleaseLegacySlot(slot);
                return;
            }
            if (mode == mask::core::MacroMode::Sequence) {
                const uint8_t count = (std::max<uint8_t>)(1U, arena_.sequenceStepCount[slot]);
                const uint8_t stepIdx = static_cast<uint8_t>(arena_.sequenceStepIndex[slot] % count);
                const uint64_t gapTsc = arena_.sequenceSteps[slot][stepIdx].recoveryTsc;
                if (gapTsc == 0ULL) {
                    arena_.sequenceStepIndex[slot] = static_cast<uint8_t>((stepIdx + 1U) % count);
                    EnterLegacyPressPhase(slot, targetTsc, currentTsc, true);
                    return;
                }
                ReleaseLegacySlotOutput(slot);
                const uint64_t jGap = ApplyUniformJitterTsc(gapTsc, arena_.humanizePct[slot], coordPrngState_);
                arena_.phase[slot] = mask::core::SlotPhase::PHASE_2_RECOVERY_WAIT;
                arena_.nextDeadlineTsc[slot] = NextLegacyDeadline(targetTsc, currentTsc, jGap);
                return;
            }
            ReleaseLegacySlotOutput(slot);
            const uint64_t jRec = ApplyUniformJitterTsc(arena_.recoveryDurationTsc[slot], arena_.humanizePct[slot], coordPrngState_);
            arena_.phase[slot] = mask::core::SlotPhase::PHASE_2_RECOVERY_WAIT;
            arena_.nextDeadlineTsc[slot] = NextLegacyDeadline(targetTsc, currentTsc, jRec);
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
                EnterLegacyPressPhase(slot, targetTsc, currentTsc, false);
            } else {
                StopAndReleaseLegacySlot(slot);
            }
            return;
        }

        default:
            StopAndReleaseLegacySlot(slot);
            return;
    }
}

void ParallelRuleScheduler::StartLegacySlot(size_t slot, uint64_t currentTsc) noexcept {
    arena_.activeMask |= (1ULL << slot);
    EnterLegacyPressPhase(slot, kNoDeadline, currentTsc, false);
}

void ParallelRuleScheduler::EnterLegacyPressPhase(size_t slot, uint64_t previousTargetTsc, uint64_t currentTsc, bool seamless) noexcept {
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
            ReleaseLegacySlotOutput(slot);
        }
        (void)outputHub_.SetKeyDown(kCoordinatorWorkerId, 1U, outVk);
        if (dx != 0 || dy != 0) {
            (void)outputHub_.SetMouseDelta(kCoordinatorWorkerId, 1U, dx, dy);
        }
        arena_.activeDispatchedVk[slot]      = 0U;
        arena_.activeDispatchedIsMouse[slot] = 0U;
    } else if (heldVk != 0U) {
        (void)outputHub_.SetSeamlessSwap(kCoordinatorWorkerId, 1U, heldVk, outVk);
        if (dx != 0 || dy != 0) {
            (void)outputHub_.SetMouseDelta(kCoordinatorWorkerId, 1U, dx, dy);
        }
        arena_.activeDispatchedVk[slot]      = outVk;
        arena_.activeDispatchedIsMouse[slot] = outIsMouse;
    } else {
        if (outVk != 0U) {
            (void)outputHub_.SetKeyDown(kCoordinatorWorkerId, 1U, outVk);
        }
        if (dx != 0 || dy != 0) {
            (void)outputHub_.SetMouseDelta(kCoordinatorWorkerId, 1U, dx, dy);
        }
        arena_.activeDispatchedVk[slot]      = outVk;
        arena_.activeDispatchedIsMouse[slot] = (outVk != 0U) ? outIsMouse : uint8_t{0};
    }

    const uint64_t jDwell = ApplyUniformJitterTsc(dwellTsc, arena_.humanizePct[slot], coordPrngState_);
    arena_.phase[slot] = mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE;
    arena_.nextDeadlineTsc[slot] = NextLegacyDeadline(previousTargetTsc, currentTsc, jDwell);
}

void ParallelRuleScheduler::ReleaseLegacySlotOutput(size_t slot) noexcept {
    const uint16_t outVk = arena_.activeDispatchedVk[slot];
    if (outVk == 0U) {
        return;
    }
    if (!mask::input::InputDispatcher::IsWheelVirtualKey(outVk)) {
        (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, 1U, outVk);
    }
    arena_.activeDispatchedVk[slot]      = 0U;
    arena_.activeDispatchedIsMouse[slot] = 0U;
}

void ParallelRuleScheduler::StopAndReleaseLegacySlot(size_t slot) noexcept {
    ReleaseLegacySlotOutput(slot);
    const uint64_t bit = (1ULL << slot);
    arena_.activeMask &= ~bit;
    arena_.toggleMask &= ~bit;
    arena_.phase[slot] = mask::core::SlotPhase::IDLE;
    arena_.nextDeadlineTsc[slot] = kNoDeadline;
}

void ParallelRuleScheduler::EmitBridgeCommand(
    const CompiledRuleSnapshot& snap,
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
    cmd.snapshotGen     = snap.generation;
    cmd.profileIdRef    = act.profileIdRef;
    cmd.resourceIndex   = (kind == RuntimeBridgeKind::RadialMenu) ? act.radialMenuIndex : act.commandIndex;

    (void)bridgeQueue_.try_push(cmd);
    if (const auto cb = bridgeCallback_.load(std::memory_order_acquire)) {
        cb(cmd);
    }
}

void ParallelRuleScheduler::PushInspectorTelemetry(
    const CompiledRuleSnapshot* snap,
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
    if (snap != nullptr && matchedRuleIdx >= 0 &&
        static_cast<uint32_t>(matchedRuleIdx) < snap->rules.size()) {
        const auto nameSv = snap->GetString(snap->rules[static_cast<size_t>(matchedRuleIdx)].nameRef);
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
//  Self-Test (6 Core Parallel Scheduler Invariants)
// =====================================================================================

bool ParallelRuleScheduler::RunParallelSchedulerSelfTest() noexcept {
    using namespace mask::rules;
    using namespace mask::core;

    auto& transport = mask::hid::NativeHidTransport::Instance();
    if (!transport.InitializeLoopbackBench(false)) {
        std::printf("  [RunParallelSchedulerSelfTest FAIL] loopback init\n");
        return false;
    }

    auto st     = std::make_unique<EngineSharedState>();
    auto te     = std::make_unique<mask::timing::TimingEngine>();
    auto hub    = std::make_unique<mask::hid::ParallelOutputHub>(*st, *te);
    auto sched  = std::make_unique<ParallelRuleScheduler>(*st, *te, *hub);

    st->benchDryRunOutput.store(false, std::memory_order_release);
    st->simulateOnly.store(false, std::memory_order_release);
    hub->Start();
    sched->Start();

    auto fail = [&](const char* msg) noexcept -> bool {
        std::printf("  [RunParallelSchedulerSelfTest FAIL] %s\n", msg);
        sched->Shutdown();
        hub->Shutdown();
        transport.Shutdown(false);
        return false;
    };

    auto pushKey = [&](uint16_t vk, bool down, uint64_t tsc) {
        st->physicalKeyState[vk & 0xFFU].store(down ? 1U : 0U, std::memory_order_release);
        (void)st->inputEventQueue.try_push(InputTriggerEvent{tsc, vk, down, {}});
    };

    auto waitUntilIdle = [&](uint32_t timeoutMs) -> bool {
        const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
        while (sched->GetActiveWorkerCount() > 0U) {
            if (GetTickCount64() >= deadline) {
                return false;
            }
            Sleep(1U);
        }
        return true;
    };

    // ---- 1. 4 Parallel Rules on 1 Trigger VK -----------------------------------------
    {
        RuleProfile prof{};
        prof.EnsureBaseLayer();
        const uint16_t outKeys[4]{'1', '2', '3', '4'};
        for (int i = 0; i < 4; ++i) {
            RuleChain rc{};
            rc.enabled = true;
            rc.trigger.vkCode = 'Q';
            rc.trigger.mode = TriggerMode::Tap;
            ActionNode ka{};
            ka.kind = ActionNodeKind::KeyAction;
            ka.keyAction.mode = KeyActionMode::Tap;
            ka.keyAction.vkCode = outKeys[i];
            ka.keyAction.downMs = 30.0;
            ka.keyAction.upMs   = 1.0; // non-zero upMs ensures worker-thread path for 4-worker concurrency test
            rc.actions.push_back(ka);
            prof.rules.push_back(rc);
        }

        sched->SetCompiledSnapshot(RuleCompiler::Compile(prof));
        const uint64_t t0 = te->ReadTsc();
        pushKey('Q', true, t0);
        sched->CoordinatorTick(t0);

        if (sched->GetActiveWorkerCount() != 4U || (sched->GetActiveRuleMask() & 0xFULL) != 0xFULL) {
            return fail("1a. 4 parallel rules launch");
        }
        Sleep(8U);
        if (!hub->FlushAndDrainForTest(500U)) {
            return fail("1b. hub drain during hold");
        }
        for (uint16_t k : outKeys) {
            if (st->syntheticHeldState[k].load(std::memory_order_acquire) != 1U) {
                return fail("1c. all 4 outputs active simultaneously");
            }
        }
        pushKey('Q', false, te->ReadTsc());
        sched->CoordinatorTick(te->ReadTsc());
        if (!waitUntilIdle(500U) || !hub->FlushAndDrainForTest(500U)) {
            return fail("1d. 4 parallel rules completion");
        }
        for (uint16_t k : outKeys) {
            if (st->syntheticHeldState[k].load(std::memory_order_acquire) != 0U) {
                return fail("1e. all 4 outputs released");
            }
        }
    }

    // ---- 2. Composite Hold + ROI Rising-Edge Arming & Falling-Edge Cancel ------------
    {
        RuleProfile prof{};
        prof.EnsureBaseLayer();

        // Rule 0: Hold VK_XBUTTON2 + ScreenRoi -> Tap 'F' (25ms) + Inc "roi_fires"
        RuleChain rTap = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
        rTap.enabled = true;
        rTap.settings.cooldownMs = 0U;
        rTap.trigger.type = TriggerType::MouseButton;
        rTap.trigger.vkCode = VK_XBUTTON2;
        rTap.trigger.mode = TriggerMode::Hold;
        rTap.conditions.nodes[0].screenRoi.persistenceFrames = 1U;
        rTap.actions.clear();
        ActionNode incF{};
        incF.kind = ActionNodeKind::SetVar;
        incF.setVar.name = "roi_fires";
        incF.setVar.op   = SetVarOp::Inc;
        incF.setVar.value = 1.0;
        ActionNode tapF{};
        tapF.kind = ActionNodeKind::KeyAction;
        tapF.keyAction.mode   = KeyActionMode::Tap;
        tapF.keyAction.vkCode = 'F';
        tapF.keyAction.downMs = 25.0;
        tapF.keyAction.upMs   = 0.0;
        rTap.actions = {incF, tapF};

        // Rule 1: Hold VK_XBUTTON1 + ScreenRoi -> HoldWhileHeld 'G' (cancels on ROI false)
        RuleChain rHold = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
        rHold.enabled = true;
        rHold.trigger.type = TriggerType::MouseButton;
        rHold.trigger.vkCode = VK_XBUTTON1;
        rHold.trigger.mode = TriggerMode::Hold;
        rHold.settings.releaseToAbort = true;
        rHold.actions.clear();
        ActionNode holdG{};
        holdG.kind = ActionNodeKind::KeyAction;
        holdG.keyAction.mode   = KeyActionMode::HoldWhileHeld;
        holdG.keyAction.vkCode = 'G';
        rHold.actions = {holdG};

        prof.rules = {rTap, rHold};
        const auto snap = RuleCompiler::Compile(prof);
        CompiledSnapshotHolder holder;
        holder.PublishSnapshot(snap, st.get());
        sched->SetSnapshotHolder(&holder);
        const uint16_t roiSlot = snap->FindVarSlot("roi_fires");

        // Press XBUTTON2 while ROI 0 is false -> armed, must NOT fire yet
        pushKey(VK_XBUTTON2, true, te->ReadTsc());
        sched->CoordinatorTick(te->ReadTsc());
        if (sched->GetVarValue(roiSlot) != 0LL || sched->GetActiveWorkerCount() != 0U) {
            return fail("2a. Hold+ROI armed wait");
        }

        // Rising edge ROI 0 -> fires once
        sched->SetScreenRoiMatched(0U, true);
        sched->EvaluateDynamicAndTimers(te->ReadTsc());
        Sleep(4U);
        if (sched->GetVarValue(roiSlot) != 1LL || sched->GetActiveWorkerCount() != 1U) {
            return fail("2b. Hold+ROI rising edge");
        }
        // Repeated tick while worker is STILL running must NOT level-restart
        sched->EvaluateDynamicAndTimers(te->ReadTsc());
        if (sched->GetVarValue(roiSlot) != 1LL) {
            return fail("2c. no level-restart while active");
        }
        // Wait for tap to finish while still held + ROI true -> held-true completion re-fires!
        if (!waitUntilIdle(300U)) {
            return fail("2d. Hold+ROI tap finish");
        }
        sched->EvaluateDynamicAndTimers(te->ReadTsc());
        Sleep(4U);
        if (sched->GetVarValue(roiSlot) != 2LL) {
            return fail("2e. held-true completion re-fire");
        }
        pushKey(VK_XBUTTON2, false, te->ReadTsc());
        sched->CoordinatorTick(te->ReadTsc());
        if (!waitUntilIdle(300U)) {
            return fail("2f. XBUTTON2 release");
        }

        // Falling edge cancel on HoldWhileHeld + ROI 1
        sched->SetScreenRoiMatched(1U, true);
        pushKey(VK_XBUTTON1, true, te->ReadTsc());
        sched->CoordinatorTick(te->ReadTsc());
        Sleep(5U);
        if (!hub->FlushAndDrainForTest(500U) ||
            sched->GetActiveWorkerCount() != 1U ||
            st->syntheticHeldState['G'].load(std::memory_order_acquire) != 1U) {
            return fail("2g. HoldWhileHeld+ROI start");
        }
        sched->SetScreenRoiMatched(1U, false);
        sched->EvaluateDynamicAndTimers(te->ReadTsc());
        if (!waitUntilIdle(300U) || !hub->FlushAndDrainForTest(500U) ||
            st->syntheticHeldState['G'].load(std::memory_order_acquire) != 0U) {
            return fail("2h. HoldWhileHeld+ROI falling-edge cancel");
        }
        pushKey(VK_XBUTTON1, false, te->ReadTsc());
        sched->CoordinatorTick(te->ReadTsc());
        sched->SetScreenRoiMatched(0U, false);
        sched->SetScreenRoiMatched(1U, false);
        sched->SetSnapshotHolder(nullptr);
    }

    // ---- 3. All 5 Re-Trigger Policies (Ignore / Restart / Queue / Cancel / Parallel) --
    {
        RuleProfile prof{};
        prof.EnsureBaseLayer();

        auto waitVar = [&](uint16_t slot, int64_t expected, uint32_t timeoutMs) -> bool {
            const ULONGLONG dl = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
            while (sched->GetVarValue(slot) != expected) {
                if (GetTickCount64() >= dl) {
                    return false;
                }
                Sleep(1U);
            }
            return true;
        };

        auto makePolicyRule = [](uint16_t vk, ConcurrencyPolicy cp, const char* varName, uint8_t maxPar = 4U) {
            RuleChain rc{};
            rc.enabled = true;
            rc.settings.concurrency = cp;
            rc.settings.maxParallelInstances = maxPar;
            rc.trigger.vkCode = vk;
            rc.trigger.mode   = TriggerMode::Tap;
            ActionNode inc{};
            inc.kind = ActionNodeKind::SetVar;
            inc.setVar.name  = varName;
            inc.setVar.op    = SetVarOp::Inc;
            inc.setVar.value = 1.0;
            ActionNode w{};
            w.kind = ActionNodeKind::Wait;
            w.wait.waitMs = 50.0;
            rc.actions = {inc, w};
            return rc;
        };

        prof.rules = {
            makePolicyRule('I', ConcurrencyPolicy::Ignore,   "cnt_i"),
            makePolicyRule('R', ConcurrencyPolicy::Restart,  "cnt_r"),
            makePolicyRule('W', ConcurrencyPolicy::Queue,    "cnt_w"),
            makePolicyRule('C', ConcurrencyPolicy::Cancel,   "cnt_c"),
            makePolicyRule('P', ConcurrencyPolicy::Parallel, "cnt_p", 3U)
        };
        const auto snap = RuleCompiler::Compile(prof);
        sched->SetCompiledSnapshot(snap);

        const uint16_t vI = snap->FindVarSlot("cnt_i");
        const uint16_t vR = snap->FindVarSlot("cnt_r");
        const uint16_t vW = snap->FindVarSlot("cnt_w");
        const uint16_t vC = snap->FindVarSlot("cnt_c");
        const uint16_t vP = snap->FindVarSlot("cnt_p");

        const int64_t bI = sched->GetVarValue(vI);
        const int64_t bR = sched->GetVarValue(vR);
        const int64_t bW = sched->GetVarValue(vW);
        const int64_t bC = sched->GetVarValue(vC);
        const int64_t bP = sched->GetVarValue(vP);

        // Ignore
        pushKey('I', true, te->ReadTsc()); sched->CoordinatorTick(te->ReadTsc());
        Sleep(4U);
        pushKey('I', true, te->ReadTsc()); sched->CoordinatorTick(te->ReadTsc());
        if (!waitVar(vI, bI + 1LL, 50U) || sched->GetActiveWorkerCount() != 1U) {
            return fail("3a. policy Ignore");
        }
        if (!waitUntilIdle(300U)) return fail("3a. wait");

        // Restart
        pushKey('R', true, te->ReadTsc()); sched->CoordinatorTick(te->ReadTsc());
        if (!waitVar(vR, bR + 1LL, 50U)) return fail("3b. policy Restart 1");
        pushKey('R', true, te->ReadTsc()); sched->CoordinatorTick(te->ReadTsc());
        if (!waitVar(vR, bR + 2LL, 50U) || sched->GetActiveWorkerCount() != 1U) {
            return fail("3b. policy Restart");
        }
        if (!waitUntilIdle(300U)) return fail("3b. wait");

        // Queue (1-deep: 3 triggers -> 2 runs total)
        pushKey('W', true, te->ReadTsc()); sched->CoordinatorTick(te->ReadTsc());
        if (!waitVar(vW, bW + 1LL, 50U)) return fail("3c. policy Queue initial");
        pushKey('W', true, te->ReadTsc()); sched->CoordinatorTick(te->ReadTsc());
        pushKey('W', true, te->ReadTsc()); sched->CoordinatorTick(te->ReadTsc());
        if (sched->GetVarValue(vW) != bW + 1LL) {
            return fail("3c. policy Queue before finish");
        }
        if (!waitUntilIdle(400U) || sched->GetVarValue(vW) != bW + 2LL) {
            return fail("3c. policy Queue 1-deep");
        }

        // Cancel
        pushKey('C', true, te->ReadTsc()); sched->CoordinatorTick(te->ReadTsc());
        if (!waitVar(vC, bC + 1LL, 50U) || sched->GetActiveWorkerCount() != 1U) return fail("3d. policy Cancel start");
        pushKey('C', true, te->ReadTsc()); sched->CoordinatorTick(te->ReadTsc());
        if (!waitUntilIdle(100U) || sched->GetVarValue(vC) != bC + 1LL) {
            return fail("3d. policy Cancel stop");
        }

        // Parallel capped at maxParallelInstances = 3
        for (int k = 0; k < 5; ++k) {
            pushKey('P', true, te->ReadTsc());
            sched->CoordinatorTick(te->ReadTsc());
        }
        if (sched->GetActiveWorkerCount() != 3U || !waitVar(vP, bP + 3LL, 50U)) {
            return fail("3e. policy Parallel maxParallelInstances");
        }
        if (!waitUntilIdle(300U)) return fail("3e. wait");
    }

    // ---- 4. Absolute __rdtscp() Phase-Locked Timing Accuracy + <1us Abort ----------
    {
        RuleProfile prof{};
        prof.EnsureBaseLayer();

        // 10 sequential Tap steps of (2ms down + 2ms up) = 40ms total phase-locked
        RuleChain paced{};
        paced.enabled = true;
        paced.trigger.vkCode = 'T';
        paced.trigger.mode   = TriggerMode::Tap;
        for (int i = 0; i < 10; ++i) {
            ActionNode ka{};
            ka.kind = ActionNodeKind::KeyAction;
            ka.keyAction.mode   = KeyActionMode::Tap;
            ka.keyAction.vkCode = 'K';
            ka.keyAction.downMs = 2.0;
            ka.keyAction.upMs   = 2.0;
            paced.actions.push_back(ka);
        }

        // Long 500ms wait rule to verify instant cancel abort
        RuleChain longWait{};
        longWait.enabled = true;
        longWait.trigger.vkCode = 'L';
        longWait.trigger.mode   = TriggerMode::Tap;
        ActionNode wn{};
        wn.kind = ActionNodeKind::Wait;
        wn.wait.waitMs = 500.0;
        longWait.actions.push_back(wn);

        prof.rules = {paced, longWait};
        sched->SetCompiledSnapshot(RuleCompiler::Compile(prof));

        const uint64_t tStart = te->ReadTsc();
        pushKey('T', true, tStart);
        sched->CoordinatorTick(tStart);
        if (!waitUntilIdle(500U)) {
            return fail("4a. phase-locked finish");
        }
        const uint64_t tEnd = te->ReadTsc();
        const double elapsedMs = te->TscToMilliseconds(tEnd - tStart);
        if (elapsedMs < 36.0 || elapsedMs > 65.0) {
            return fail("4b. phase-locked elapsed accuracy");
        }

        // Instant abort of 500ms wait
        pushKey('L', true, te->ReadTsc());
        sched->CoordinatorTick(te->ReadTsc());
        Sleep(5U);
        if (sched->GetActiveWorkerCount() != 1U) {
            return fail("4c. long wait active");
        }
        const uint64_t abortT0 = te->ReadTsc();
        sched->AbortAllWorkers();
        const double abortMs = te->TscToMilliseconds(te->ReadTsc() - abortT0);
        if (sched->GetActiveWorkerCount() != 0U || abortMs > 15.0) {
            return fail("4d. fast cancel abort");
        }
    }

    // ---- 5. appOverrideExe Foreground Exe Filtering ----------------------------------
    {
        RuleProfile prof{};
        prof.EnsureBaseLayer();
        RuleChain appRule{};
        appRule.enabled = true;
        appRule.settings.appOverrideExe = "Valorant.exe";
        appRule.trigger.vkCode = 'E';
        appRule.trigger.mode   = TriggerMode::Tap;
        ActionNode sv{};
        sv.kind = ActionNodeKind::SetVar;
        sv.setVar.name  = "app_ok";
        sv.setVar.op    = SetVarOp::Inc;
        sv.setVar.value = 1.0;
        appRule.actions.push_back(sv);
        prof.rules.push_back(appRule);

        const auto snap = RuleCompiler::Compile(prof);
        sched->SetCompiledSnapshot(snap);
        const uint16_t slot = snap->FindVarSlot("app_ok");
        const int64_t baseApp = sched->GetVarValue(slot);

        st->SetForegroundExeLower("notepad.exe");
        pushKey('E', true, te->ReadTsc());
        sched->CoordinatorTick(te->ReadTsc());
        (void)waitUntilIdle(100U);
        if (sched->GetVarValue(slot) != baseApp) {
            return fail("5a. appOverrideExe mismatch");
        }

        st->SetForegroundExeLower("VALORANT.exe");
        pushKey('E', true, te->ReadTsc());
        sched->CoordinatorTick(te->ReadTsc());
        if (!waitUntilIdle(200U) || sched->GetVarValue(slot) != baseApp + 1LL) {
            return fail("5b. appOverrideExe match");
        }
    }

    // ---- 6. Local-Only Jitter (Chain Jitter Ignored, Local Node Override Honored) ----
    {
        RuleProfile prof{};
        prof.EnsureBaseLayer();
        RuleChain jRule{};
        jRule.enabled = true;
        jRule.settings.jitter = JitterConfig{JitterMode::Uniform, 45U}; // deprecated chain jitter
        jRule.trigger.vkCode = 'J';
        jRule.trigger.mode   = TriggerMode::Tap;

        ActionNode wExact{};
        wExact.kind = ActionNodeKind::Wait;
        wExact.wait.waitMs = 5.0;

        ActionNode wLocal{};
        wLocal.kind = ActionNodeKind::Wait;
        wLocal.wait.waitMs = 5.0;
        wLocal.wait.jitterOverride = JitterConfig{JitterMode::Gaussian, 30U};

        jRule.actions = {wExact, wLocal};
        prof.rules.push_back(jRule);

        const auto snap = RuleCompiler::Compile(prof);
        if (!snap || snap->rules.size() != 1U || snap->actions.size() != 2U) {
            return fail("6a. local jitter compile");
        }
        const auto& cr  = snap->rules[0];
        const auto& ca0 = snap->actions[0];
        const auto& ca1 = snap->actions[1];
        if (cr.jitterMode != JitterMode::Exact || cr.jitterPct != 0U ||
            ca0.hasJitterOverride ||
            ca0.effectiveJitterMode != static_cast<uint8_t>(JitterMode::Exact) ||
            ca0.effectiveJitterPct != 0U ||
            !ca1.hasJitterOverride ||
            ca1.effectiveJitterMode != static_cast<uint8_t>(JitterMode::Gaussian) ||
            ca1.effectiveJitterPct != 30U) {
            return fail("6b. local jitter fields");
        }

        uint64_t rng = 0x123456789ABCDEF0ULL;
        const uint64_t baseNs  = 10'000'000ULL;
        const uint64_t baseTsc = te->NanosecondsToTsc(baseNs);
        double sumSqU = 0.0;
        double sumSqG = 0.0;
        for (int i = 0; i < 1024; ++i) {
            const uint64_t ex = sched->ApplyJitterAndSpeedTsc(baseNs, 1.0f, JitterMode::Exact, 45U, rng);
            if (ex != baseTsc) {
                return fail("6c. exact jitter");
            }
            const uint64_t u = sched->ApplyJitterAndSpeedTsc(baseNs, 1.0f, JitterMode::Uniform, 30U, rng);
            const uint64_t g = sched->ApplyJitterAndSpeedTsc(baseNs, 1.0f, JitterMode::Gaussian, 30U, rng);
            const double du = static_cast<double>(u) - static_cast<double>(baseTsc);
            const double dg = static_cast<double>(g) - static_cast<double>(baseTsc);
            sumSqU += du * du;
            sumSqG += dg * dg;
        }
        if (!(sumSqG < sumSqU * 0.6)) {
            return fail("6d. gaussian vs uniform variance");
        }
    }

    // ---- 7. AlwaysActive+ROI, Toggle+ROI & Hold+ROI Hot-Swap --------------------------
    {
        // 7a. AlwaysActive + ScreenRoi rising edge via PublishScreenRoiStates + EvaluateDynamicAndTimers
        {
            RuleProfile prof{};
            prof.EnsureBaseLayer();

            RuleChain alwaysRoi = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
            alwaysRoi.enabled = true;
            alwaysRoi.settings.cooldownMs = 0U;
            alwaysRoi.trigger.type = TriggerType::AlwaysActive;
            alwaysRoi.trigger.mode = TriggerMode::Tap; // verify RuleCompiler::Compile normalizes to AlwaysActive
            alwaysRoi.conditions.nodes[0].screenRoi.persistenceFrames = 1U;
            alwaysRoi.actions.clear();
            ActionNode incAlways{};
            incAlways.kind = ActionNodeKind::SetVar;
            incAlways.setVar.name  = "always_roi_fires";
            incAlways.setVar.op    = SetVarOp::Inc;
            incAlways.setVar.value = 1.0;
            ActionNode tapH{};
            tapH.kind = ActionNodeKind::KeyAction;
            tapH.keyAction.mode   = KeyActionMode::Tap;
            tapH.keyAction.vkCode = 'H';
            tapH.keyAction.downMs = 20.0;
            tapH.keyAction.upMs   = 0.0;
            alwaysRoi.actions = {incAlways, tapH};
            prof.rules = {alwaysRoi};

            const auto snap = RuleCompiler::Compile(prof, 200ULL);
            if (!snap || snap->rules.size() != 1U ||
                snap->rules[0].triggerMode != TriggerMode::AlwaysActive ||
                snap->rules[0].triggerType != TriggerType::AlwaysActive) {
                return fail("7a0. AlwaysActive compile normalization");
            }

            CompiledSnapshotHolder holder;
            holder.PublishSnapshot(snap, st.get());
            sched->SetSnapshotHolder(&holder);
            sched->SyncSnapshotAtTickBoundary();
            const uint16_t alwaysSlot = snap->FindVarSlot("always_roi_fires");
            const int64_t  baseAlways = sched->GetVarValue(alwaysSlot);

            const uint64_t zeroBits[4]{0ULL, 0ULL, 0ULL, 0ULL};
            holder.PublishScreenRoiStates(snap->generation, zeroBits, 4U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            if (sched->GetVarValue(alwaysSlot) != baseAlways || sched->GetActiveWorkerCount() != 0U) {
                return fail("7a1. AlwaysActive+ROI idle while ROI=false");
            }

            const uint64_t roi0Bits[4]{1ULL, 0ULL, 0ULL, 0ULL};
            holder.PublishScreenRoiStates(snap->generation, roi0Bits, 4U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            Sleep(4U);
            if (sched->GetVarValue(alwaysSlot) != baseAlways + 1LL) {
                return fail("7a2. AlwaysActive+ROI rising edge fire");
            }

            holder.PublishScreenRoiStates(snap->generation, zeroBits, 4U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            if (!waitUntilIdle(300U)) {
                return fail("7a3. AlwaysActive+ROI settle");
            }
            sched->SetSnapshotHolder(nullptr);
        }

        // 7b. Toggle + ScreenRoi (toggle ON while ROI=false -> wait -> ROI=true fires -> toggle OFF stops)
        {
            RuleProfile prof{};
            prof.EnsureBaseLayer();

            RuleChain togRoi = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
            togRoi.enabled = true;
            togRoi.settings.cooldownMs = 0U;
            togRoi.settings.releaseToAbort = true;
            togRoi.trigger.type   = TriggerType::Key;
            togRoi.trigger.vkCode = 'M';
            togRoi.trigger.mode   = TriggerMode::Toggle;
            togRoi.conditions.nodes[0].screenRoi.persistenceFrames = 1U;
            togRoi.actions.clear();
            ActionNode incTog{};
            incTog.kind = ActionNodeKind::SetVar;
            incTog.setVar.name  = "toggle_roi_fires";
            incTog.setVar.op    = SetVarOp::Inc;
            incTog.setVar.value = 1.0;
            ActionNode holdN{};
            holdN.kind = ActionNodeKind::KeyAction;
            holdN.keyAction.mode   = KeyActionMode::HoldWhileHeld;
            holdN.keyAction.vkCode = 'N';
            togRoi.actions = {incTog, holdN};
            prof.rules = {togRoi};

            const auto snap = RuleCompiler::Compile(prof, 201ULL);
            CompiledSnapshotHolder holder;
            holder.PublishSnapshot(snap, st.get());
            sched->SetSnapshotHolder(&holder);
            sched->SyncSnapshotAtTickBoundary();
            const uint16_t togSlot = snap->FindVarSlot("toggle_roi_fires");
            const int64_t  baseTog = sched->GetVarValue(togSlot);

            const uint64_t zeroBits[4]{0ULL, 0ULL, 0ULL, 0ULL};
            holder.PublishScreenRoiStates(snap->generation, zeroBits, 4U);

            // Toggle ON while ROI=false, then release toggle key
            pushKey('M', true, te->ReadTsc());
            sched->CoordinatorTick(te->ReadTsc());
            pushKey('M', false, te->ReadTsc());
            sched->CoordinatorTick(te->ReadTsc());
            Sleep(3U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            if (sched->GetVarValue(togSlot) != baseTog || sched->GetActiveWorkerCount() != 0U) {
                return fail("7b1. Toggle+ROI armed while ROI=false");
            }

            // ROI=true -> fires and holds 'N' even though 'M' is released
            const uint64_t roi0Bits[4]{1ULL, 0ULL, 0ULL, 0ULL};
            holder.PublishScreenRoiStates(snap->generation, roi0Bits, 4U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            Sleep(5U);
            if (!hub->FlushAndDrainForTest(500U) ||
                sched->GetVarValue(togSlot) != baseTog + 1LL ||
                sched->GetActiveWorkerCount() != 1U ||
                st->syntheticHeldState['N'].load(std::memory_order_acquire) != 1U) {
                return fail("7b2. Toggle+ROI fires on ROI=true");
            }

            // Toggle OFF -> stops worker and releases 'N'
            pushKey('M', true, te->ReadTsc());
            sched->CoordinatorTick(te->ReadTsc());
            pushKey('M', false, te->ReadTsc());
            sched->CoordinatorTick(te->ReadTsc());
            if (!waitUntilIdle(300U) || !hub->FlushAndDrainForTest(500U) ||
                st->syntheticHeldState['N'].load(std::memory_order_acquire) != 0U) {
                return fail("7b3. Toggle+ROI stops on toggle OFF");
            }

            // Subsequent ticks while ROI=true must not re-fire once toggled OFF
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            if (sched->GetVarValue(togSlot) != baseTog + 1LL || sched->GetActiveWorkerCount() != 0U) {
                return fail("7b4. Toggle+ROI stays off");
            }
            sched->SetSnapshotHolder(nullptr);
        }

        // 7c. Hold + ScreenRoi across snapshot hot-swap and falling edge release
        {
            RuleProfile prof{};
            prof.EnsureBaseLayer();

            RuleChain holdRoi = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
            holdRoi.enabled = true;
            holdRoi.settings.cooldownMs = 0U;
            holdRoi.settings.releaseToAbort = true;
            holdRoi.trigger.type   = TriggerType::MouseButton;
            holdRoi.trigger.vkCode = VK_XBUTTON2;
            holdRoi.trigger.mode   = TriggerMode::Hold;
            holdRoi.conditions.nodes[0].screenRoi.persistenceFrames = 1U;
            holdRoi.actions.clear();
            ActionNode incHold{};
            incHold.kind = ActionNodeKind::SetVar;
            incHold.setVar.name  = "hold_hotswap_fires";
            incHold.setVar.op    = SetVarOp::Inc;
            incHold.setVar.value = 1.0;
            ActionNode holdB{};
            holdB.kind = ActionNodeKind::KeyAction;
            holdB.keyAction.mode   = KeyActionMode::HoldWhileHeld;
            holdB.keyAction.vkCode = 'B';
            holdRoi.actions = {incHold, holdB};
            prof.rules = {holdRoi};

            const auto snap1 = RuleCompiler::Compile(prof, 202ULL);
            const auto snap2 = RuleCompiler::Compile(prof, 203ULL);
            CompiledSnapshotHolder holder;
            holder.PublishSnapshot(snap1, st.get());
            sched->SetSnapshotHolder(&holder);
            sched->SyncSnapshotAtTickBoundary();
            const uint16_t holdSlot = snap1->FindVarSlot("hold_hotswap_fires");
            const int64_t  baseHold = sched->GetVarValue(holdSlot);

            const uint64_t zeroBits[4]{0ULL, 0ULL, 0ULL, 0ULL};
            holder.PublishScreenRoiStates(snap1->generation, zeroBits, 4U);

            // Press and hold XBUTTON2 while ROI=false
            pushKey(VK_XBUTTON2, true, te->ReadTsc());
            sched->CoordinatorTick(te->ReadTsc());
            if (sched->GetVarValue(holdSlot) != baseHold || sched->GetActiveWorkerCount() != 0U) {
                return fail("7c1. Hold+ROI armed before hot-swap");
            }

            // Hot-swap snapshot while XBUTTON2 stays physically held
            holder.PublishSnapshot(snap2, st.get());
            sched->SyncSnapshotAtTickBoundary();

            const uint64_t roi0Bits[4]{1ULL, 0ULL, 0ULL, 0ULL};
            holder.PublishScreenRoiStates(snap2->generation, roi0Bits, 4U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            Sleep(5U);
            if (!hub->FlushAndDrainForTest(500U) ||
                sched->GetVarValue(holdSlot) != baseHold + 1LL ||
                sched->GetActiveWorkerCount() != 1U ||
                st->syntheticHeldState['B'].load(std::memory_order_acquire) != 1U) {
                return fail("7c2. Hold+ROI fires after snapshot hot-swap");
            }

            // Falling edge on ROI cancels HoldWhileHeld
            holder.PublishScreenRoiStates(snap2->generation, zeroBits, 4U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            if (!waitUntilIdle(300U) || !hub->FlushAndDrainForTest(500U) ||
                st->syntheticHeldState['B'].load(std::memory_order_acquire) != 0U) {
                return fail("7c3. Hold+ROI falling edge release");
            }

            pushKey(VK_XBUTTON2, false, te->ReadTsc());
            sched->CoordinatorTick(te->ReadTsc());
            sched->SetSnapshotHolder(nullptr);
        }

        // 7d. Zero-Worker-Hop Atomic Single-Tap Dispatch (ScreenTriggerBot 1-action Tap LMB)
        {
            RuleProfile prof{};
            prof.EnsureBaseLayer();

            RuleChain atomicBot = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
            if (atomicBot.conditions.nodes.empty() ||
                atomicBot.conditions.nodes[0].screenRoi.radiusPx != 0U ||
                atomicBot.conditions.nodes[0].screenRoi.reactionDelayMs != 0.0 ||
                atomicBot.conditions.nodes[0].screenRoi.reactionJitterMs != 0.0 ||
                atomicBot.settings.cooldownMs != 20U) {
                return fail("7d0. ScreenTriggerBot atomic template defaults");
            }
            atomicBot.enabled = true;
            atomicBot.settings.cooldownMs = 0U;
            atomicBot.conditions.nodes[0].screenRoi.reactionDelayMs  = 0.5;
            atomicBot.conditions.nodes[0].screenRoi.reactionJitterMs = 0.25;
            prof.rules = {atomicBot};

            const auto snap = RuleCompiler::Compile(prof, 204ULL);
            if (!snap || snap->rules.size() != 1U || snap->screenRois.size() != 1U ||
                !snap->rules[0].isAtomicSingleTap ||
                snap->rules[0].atomicTapVk != VK_LBUTTON ||
                snap->rules[0].atomicTapDownNs != 15'000'000ULL ||
                snap->screenRois[0].reactionDelayUs != 500ULL ||
                snap->screenRois[0].reactionJitterUs != 250ULL) {
                return fail("7d1. atomic single-tap compile metadata");
            }

            CompiledSnapshotHolder holder;
            holder.PublishSnapshot(snap, st.get());
            sched->SetSnapshotHolder(&holder);
            sched->SyncSnapshotAtTickBoundary();

            const uint64_t zeroBits[4]{0ULL, 0ULL, 0ULL, 0ULL};
            holder.PublishScreenRoiStates(snap->generation, zeroBits, 4U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            if (st->syntheticHeldState[VK_LBUTTON].load(std::memory_order_acquire) != 0U ||
                sched->GetActiveWorkerCount() != 0U ||
                sched->HasActiveAuxTimedReleaseForVk(VK_LBUTTON)) {
                return fail("7d2. atomic single-tap idle while ROI=false");
            }

            const uint64_t roi0Bits[4]{1ULL, 0ULL, 0ULL, 0ULL};
            holder.PublishScreenRoiStates(snap->generation, roi0Bits, 4U);
            const uint64_t tFire0 = te->ReadTsc();
            sched->EvaluateDynamicAndTimers(tFire0);
            const uint64_t tFire1 = te->ReadTsc();
            const double dispatchUs = te->TscToMicroseconds(tFire1 - tFire0);

            if (dispatchUs >= 50.0 ||
                sched->GetActiveWorkerCount() != 0U ||
                st->syntheticHeldState[VK_LBUTTON].load(std::memory_order_acquire) != 1U ||
                !sched->HasActiveAuxTimedReleaseForVk(VK_LBUTTON)) {
                return fail("7d3. atomic single-tap coordinator dispatch < 50us");
            }

            // While ROI remains true & aux timed release is pending, must not re-fire
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            if (sched->GetActiveWorkerCount() != 0U ||
                !sched->HasActiveAuxTimedReleaseForVk(VK_LBUTTON) ||
                st->syntheticHeldState[VK_LBUTTON].load(std::memory_order_acquire) != 1U) {
                return fail("7d4. atomic single-tap held-true guard");
            }

            // Clear ROI and wait past downMs (15ms) -> Coordinator AuxTimedRelease releases LMB cleanly
            holder.PublishScreenRoiStates(snap->generation, zeroBits, 4U);
            Sleep(20U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            if (!hub->FlushAndDrainForTest(500U) ||
                sched->HasActiveAuxTimedReleaseForVk(VK_LBUTTON) ||
                st->syntheticHeldState[VK_LBUTTON].load(std::memory_order_acquire) != 0U) {
                return fail("7d5. atomic single-tap timed release");
            }

            sched->SetSnapshotHolder(nullptr);
        }
    }

    sched->Shutdown();
    hub->Shutdown();
    transport.Shutdown(false);
    return true;
}

} // namespace mask::runtime
