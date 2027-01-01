#pragma once

#include "core/core_contracts.hpp"
#include "core/handoff_test_hook.hpp"
#include "core/timing_engine.hpp"
#include "engine/rule_compiler.hpp"
#include "engine/macro_runtime.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string_view>
#include <thread>

namespace mask::hid {
class ParallelOutputHub;
} // namespace mask::hid

namespace mask::runtime {

inline constexpr size_t  kMaxParallelWorkers   = 32U;
inline constexpr uint8_t kCoordinatorWorkerId  = 56U;

/**
 * @brief Parallel Rule Execution Scheduler (Coordinator + 32 Parallel Worker Threads).
 *
 * - Coordinator runs on EngineThreadMain: processes input/aux queues, evaluates SOCD/Chord/TapHold/MultiTap
 *   via ParallelOutputHub (workerId 56), handles composite Hold+ROI rising/falling edges & AlwaysActive
 *   rules, and dispatches all matching Schema v3 rules onto independent worker slots 0..31 in parallel.
 * - Each worker parks at 0% CPU on its private Win32 event when idle, boosts to MMCSS "Pro Audio"
 *   while active (with 50ms idle grace before reverting), and paces every action delay, dwell, recovery,
 *   wait, and Bezier slice with an absolute __rdtscp() phase-locked clock via WaitUntilTscOrCancel().
 */
class alignas(mask::core::kApart) ParallelRuleScheduler {
public:
    using ComplexSeqTriggerCallback = void(*)(uint8_t sequenceIndex) noexcept;
    using RuntimeBridgeCallback     = void(*)(const RuntimeBridgeCommand& cmd) noexcept;

    ParallelRuleScheduler(
        mask::core::EngineSharedState& sharedState,
        mask::timing::TimingEngine& timingEngine,
        mask::hid::ParallelOutputHub& outputHub
    ) noexcept;

    ~ParallelRuleScheduler() noexcept;

    ParallelRuleScheduler(const ParallelRuleScheduler&) = delete;
    ParallelRuleScheduler& operator=(const ParallelRuleScheduler&) = delete;

    // ---- Lifecycle -------------------------------------------------------------------
    void Start() noexcept;
    void Shutdown() noexcept;
    // `launching`: called by the thread that launches flows, which may let go of every key itself at once.
    void AbortAllWorkers(bool launching = false) noexcept;

    // ---- Snapshot, Sensors, Monitors & Bridge ----------------------------------------
    void SetSnapshotHolder(CompiledSnapshotHolder* holder) noexcept;
    void SetCompiledSnapshot(std::shared_ptr<const CompiledRuleSnapshot> snapshot) noexcept;
    void SyncSnapshotAtTickBoundary() noexcept;
    [[nodiscard]] const CompiledRuleSnapshot* GetActiveSnapshot() const noexcept {
        return activeSnap_;
    }

    void SetComplexSeqTriggerCallback(ComplexSeqTriggerCallback cb) noexcept;
    void SetBridgeCallback(RuntimeBridgeCallback cb) noexcept;
    [[nodiscard]] bool PopBridgeCommand(RuntimeBridgeCommand& outCmd) noexcept;

    void SetMonitorRects(const MonitorBounds* monitors, size_t count) noexcept;
    void SetScreenRoiMatched(uint32_t roiIndex, bool matched) noexcept;

    // ---- Coordinator Tick Entry Points -----------------------------------------------
    // `borrowed`: an input thread runs this tick for the sleeping engine (App::RunBorrowedEnginePass). Whatever
    // may take long, such as waiting for the workers to stop, is then left to the engine's own next tick.
    void CoordinatorTick(uint64_t currentTsc, bool borrowed = false) noexcept;
    // Whether a borrowed tick would have work it must leave to the engine. Only for the engine or its borrower.
    [[nodiscard]] bool CanBorrowTick() const noexcept;
    // False = stopped early, and the rest of the queue is for the engine's own tick.
    bool ProcessPendingQueues(uint64_t currentTsc) noexcept;
    void EvaluateDynamicAndTimers(uint64_t currentTsc) noexcept;
    [[nodiscard]] uint64_t GetNextCoordinatorDeadlineTsc() const noexcept;

    // ---- Legacy 64-Slot Fallback API -------------------------------------------------
    void ResetLegacyArena() noexcept;
    bool ConfigureLegacySlot(const mask::core::MacroConfig& cfg) noexcept;
    void TriggerLegacyMacroSlot(uint8_t slotIndex, uint64_t currentTsc) noexcept;

    // ---- Live State Queries ----------------------------------------------------------
    [[nodiscard]] uint64_t GetActiveRuleMask() const noexcept;
    [[nodiscard]] uint32_t GetActiveWorkerMask() const noexcept;
    [[nodiscard]] uint32_t GetActiveWorkerCount() const noexcept;
    [[nodiscard]] uint32_t GetLayerStackMask() const noexcept {
        return layerStackMask_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint8_t GetHighestActiveLayer() const noexcept;
    [[nodiscard]] int64_t GetVarValue(uint16_t slot) const noexcept;
    [[nodiscard]] bool IsCooldownReady(uint16_t slot, uint64_t currentTsc) const noexcept;
    [[nodiscard]] bool HasActiveAuxTimedReleaseForVk(uint16_t vk) const noexcept;
    [[nodiscard]] uint64_t GetTotalHookEventsProcessed() const noexcept {
        return totalHookEventsProcessed_;
    }

    // ---- Self-Test -------------------------------------------------------------------
    [[nodiscard]] static bool RunParallelSchedulerSelfTest() noexcept;

private:
    friend struct mask::core::HandoffProbe;
    [[nodiscard]] const char* RunRuleLookupSelfTest(); // what failed, or null

    static constexpr uint64_t kNoDeadline               = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
    static constexpr size_t   kMaxAuxTimedReleases      = 16U;
    static constexpr size_t   kMaxAuxBatchPerPass       = 64U;
    static constexpr size_t   kMaxCompiledTrackedRules  = 256U;
    static constexpr size_t   kMaxTapDanceTrackedKeys   = 32U;
    static constexpr size_t   kMaxTrackedChords         = 32U;
    static constexpr size_t   kMaxBufferedChordKeys     = 16U;
    static constexpr size_t   kMaxTrackedSocdPairs      = 32U;
    static constexpr size_t   kMaxAudioSensors          = 32U;
    static constexpr size_t   kMaxTimedGamepadReleases  = 16U;

    struct CompiledLoopFrame {
        uint32_t loopStartActionIdx{0};
        uint32_t remainingIterations{0};
        bool     infinite{false};
        bool     whileHeld{false};
        bool     hasWhileCondition{false};
        uint32_t whileConditionIdx{kInvalidIndex};
    };

    // What a waiting worker promises: it looks at cancelGen again before it does anything else, so the thread that
    // cancels it can release its output at once instead of waiting for it to wake.
    enum class AtRest : uint8_t {
        No      = 0,
        Outputs = 1, // still has other things to undo: a layer, a lock, keys a "press" step left down
        Fully   = 2  // its output is all there is, so the flow may start again elsewhere straight away
    };

    struct alignas(mask::core::kCacheLineSize) WorkerSlot {
        std::thread thread{};
        HANDLE      wakeEvent{nullptr};
        HANDLE      waitTimer{nullptr};

        std::atomic<uint32_t> commandGen{0U};
        std::atomic<uint32_t> cancelGen{0U};
        std::atomic<bool>     stopRequested{false};
        std::atomic<bool>     parked{false};  // waiting for a job: only then does a new one need the event
        // The job is only "keep this key down", already done by the launching thread: the worker sleeps on. Whoever
        // takes this flag back to false lets the key go and frees the slot.
        std::atomic<bool>     holdsAlone{false};
        std::atomic<AtRest>   atRest{AtRest::No};

        std::atomic<uint32_t> assignedRuleIndex{kInvalidIndex};
        std::atomic<uint32_t> assignedSourceRuleIndex{kInvalidIndex};
        std::atomic<uint16_t> assignedTriggerVk{0U};
        std::atomic<uint8_t>  assignedChordIndex{0xFFU};
        std::atomic<bool>     assignedTriggeredByHold{false};
        std::atomic<bool>     assignedTriggeredByAlwaysActive{false};

        // Job payload written by Coordinator before incrementing commandGen
        std::shared_ptr<const CompiledRuleSnapshot> jobSnapshot{};
        uint64_t jobLaunchTsc{0ULL};
        uint64_t jobFirstPressTsc{0ULL}; // when the launching thread sent the first step's press; 0 = it did not
        uint32_t jobRuleIndex{0U};
        uint32_t jobExpectedCancelGen{0U};
        uint16_t jobTriggerVk{0U};
        uint16_t jobHoldVk{0U}; // for holdsAlone
        uint8_t  jobChordIndex{0xFFU};
        uint8_t  jobPriorityTier{1U};
        bool     jobTriggeredByHold{false};
        bool     jobTriggeredByAlwaysActive{false};
        bool     jobSkipFirstAction{false};

        // Worker-private execution state
        uint64_t prngState{0x9E3779B97F4A7C15ULL};
        uint32_t momentaryLayerMask{0U};
        bool     exclusiveMouseLockHeld{false};
        bool     leftKeysDown{false}; // a "press" step ran in this job
    };

    struct AuxTimedRelease {
        uint64_t releaseDeadlineTsc{0};
        uint16_t vk{0};
        bool     active{false};
        uint8_t  priorityTier{1U};
        uint8_t  reserved[4]{0, 0, 0, 0};
    };

    enum class TapDancePhase : uint8_t {
        Idle                = 0,
        DecidingTapOrHold   = 1,
        WaitingNextTap      = 2,
        DecidingTapThenHold = 3,
        ActiveHoldResolved  = 4
    };

    struct TapDanceKeyState {
        bool                    active{false};
        TapDancePhase           phase{TapDancePhase::Idle};
        uint16_t                vk{0};
        uint8_t                 tapCount{0};
        uint32_t                tappingTermMs{200};
        bool                    permissiveHold{false};
        bool                    holdOnOtherKey{false};
        bool                    suppressTrigger{false};
        uint64_t                deadlineTsc{kNoDeadline};
        uint64_t                pressStartTsc{0};
        uint32_t                tapHoldRuleIdx{kInvalidIndex};
        uint32_t                resolvedHoldRuleIdx{kInvalidIndex};
        std::array<uint64_t, 4> pressedWhileDecidingBits{};
    };

    struct ChordRuntimeState {
        bool     active{false};
        bool     pending{false};
        uint32_t heldBitMask{0};
        uint64_t windowStartTsc{0};
        uint64_t windowDeadlineTsc{kNoDeadline};
    };

    struct BufferedChordKey {
        bool     active{false};
        bool     releasedEarly{false};
        uint16_t vk{0};
        uint64_t downTsc{0};
        uint64_t releaseTsc{0};
        uint64_t deadlineTsc{kNoDeadline};
    };

    struct SocdRuntimeState {
        uint16_t assertedVk{0};
        uint16_t lastPressedVk{0};
        uint16_t firstPressedVk{0};
        uint8_t  priorityTier{1U};
    };

    struct GamepadTimedRelease {
        bool                             active{false};
        mask::rules::GamepadOutputTarget target{mask::rules::GamepadOutputTarget::Button};
        uint16_t                         buttonMask{0};
        uint64_t                         releaseDeadlineTsc{0};
    };

    // ---- Worker Thread Entry & Execution ---------------------------------------------
    void WorkerThreadLoop(size_t slotIdx) noexcept;
    void ExecuteRuleOnWorker(
        size_t slotIdx,
        const CompiledRuleSnapshot& snap,
        uint32_t ruleIndex,
        uint16_t triggerVk,
        bool triggeredByHold,
        bool triggeredByAlwaysActive,
        bool skipFirstAction,
        uint64_t firstPressTsc,
        uint64_t launchTsc,
        uint32_t myCancelGen
    ) noexcept;

    [[nodiscard]] bool WaitPhaseLocked(
        WorkerSlot& slot,
        uint64_t targetTsc,
        uint32_t expectedCancelGen
    ) const noexcept;
    static void SetAtRest(WorkerSlot& slot) noexcept;

    [[nodiscard]] bool ExecuteBezierOnWorker(
        size_t slotIdx,
        const CompiledRuleSnapshot& snap,
        const CompiledRule& rule,
        const CompiledAction& act,
        uint64_t& nextTargetTsc,
        uint32_t myCancelGen
    ) noexcept;

    // `letGoHere` only from the thread that launches workers: the slot must not get a new job meanwhile.
    void CancelWorkerSlot(size_t slotIdx, bool letGoHere = false) noexcept;
    void EndHoldAlone(size_t slotIdx, bool launching) noexcept; // only after winning holdsAlone
    void FreeWorkerSlot(size_t slotIdx) noexcept;
    void WakeWorkers() noexcept; // does the wakes noted above
    struct WakeAtExit {
        ParallelRuleScheduler& scheduler;
        ~WakeAtExit() { scheduler.WakeWorkers(); }
    };
    [[nodiscard]] bool SendFirstPress(const CompiledRule& rule, uint32_t actionIndex, uint8_t workerId) noexcept;
    [[nodiscard]] static bool IsInstantTap(const CompiledAction& action) noexcept;
    [[nodiscard]] bool StopWorkersOrLeaveIt() noexcept;
    void CancelWorkersForRule(uint32_t ruleIndex, bool onlyHoldOrReleaseToAbort = false) noexcept;
    void CancelWorkersForTriggerVk(uint16_t vk) noexcept;
    void CancelWorkersForChord(uint8_t chordIdx) noexcept;
    [[nodiscard]] uint32_t CountActiveWorkersForRule(uint32_t ruleIndex) const noexcept;
    void WaitForWorkersOfRule(uint32_t ruleIndex) noexcept; // at most 2 ms
    [[nodiscard]] bool OnlyCancelledWorkersForRule(uint32_t ruleIndex) const noexcept;
    // Calls fn(index, slot) for every worker that has a job. Pairs with the worker's release, so a slot seen
    // free is really finished with; seq_cst (a plain load on x64) for AbortAllWorkers.
    template <typename Fn>
    void ForEachBusyWorker(Fn&& fn) const noexcept {
        for (uint32_t left = busyWorkers_.load(std::memory_order_seq_cst); left != 0U; left &= left - 1U) {
            const auto i = static_cast<size_t>(std::countr_zero(left));
            fn(i, workers_[i]);
        }
    }

    // ---- PRNG & Jitter Helpers -------------------------------------------------------
    [[nodiscard]] static uint64_t NextRandomU64(uint64_t& state) noexcept;
    [[nodiscard]] uint64_t ApplyUniformJitterTsc(uint64_t baseTsc, uint8_t pct, uint64_t& rngState) const noexcept;
    [[nodiscard]] uint64_t ApplyJitterAndSpeedTsc(
        uint64_t rawNs,
        float speedScale,
        mask::rules::JitterMode jitterMode,
        uint8_t jitterPct,
        uint64_t& rngState
    ) const noexcept;

    // ---- Shared State & Layer Helpers (Thread-Safe) ----------------------------------
    void ResetCompiledRuntimeState(bool preserveVarsAndToggles = false) noexcept;
    void RecomputeLayerStackMaskLocked() noexcept;
    void AcquireMomentaryLayer(uint32_t& workerMomentaryMask, uint8_t layer) noexcept;
    void ReleaseMomentaryLayers(uint32_t& workerMomentaryMask) noexcept;
    void ToggleLayerBit(uint8_t layer) noexcept;
    void SetBaseLayer(uint8_t layer) noexcept;
    void ArmOneShotLayer(uint8_t layer, uint16_t triggerVk) noexcept;
    void ConsumeOneShotLayerIfArmed(uint32_t preEventOneShot, uint16_t vk) noexcept;

    [[nodiscard]] bool TriggersSuppressed() const noexcept;
    [[nodiscard]] bool IsPhysicallyHeld(uint16_t vk) const noexcept;
    [[nodiscard]] bool IsLocalScreenRoiMatched(uint32_t roiIndex) const noexcept;
    [[nodiscard]] bool MatchesAppOverride(
        const CompiledRuleSnapshot& snap,
        const CompiledRule& rule,
        std::string_view fgExeLower
    ) const noexcept;

    [[nodiscard]] bool EvaluateCompiledCondition(
        const CompiledRuleSnapshot& snap,
        uint32_t condIdx,
        uint64_t currentTsc,
        uint64_t& rngState
    ) noexcept;

    [[nodiscard]] bool EvaluateRuleEntryConditions(
        const CompiledRuleSnapshot& snap,
        const CompiledRule& rule,
        uint64_t currentTsc,
        uint64_t& rngState,
        bool& outSkipFirstAction
    ) noexcept;

    // ---- Coordinator Input & Trigger Routing -----------------------------------------
    void HandleCompiledInputEvent(const mask::core::InputTriggerEvent& ev, uint64_t currentTsc) noexcept;
    [[nodiscard]] bool HandleCompiledSocdTransition(uint16_t vk, bool isDown, std::string_view fgExeLower) noexcept;
    void SyncCompiledSocdStates() noexcept;
    void ReleaseCompiledSocdPair(size_t idx) noexcept;

    [[nodiscard]] bool HandleCompiledChordTransition(
        uint16_t vk,
        bool isDown,
        uint64_t eventTsc,
        uint64_t currentTsc,
        std::string_view fgExeLower
    ) noexcept;
    void ExpirePendingChordKeys(uint64_t currentTsc, std::string_view fgExeLower) noexcept;
    void FlushBufferedChordKey(BufferedChordKey& bk, uint64_t currentTsc, std::string_view fgExeLower) noexcept;

    void ProcessKeyAfterChordCheck(
        uint16_t vk,
        bool isDown,
        uint64_t eventTsc,
        uint64_t currentTsc,
        bool fromChordFallback,
        std::string_view fgExeLower
    ) noexcept;
    [[nodiscard]] bool HasTapDanceOrTapHoldForVk(uint16_t vk) const noexcept;
    void NotifyTapHoldOtherKey(uint16_t otherVk, bool otherIsDown, uint64_t eventTsc, uint64_t currentTsc, std::string_view fgExeLower) noexcept;
    void ProcessTapDanceTransition(uint16_t vk, bool isDown, uint64_t eventTsc, uint64_t currentTsc, std::string_view fgExeLower) noexcept;
    void ExpireTapDanceStates(uint64_t currentTsc, std::string_view fgExeLower) noexcept;
    void ResolveTapCountDispatch(uint16_t vk, uint8_t tapCount, uint64_t currentTsc, std::string_view fgExeLower) noexcept;

    void ProcessStandardRuleTrigger(
        uint16_t vk,
        bool isDown,
        uint64_t eventTsc,
        uint64_t currentTsc,
        bool rawFallbackAllowed,
        std::string_view fgExeLower
    ) noexcept;

    void EvaluateCompositeAndAlwaysActive(uint64_t currentTsc, std::string_view fgExeLower) noexcept;

    void TriggerRuleChain(
        uint32_t ruleIndex,
        uint16_t triggerVk,
        bool triggeredByHold,
        bool triggeredByAlwaysActive,
        uint8_t chordIndex,
        uint64_t eventTsc,
        uint64_t currentTsc,
        bool skipFirstAction = false
    ) noexcept;

    /// Graph telemetry for a firing chain: trigger slot stamp + activation count (relaxed atomics).
    void NoteGraphTriggerFired(
        const CompiledRuleSnapshot& snap,
        const CompiledRule& rule,
        uint64_t tsc,
        bool stampFirstAction
    ) noexcept;

    void LaunchOnFreeWorker(
        uint32_t ruleIndex,
        uint16_t triggerVk,
        bool triggeredByHold,
        bool triggeredByAlwaysActive,
        uint8_t chordIndex,
        uint64_t launchTsc,
        bool skipFirstAction
    ) noexcept;

    // ---- Gamepad, Aux & Legacy Arena Helpers -----------------------------------------
    void ApplyGamepadAction(
        uint8_t workerId,
        uint8_t priorityTier,
        const CompiledAction& act,
        uint64_t currentTsc,
        bool& inOutHeldGamepad
    ) noexcept;
    void ProcessTimedGamepadReleases(uint64_t currentTsc) noexcept;

    void ExecuteAuxOutputCommand(const mask::core::AuxOutputCommand& cmd, uint64_t currentTsc) noexcept;
    void ScheduleAuxTimedRelease(uint16_t vk, uint64_t releaseDeadlineTsc, uint8_t priorityTier = 1U) noexcept;
    void CancelAuxTimedReleaseForVk(uint16_t vk) noexcept;
    void ProcessAuxTimedReleases(uint64_t currentTsc) noexcept;
    void ReleaseAllAuxTimedReleases() noexcept;

    void HandleLegacyTriggerTransition(const mask::core::InputTriggerEvent& ev, uint64_t currentTsc) noexcept;
    void ResolveLegacySocd(size_t slot, uint16_t changedVk, bool isDown) noexcept;
    void ReleaseLegacyTriggerFollowingSlots() noexcept;
    void ReleaseLegacySocdSlot(size_t slot) noexcept;
    void SyncLegacyHoldTriggerStates(uint64_t currentTsc, bool allowStart) noexcept;
    void AdvanceLegacySlotStateMachine(size_t slot, uint64_t currentTsc) noexcept;
    void StartLegacySlot(size_t slot, uint64_t currentTsc) noexcept;
    void EnterLegacyPressPhase(size_t slot, uint64_t previousTargetTsc, uint64_t currentTsc, bool seamless) noexcept;
    void ReleaseLegacySlotOutput(size_t slot) noexcept;
    void StopAndReleaseLegacySlot(size_t slot) noexcept;

    void EmitBridgeCommand(
        const CompiledRuleSnapshot& snap,
        RuntimeBridgeKind kind,
        const CompiledRule& rule,
        const CompiledAction& act,
        uint32_t actionIdx
    ) noexcept;

    void PushInspectorTelemetry(
        const CompiledRuleSnapshot* snap,
        uint16_t rawVk,
        bool isDown,
        int32_t matchedRuleIdx,
        uint64_t eventTsc,
        uint64_t currentTsc,
        uint8_t outputKind,
        const char* summaryAscii
    ) noexcept;

    mask::core::EngineSharedState&  sharedState_;
    mask::timing::TimingEngine&     timingEngine_;
    mask::hid::ParallelOutputHub&   outputHub_;

    std::atomic<bool> started_{false};
    bool              wasSuppressed_{false};
    bool              borrowedTick_{false}; // engine thread, or whoever borrows its pass
    bool              abortOwed_{false};    // a borrowed tick met a stop: the engine finishes it first
    bool              hasAvx2Bmi2_{false};
    uint64_t          totalHookEventsProcessed_{0ULL};
    uint64_t          coordPrngState_{0x9E3779B97F4A7C15ULL};
    uint64_t          minPulseFloorTsc_{0ULL};

    // Snapshot Management
    CompiledSnapshotHolder*                     snapshotHolder_{nullptr};
    std::shared_ptr<const CompiledRuleSnapshot> ownedSnapshot_{};
    const CompiledRuleSnapshot*                 activeSnap_{nullptr};
    std::atomic<uint64_t>                       cachedSnapshotGen_{0ULL};

    // 32 Parallel Rule Worker Pool
    std::array<WorkerSlot, kMaxParallelWorkers> workers_{};

    // Bit i = worker i has a job. Set by the thread that launches, cleared by the worker when it is done with
    // the slot. One word, because every trigger asks about all 32 workers and each slot is a separate cache miss.
    alignas(mask::core::kCacheLineSize) std::atomic<uint32_t> busyWorkers_{0U};
    static_assert(kMaxParallelWorkers == 32U, "busyWorkers_ has one bit per worker.");
    // Launching thread only: workers to wake once every press and release of this pass is out. Waking a thread
    // takes longer than sending, so a wake in between would hold up the next flow on the same key.
    uint32_t launchedToWake_{0U};
    uint32_t cancelledToWake_{0U};

    // Thread-Safe Shared Rule Variables, Cooldowns, Layer Stack & Sensors
    std::array<std::atomic<int64_t>, kMaxVarSlots>              vars_{};
    std::array<std::atomic<uint64_t>, kMaxCooldownSlots>        cooldownExpireTsc_{};
    std::array<uint64_t, kMaxCompiledTrackedRules>              ruleCooldownExpireTsc_{};
    std::array<std::atomic<uint64_t>, 4>                        rulePendingBits_{}; // Queue policy: run once more when done
    std::array<uint64_t, 4>                                     ruleToggleBits_{};
    std::array<uint64_t, 4>                                     holdArmedBits_{};
    std::array<uint64_t, 4>                                     compositePrevActiveBits_{};
    std::array<std::atomic<uint64_t>, 4>                        localScreenRoiBits_{};
    std::array<std::atomic<uint64_t>, kMaxAudioSensors>         audioPersistenceStartTsc_{};

    std::atomic_flag                                            layerLock_ = ATOMIC_FLAG_INIT;
    uint32_t                                                    setLayerMask_{1U};
    uint32_t                                                    toggleLayerMask_{0U};
    uint32_t                                                    momentaryLayerMask_{0U};
    uint32_t                                                    oneShotLayerMask_{0U};
    std::atomic<uint32_t>                                       layerStackMask_{1U};
    std::array<uint8_t, mask::core::kMaxLayers>                 momentaryHoldCounts_{};
    bool                                                        oneShotArmedOnThisDown_{false};
    uint16_t                                                    oneShotTriggerVk_{0U};

    // Coordinator Cross-Key Primitives
    std::array<TapDanceKeyState, kMaxTapDanceTrackedKeys>       tapDanceStates_{};
    std::array<ChordRuntimeState, kMaxTrackedChords>            chordStates_{};
    std::array<BufferedChordKey, kMaxBufferedChordKeys>         bufferedChordKeys_{};
    std::array<uint64_t, 4>                                     chordFallbackPressedVkBits_{};
    std::array<SocdRuntimeState, kMaxTrackedSocdPairs>           socdStates_{};

    // Timed Gamepad & Aux Releases (Coordinator-managed)
    std::array<GamepadTimedRelease, kMaxTimedGamepadReleases>   gamepadTimedReleases_{};
    std::array<AuxTimedRelease, kMaxAuxTimedReleases>           auxTimedReleases_{};
    uint16_t                                                    auxTimedActiveMask_{0U};

    // Monitors (protected by SRWLOCK for WarpToMonitor across workers)
    mutable SRWLOCK                                             monitorLock_ = SRWLOCK_INIT;
    std::array<MonitorBounds, 8>                                monitors_{};
    size_t                                                      monitorCount_{1U};

    // Legacy 64-slot Arena Fallback
    MacroArenaSoA                                               arena_{};

    // Callbacks & MPSC Bridge Queue
    std::atomic<ComplexSeqTriggerCallback>                      complexSeqTriggerCallback_{nullptr};
    mask::core::MPSCQueue<RuntimeBridgeCommand, 64>             bridgeQueue_{};
    std::atomic<RuntimeBridgeCallback>                          bridgeCallback_{nullptr};
};

} // namespace mask::runtime
