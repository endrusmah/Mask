// Node catalog table: ports, parameters, defaults and previews for every node kind.
// See include/graph/node_catalog.hpp for the editing rules (append only, keys are persisted).

#include "graph/node_catalog.hpp"
#include "ui/theme_monochrome.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace mask::graph {
namespace {

// ---- Small constexpr builder so the table below stays readable ---------------------------

struct B {
    ParamDesc d;
    constexpr B(const char* key, const wchar_t* label, ParamType type,
                double def = 0.0, double mn = 0.0, double mx = 1.0, double step = 1.0,
                const wchar_t* unit = nullptr) noexcept
        : d{key, label, type, def, mn, mx, step, unit, nullptr, 0U, -1, 0xFFFFFFFFU, "", 0U, nullptr} {}
    template <size_t N>
    constexpr B& Opt(const std::array<EnumOption, N>& o) noexcept {
        d.options = o.data();
        d.optionCount = static_cast<uint8_t>(N);
        return *this;
    }
    constexpr B& If(int idx, uint32_t mask) noexcept { d.showIfParam = static_cast<int8_t>(idx); d.showIfMask = mask; return *this; }
    constexpr B& Txt(const char* t) noexcept { d.defText = t; return *this; }
    constexpr B& Fl(uint8_t f) noexcept { d.flags = f; return *this; }
    constexpr B& Sec(const wchar_t* s) noexcept { d.section = s; return *this; }
    constexpr operator ParamDesc() const noexcept { return d; }
};

constexpr uint32_t Bit(int v) noexcept { return 1U << static_cast<uint32_t>(v); }

// ---- Shared option lists -----------------------------------------------------------------

constexpr std::array<EnumOption, 4> kTriggerModes{{
    {L"On press", 0}, {L"On release", 1}, {L"While held", 2}, {L"Toggle", 3}}};
constexpr std::array<EnumOption, 5> kMouseButtons{{
    {L"Left", 1}, {L"Right", 2}, {L"Middle", 4}, {L"X1", 5}, {L"X2", 6}}};
constexpr std::array<EnumOption, 3> kArming{{
    {L"Always active", 0}, {L"While key held", 1}, {L"Toggle key", 2}}};
constexpr std::array<EnumOption, 3> kAnchors{{
    {L"Screen center", 0}, {L"Fixed spot", 1}, {L"Near cursor", 2}}};
constexpr std::array<EnumOption, 2> kDetect{{
    {L"Match color", 0}, {L"Color changed", 1}}};
constexpr std::array<EnumOption, 2> kSampling{{
    {L"Any pixel", 0}, {L"Zone average", 1}}};
constexpr std::array<EnumOption, 3> kColorModels{{
    {L"RGB", 0}, {L"HSV", 1}, {L"Perceptual", 2}}};
constexpr std::array<EnumOption, 5> kJitter{{
    {L"None", 0}, {L"\u00B15%", 5}, {L"\u00B110%", 10}, {L"\u00B120%", 20}, {L"\u00B135%", 35}}};
constexpr std::array<EnumOption, 4> kClickActions{{
    {L"Click", 0}, {L"Press", 1}, {L"Release", 2}, {L"Double", 3}}};
constexpr std::array<EnumOption, 2> kClickTiming{{
    {L"Hold / release", 0}, {L"Clicks per second", 1}}};
constexpr std::array<EnumOption, 5> kKeyModes{{
    {L"Tap", 0}, {L"Hold for", 1}, {L"Press", 2}, {L"Release", 3}, {L"Follow trigger", 4}}};
constexpr std::array<EnumOption, 3> kKeySends{{
    {L"Same as Settings", 0}, {L"Virtual keyboard", 1}, {L"Windows", 2}}};
constexpr std::array<EnumOption, 2> kMoveModes{{
    {L"By amount", 0}, {L"To a spot", 1}}};
constexpr std::array<EnumOption, 4> kScrollDirs{{
    {L"Up", 0}, {L"Down", 1}, {L"Left", 2}, {L"Right", 3}}};
constexpr std::array<EnumOption, 2> kWarpPlace{{
    {L"Center", 0}, {L"Keep relative", 1}}};
constexpr std::array<EnumOption, 6> kIfChecks{{
    {L"Key held", 0}, {L"Color matches", 1}, {L"Active layer is", 2},
    {L"Switch is on", 3}, {L"Flow active", 4}, {L"Random chance", 5}}};
constexpr std::array<EnumOption, 5> kGateOps{{
    {L"Toggle", 0}, {L"Set on", 1}, {L"Set off", 2}, {L"Pass if on", 3}, {L"Pass if off", 4}}};
constexpr std::array<EnumOption, 4> kLayerModes{{
    {L"Set", 0}, {L"Hold while trigger held", 1}, {L"Toggle", 2}, {L"One shot", 3}}};
constexpr std::array<EnumOption, 3> kFlowOps{{
    {L"Toggle", 0}, {L"Enable", 1}, {L"Disable", 2}}};
constexpr std::array<EnumOption, 3> kStopScopes{{
    {L"This branch", 0}, {L"Entire flow", 1}, {L"All flows", 2}}};
constexpr std::array<EnumOption, 4> kAudioBands{{
    {L"Full range", 0}, {L"Low (<250 Hz)", 1}, {L"Mid", 2}, {L"High (>4 kHz)", 3}}};

constexpr uint32_t kArmKeyMask = Bit(1) | Bit(2);
constexpr uint32_t kSpotMask   = Bit(1) | Bit(2); // Fixed spot / near cursor show X/Y

// ---- Ports -------------------------------------------------------------------------------

constexpr const char* kInOnly[]    = {"in"};
constexpr const char* kOutOnly[]   = {"out"};
constexpr const char* kNextOnly[]  = {"next"};
constexpr const char* kIfOuts[]    = {"true", "false"};
constexpr const char* kLoopOuts[]  = {"body", "done"};
constexpr const char* kLoopIns[]   = {"in", "reset"};
constexpr const char* kChanceOuts[]= {"pass", "fail"};
constexpr const char* kWaitOuts[]  = {"matched", "timeout"};

// ---- Parameters per kind (order == p::<Kind> enums) --------------------------------------

constexpr ParamDesc kMouseTriggerParams[] = {
    B("button", L"Button", ParamType::Enum, 5).Opt(kMouseButtons).Sec(L"Input"),
    B("mode", L"Fires", ParamType::Enum, 2).Opt(kTriggerModes),
    B("device", L"Device", ParamType::Device).Txt("any"),
    B("suppress", L"Block original input", ParamType::Bool, 0),
};
constexpr ParamDesc kKeyTriggerParams[] = {
    B("key", L"Key", ParamType::Key, 0x70).Txt("VK_F1").Sec(L"Input"),
    B("mode", L"Fires", ParamType::Enum, 0).Opt(kTriggerModes),
    B("device", L"Device", ParamType::Device).Txt("any"),
    B("suppress", L"Block original input", ParamType::Bool, 0),
};
constexpr ParamDesc kColorMatchParams[] = {
    B("monitor", L"Screen", ParamType::Monitor, 0, 0, 7).Sec(L"Where to look"),
    B("anchor", L"Spot", ParamType::Enum, 0).Opt(kAnchors),
    B("x", L"X", ParamType::Int, 0, -8192, 8192, 1, L"px").If(1, kSpotMask),
    B("y", L"Y", ParamType::Int, 0, -8192, 8192, 1, L"px").If(1, kSpotMask),
    B("color", L"Target color", ParamType::Color, 0xFF3232).Sec(L"What to match"),
    B("detect", L"Detect", ParamType::Enum, 0).Opt(kDetect),
    B("sampling", L"Sampling", ParamType::Enum, 0).Opt(kSampling),
    B("model", L"Color model", ParamType::Enum, 0).Opt(kColorModels),
    B("tolerance", L"Color leeway", ParamType::Int, 28, 0, 255, 1),
    B("radius", L"Sample radius", ParamType::Int, 2, 0, 15, 1, L"px"),
    B("confirm_frames", L"Checks in a row", ParamType::Int, 1, 1, 30, 1),
    B("reaction_ms", L"Reaction delay", ParamType::Float, 0, 0, 2000, 0.1, L"ms").Fl(kParamSubMs),
    B("arming", L"Armed", ParamType::Enum, 0).Opt(kArming).Sec(L"Arming"),
    B("arm_key", L"Arming key", ParamType::Key, 0x06).Txt("VK_XBUTTON2").If(12, kArmKeyMask),
};
constexpr ParamDesc kTimerParams[] = {
    B("interval_ms", L"Every", ParamType::Float, 1000, 1, 3600000, 1, L"ms").Fl(kParamLogScale).Sec(L"Timing"),
    B("arming", L"Armed", ParamType::Enum, 0).Opt(kArming),
    B("arm_key", L"Arming key", ParamType::Key, 0x75).Txt("VK_F6").If(1, kArmKeyMask),
};
constexpr ParamDesc kInterceptParams[] = {
    B("key", L"Intercept", ParamType::Key, 0x14).Txt("VK_CAPITAL").Sec(L"Input"),
    B("device", L"Device", ParamType::Device).Txt("any"),
    B("suppress", L"Block original input", ParamType::Bool, 1),
    B("layer", L"Only on layer", ParamType::Layer, 0, 0, 3),
};
constexpr ParamDesc kAudioParams[] = {
    B("band", L"Band", ParamType::Enum, 0).Opt(kAudioBands).Sec(L"Sound"),
    B("threshold_db", L"Louder than", ParamType::Float, -20, -96, 0, 0.5, L"dB"),
    B("hold_ms", L"For at least", ParamType::Float, 0, 0, 5000, 1, L"ms"),
};

constexpr ParamDesc kIfElseParams[] = {
    B("check", L"Check", ParamType::Enum, 0).Opt(kIfChecks).Sec(L"Condition"),
    B("negate", L"Invert result", ParamType::Bool, 0),
    B("key", L"Key", ParamType::Key, 0xA0).Txt("VK_LSHIFT").If(0, Bit(0)),
    B("layer", L"Layer", ParamType::Layer, 0, 0, 3).If(0, Bit(2)),
    B("gate", L"Switch name", ParamType::Text).Txt("gate").If(0, Bit(3)),
    B("flow", L"Flow", ParamType::NodeRef, 0).If(0, Bit(4)),
    B("chance", L"Chance", ParamType::Int, 50, 0, 100, 1, L"%").If(0, Bit(5)),
    B("monitor", L"Screen", ParamType::Monitor, 0, 0, 7).If(0, Bit(1)),
    B("anchor", L"Spot", ParamType::Enum, 0).Opt(kAnchors).If(0, Bit(1)),
    B("x", L"X", ParamType::Int, 0, -8192, 8192, 1, L"px").If(0, Bit(1)),
    B("y", L"Y", ParamType::Int, 0, -8192, 8192, 1, L"px").If(0, Bit(1)),
    B("color", L"Target color", ParamType::Color, 0xFF3232).If(0, Bit(1)),
    B("tolerance", L"Color leeway", ParamType::Int, 28, 0, 255, 1).If(0, Bit(1)),
    B("radius", L"Sample radius", ParamType::Int, 2, 0, 15, 1, L"px").If(0, Bit(1)),
};
constexpr ParamDesc kWhileHeldParams[] = {
    B("key", L"While held", ParamType::Key, 0).Txt("").Sec(L"Loop"),  // 0 = the flow's trigger key
};
constexpr ParamDesc kLoopParams[] = {
    B("times", L"Repeat", ParamType::Int, 10, 1, 100000, 1, L"times").Fl(kParamLogScale).Sec(L"Loop"),
    B("infinite", L"Repeat forever", ParamType::Bool, 0),
};
constexpr ParamDesc kGateParams[] = {
    B("name", L"Switch name", ParamType::Text).Txt("gate").Sec(L"State"),
    B("op", L"Do", ParamType::Enum, 0).Opt(kGateOps),
};
constexpr ParamDesc kChanceParams[] = {
    B("percent", L"Chance to pass", ParamType::Int, 50, 0, 100, 1, L"%").Sec(L"Routing"),
};
constexpr ParamDesc kCooldownParams[] = {
    B("duration_ms", L"Cooldown", ParamType::Float, 500, 0, 600000, 1, L"ms").Fl(kParamLogScale).Sec(L"Timing"),
};

constexpr ParamDesc kMouseClickParams[] = {
    B("action", L"Action", ParamType::Enum, 0).Opt(kClickActions).Sec(L"Click"),
    B("button", L"Button", ParamType::Enum, 1).Opt(kMouseButtons),
    B("times", L"Times", ParamType::Int, 1, 0, 1000000, 1).Fl(kParamLogScale), // 0 = until released
    B("timing", L"Set as", ParamType::Enum, 0).Opt(kClickTiming).Sec(L"Timing"),
    B("hold_ms", L"Hold time", ParamType::Float, 18, 0, 1000, 0.01, L"ms").If(3, Bit(0)).Fl(kParamSubMs | kParamHazard | kParamLogScale),
    B("release_ms", L"Release delay", ParamType::Float, 32, 0, 1000, 0.01, L"ms").If(3, Bit(0)).Fl(kParamSubMs | kParamHazard | kParamLogScale),
    B("cps", L"Clicks per second", ParamType::Float, 20, 0.1, 100000, 0.1).If(3, Bit(1)).Fl(kParamHazard | kParamLogScale),
    B("duty", L"Time held down", ParamType::Float, 50, 1, 99, 1, L"%").If(3, Bit(1)),
    B("jitter", L"Vary timing", ParamType::Enum, 0).Opt(kJitter),
    B("dx", L"Nudge X", ParamType::Int, 0, -500, 500, 1, L"px").Sec(L"Move after each click"),
    B("dy", L"Nudge Y", ParamType::Int, 0, -500, 500, 1, L"px"),
};
constexpr ParamDesc kKeystrokeParams[] = {
    B("key", L"Key", ParamType::Key, 0x45).Txt("VK_E").Sec(L"Key"),
    B("mode", L"Mode", ParamType::Enum, 0).Opt(kKeyModes),
    B("hold_ms", L"Hold time", ParamType::Float, 15, 0, 60000, 0.01, L"ms").If(1, Bit(0) | Bit(1)).Fl(kParamSubMs | kParamHazard | kParamLogScale),
    B("times", L"Times", ParamType::Int, 1, 1, 100000, 1).If(1, Bit(0)),
    B("gap_ms", L"Gap between taps", ParamType::Float, 15, 0, 60000, 0.01, L"ms").If(1, Bit(0)).Fl(kParamSubMs | kParamHazard | kParamLogScale),
    B("jitter", L"Vary timing", ParamType::Enum, 0).Opt(kJitter),
    // A release goes the way its press went, so "Release" has nothing to choose.
    B("send", L"Send with", ParamType::Enum, 0).Opt(kKeySends).If(1, ~Bit(3)).Sec(L"Sending"),
    B("batch", L"Send in batches", ParamType::Bool, 1).If(6, Bit(2)),
};
constexpr ParamDesc kMouseMoveParams[] = {
    B("mode", L"Move", ParamType::Enum, 0).Opt(kMoveModes).Sec(L"Move"),
    B("dx", L"Right / left", ParamType::Int, 0, -10000, 10000, 1, L"px").If(0, Bit(0)),
    B("dy", L"Down / up", ParamType::Int, 10, -10000, 10000, 1, L"px").If(0, Bit(0)),
    B("abs_x", L"Screen X", ParamType::Int, 0, -16384, 16384, 1, L"px").If(0, Bit(1)),
    B("abs_y", L"Screen Y", ParamType::Int, 0, -16384, 16384, 1, L"px").If(0, Bit(1)),
    B("duration_ms", L"Glide time", ParamType::Float, 0, 0, 5000, 1, L"ms"),
};
constexpr ParamDesc kScrollParams[] = {
    B("direction", L"Direction", ParamType::Enum, 1).Opt(kScrollDirs).Sec(L"Scroll"),
    B("ticks", L"Notches", ParamType::Int, 1, 1, 100, 1),
};
constexpr ParamDesc kDelayParams[] = {
    B("ms", L"Wait", ParamType::Float, 50, 0, 600000, 0.01, L"ms").Fl(kParamSubMs | kParamLogScale).Sec(L"Timing"),
    B("jitter", L"Vary", ParamType::Enum, 0).Opt(kJitter),
};
constexpr ParamDesc kWaitColorParams[] = {
    B("monitor", L"Screen", ParamType::Monitor, 0, 0, 7).Sec(L"Where to look"),
    B("anchor", L"Spot", ParamType::Enum, 0).Opt(kAnchors),
    B("x", L"X", ParamType::Int, 0, -8192, 8192, 1, L"px").If(1, kSpotMask),
    B("y", L"Y", ParamType::Int, 0, -8192, 8192, 1, L"px").If(1, kSpotMask),
    B("color", L"Target color", ParamType::Color, 0xFF3232).Sec(L"What to match"),
    B("detect", L"Detect", ParamType::Enum, 0).Opt(kDetect),
    B("sampling", L"Sampling", ParamType::Enum, 0).Opt(kSampling),
    B("model", L"Color model", ParamType::Enum, 0).Opt(kColorModels),
    B("tolerance", L"Color leeway", ParamType::Int, 28, 0, 255, 1),
    B("radius", L"Sample radius", ParamType::Int, 2, 0, 15, 1, L"px"),
    B("timeout_ms", L"Give up after", ParamType::Float, 2000, 0, 600000, 1, L"ms").Fl(kParamLogScale).Sec(L"Timeout"),
};
constexpr ParamDesc kWarpParams[] = {
    B("monitor", L"Screen", ParamType::Monitor, 0, 0, 7).Sec(L"Warp"),
    B("placement", L"Placement", ParamType::Enum, 0).Opt(kWarpPlace),
};
constexpr ParamDesc kLaunchParams[] = {
    B("path", L"Program", ParamType::Path).Txt("").Sec(L"Program"),
    B("args", L"Arguments", ParamType::Text).Txt(""),
};
constexpr ParamDesc kRunCmdParams[] = {
    B("command", L"Command", ParamType::Text).Txt("").Sec(L"Command"),
};
constexpr ParamDesc kSwitchLayerParams[] = {
    B("layer", L"Layer", ParamType::Layer, 1, 0, 3).Sec(L"Layer"),
    B("mode", L"Mode", ParamType::Enum, 0).Opt(kLayerModes),
};
constexpr ParamDesc kToggleFlowParams[] = {
    B("target", L"Flow", ParamType::NodeRef, 0).Sec(L"Target"),
    B("op", L"Do", ParamType::Enum, 0).Opt(kFlowOps),
};
constexpr ParamDesc kStopParams[] = {
    B("scope", L"Stop", ParamType::Enum, 0).Opt(kStopScopes).Sec(L"Stop"),
};

template <size_t N>
constexpr uint16_t Cnt(const ParamDesc (&)[N]) noexcept { return static_cast<uint16_t>(N); }
template <size_t N>
constexpr uint8_t PortCnt(const char* const (&)[N]) noexcept { return static_cast<uint8_t>(N); }

#define MASK_PORTS(arr) arr, PortCnt(arr)
#define MASK_NOPORTS nullptr, 0
#define MASK_PARAMS(arr) arr, Cnt(arr)

constexpr NodeDesc kCatalog[] = {
    // ---- Triggers ----
    {NodeKind::MouseTrigger, NodeCategory::Trigger, "mouse_trigger", L"Mouse button", L"TRIGGER",
     L"Starts the flow when a mouse button is pressed, released, held or toggled.",
     MASK_NOPORTS, MASK_PORTS(kOutOnly), MASK_PARAMS(kMouseTriggerParams), NodePreview::None, kNodeIsTrigger},
    {NodeKind::KeyTrigger, NodeCategory::Trigger, "key_trigger", L"Key press", L"TRIGGER",
     L"Starts the flow from a keyboard key.",
     MASK_NOPORTS, MASK_PORTS(kOutOnly), MASK_PARAMS(kKeyTriggerParams), NodePreview::None, kNodeIsTrigger},
    {NodeKind::ColorMatch, NodeCategory::Trigger, "color_match", L"Color on screen", L"TRIGGER",
     L"Starts the flow when a spot on screen matches (or changes from) a color.",
     MASK_NOPORTS, MASK_PORTS(kOutOnly), MASK_PARAMS(kColorMatchParams), NodePreview::RoiThumb,
     static_cast<uint8_t>(kNodeIsTrigger | kNodeSamplesScreen)},
    {NodeKind::TimerInterval, NodeCategory::Trigger, "timer_interval", L"Timer", L"TRIGGER",
     L"Starts the flow on a fixed interval.",
     MASK_NOPORTS, MASK_PORTS(kOutOnly), MASK_PARAMS(kTimerParams), NodePreview::TimingBar, kNodeIsTrigger},
    {NodeKind::InputIntercept, NodeCategory::Trigger, "input_intercept", L"Catch and remap", L"INTERCEPT",
     L"Catches a physical key or button, optionally blocking it, to remap it to new output.",
     MASK_NOPORTS, MASK_PORTS(kOutOnly), MASK_PARAMS(kInterceptParams), NodePreview::None, kNodeIsTrigger},
    {NodeKind::AudioLevel, NodeCategory::Trigger, "audio_level", L"Sound level", L"TRIGGER",
     L"Starts the flow when system audio gets louder than a threshold.",
     MASK_NOPORTS, MASK_PORTS(kOutOnly), MASK_PARAMS(kAudioParams), NodePreview::None, kNodeIsTrigger},

    // ---- Logic ----
    {NodeKind::IfElse, NodeCategory::Logic, "if_else", L"If / else", L"BRANCH",
     L"Sends the signal to true or false depending on a check.",
     MASK_PORTS(kInOnly), MASK_PORTS(kIfOuts), MASK_PARAMS(kIfElseParams), NodePreview::None, 0},
    {NodeKind::WhileHeld, NodeCategory::Logic, "while_held", L"While held", L"LOOP",
     L"Repeats the body for as long as a key or button stays held.",
     MASK_PORTS(kInOnly), MASK_PORTS(kLoopOuts), MASK_PARAMS(kWhileHeldParams), NodePreview::None, 0},
    {NodeKind::LoopCount, NodeCategory::Logic, "loop_count", L"Repeat", L"LOOP",
     L"Runs the body a fixed number of times (or forever), then continues from done.",
     MASK_PORTS(kLoopIns), MASK_PORTS(kLoopOuts), MASK_PARAMS(kLoopParams), NodePreview::None, 0},
    {NodeKind::StateGate, NodeCategory::Logic, "state_gate", L"On/off switch", L"STATE",
     L"A named on/off switch that flows can set, toggle or check.",
     MASK_PORTS(kInOnly), MASK_PORTS(kOutOnly), MASK_PARAMS(kGateParams), NodePreview::None, 0},
    {NodeKind::RandomChance, NodeCategory::Logic, "random_chance", L"Random chance", L"CHANCE",
     L"Passes the signal with a set probability.",
     MASK_PORTS(kInOnly), MASK_PORTS(kChanceOuts), MASK_PARAMS(kChanceParams), NodePreview::None, 0},
    {NodeKind::Cooldown, NodeCategory::Logic, "cooldown", L"Cooldown", L"COOLDOWN",
     L"Lets a signal through at most once per cooldown period.",
     MASK_PORTS(kInOnly), MASK_PORTS(kOutOnly), MASK_PARAMS(kCooldownParams), NodePreview::TimingBar, 0},

    // ---- Actions ----
    {NodeKind::MouseClick, NodeCategory::Action, "mouse_click", L"Mouse click", L"ACTION",
     L"Clicks, presses or releases a mouse button, once or rapidly.",
     MASK_PORTS(kInOnly), MASK_PORTS(kNextOnly), MASK_PARAMS(kMouseClickParams), NodePreview::PulseWave, 0},
    {NodeKind::Keystroke, NodeCategory::Action, "keystroke", L"Key tap or hold", L"ACTION",
     L"Taps, holds or releases a key.",
     MASK_PORTS(kInOnly), MASK_PORTS(kNextOnly), MASK_PARAMS(kKeystrokeParams), NodePreview::PulseWave, 0},
    {NodeKind::MouseMove, NodeCategory::Action, "mouse_move", L"Move mouse", L"ACTION",
     L"Moves the pointer by an amount or to a spot on screen.",
     MASK_PORTS(kInOnly), MASK_PORTS(kNextOnly), MASK_PARAMS(kMouseMoveParams), NodePreview::None, 0},
    {NodeKind::MouseScroll, NodeCategory::Action, "mouse_scroll", L"Scroll", L"ACTION",
     L"Scrolls the wheel up, down, left or right.",
     MASK_PORTS(kInOnly), MASK_PORTS(kNextOnly), MASK_PARAMS(kScrollParams), NodePreview::None, 0},
    {NodeKind::Delay, NodeCategory::Action, "delay", L"Wait", L"WAIT",
     L"Pauses the flow for a set time, exact or slightly random.",
     MASK_PORTS(kInOnly), MASK_PORTS(kNextOnly), MASK_PARAMS(kDelayParams), NodePreview::TimingBar, 0},
    {NodeKind::WaitForColor, NodeCategory::Action, "wait_for_color", L"Wait for color", L"WAIT",
     L"Holds the flow until a screen spot matches, or gives up after a timeout.",
     MASK_PORTS(kInOnly), MASK_PORTS(kWaitOuts), MASK_PARAMS(kWaitColorParams), NodePreview::RoiThumb, kNodeSamplesScreen},
    {NodeKind::WarpToMonitor, NodeCategory::Action, "warp_to_monitor", L"Jump to screen", L"ACTION",
     L"Jumps the pointer to another screen.",
     MASK_PORTS(kInOnly), MASK_PORTS(kNextOnly), MASK_PARAMS(kWarpParams), NodePreview::None, 0},
    {NodeKind::LaunchApp, NodeCategory::Action, "launch_app", L"Launch app", L"ACTION",
     L"Starts a program.",
     MASK_PORTS(kInOnly), MASK_PORTS(kNextOnly), MASK_PARAMS(kLaunchParams), NodePreview::None, kNodeRunsCommand},
    {NodeKind::RunCommand, NodeCategory::Action, "run_command", L"Run command", L"ACTION",
     L"Runs a shell command.",
     MASK_PORTS(kInOnly), MASK_PORTS(kNextOnly), MASK_PARAMS(kRunCmdParams), NodePreview::None, kNodeRunsCommand},

    // ---- System ----
    {NodeKind::SwitchLayer, NodeCategory::System, "switch_layer", L"Switch layer", L"SYSTEM",
     L"Changes the active layer (L0 to L3).",
     MASK_PORTS(kInOnly), MASK_PORTS(kNextOnly), MASK_PARAMS(kSwitchLayerParams), NodePreview::None, 0},
    {NodeKind::ToggleFlow, NodeCategory::System, "toggle_flow", L"Turn flow on/off", L"SYSTEM",
     L"Enables or disables another flow.",
     MASK_PORTS(kInOnly), MASK_PORTS(kNextOnly), MASK_PARAMS(kToggleFlowParams), NodePreview::None, 0},
    {NodeKind::StopHalt, NodeCategory::System, "stop", L"Stop", L"SYSTEM",
     L"Stops this branch, this flow, or everything.",
     MASK_PORTS(kInOnly), MASK_NOPORTS, MASK_PARAMS(kStopParams), NodePreview::None, 0},
};

#undef MASK_PORTS
#undef MASK_NOPORTS
#undef MASK_PARAMS

// Compile-time guard: named indices must match table sizes.
static_assert(Cnt(kMouseTriggerParams) == p::MouseTrigger::Count);
static_assert(Cnt(kKeyTriggerParams) == p::KeyTrigger::Count);
static_assert(Cnt(kColorMatchParams) == p::ColorMatch::Count);
static_assert(Cnt(kTimerParams) == p::TimerInterval::Count);
static_assert(Cnt(kInterceptParams) == p::InputIntercept::Count);
static_assert(Cnt(kAudioParams) == p::AudioLevel::Count);
static_assert(Cnt(kIfElseParams) == p::IfElse::Count);
static_assert(Cnt(kWhileHeldParams) == p::WhileHeld::Count);
static_assert(Cnt(kLoopParams) == p::LoopCount::Count);
static_assert(Cnt(kGateParams) == p::StateGate::Count);
static_assert(Cnt(kChanceParams) == p::RandomChance::Count);
static_assert(Cnt(kCooldownParams) == p::Cooldown::Count);
static_assert(Cnt(kMouseClickParams) == p::MouseClick::Count);
static_assert(Cnt(kKeystrokeParams) == p::Keystroke::Count);
static_assert(Cnt(kMouseMoveParams) == p::MouseMove::Count);
static_assert(Cnt(kScrollParams) == p::MouseScroll::Count);
static_assert(Cnt(kDelayParams) == p::Delay::Count);
static_assert(Cnt(kWaitColorParams) == p::WaitForColor::Count);
static_assert(Cnt(kWarpParams) == p::WarpToMonitor::Count);
static_assert(Cnt(kLaunchParams) == p::LaunchApp::Count);
static_assert(Cnt(kRunCmdParams) == p::RunCommand::Count);
static_assert(Cnt(kSwitchLayerParams) == p::SwitchLayer::Count);
static_assert(Cnt(kToggleFlowParams) == p::ToggleFlow::Count);
static_assert(Cnt(kStopParams) == p::StopHalt::Count);

const std::string kEmptyText{};

ParamValue MakeDefault(const ParamDesc& d) {
    ParamValue v{};
    v.num = d.def;
    if (d.defText != nullptr) {
        v.text = d.defText;
    }
    return v;
}

} // namespace

std::span<const NodeDesc> AllNodeDescs() noexcept {
    return std::span<const NodeDesc>(kCatalog);
}

const NodeDesc* FindNodeDesc(NodeKind kind) noexcept {
    for (const NodeDesc& d : kCatalog) {
        if (d.kind == kind) {
            return &d;
        }
    }
    return nullptr;
}

const NodeDesc& Describe(NodeKind kind) noexcept {
    const NodeDesc* d = FindNodeDesc(kind);
    return d != nullptr ? *d : kCatalog[0];
}

const NodeDesc* FindNodeDescByTypeKey(std::string_view typeKey) noexcept {
    for (const NodeDesc& d : kCatalog) {
        if (typeKey == d.typeKey) {
            return &d;
        }
    }
    return nullptr;
}

const wchar_t* CategoryLabel(NodeCategory category) noexcept {
    switch (category) {
    case NodeCategory::Trigger: return L"Triggers";
    case NodeCategory::Logic:   return L"Logic";
    case NodeCategory::Action:  return L"Actions";
    case NodeCategory::System:  return L"System";
    }
    return L"Nodes";
}

std::vector<ParamValue> DefaultParams(NodeKind kind) {
    const NodeDesc& d = Describe(kind);
    std::vector<ParamValue> out;
    out.reserve(d.paramCount);
    for (uint16_t i = 0; i < d.paramCount; ++i) {
        out.push_back(MakeDefault(d.params[i]));
    }
    return out;
}

void NormalizeParams(NodeKind kind, std::vector<ParamValue>& params) {
    const NodeDesc& d = Describe(kind);
    if (params.size() > d.paramCount) {
        params.resize(d.paramCount);
    }
    while (params.size() < d.paramCount) {
        params.push_back(MakeDefault(d.params[params.size()]));
    }
    for (uint16_t i = 0; i < d.paramCount; ++i) {
        const ParamDesc& pd = d.params[i];
        ParamValue& v = params[i];
        if (!std::isfinite(v.num)) {
            v.num = pd.def;
        }
        switch (pd.type) {
        case ParamType::Bool:
            v.num = v.num != 0.0 ? 1.0 : 0.0;
            break;
        case ParamType::Int:
        case ParamType::Monitor:
        case ParamType::Layer:
            v.num = std::clamp(std::round(v.num), pd.min, pd.max);
            break;
        case ParamType::Float:
            v.num = std::clamp(v.num, pd.min, pd.max);
            break;
        case ParamType::Enum: {
            bool ok = false;
            for (uint8_t o = 0; o < pd.optionCount; ++o) {
                if (static_cast<double>(pd.options[o].value) == v.num) {
                    ok = true;
                    break;
                }
            }
            if (!ok) {
                v.num = pd.def;
            }
            break;
        }
        case ParamType::Key:
            v.num = std::clamp(std::round(v.num), 0.0, 255.0);
            break;
        case ParamType::Color:
            v.num = static_cast<double>(static_cast<uint32_t>(std::clamp(v.num, 0.0, 16777215.0)));
            break;
        case ParamType::NodeRef:
            v.num = std::max(0.0, std::round(v.num));
            break;
        case ParamType::Text:
        case ParamType::Path:
        case ParamType::Device:
            if (v.text.size() > 4096U) {
                v.text.resize(4096U);
            }
            break;
        }
    }
}

int FindParamIndex(NodeKind kind, std::string_view key) noexcept {
    const NodeDesc& d = Describe(kind);
    for (uint16_t i = 0; i < d.paramCount; ++i) {
        if (key == d.params[i].key) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool IsParamVisible(const NodeDesc& desc, const std::vector<ParamValue>& params, uint16_t idx) noexcept {
    if (idx >= desc.paramCount) {
        return false;
    }
    const ParamDesc& pd = desc.params[idx];
    if (pd.showIfParam < 0) {
        return true;
    }
    const auto src = static_cast<size_t>(pd.showIfParam);
    if (src < idx && !IsParamVisible(desc, params, static_cast<uint16_t>(src))) {
        return false; // what it depends on is hidden itself
    }
    const double v = src < params.size() ? params[src].num : desc.params[src].def;
    const int iv = static_cast<int>(v);
    if (iv < 0 || iv > 31) {
        return false;
    }
    return (pd.showIfMask & (1U << static_cast<uint32_t>(iv))) != 0U;
}

double ParamNum(const GraphNode& node, uint16_t idx) noexcept {
    if (idx < node.params.size()) {
        return node.params[idx].num;
    }
    const NodeDesc& d = Describe(node.kind);
    return idx < d.paramCount ? d.params[idx].def : 0.0;
}

const std::string& ParamText(const GraphNode& node, uint16_t idx) noexcept {
    if (idx < node.params.size()) {
        return node.params[idx].text;
    }
    return kEmptyText;
}

float NodeCardWidth(const GraphNode& /*node*/) noexcept {
    return mask::ui::metrics::kNodeWidth;
}

float NodeCardHeight(const GraphNode& node) noexcept {
    using namespace mask::ui::metrics;
    const NodeDesc& d = Describe(node.kind);
    const float ports = static_cast<float>(std::max<uint8_t>(std::max(d.inputCount, d.outputCount), 1U)) * kNodePortRowH;
    if (node.collapsed) {
        return kNodeHeaderH + ports + 4.0f;
    }
    const float preview = d.preview != NodePreview::None ? kNodePreviewH + 4.0f : 0.0f;
    return kNodeHeaderH + ports + preview + kNodeBottomPad;
}

bool NodeHasTimingHazard(const GraphNode& node) noexcept {
    using mask::ui::hazard::kCpsThreshold;
    using mask::ui::hazard::kMinPulseMs;
    switch (node.kind) {
    case NodeKind::MouseClick: {
        const auto timing = static_cast<int>(ParamNum(node, p::MouseClick::Timing));
        if (timing == static_cast<int>(ClickTimingOpt::CpsDuty)) {
            return ParamNum(node, p::MouseClick::Cps) > kCpsThreshold;
        }
        const double hold = ParamNum(node, p::MouseClick::HoldMs);
        const double rel = ParamNum(node, p::MouseClick::ReleaseMs);
        const double period = hold + rel;
        return hold < kMinPulseMs || rel < kMinPulseMs || (period > 0.0 && 1000.0 / period > kCpsThreshold);
    }
    case NodeKind::Keystroke: {
        const auto mode = static_cast<int>(ParamNum(node, p::Keystroke::Mode));
        if (mode == static_cast<int>(KeyModeOpt::Tap)) {
            return ParamNum(node, p::Keystroke::HoldMs) < kMinPulseMs ||
                   (ParamNum(node, p::Keystroke::Times) > 1.0 && ParamNum(node, p::Keystroke::GapMs) < kMinPulseMs);
        }
        return false;
    }
    default:
        return false;
    }
}

} // namespace mask::graph
