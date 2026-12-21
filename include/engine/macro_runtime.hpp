#pragma once

#include "core/core_contracts.hpp"
#include "core/timing_engine.hpp"
#include "input/input_pipeline.hpp"
#include "engine/rule_compiler.hpp"

#include <cstdint>
#include <cstddef>
#include <array>
#include <atomic>
#include <limits>
#include <memory>
#include <type_traits>

namespace mask::runtime {

/**
 * @brief Isolated AVX2 deadline evaluation entry point (compiled solely in `src/macro_runtime_avx2.cpp` with `/arch:AVX2`).
 */
[[nodiscard]] uint64_t EvaluateExpiredMaskAvx2Bmi2Impl(
    const uint64_t* deadlines,
    uint64_t activeMask,
    uint64_t currentTsc
) noexcept;

/**
 * @brief Isolated AVX2 16x16 & 32x32 byte Sum-of-Absolute-Differences kernels (compiled solely in `src/macro_runtime_avx2.cpp`).
 */
[[nodiscard]] uint32_t ComputeTemplateSad16x16Avx2(const uint8_t* a, const uint8_t* b) noexcept;
[[nodiscard]] uint32_t ComputeTemplateSad32x32Avx2(const uint8_t* a, const uint8_t* b) noexcept;

/**
 * @brief Portable SSE2 baseline 16x16 & 32x32 SAD kernels.
 */
[[nodiscard]] uint32_t ComputeTemplateSad16x16Sse2(const uint8_t* a, const uint8_t* b) noexcept;
[[nodiscard]] uint32_t ComputeTemplateSad32x32Sse2(const uint8_t* a, const uint8_t* b) noexcept;

/**
 * @brief CPUID-dispatched 16x16 & 32x32 SAD kernels (AVX2 when supported, SSE2 fallback otherwise).
 */
[[nodiscard]] uint32_t ComputeTemplateSad16x16(const uint8_t* a, const uint8_t* b) noexcept;
[[nodiscard]] uint32_t ComputeTemplateSad32x32(const uint8_t* a, const uint8_t* b) noexcept;

/**
 * @brief Pre-computed TSC step entry for legacy Multi-Key Sequence execution.
 */
struct SequenceStepTsc {
    uint64_t dwellTsc{0};
    uint64_t recoveryTsc{0};
    uint16_t outputVk{'1'};
    uint8_t  isMouse{0};
    uint8_t  enabled{1};
    uint8_t  padding[4]{0, 0, 0, 0};
};

/**
 * @brief Cache-Aligned Struct-of-Arrays (SoA) Macro Arena for 64 concurrent legacy slots.
 * Layouts are aligned to 64-byte boundaries for single-instruction AVX2/SSE2 vector loads.
 */
struct alignas(mask::core::kCacheLineSize) MacroArenaSoA {
    // Hot SIMD-evaluated arrays (64 x uint64_t = 512 bytes = 8 cache lines)
    alignas(mask::core::kCacheLineSize) std::array<uint64_t, mask::core::kMaxMacroSlots> nextDeadlineTsc{};
    alignas(mask::core::kCacheLineSize) std::array<uint64_t, mask::core::kMaxMacroSlots> dwellDurationTsc{};
    alignas(mask::core::kCacheLineSize) std::array<uint64_t, mask::core::kMaxMacroSlots> recoveryDurationTsc{};

    // Per-slot configuration and phase metadata
    alignas(mask::core::kCacheLineSize) std::array<mask::core::SlotPhase, mask::core::kMaxMacroSlots> phase{};
    alignas(mask::core::kCacheLineSize) std::array<uint16_t, mask::core::kMaxMacroSlots> triggerVk{};
    alignas(mask::core::kCacheLineSize) std::array<uint16_t, mask::core::kMaxMacroSlots> outputVk{};
    alignas(mask::core::kCacheLineSize) std::array<uint16_t, mask::core::kMaxMacroSlots> activeDispatchedVk{};
    alignas(mask::core::kCacheLineSize) std::array<uint8_t,  mask::core::kMaxMacroSlots> activeDispatchedIsMouse{};
    alignas(mask::core::kCacheLineSize) std::array<uint8_t,  mask::core::kMaxMacroSlots> mode{};
    alignas(mask::core::kCacheLineSize) std::array<uint8_t,  mask::core::kMaxMacroSlots> isMouse{};
    alignas(mask::core::kCacheLineSize) std::array<int32_t,  mask::core::kMaxMacroSlots> mouseDeltaX{};
    alignas(mask::core::kCacheLineSize) std::array<int32_t,  mask::core::kMaxMacroSlots> mouseDeltaY{};
    alignas(mask::core::kCacheLineSize) std::array<uint32_t, mask::core::kMaxMacroSlots> targetRepeatCount{};
    alignas(mask::core::kCacheLineSize) std::array<uint32_t, mask::core::kMaxMacroSlots> remainingRepeats{};
    alignas(mask::core::kCacheLineSize) std::array<uint8_t,  mask::core::kMaxMacroSlots> sequenceStepIndex{};
    alignas(mask::core::kCacheLineSize) std::array<uint8_t,  mask::core::kMaxMacroSlots> sequenceStepCount{};
    alignas(mask::core::kCacheLineSize) std::array<uint8_t,  mask::core::kMaxMacroSlots> humanizePct{};
    alignas(mask::core::kCacheLineSize) std::array<uint16_t, mask::core::kMaxMacroSlots> socdAssertedVk{};
    alignas(mask::core::kCacheLineSize) std::array<std::array<SequenceStepTsc, mask::core::kMaxSequenceSteps>, mask::core::kMaxMacroSlots> sequenceSteps{};

    // Bitmasks for branchless active-slot evaluation
    uint64_t configuredMask{0}; // Bit i = 1 if slot i is configured and enabled
    uint64_t activeMask{0};     // Bit i = 1 if slot i is currently running Phase 1 or Phase 2
    uint64_t toggleMask{0};     // Bit i = 1 if an InfiniteToggleLoop or Sequence slot is toggled ON
};

enum class RuntimeBridgeKind : uint8_t {
    LaunchProgram = 0,
    RunCommand    = 1,
    SwitchProfile = 2,
    RadialMenu    = 3,
    WarpToMonitor = 4,
    FeedbackAudio = 5,
    FeedbackToast = 6
};

struct alignas(8) RuntimeBridgeCommand {
    RuntimeBridgeKind kind{RuntimeBridgeKind::LaunchProgram};
    bool              untrustedImport{false};
    uint8_t           reserved[2]{};
    uint32_t          ruleIndex{kInvalidIndex};
    uint32_t          actionIndex{kInvalidIndex};
    uint32_t          resourceIndex{kInvalidIndex};
    int32_t           monitorIdx{0};
    uint64_t          snapshotGen{0ULL};
    StringRef         profileIdRef{};
};

static_assert(std::is_trivially_copyable_v<RuntimeBridgeCommand>);

struct MonitorBounds {
    int32_t left{0};
    int32_t top{0};
    int32_t right{1920};
    int32_t bottom{1080};
};

/**
 * @brief SIMD & Data-Oriented Macro Runtime (Legacy 64-slot Arena + Schema v3 CompiledRuleSnapshot Engine).
 * Zero hot-path heap allocations across QMK/Kanata primitives (Tap-Hold, Multi-Tap, Chords, SOCD, 32-layer stack),
 * 32 concurrent chain instances, 8-level nested loops, If/Else branching, Bezier pointer curves, and Uniform/Gaussian jitter.
 */
class alignas(mask::core::kCacheLineSize) MacroRuntime {
public:
    using ComplexSeqTriggerCallback = void(*)(uint8_t sequenceIndex) noexcept;
    using RuntimeBridgeCallback     = void(*)(const RuntimeBridgeCommand& cmd) noexcept;

    MacroRuntime(
        mask::core::EngineSharedState& sharedState,
        mask::timing::TimingEngine& timingEngine,
        mask::input::InputDispatcher& dispatcher
    ) noexcept;

    ~MacroRuntime() noexcept = default;

    MacroRuntime(const MacroRuntime&) = delete;
    MacroRuntime& operator=(const MacroRuntime&) = delete;

    // ---- Legacy Arena & CPU Detection API --------------------------------------------
    void ResetArena() noexcept;
    void SetComplexSeqTriggerCallback(ComplexSeqTriggerCallback cb) noexcept;
    void DetectCpuCapabilities() noexcept;

    [[nodiscard]] bool HasAvx2Bmi2() const noexcept {
        return hasAvx2Bmi2_;
    }

    bool ConfigureSlot(const mask::core::MacroConfig& cfg) noexcept;
    void ProcessPendingQueues(uint64_t currentTsc) noexcept;
    void EvaluateAndExecute(uint64_t currentTsc) noexcept;

    [[nodiscard]] uint64_t GetEarliestActiveDeadlineTsc() const noexcept;
    void TriggerMacroSlot(uint8_t slotIndex, uint64_t currentTsc) noexcept;

    [[nodiscard]] uint32_t GetActiveSlotCount() const noexcept;

    [[nodiscard]] uint64_t GetActiveSlotBitmask() const noexcept {
        return arena_.activeMask;
    }

    [[nodiscard]] uint64_t GetToggledSlotBitmask() const noexcept {
        return arena_.toggleMask;
    }

    [[nodiscard]] uint32_t GetConfiguredSlotCount() const noexcept;

    [[nodiscard]] uint64_t GetTotalHookEventsProcessed() const noexcept {
        return totalHookEventsProcessed_;
    }

    void AbortAllActiveSlots() noexcept;

    // ---- Schema v3 Compiled Snapshot Runtime API ------------------------------------
    void SetSnapshotHolder(CompiledSnapshotHolder* holder) noexcept;
    void SetCompiledSnapshot(std::shared_ptr<const CompiledRuleSnapshot> snapshot) noexcept;
    void SyncSnapshotAtTickBoundary() noexcept;
    [[nodiscard]] const CompiledRuleSnapshot* GetActiveSnapshot() const noexcept {
        return activeSnap_;
    }

    void SetScreenRoiMatched(uint32_t roiIndex, bool matched) noexcept;
    void SetMonitorRects(const MonitorBounds* monitors, size_t count) noexcept;

    void SetBridgeCallback(RuntimeBridgeCallback cb) noexcept;
    [[nodiscard]] bool PopBridgeCommand(RuntimeBridgeCommand& outCmd) noexcept;

    [[nodiscard]] uint32_t GetLayerStackMask() const noexcept {
        return layerStackMask_;
    }
    [[nodiscard]] uint8_t GetHighestActiveLayer() const noexcept;
    [[nodiscard]] int64_t GetVarValue(uint16_t slot) const noexcept;
    [[nodiscard]] bool IsCooldownReady(uint16_t slot, uint64_t currentTsc) const noexcept;
    [[nodiscard]] uint32_t GetActiveChainMask() const noexcept {
        return activeChainMask_;
    }
    [[nodiscard]] uint32_t GetActiveChainCount() const noexcept;
    [[nodiscard]] uint64_t GetNextCompiledDeadlineTsc() const noexcept;

    [[nodiscard]] static bool RunSimdEquivalenceSelfTest() noexcept;
    [[nodiscard]] static bool RunRuleRuntimeSelfTest() noexcept;

private:
    static constexpr uint64_t kNoDeadline               = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
    static constexpr size_t   kMaxAuxTimedReleases      = 16;
    static constexpr size_t   kMaxAuxBatchPerPass       = 64;
    static constexpr size_t   kMaxCompiledTrackedRules  = 256;
    static constexpr size_t   kMaxTapDanceTrackedKeys   = 32;
    static constexpr size_t   kMaxTrackedChords         = 32;
    static constexpr size_t   kMaxBufferedChordKeys     = 16;
    static constexpr size_t   kMaxTrackedSocdPairs      = 32;
    static constexpr size_t   kMaxAudioSensors          = 32;
    static constexpr size_t   kMaxImmediateStepsPerTick = 64;
    static constexpr size_t   kMaxTimedGamepadReleases  = 16;

    struct AuxTimedRelease {
        uint64_t releaseDeadlineTsc{0};
        uint16_t vk{0};
        bool     active{false};
        uint8_t  reserved[5]{0, 0, 0, 0, 0};
    };

    struct CompiledLoopFrame {
        uint32_t loopStartActionIdx{0};
        uint32_t remainingIterations{0};
        bool     infinite{false};
        bool     whileHeld{false};
        bool     hasWhileCondition{false};
        uint32_t whileConditionIdx{kInvalidIndex};
    };

    enum class ChainPhase : uint8_t {
        Idle                 = 0,
        ActionDwell          = 1,
        ActionRecovery       = 2,
        RepeatDwell          = 3,
        RepeatRecovery       = 4,
        PointerBezier        = 5,
        PointerFixedWait     = 6,
        WaitTimer            = 7,
        WaitCondition        = 8,
        HoldingUntilRelease  = 9
    };

    struct ChainInstance {
        bool                              active{false};
        ChainPhase                        phase{ChainPhase::Idle};
        uint32_t                          ruleIndex{0};
        uint32_t                          pc{0};
        uint16_t                          triggerVk{0};
        mask::rules::TriggerMode          triggerMode{mask::rules::TriggerMode::Hold};
        bool                              triggeredByHold{false};
        bool                              triggeredByAlwaysActive{false};
        uint8_t                           chordIndex{0xFFU};
        uint64_t                          nextDeadlineTsc{kNoDeadline};
        uint64_t                          previousTargetTsc{kNoDeadline};
        uint64_t                          waitTimeoutTsc{kNoDeadline};
        uint64_t                          actionStartTsc{0};
        uint64_t                          actionDurationTsc{0};
        uint32_t                          repeatRemaining{0};
        uint16_t                          activePulseVk{0};
        std::array<uint64_t, 4>           heldVkBits{};
        uint32_t                          heldMomentaryLayerMask{0};
        uint16_t                          heldGamepadButtons{0};
        uint8_t                           heldGamepadTargetsMask{0}; // bit i = GamepadOutputTarget i
        double                            prevCurveX{0.0};
        double                            prevCurveY{0.0};
        double                            fracAccumX{0.0};
        double                            fracAccumY{0.0};
        double                            varOffsetX{0.0};
        double                            varOffsetY{0.0};
        uint8_t                           loopDepth{0};
        std::array<CompiledLoopFrame, kMaxLoopDepth> loopStack{};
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
    };

    struct GamepadTimedRelease {
        bool                             active{false};
        mask::rules::GamepadOutputTarget target{mask::rules::GamepadOutputTarget::Button};
        uint16_t                         buttonMask{0};
        uint64_t                         releaseDeadlineTsc{0};
    };

    // ---- Legacy Helpers --------------------------------------------------------------
    void ExecuteAuxOutputCommand(const mask::core::AuxOutputCommand& cmd, uint64_t currentTsc) noexcept;
    void ScheduleAuxTimedRelease(uint16_t vk, uint64_t releaseDeadlineTsc) noexcept;
    void CancelAuxTimedReleaseForVk(uint16_t vk) noexcept;
    void ProcessAuxTimedReleases(uint64_t currentTsc) noexcept;
    void ReleaseAllAuxTimedReleases() noexcept;

    [[nodiscard]] bool TriggersSuppressed() const noexcept;
    [[nodiscard]] bool IsPhysicallyHeld(uint16_t vk) const noexcept;
    [[nodiscard]] static uint64_t NextDeadline(uint64_t previousTargetTsc, uint64_t nowTsc, uint64_t durationTsc) noexcept;

    [[nodiscard]] uint64_t EvaluateExpiredMaskAvx2Bmi2(uint64_t currentTsc) const noexcept;
    [[nodiscard]] uint64_t EvaluateExpiredMaskSse2(uint64_t currentTsc) const noexcept;
    [[nodiscard]] static uint64_t NextSetBitIndex(uint64_t mask) noexcept;

    void HandleTriggerTransition(const mask::core::InputTriggerEvent& ev, uint64_t currentTsc) noexcept;
    void ResolveSocdLastInputPriority(size_t slot, uint16_t changedVk, bool isDown) noexcept;
    void ReleaseTriggerFollowingSlots() noexcept;
    void ReleaseSocdSlot(size_t slot) noexcept;
    void SyncHoldTriggerStates(uint64_t currentTsc, bool allowStart) noexcept;
    void AdvanceSlotStateMachine(size_t slot, uint64_t currentTsc) noexcept;
    void StartSlot(size_t slot, uint64_t currentTsc) noexcept;
    void EnterPressPhase(size_t slot, uint64_t previousTargetTsc, uint64_t currentTsc, bool seamless) noexcept;
    void ReleaseSlotOutput(size_t slot) noexcept;
    void StopAndReleaseSlot(size_t slot) noexcept;

    // ---- PRNG & Jitter Helpers -------------------------------------------------------
    [[nodiscard]] uint64_t NextRandomU64() noexcept;
    [[nodiscard]] uint64_t ApplyHumanizeJitterTsc(uint64_t baseTsc, uint8_t pct) noexcept;
    [[nodiscard]] uint64_t ApplyJitterAndSpeedTsc(
        uint64_t rawNs,
        float speedScale,
        mask::rules::JitterMode jitterMode,
        uint8_t jitterPct
    ) noexcept;

    // ---- Schema v3 Compiled Snapshot Runtime Helpers ---------------------------------
    void ResetCompiledRuntimeState(bool preserveVarsAndToggles = false) noexcept;
    void RecomputeLayerStackMask() noexcept;
    void AcquireMomentaryLayer(ChainInstance& inst, uint8_t layer) noexcept;
    void ReleaseInstanceResources(ChainInstance& inst) noexcept;
    void StopAndReleaseChainInstance(size_t idx) noexcept;
    void AbortCompiledChainsAndPrimitives() noexcept;

    [[nodiscard]] bool IsLocalScreenRoiMatched(uint32_t roiIndex) const noexcept;
    [[nodiscard]] bool EvaluateCompiledCondition(uint32_t condIdx, uint64_t currentTsc) noexcept;
    [[nodiscard]] bool EvaluateRuleEntryConditions(const CompiledRule& rule, uint64_t currentTsc, bool& outSkipFirstAction) noexcept;

    void HandleCompiledInputEvent(const mask::core::InputTriggerEvent& ev, uint64_t currentTsc) noexcept;
    void EvaluateCompiledRuntime(uint64_t currentTsc) noexcept;

    [[nodiscard]] bool HandleCompiledSocdTransition(uint16_t vk, bool isDown) noexcept;
    void SyncCompiledSocdStates() noexcept;
    void ReleaseCompiledSocdPair(size_t idx) noexcept;

    [[nodiscard]] bool HandleCompiledChordTransition(uint16_t vk, bool isDown, uint64_t eventTsc, uint64_t currentTsc) noexcept;
    void ExpirePendingChordKeys(uint64_t currentTsc) noexcept;
    void FlushBufferedChordKey(BufferedChordKey& bk, uint64_t currentTsc) noexcept;

    void ProcessKeyAfterChordCheck(uint16_t vk, bool isDown, uint64_t eventTsc, uint64_t currentTsc, bool fromChordFallback) noexcept;
    [[nodiscard]] bool HasTapDanceOrTapHoldForVk(uint16_t vk) const noexcept;
    void NotifyTapHoldOtherKey(uint16_t otherVk, bool otherIsDown, uint64_t eventTsc, uint64_t currentTsc) noexcept;
    void ProcessTapDanceTransition(uint16_t vk, bool isDown, uint64_t eventTsc, uint64_t currentTsc) noexcept;
    void ExpireTapDanceStates(uint64_t currentTsc) noexcept;
    void ResolveTapCountDispatch(uint16_t vk, uint8_t tapCount, uint64_t currentTsc) noexcept;

    void ProcessStandardRuleTrigger(uint16_t vk, bool isDown, uint64_t eventTsc, uint64_t currentTsc, bool rawFallbackAllowed) noexcept;
    [[nodiscard]] uint32_t FindBestMatchingStandardRule(uint16_t vk, uint64_t currentTsc, bool& outSkipFirstAction) noexcept;
    void EvaluateAlwaysActiveRules(uint64_t currentTsc) noexcept;
    void SyncCompiledHoldChains(uint64_t currentTsc) noexcept;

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

    void LaunchChainInstance(
        uint32_t ruleIndex,
        uint16_t triggerVk,
        bool triggeredByHold,
        bool triggeredByAlwaysActive,
        uint8_t chordIndex,
        uint64_t currentTsc,
        bool skipFirstAction
    ) noexcept;

    void AdvanceChainInstance(size_t idx, uint64_t currentTsc) noexcept;
    void BeginActionStep(ChainInstance& inst, uint64_t previousTargetTsc, uint64_t currentTsc) noexcept;
    void StepBezierPointerAction(ChainInstance& inst, const CompiledAction& act, uint64_t currentTsc) noexcept;
    void ApplyGamepadAction(ChainInstance* inst, const CompiledAction& act, uint64_t currentTsc) noexcept;
    void ProcessTimedGamepadReleases(uint64_t currentTsc) noexcept;
    void PushGamepadReport(bool simulated) noexcept;

    void EmitBridgeCommand(
        RuntimeBridgeKind kind,
        const CompiledRule& rule,
        const CompiledAction& act,
        uint32_t actionIdx
    ) noexcept;

    void PushInspectorTelemetry(
        uint16_t rawVk,
        bool isDown,
        int32_t matchedRuleIdx,
        uint64_t eventTsc,
        uint64_t currentTsc,
        uint8_t outputKind,
        const char* summaryAscii
    ) noexcept;

    mask::core::EngineSharedState&                    sharedState_;
    mask::timing::TimingEngine&                       timingEngine_;
    mask::input::InputDispatcher&                     dispatcher_;
    MacroArenaSoA                                     arena_{};
    bool                                              hasAvx2Bmi2_{false};
    bool                                              wasSuppressed_{false};
    uint64_t                                          totalHookEventsProcessed_{0};
    uint64_t                                          prngState_{0x9E3779B97F4A7C15ULL};
    uint64_t                                          minPulseFloorTsc_{0};
    std::array<AuxTimedRelease, kMaxAuxTimedReleases> auxTimedReleases_{};
    uint16_t                                          auxTimedActiveMask_{0};
    std::atomic<ComplexSeqTriggerCallback>            complexSeqTriggerCallback_{nullptr};

    // ---- Compiled Schema v3 Runtime State (Zero Hot-Path Allocations) ----------------
    CompiledSnapshotHolder*                           snapshotHolder_{nullptr};
    std::shared_ptr<const CompiledRuleSnapshot>       ownedSnapshot_{};
    const CompiledRuleSnapshot*                       activeSnap_{nullptr};
    uint64_t                                          cachedSnapshotGen_{0ULL};

    std::array<int64_t, kMaxVarSlots>                 vars_{};
    std::array<uint64_t, kMaxCooldownSlots>           cooldownExpireTsc_{};
    std::array<uint64_t, kMaxCompiledTrackedRules>    ruleCooldownExpireTsc_{};
    std::array<uint8_t, kMaxCompiledTrackedRules>     rulePendingQueueCount_{};
    std::array<uint64_t, 4>                           ruleToggleBits_{};
    std::array<uint64_t, 4>                           alwaysActivePrevCondBits_{};
    std::array<uint64_t, 4>                           localScreenRoiBits_{};
    std::array<uint64_t, kMaxAudioSensors>            audioPersistenceStartTsc_{};

    uint32_t                                          setLayerMask_{1U};
    uint32_t                                          toggleLayerMask_{0U};
    uint32_t                                          momentaryLayerMask_{0U};
    uint32_t                                          oneShotLayerMask_{0U};
    uint32_t                                          layerStackMask_{1U};
    std::array<uint8_t, mask::core::kMaxLayers>       momentaryHoldCounts_{};
    bool                                              oneShotArmedOnThisDown_{false};
    uint16_t                                          oneShotTriggerVk_{0U};

    std::array<ChainInstance, kMaxConcurrentChains>   chainPool_{};
    uint32_t                                          activeChainMask_{0U};
    std::array<TapDanceKeyState, kMaxTapDanceTrackedKeys> tapDanceStates_{};
    std::array<ChordRuntimeState, kMaxTrackedChords>  chordStates_{};
    std::array<BufferedChordKey, kMaxBufferedChordKeys> bufferedChordKeys_{};
    std::array<uint64_t, 4>                           chordFallbackPressedVkBits_{};
    std::array<SocdRuntimeState, kMaxTrackedSocdPairs> socdStates_{};
    std::array<GamepadTimedRelease, kMaxTimedGamepadReleases> gamepadTimedReleases_{};

    uint16_t                                          gpButtons_{0};
    uint8_t                                           gpLt_{0};
    uint8_t                                           gpRt_{0};
    int16_t                                           gpLx_{0};
    int16_t                                           gpLy_{0};
    int16_t                                           gpRx_{0};
    int16_t                                           gpRy_{0};

    std::array<MonitorBounds, 8>                      monitors_{};
    size_t                                            monitorCount_{1};

    mask::core::SPSCQueue<RuntimeBridgeCommand, 64>   bridgeQueue_{};
    std::atomic<RuntimeBridgeCallback>                bridgeCallback_{nullptr};
};

} // namespace mask::runtime
