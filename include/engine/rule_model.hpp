#pragma once

// Schema v3 dynamic composable Rule Chain model for Mask:
// - RuleWorkspace (Global Base + unlimited RuleProfiles + device nicknames + inheritance)
// - RuleProfile (32 layers max ID 0..31, AutoSwitchConfig, per-layer mouse curves & gamepad profiles)
// - RuleChain (TriggerNode -> ConditionGroup (up to 4) -> unbounded ActionNode pipeline)
// - 5 Quick-Start Templates + one-way legacy v1/v2/v3 binary (.bin) -> v3 migration.

#include "core/core_contracts.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mask::rules {

inline constexpr uint32_t kRuleSchemaVersion         = 3U;
inline constexpr uint8_t  kMaxLayerId                = 31U; // 32 layers (0..31)
inline constexpr size_t   kMaxConditionNodesPerGroup = 4U;

struct Point2f {
    float x{0.0f};
    float y{0.0f};
};

struct DeviceNickname {
    std::string deviceId;
    uint16_t    vid{0};
    uint16_t    pid{0};
    std::string nickname;
};

struct AutoSwitchConfig {
    bool        enabled{false};
    std::string matchExe;
    std::string matchWindowTitle;
};

struct MouseCurveConfig {
    bool  enabled{false};
    float sensMultiplier{1.0f};
    float accelStrength{0.0f};
    float xScale{1.0f};
    float yScale{1.0f};
};

struct GamepadProfileConfig {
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

struct LayerDef {
    uint8_t              id{0}; // 0..31
    std::string          name{"Base"};
    uint32_t             colorRgb{0x38BDF8U};
    MouseCurveConfig     mouseCurve{};
    GamepadProfileConfig gamepadProfile{};
};

enum class CategoryHint : uint8_t {
    Auto     = 0,
    Remap    = 1,
    Macro    = 2,
    Trigger  = 3,
    Sequence = 4
};

enum class ChainPriority : uint8_t {
    Low      = 0,
    Normal   = 1,
    High     = 2,
    Realtime = 3
};

enum class ConcurrencyPolicy : uint8_t {
    Ignore   = 0,
    Restart  = 1,
    Queue    = 2,
    Cancel   = 3,
    Parallel = 4
};

enum class JitterMode : uint8_t {
    Exact    = 0,
    Uniform  = 1,
    Gaussian = 2
};

struct JitterConfig {
    JitterMode mode{JitterMode::Exact};
    uint8_t    percent{0}; // 0..50
};

enum class FeedbackMode : uint8_t {
    None      = 0,
    AudioTick = 1,
    Toast     = 2
};

struct ChainSettings {
    ChainPriority     priority{ChainPriority::Normal};
    ConcurrencyPolicy concurrency{ConcurrencyPolicy::Restart};
    uint8_t           maxParallelInstances{4U}; // Clamped 1..8 when ConcurrencyPolicy::Parallel
    uint32_t          cooldownMs{0};
    bool              suppressTrigger{false};
    bool              exclusiveMouseLock{false};
    uint32_t          layerGateMask{0xFFFFFFFFU};
    std::string       deviceId{"any"};
    std::string       appOverrideExe;
    float             speedScale{1.0f}; // 0.25f..4.0f
    JitterConfig      jitter{};         // Deprecated: always Exact/0 (timing jitter is node-local only)
    bool              releaseToAbort{false};
    FeedbackMode      feedback{FeedbackMode::None};
    // Appended (graph compiler): chains compiled from the same graph flow share a non-zero group
    // id so a Stop "Entire flow" action can cancel all of them. 0 = not part of a graph flow.
    uint32_t          flowGroupId{0};
};

// =====================================================================================
//  Trigger Node
// =====================================================================================

enum class TriggerType : uint8_t {
    Key           = 0,
    MouseButton   = 1,
    MouseWheel    = 2,
    GamepadButton = 3,
    GamepadAxis   = 4,
    MonitorWarp   = 5,
    AlwaysActive  = 6
};

enum class TriggerMode : uint8_t {
    Hold         = 0,
    Toggle       = 1,
    Tap          = 2,
    DoubleTap    = 3,
    TripleTap    = 4,
    TapHold      = 5,
    TapThenHold  = 6,
    Chord        = 7,
    Socd         = 8,
    AlwaysActive = 9,
    // Appended (graph compiler):
    Press        = 10, // Fires on press and runs to completion (release does not cancel)
    Release      = 11  // Fires when the key/button is released
};

enum class SocdMode : uint8_t {
    LastInput       = 0,
    FirstInput      = 1,
    Neutral         = 2,
    AbsolutePrimary = 3
};

struct SecondaryCode {
    uint16_t    vkCode{0};
    std::string codeStr;
};

struct TriggerNode {
    TriggerType                type{TriggerType::Key};
    uint16_t                   vkCode{0};
    std::string                codeStr;
    std::vector<SecondaryCode> secondaryCodes; // chords / SOCD opposing codes
    TriggerMode                mode{TriggerMode::Hold};
    uint32_t                   holdThresholdMs{200};
    uint32_t                   tappingTermMs{200};
    uint32_t                   chordWindowMs{50};
    uint32_t                   debounceMs{0};
    bool                       permissiveHold{false};
    bool                       holdOnOtherKey{false};
    SocdMode                   socdMode{SocdMode::LastInput};
    uint16_t                   telemetrySlot{0}; // Graph telemetry slot stamped on fire (0 = none)

    void AddSecondaryCode(uint16_t vk, std::string_view code = {});
};

// =====================================================================================
//  Condition Group (up to 4 ConditionNodes)
// =====================================================================================

enum class ConditionGroupOp : uint8_t {
    And = 0,
    Or  = 1
};

enum class ConditionKind : uint8_t {
    ScreenRoi  = 0,
    AudioPeak  = 1,
    StateCheck = 2
};

enum class ConditionFailPolicy : uint8_t {
    BlockChain   = 0,
    SkipNextNode = 1
};

enum class ColorSpaceMode : uint8_t {
    Hsv    = 0,
    CieLab = 1,
    Rgb    = 2
};

enum class RoiMatchMode : uint8_t {
    ColorMatch  = 0,
    ColorChange = 1,
    TemplateSad = 2
};

enum class RoiAnchor : uint8_t {
    Fixed          = 0,
    ScreenCenter   = 1,
    CursorRelative = 2
};

struct ScreenRoiCondition {
    ColorSpaceMode                    colorSpace{ColorSpaceMode::Rgb};
    RoiMatchMode                      matchMode{RoiMatchMode::ColorMatch};
    mask::core::ColorTriggerMatchRule matchRule{mask::core::ColorTriggerMatchRule::AnyPixel};
    RoiAnchor                         anchor{RoiAnchor::ScreenCenter};
    int32_t                           offsetX{0};
    int32_t                           offsetY{0};
    uint8_t                           radiusPx{2};
    uint8_t                           monitorIndex{0};
    float                             targetColor[3]{255.0f, 50.0f, 50.0f};
    float                             tolerance[3]{28.0f, 28.0f, 28.0f};
    uint32_t                          persistenceFrames{1};
    double                            reactionDelayMs{0.0};
    double                            reactionJitterMs{0.0};
    uint8_t                           templateSize{16}; // 16 or 32
    std::vector<uint8_t>              templatePixels;
};

enum class AudioBand : uint8_t {
    Full = 0,
    Low  = 1,
    Mid  = 2,
    High = 3
};

struct AudioPeakCondition {
    AudioBand band{AudioBand::Full};
    float     thresholdDb{-20.0f};
    uint32_t  persistenceMs{0};
};

enum class StateCheckKind : uint8_t {
    KeyHeld       = 0,
    LayerIs       = 1,
    VarCompare    = 2,
    CooldownReady = 3,
    RandomChance  = 4
};

enum class CompareOp : uint8_t {
    Eq = 0,
    Ne = 1,
    Gt = 2,
    Ge = 3,
    Lt = 4,
    Le = 5
};

struct StateCheckCondition {
    StateCheckKind kind{StateCheckKind::KeyHeld};
    uint16_t       vkCode{0};
    std::string    codeStr;
    uint8_t        layerId{0};
    std::string    varName;
    CompareOp      compareOp{CompareOp::Eq};
    double         compareVal{0.0};
};

struct ConditionNode {
    ConditionKind       kind{ConditionKind::ScreenRoi};
    bool                invert{false};
    ConditionFailPolicy onFail{ConditionFailPolicy::BlockChain};
    ScreenRoiCondition  screenRoi{};
    AudioPeakCondition  audioPeak{};
    StateCheckCondition stateCheck{};
};

struct ConditionGroup {
    ConditionGroupOp           op{ConditionGroupOp::And};
    std::vector<ConditionNode> nodes; // up to kMaxConditionNodesPerGroup (4)
};

// =====================================================================================
//  Action Nodes
// =====================================================================================

enum class ActionNodeKind : uint8_t {
    KeyAction     = 0,
    RepeatOutput  = 1,
    PointerDelta  = 2,
    Wait          = 3,
    LoopStart     = 4,
    LoopEnd       = 5,
    IfCheck       = 6,
    ElseBranch    = 7,
    EndIf         = 8,
    LayerAction   = 9,
    SetVar        = 10,
    StartCooldown = 11,
    GamepadOutput = 12,
    RadialMenu    = 13,
    WarpToMonitor = 14,
    SwitchProfile = 15,
    LaunchProgram = 16,
    RunCommand    = 17,
    StopFlow      = 18  // Appended (graph compiler): ends the run / flow / all flows
};

enum class KeyActionMode : uint8_t {
    Tap           = 0,
    HoldWhileHeld = 1,
    DownOnly      = 2,
    UpOnly        = 3
};

struct KeyActionData {
    KeyActionMode               mode{KeyActionMode::Tap};
    uint16_t                    vkCode{0};
    std::string                 codeStr;
    double                      downMs{15.0}; // 0 ms supported (no floor cap)
    double                      upMs{0.0};    // 0 ms supported (no floor cap)
    std::optional<JitterConfig> jitterOverride;
    mask::core::KeySend         send{mask::core::KeySend::Settings};
};

enum class RepeatTimingMode : uint8_t {
    CpsDuty  = 0,
    DownUpMs = 1
};

struct RepeatOutputData {
    uint16_t                    vkCode{mask::core::kVkLeftButton};
    std::string                 codeStr{"VK_LBUTTON"};
    RepeatTimingMode            timingMode{RepeatTimingMode::CpsDuty};
    double                      cps{20.0};
    double                      dutyPct{50.0};
    double                      downMs{25.0}; // 0 ms supported (no floor cap)
    double                      upMs{25.0};   // 0 ms supported (no floor cap)
    uint32_t                    repeats{0};   // 0 = infinite while held / toggled
    int32_t                     mouseDeltaX{0};
    int32_t                     mouseDeltaY{0};
    std::optional<JitterConfig> jitterOverride;

    [[nodiscard]] double EffectiveDownMs() const noexcept;
    [[nodiscard]] double EffectiveUpMs() const noexcept;
    [[nodiscard]] double EffectiveCps() const noexcept;
    [[nodiscard]] bool   IsUnstableTiming() const noexcept;
    void                 SyncDownUpFromCpsDuty() noexcept;
    void                 SyncCpsDutyFromDownUp() noexcept;
};

enum class PointerDeltaMode : uint8_t {
    RelativeBezier = 0,
    AbsoluteMove   = 1,
    Scroll         = 2
};

struct PointerDeltaData {
    PointerDeltaMode     mode{PointerDeltaMode::RelativeBezier};
    std::vector<Point2f> curve{{0.0f, 0.0f}, {12.0f, -6.0f}, {24.0f, 0.0f}}; // default 3+ points
    double               durationMs{20.0};
    float                smoothing{0.5f}; // 0.0..1.0
    float                variancePx[2]{0.0f, 0.0f};
    int32_t              absX{0};
    int32_t              absY{0};
    int32_t              scrollWheel{0};
    int32_t              scrollPan{0};
};

struct WaitActionData {
    double                      waitMs{50.0}; // 0 ms supported
    bool                        waitUntilCondition{false};
    ConditionNode               condition{};
    uint32_t                    timeoutMs{2000};
    std::optional<JitterConfig> jitterOverride;
};

struct LoopStartData {
    uint32_t      count{0}; // 0 = infinite
    bool          whileHeld{false};
    bool          hasWhileCondition{false};
    ConditionNode whileCondition{};
};

struct IfCheckData {
    ConditionNode condition{};
};

enum class LayerActionMode : uint8_t {
    Momentary = 0, // MO
    Toggle    = 1, // TG
    OneShot   = 2, // OSL
    Set       = 3  // Set
};

struct LayerActionData {
    LayerActionMode mode{LayerActionMode::Momentary};
    uint8_t         targetLayer{0}; // 0..31
};

enum class SetVarOp : uint8_t {
    Set    = 0,
    Inc    = 1,
    Dec    = 2,
    Toggle = 3
};

struct SetVarData {
    std::string name;
    SetVarOp    op{SetVarOp::Set};
    double      value{0.0};
};

struct StartCooldownData {
    std::string name;
    uint32_t    durationMs{1000};
};

enum class GamepadOutputTarget : uint8_t {
    Button       = 0,
    LeftStickX   = 1,
    LeftStickY   = 2,
    RightStickX  = 3,
    RightStickY  = 4,
    LeftTrigger  = 5,
    RightTrigger = 6
};

struct GamepadOutputData {
    GamepadOutputTarget target{GamepadOutputTarget::Button};
    uint16_t            buttonMask{0};
    std::string         controlStr;
    float               value{1.0f};
    bool                isHold{false};
    double              durationMs{15.0};
};

struct RadialSlice {
    std::string label;
    std::string iconHint;
    uint32_t    colorRgb{0x38BDF8U};
    std::string actionKind;
    std::string targetId;
};

struct RadialMenuData {
    std::vector<RadialSlice> slices;
};

struct WarpToMonitorData {
    int32_t monitorIdx{0};
};

struct SwitchProfileData {
    std::string profileId;
};

struct CommandActionData {
    std::string commandText;
    bool        untrustedImport{false};
};

enum class StopScope : uint8_t {
    ThisRun    = 0, // End this chain instance
    EntireFlow = 1, // Also cancel running chains with the same ChainSettings::flowGroupId
    AllFlows   = 2  // Cancel every running chain
};

struct StopFlowData {
    StopScope scope{StopScope::ThisRun};
};

struct ActionNode {
    ActionNodeKind    kind{ActionNodeKind::KeyAction};
    KeyActionData     keyAction{};
    RepeatOutputData  repeatOutput{};
    PointerDeltaData  pointerDelta{};
    WaitActionData    wait{};
    LoopStartData     loopStart{};
    IfCheckData       ifCheck{};
    LayerActionData   layerAction{};
    SetVarData        setVar{};
    StartCooldownData startCooldown{};
    GamepadOutputData gamepadOutput{};
    RadialMenuData    radialMenu{};
    WarpToMonitorData warpToMonitor{};
    SwitchProfileData switchProfile{};
    CommandActionData command{};
    StopFlowData      stopFlow{};      // Appended (graph compiler)
    uint16_t          telemetrySlot{0}; // Graph telemetry slot stamped on execution (0 = none)
};

// =====================================================================================
//  RuleChain, RuleProfile, RuleWorkspace
// =====================================================================================

struct RuleChain {
    std::string             id;
    std::string             name{"New Rule"};
    bool                    enabled{false};
    bool                    pinned{false};
    bool                    expanded{false};
    bool                    wrapRows{true};
    bool                    popOutEditor{false};
    CategoryHint            category{CategoryHint::Auto};
    ChainSettings           settings{};
    TriggerNode             trigger{};
    ConditionGroup          conditions{};
    std::vector<ActionNode> actions;

    [[nodiscard]] CategoryHint EffectiveCategory() const noexcept;
    [[nodiscard]] bool         HasUntrustedCommands() const noexcept;
    void                       MarkAllCommandsUntrusted(bool untrusted = true) noexcept;
};

struct RuleProfile {
    uint32_t               schemaVersion{kRuleSchemaVersion};
    std::string            profileId;
    std::string            name{"Default"};
    bool                   inheritsGlobal{true};
    AutoSwitchConfig       autoSwitch{};
    std::vector<LayerDef>  layers;
    std::vector<RuleChain> rules;

    void EnsureBaseLayer();
    [[nodiscard]] const LayerDef* FindLayer(uint8_t layerId) const noexcept;
    [[nodiscard]] LayerDef*       FindLayer(uint8_t layerId) noexcept;
};

struct RuleWorkspace {
    RuleProfile                 globalBase;
    std::vector<RuleProfile>    profiles;
    size_t                      activeProfileIdx{0};
    std::vector<DeviceNickname> deviceNicknames;

    RuleWorkspace();

    void EnsureValidDefaults();
    [[nodiscard]] RuleProfile ResolveEffectiveProfile(size_t profIdx) const;
    [[nodiscard]] bool        DeleteProfile(size_t profIdx) noexcept;
    [[nodiscard]] std::string ResolveDeviceDisplayName(
        std::string_view deviceId,
        uint16_t vid = 0,
        uint16_t pid = 0
    ) const;
    void SetDeviceNickname(const DeviceNickname& nick);
};

// =====================================================================================
//  Templates, Sanitization, String / VK Helpers & Legacy Binary Migration
// =====================================================================================

enum class TemplateKind : uint8_t {
    BlankChain        = 0,
    SimpleRemap       = 1,
    RapidFireRepeat   = 2,
    ScreenTriggerBot  = 3,
    MultiStepSequence = 4
};

[[nodiscard]] RuleChain CreateRuleFromTemplate(TemplateKind kind);

void SanitizeConditionNode(ConditionNode& node);
void SanitizeActionNode(ActionNode& node);
void SanitizeRuleChain(RuleChain& rule);
void SanitizeRuleProfile(RuleProfile& profile);
void SanitizeRuleWorkspace(RuleWorkspace& workspace);

[[nodiscard]] std::string  GenerateUniqueId(std::string_view prefix);
[[nodiscard]] std::string  WideToUtf8(std::wstring_view ws);
[[nodiscard]] std::wstring Utf8ToWide(std::string_view utf8);
[[nodiscard]] std::string  VkToCodeString(uint16_t vk);
[[nodiscard]] uint16_t     CodeStringToVk(std::string_view codeStr) noexcept;

/**
 * @brief One-way migration reading legacy `profiles*.bin` (v1/v2/v3), `sequences*.bin`,
 *        `triggers*.bin`, and `remaps*.bin` in `dirPath` into unified Schema v3 profiles,
 *        preserving legacy `.bin` files as `.bin.bak` backups.
 * @return true if at least one legacy bank file was found and migrated cleanly.
 */
[[nodiscard]] bool MigrateLegacyBinsToWorkspace(const wchar_t* dirPath, RuleWorkspace& outWorkspace);

} // namespace mask::rules
