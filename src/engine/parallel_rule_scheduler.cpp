// ParallelRuleScheduler core: construction/lifecycle, snapshot binding, live state queries,
// PRNG/jitter math, shared layer/var/cooldown state and compiled condition evaluation.
// Worker execution, input routing, dispatch, aux/legacy output and self-tests live in the
// sibling parallel_rule_scheduler_*.cpp files.

#include "parallel_rule_scheduler_internal.hpp"

namespace mask::runtime {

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
    }
    busyWorkers_.store(0U, std::memory_order_release);
}

void ParallelRuleScheduler::AbortAllWorkers(bool launching) noexcept {
    // The watchdog also stops everything, possibly while the engine is launching a flow. Cancel first and look
    // for busy workers second: a launch marks its worker busy before it reads cancelGen, so either it is seen
    // here, or it read the new cancelGen and started after this stop. Idle workers need no signal.
    for (auto& w : workers_) {
        w.cancelGen.fetch_add(1U, std::memory_order_seq_cst);
    }
    ForEachBusyWorker([this, launching](size_t i, const WorkerSlot&) noexcept { CancelWorkerSlot(i, launching); });
    if (launching) {
        WakeWorkers(); // the wait below is for them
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
    for (auto& word : rulePendingBits_) {
        word.store(0ULL, std::memory_order_release);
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
    ForEachBusyWorker([&](size_t, const WorkerSlot& w) noexcept {
        const uint32_t srcIdx = w.assignedSourceRuleIndex.load(std::memory_order_acquire);
        if (srcIdx < 64U) {
            mask |= (1ULL << srcIdx);
        }
    });
    return mask;
}

uint32_t ParallelRuleScheduler::GetActiveWorkerMask() const noexcept {
    return busyWorkers_.load(std::memory_order_acquire);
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
    AbortAllWorkers(true);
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

} // namespace mask::runtime
