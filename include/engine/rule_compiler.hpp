#pragma once

// Immutable, cache-aligned CompiledRuleSnapshot & RuleCompiler for Mask Schema v3.
// Compiles a resolved RuleProfile (Global Base + Active Profile + layers[0..31]) into
// flat, contiguous, pointer-free structures safe for zero-allocation real-time evaluation.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <intrin.h>

#include "core/core_contracts.hpp"
#include "engine/rule_model.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace mask::runtime {

inline constexpr size_t   kMaxVarSlots         = 64U;
inline constexpr size_t   kMaxCooldownSlots    = 32U;
inline constexpr size_t   kMaxSnapshotLayers   = mask::core::kMaxLayers; // 32
inline constexpr size_t   kMaxConcurrentChains = 32U;
inline constexpr size_t   kMaxLoopDepth        = 8U;
inline constexpr size_t   kMaxIfDepth          = 8U;
inline constexpr size_t   kMaxScreenRoiSensors = 256U;
inline constexpr uint16_t kInvalidSlot         = 0xFFFFU;
inline constexpr uint32_t kInvalidIndex        = 0xFFFFFFFFU;

struct StringRef {
    uint32_t offset{0};
    uint32_t length{0};

    [[nodiscard]] constexpr bool Empty() const noexcept {
        return length == 0U;
    }
};

struct LayerMouseCurve {
    bool  enabled{false};
    float sensMultiplier{1.0f};
    float accelStrength{0.0f};
    float xScale{1.0f};
    float yScale{1.0f};
};

struct CompiledLayerGamepad {
    bool  enabled{false};
    bool  stickToWasd{false};
    float outerSprintThreshold{0.85f};
    bool  stickToMouse{false};
    bool  gyroToMouse{false};
    float innerDeadzone{0.08f};
    float outerDeadzone{0.95f};
    float responseGamma{1.0f};
    bool  dualStageTrigger{false};
    bool  kbmToGamepad{false};
};

struct alignas(32) Template16x16 {
    std::array<uint8_t, 256> pixels{};
};

struct alignas(32) Template32x32 {
    std::array<uint8_t, 1024> pixels{};
};

struct CompiledScreenRoi {
    uint32_t                           roiIndex{0};
    uint32_t                           ruleIndex{kInvalidIndex};
    mask::rules::ColorSpaceMode        colorSpace{mask::rules::ColorSpaceMode::Rgb};
    mask::rules::RoiMatchMode          matchMode{mask::rules::RoiMatchMode::ColorMatch};
    mask::core::ColorTriggerMatchRule  matchRule{mask::core::ColorTriggerMatchRule::AnyPixel};
    mask::rules::RoiAnchor             anchor{mask::rules::RoiAnchor::ScreenCenter};
    int32_t                            offsetX{0};
    int32_t                            offsetY{0};
    uint8_t                            radiusPx{2};
    uint8_t                            monitorIndex{0};
    uint8_t                            templateSize{16};
    uint8_t                            reserved{0};
    float                              targetColor[3]{};
    float                              tolerance[3]{};
    uint32_t                           persistenceFrames{1};
    uint64_t                           reactionDelayUs{0};
    uint64_t                           reactionJitterUs{0};
    uint32_t                           template16Index{kInvalidIndex};
    uint32_t                           template32Index{kInvalidIndex};
    uint32_t                           templateByteCount{0};
};

struct CompiledCondition {
    mask::rules::ConditionKind       kind{mask::rules::ConditionKind::ScreenRoi};
    bool                             invert{false};
    mask::rules::ConditionFailPolicy onFail{mask::rules::ConditionFailPolicy::BlockChain};
    uint8_t                          reserved0{0};

    // ScreenRoi
    uint32_t screenRoiIndex{kInvalidIndex};

    // AudioPeak
    mask::rules::AudioBand audioBand{mask::rules::AudioBand::Full};
    uint8_t                reserved1[3]{};
    float                  audioThresholdDb{-20.0f};
    uint32_t               audioPersistenceMs{0};
    uint16_t               audioSensorSlot{0};

    // StateCheck
    mask::rules::StateCheckKind stateKind{mask::rules::StateCheckKind::KeyHeld};
    uint8_t                     layerId{0};
    uint16_t                    vkCode{0};
    uint16_t                    varSlot{kInvalidSlot};
    uint16_t                    cooldownSlot{kInvalidSlot};
    bool                        isBuiltinUnlocked{false};
    mask::rules::CompareOp      compareOp{mask::rules::CompareOp::Eq};
    bool                        compareValIsExactInt{true};
    uint8_t                     reserved2{0};
    double                      compareVal{0.0};
    int64_t                     compareValInt{0};
};

struct CompiledAction {
    mask::rules::ActionNodeKind kind{mask::rules::ActionNodeKind::KeyAction};
    uint8_t                     subMode{0};
    uint8_t                     effectiveJitterMode{0};
    uint8_t                     effectiveJitterPct{0};
    bool                        hasJitterOverride{false};
    bool                        flagA{false};
    bool                        flagB{false};
    bool                        isBuiltinUnlockedVar{false};
    uint16_t                    vkCode{0};
    uint16_t                    varSlot{kInvalidSlot};
    uint16_t                    cooldownSlot{kInvalidSlot};
    uint8_t                     targetLayer{0};
    mask::core::KeySend         send{mask::core::KeySend::Settings}; // KeyAction

    uint64_t downNs{0};
    uint64_t upNs{0};
    uint64_t durationNs{0};

    uint32_t repeatCount{0};
    int32_t  deltaX{0};
    int32_t  deltaY{0};
    int32_t  auxParamA{0};
    int32_t  auxParamB{0};

    // PointerDelta Bezier curve slice into CompiledRuleSnapshot::curvePoints[]
    uint32_t curvePointStart{0};
    uint32_t curvePointCount{0};
    float    smoothing{0.5f};
    float    variancePx[2]{0.0f, 0.0f};
    float    floatVal{0.0f};

    // SetVar
    int64_t varValueInt{0};

    // Pre-resolved control-flow targets (indices in CompiledRuleSnapshot::actions[])
    uint32_t conditionIndex{kInvalidIndex};
    uint32_t jumpTargetA{kInvalidIndex}; // LoopStart->LoopEnd, LoopEnd->LoopStart, IfCheck->Else/EndIf, ElseBranch->EndIf
    uint32_t jumpTargetB{kInvalidIndex}; // IfCheck->EndIf

    // Off-hot-path bridge references
    uint32_t  radialMenuIndex{kInvalidIndex};
    uint32_t  commandIndex{kInvalidIndex};
    StringRef profileIdRef{};

    // Graph telemetry slot stamped into EngineSharedState::graphTelemetry when this action
    // starts executing (0 = none). StopFlow keeps its StopScope in subMode.
    uint16_t telemetrySlot{0};
};

struct CompiledRule {
    uint32_t                       ruleIndex{0};
    uint32_t                       sourceRuleIndex{0};
    StringRef                      idRef{};
    StringRef                      nameRef{};
    StringRef                      deviceIdRef{};
    StringRef                      appOverrideExeRef{};
    bool                           anyDevice{true};
    bool                           enabled{true};
    mask::rules::CategoryHint      category{mask::rules::CategoryHint::Auto};
    mask::rules::ChainPriority     priority{mask::rules::ChainPriority::Normal};
    mask::rules::ConcurrencyPolicy concurrency{mask::rules::ConcurrencyPolicy::Restart};
    uint8_t                        maxParallelInstances{4U};
    bool                           suppressTrigger{false};
    bool                           exclusiveMouseLock{false};
    bool                           releaseToAbort{false};
    mask::rules::FeedbackMode      feedback{mask::rules::FeedbackMode::None};
    uint64_t                       cooldownNs{0};
    uint32_t                       layerGateMask{0xFFFFFFFFU};
    float                          speedScale{1.0f};
    mask::rules::JitterMode        jitterMode{mask::rules::JitterMode::Exact};
    uint8_t                        jitterPct{0};

    // Trigger
    mask::rules::TriggerType triggerType{mask::rules::TriggerType::Key};
    mask::rules::TriggerMode triggerMode{mask::rules::TriggerMode::Hold};
    uint16_t                 triggerVk{0};
    uint32_t                 holdThresholdMs{200};
    uint32_t                 tappingTermMs{200};
    uint32_t                 chordWindowMs{50};
    uint32_t                 debounceMs{0};
    bool                     permissiveHold{false};
    bool                     holdOnOtherKey{false};
    mask::rules::SocdMode    socdMode{mask::rules::SocdMode::LastInput};

    // Slices into snapshot->conditions[] and snapshot->actions[]
    mask::rules::ConditionGroupOp conditionOp{mask::rules::ConditionGroupOp::And};
    uint32_t                      firstConditionIdx{0};
    uint32_t                      conditionCount{0};
    uint32_t                      firstActionIdx{0};
    uint32_t                      actionCount{0};

    // Remap / hold hints
    uint16_t remapPrimaryTargetVk{0};
    uint16_t atomicTapVk{0};
    mask::core::KeySend atomicTapSend{mask::core::KeySend::Settings};
    uint64_t atomicTapDownNs{0};
    bool     isAtomicSingleTap{false};
    mask::core::KeySend remapSend{mask::core::KeySend::Settings};
    bool     isPureKeyRemap{false};
    bool     isPureBlockKey{false};
    bool     hasHoldWhileHeldAction{false};
    bool     hasMomentaryLayerAction{false};
    bool     hasHeldGamepadAction{false};
    bool     hasLiveCondition{false}; // a screen, sound or state check, whose answer can change while the key is held

    // Graph telemetry: trigger slot stamped when the chain fires (0 = none) and the flow group
    // shared by chains compiled from the same graph flow (0 = none).
    uint16_t telemetrySlot{0};
    uint32_t flowGroupId{0};

    [[nodiscard]] uint8_t EffectiveLayerRank(uint32_t activeLayerMask) const noexcept {
        const uint32_t matched = layerGateMask & activeLayerMask;
        if (matched == 0U || layerGateMask == 0xFFFFFFFFU) {
            return 0U;
        }
        unsigned long highest = 0;
        if (_BitScanReverse(&highest, matched)) {
            return static_cast<uint8_t>(highest);
        }
        return 0U;
    }
};

struct CompiledTapHold {
    uint32_t ruleIndex{kInvalidIndex};
    uint32_t companionTapRuleIndex{kInvalidIndex};
    uint16_t vkCode{0};
    uint32_t tappingTermMs{200};
    bool     permissiveHold{false};
    bool     holdOnOtherKey{false};
    bool     suppressTrigger{false};
    uint32_t layerGateMask{0xFFFFFFFFU};
    uint8_t  priority{1};
};

struct CompiledMultiTap {
    uint32_t                 ruleIndex{kInvalidIndex};
    uint16_t                 vkCode{0};
    mask::rules::TriggerMode mode{mask::rules::TriggerMode::Tap};
    uint32_t                 tappingTermMs{200};
    bool                     suppressTrigger{false};
    uint32_t                 layerGateMask{0xFFFFFFFFU};
    uint8_t                  priority{1};
};

struct CompiledChord {
    uint32_t ruleIndex{kInvalidIndex};
    uint32_t keyStartIdx{0};
    uint32_t keyCount{0}; // indexes CompiledRuleSnapshot::chordTriggerVks[]
    uint32_t chordWindowMs{25};
    bool     suppressTrigger{false};
    uint32_t layerGateMask{0xFFFFFFFFU};
    uint8_t  priority{1};
};

struct CompiledSocdPair {
    uint32_t              ruleIndex{kInvalidIndex};
    uint16_t              primaryVk{0};
    uint16_t              opposingVk{0};
    mask::rules::SocdMode socdMode{mask::rules::SocdMode::LastInput};
    bool                  suppressTrigger{false};
    uint32_t              layerGateMask{0xFFFFFFFFU};
    uint8_t               priority{1};
};

struct CompiledRadialSlice {
    char     label[64]{};
    char     iconHint[32]{};
    uint32_t colorRgb{0x38BDF8U};
    char     actionKind[32]{};
    char     targetId[64]{};
};

struct CompiledRadialMenu {
    uint32_t ruleIndex{kInvalidIndex};
    uint32_t sliceStart{0};
    uint32_t sliceCount{0};
};

struct CompiledCommand {
    uint32_t  ruleIndex{kInvalidIndex};
    uint32_t  actionIndex{kInvalidIndex};
    bool      isShellCommand{false};
    bool      untrustedImport{false};
    StringRef commandTextRef{};
};

static_assert(std::is_trivially_copyable_v<StringRef>);
static_assert(std::is_trivially_copyable_v<LayerMouseCurve>);
static_assert(std::is_trivially_copyable_v<CompiledLayerGamepad>);
static_assert(std::is_trivially_copyable_v<Template16x16>);
static_assert(std::is_trivially_copyable_v<Template32x32>);
static_assert(std::is_trivially_copyable_v<CompiledScreenRoi>);
static_assert(std::is_trivially_copyable_v<CompiledCondition>);
static_assert(std::is_trivially_copyable_v<CompiledAction>);
static_assert(std::is_trivially_copyable_v<CompiledRule>);
static_assert(std::is_trivially_copyable_v<CompiledTapHold>);
static_assert(std::is_trivially_copyable_v<CompiledMultiTap>);
static_assert(std::is_trivially_copyable_v<CompiledChord>);
static_assert(std::is_trivially_copyable_v<CompiledSocdPair>);
static_assert(std::is_trivially_copyable_v<CompiledRadialSlice>);
static_assert(std::is_trivially_copyable_v<CompiledRadialMenu>);
static_assert(std::is_trivially_copyable_v<CompiledCommand>);

/**
 * @brief Flat, cache-aligned, immutable compiled rule snapshot.
 * Zero heap allocations or pointer chasing when evaluated by real-time workers.
 */
struct alignas(mask::core::kCacheLineSize) CompiledRuleSnapshot {
    uint64_t generation{0ULL};
    char     profileId[64]{};
    char     profileName[64]{};

    std::array<LayerMouseCurve, kMaxSnapshotLayers>      layerMouseCurves{};
    std::array<CompiledLayerGamepad, kMaxSnapshotLayers> layerGamepadProfiles{};
    std::array<uint32_t, kMaxSnapshotLayers>             layerColorsRgb{};
    uint32_t                                             definedLayerMask{1U};

    std::array<uint64_t, 4> watchedVkMask{};
    std::array<uint64_t, 4> suppressedVkMask{};
    std::array<uint64_t, 4> remapWatchedVkMask{};

    std::vector<CompiledRule>        rules;
    std::vector<CompiledCondition>   conditions;
    std::vector<CompiledAction>      actions;
    std::vector<CompiledScreenRoi>   screenRois;
    std::vector<Template16x16>       templates16x16;
    std::vector<Template32x32>       templates32x32;
    std::vector<mask::rules::Point2f> curvePoints;
    std::vector<CompiledTapHold>     tapHolds;
    std::vector<CompiledMultiTap>    multiTaps;
    std::vector<CompiledChord>       chords;
    std::vector<uint16_t>            chordTriggerVks;
    std::vector<CompiledSocdPair>    socdPairs;
    std::vector<CompiledRadialMenu>  radialMenus;
    std::vector<CompiledRadialSlice> radialSlices;
    std::vector<CompiledCommand>     commands;
    std::vector<char>                stringPool;

    // Lookup tables made by BuildLookup, so an input looks only at the rules for its own key.
    // Rules for key k are keyRules[keyRuleStart[k] .. keyRuleStart[k + 1]), in rule order, which is the order
    // they fire in. Codes above 255 share the last bucket, so a caller still compares triggerVk.
    static constexpr size_t               kKeyBuckets = 257U;
    std::array<uint32_t, kKeyBuckets + 1U> keyRuleStart{};
    std::vector<uint32_t>                 keyRules;
    std::vector<uint32_t>                 polledRules;             // the only rules an engine pass has to look at, in rule order
    std::array<uint64_t, 4>               tapDanceVkMask{};        // keys with a tap-hold, double, triple or tap-then-hold rule
    bool                                  hasTapDance{false};
    bool                                  readsForegroundApp{false}; // some rule is limited to one app
    bool                                  namesDevices{false};       // some rule is limited to one keyboard or mouse

    // Cold-path string -> slot lookup tables (compiled once per snapshot; runtime uses integer slots only)
    std::unordered_map<std::string, uint16_t> varNameToSlot;
    std::unordered_map<std::string, uint16_t> cooldownNameToSlot;

    void BuildLookup();

    [[nodiscard]] std::span<const uint32_t> RulesForKey(uint16_t vk) const noexcept {
        const size_t b = (vk < kKeyBuckets - 1U) ? vk : kKeyBuckets - 1U;
        return {keyRules.data() + keyRuleStart[b], keyRuleStart[b + 1U] - keyRuleStart[b]};
    }

    [[nodiscard]] std::string_view GetString(StringRef ref) const noexcept;
    [[nodiscard]] const CompiledRule* GetRule(uint32_t ruleIdx) const noexcept;

    [[nodiscard]] size_t ScreenRoiCount() const noexcept { return screenRois.size(); }
    [[nodiscard]] bool HasAnyScreenRois() const noexcept { return !screenRois.empty(); }
    [[nodiscard]] const CompiledScreenRoi* GetScreenRoi(size_t idx) const noexcept;
    [[nodiscard]] const uint8_t* GetTemplate16x16Data(uint32_t templateIdx) const noexcept;
    [[nodiscard]] const uint8_t* GetTemplate32x32Data(uint32_t templateIdx) const noexcept;

    template <typename Fn>
    void ForEachScreenRoi(Fn&& fn) const {
        for (const auto& roi : screenRois) {
            fn(roi);
        }
    }

    [[nodiscard]] static bool IsBitSet256(const std::array<uint64_t, 4>& mask, uint16_t vk) noexcept {
        const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
        if (b == 0U) return false;
        return ((mask[b >> 6U] >> (b & 63U)) & 1ULL) != 0ULL;
    }

    [[nodiscard]] bool IsVkWatched(uint16_t vk) const noexcept {
        return IsBitSet256(watchedVkMask, vk);
    }
    [[nodiscard]] bool IsVkSuppressed(uint16_t vk) const noexcept {
        return IsBitSet256(suppressedVkMask, vk);
    }
    [[nodiscard]] bool IsVkRemapWatched(uint16_t vk) const noexcept {
        return IsBitSet256(remapWatchedVkMask, vk);
    }
    [[nodiscard]] bool HasAnyRemapRules() const noexcept {
        return (remapWatchedVkMask[0] | remapWatchedVkMask[1] |
                remapWatchedVkMask[2] | remapWatchedVkMask[3]) != 0ULL;
    }

    [[nodiscard]] const CompiledRule* FindBestRemapRule(
        uint16_t vk,
        uint32_t activeLayerMask,
        std::string_view deviceId = {},
        bool* outHasDeviceSpecific = nullptr
    ) const noexcept;

    [[nodiscard]] size_t CollectRemapRulesForVk(
        uint16_t vk,
        uint32_t activeLayerMask,
        const CompiledRule** outRules,
        size_t maxOut
    ) const noexcept;

    [[nodiscard]] const LayerMouseCurve& GetLayerMouseCurve(uint8_t layer) const noexcept;
    [[nodiscard]] const CompiledLayerGamepad& GetLayerGamepadProfile(uint8_t layer) const noexcept;

    [[nodiscard]] uint16_t FindVarSlot(std::string_view name) const noexcept;
    [[nodiscard]] uint16_t FindCooldownSlot(std::string_view name) const noexcept;

    void ApplyMasksToSharedState(mask::core::EngineSharedState& state) const noexcept;
};

/**
 * @brief Thread-safe snapshot publisher/holder for UI -> Real-Time Worker swap,
 *        plus lock-free ScreenRoi sensor bitmask mailbox updated by PixelTriggerEngine.
 *
 * Hot-path workers check `PublishedGeneration()` (single acquire atomic load) at tick boundaries
 * and only call `AcquireSnapshot()` when the generation changes.
 */
class alignas(mask::core::kCacheLineSize) CompiledSnapshotHolder {
public:
    CompiledSnapshotHolder() noexcept = default;
    ~CompiledSnapshotHolder() noexcept = default;

    CompiledSnapshotHolder(const CompiledSnapshotHolder&) = delete;
    CompiledSnapshotHolder& operator=(const CompiledSnapshotHolder&) = delete;

    void PublishSnapshot(
        std::shared_ptr<const CompiledRuleSnapshot> snapshot,
        mask::core::EngineSharedState* sharedState = nullptr
    ) noexcept;

    [[nodiscard]] std::shared_ptr<const CompiledRuleSnapshot> AcquireSnapshot() const noexcept;

    [[nodiscard]] uint64_t PublishedGeneration() const noexcept {
        return publishedGen_.load(std::memory_order_acquire);
    }

    void PublishScreenRoiStates(uint64_t snapshotGen, const uint64_t* matchedBits, size_t wordCount) noexcept;
    void SetScreenRoiMatched(uint64_t snapshotGen, uint32_t roiIndex, bool matched) noexcept;
    [[nodiscard]] bool IsScreenRoiMatched(uint64_t snapshotGen, uint32_t roiIndex) const noexcept;
    void ClearScreenRoiStates() noexcept;

private:
    mutable SRWLOCK                             lock_ = SRWLOCK_INIT;
    std::shared_ptr<const CompiledRuleSnapshot> currentSnapshot_{};
    // Replaced snapshots, kept until no engine thread holds them so the publisher frees them, not a worker.
    std::vector<std::shared_ptr<const CompiledRuleSnapshot>> retired_{};
    alignas(mask::core::kCacheLineSize) std::atomic<uint64_t> publishedGen_{0ULL};
    alignas(mask::core::kCacheLineSize) std::atomic<uint64_t> roiGen_{0ULL};
    std::array<std::atomic<uint64_t>, 4>                      roiMatchedBits_{};
};

/**
 * @brief Compiles a resolved `mask::rules::RuleProfile` (or `RuleWorkspace`) into an immutable
 *        `CompiledRuleSnapshot`. Cold-path only.
 */
class RuleCompiler {
public:
    [[nodiscard]] static std::shared_ptr<const CompiledRuleSnapshot> Compile(
        const mask::rules::RuleProfile& effectiveProfile,
        uint64_t generation = 0ULL
    );

    [[nodiscard]] static std::shared_ptr<const CompiledRuleSnapshot> CompileWorkspace(
        const mask::rules::RuleWorkspace& workspace,
        uint64_t generation = 0ULL
    );
};

} // namespace mask::runtime
