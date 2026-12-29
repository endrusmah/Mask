#pragma once

// Node type catalog: the single source of truth for every node kind's ports, parameters,
// labels, defaults and inline preview. The palette, canvas, inspector, compiler and persistence
// are all driven from this table, so adding a parameter here makes it editable, saved and
// (once the compiler reads it) executed.
//
// Rules for editing the catalog:
// - Never reorder or remove ports/params of an existing kind. Append only.
// - The named index enums below (`p::MouseClick::HoldMs` ...) must match table order.
// - Param `key` strings are persisted in JSON/.bin: never rename.

#include "graph/graph_types.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mask::graph {

enum class ParamType : uint8_t {
    Bool    = 0,
    Int     = 1,
    Float   = 2,
    Enum    = 3,  // num = option value
    Key     = 4,  // num = VK, text = code string; edited with click-to-capture
    Color   = 5,  // num = 0xRRGGBB; edited with swatch + eyedropper
    Text    = 6,
    Path    = 7,  // Text with a browse button
    Device  = 8,  // text = device id ("any" = all devices)
    Monitor = 9,  // num = 0..7, shown as "Monitor 1..8"
    Layer   = 10, // num = 0..3, shown with bank layer names
    NodeRef = 11  // num = NodeId of a trigger node (Toggle Flow target, Flow Active check)
};

inline constexpr uint8_t kParamLogScale = 0x01U; // Slider uses log mapping
inline constexpr uint8_t kParamSubMs    = 0x02U; // Allow sub-millisecond precision display
inline constexpr uint8_t kParamHazard   = 0x04U; // Participates in hazard evaluation

struct EnumOption {
    const wchar_t* label;
    int32_t        value;
};

struct ParamDesc {
    const char*       key;          // Stable persistence key
    const wchar_t*    label;        // Inspector label (sentence case, plain English)
    ParamType         type;
    double            def;
    double            min;
    double            max;
    double            step;
    const wchar_t*    unit;         // L"ms", L"%", L"px", nullptr
    const EnumOption* options;      // For Enum
    uint8_t           optionCount;
    int8_t            showIfParam;  // -1 = always visible
    uint32_t          showIfMask;   // Visible when (1 << value(showIfParam)) & mask
    const char*       defText;      // Default text for Key/Text/Path/Device
    uint8_t           flags;
    const wchar_t*    section;      // Inspector group header (nullptr = previous group)
};

enum class NodePreview : uint8_t {
    None      = 0,
    PulseWave = 1, // Recessed square wave: hold vs release duty
    RoiThumb  = 2, // Live 15x15 ROI pixel grid (the Single Color Island)
    TimingBar = 3  // Horizontal timing bar
};

inline constexpr uint8_t kNodeIsTrigger   = 0x01U;
inline constexpr uint8_t kNodeRunsCommand = 0x02U; // Launch App / Run Command: trust gate applies
inline constexpr uint8_t kNodeSamplesScreen = 0x04U;

struct NodeDesc {
    NodeKind           kind;
    NodeCategory       category;
    const char*        typeKey;      // Stable JSON type, e.g. "mouse_click"
    const wchar_t*     paletteName;  // "Mouse click"
    const wchar_t*     titlePrefix;  // Search keyword only ("ACTION"); never shown on cards
    const wchar_t*     blurb;        // One plain-English line for palette hover / inspector
    const char* const* inputs;
    uint8_t            inputCount;
    const char* const* outputs;
    uint8_t            outputCount;
    const ParamDesc*   params;
    uint16_t           paramCount;
    NodePreview        preview;
    uint8_t            flags;
};

// -------------------------------------------------------------------------------------
//  Shared enum value conventions (stored in ParamValue::num)
// -------------------------------------------------------------------------------------

enum class TriggerModeOpt : int32_t { OnPress = 0, OnRelease = 1, WhileHeld = 2, Toggle = 3 };
enum class ArmingOpt      : int32_t { Always = 0, WhileKeyHeld = 1, ToggleKey = 2 };
enum class AnchorOpt      : int32_t { ScreenCenter = 0, FixedSpot = 1, NearCursor = 2 };
enum class DetectOpt      : int32_t { MatchColor = 0, ColorChanged = 1 };
enum class SamplingOpt    : int32_t { AnyPixel = 0, ZoneAverage = 1 };
enum class ColorModelOpt  : int32_t { Rgb = 0, Hsv = 1, Perceptual = 2 };
enum class ClickActionOpt : int32_t { Click = 0, Press = 1, Release = 2, Double = 3 };
enum class ClickTimingOpt : int32_t { HoldRelease = 0, CpsDuty = 1 };
enum class KeyModeOpt     : int32_t { Tap = 0, HoldFor = 1, Press = 2, Release = 3, FollowTrigger = 4 };
enum class KeySendOpt     : int32_t { Settings = 0, VirtualKeyboard = 1, Windows = 2 };
enum class MoveModeOpt    : int32_t { Relative = 0, Absolute = 1 };
enum class ScrollDirOpt   : int32_t { Up = 0, Down = 1, Left = 2, Right = 3 };
enum class WarpPlaceOpt   : int32_t { Center = 0, KeepRelative = 1 };
enum class IfCheckOpt     : int32_t { KeyHeld = 0, ColorMatches = 1, LayerIs = 2, StateGateIs = 3, FlowActive = 4, RandomChance = 5 };
enum class GateOpOpt      : int32_t { Toggle = 0, SetOn = 1, SetOff = 2, PassIfOn = 3, PassIfOff = 4 };
enum class LayerModeOpt   : int32_t { Set = 0, HoldWhileTriggerHeld = 1, Toggle = 2, OneShot = 3 };
enum class FlowOpOpt      : int32_t { Toggle = 0, Enable = 1, Disable = 2 };
enum class StopScopeOpt   : int32_t { ThisBranch = 0, EntireFlow = 1, AllFlows = 2 };
enum class AudioBandOpt   : int32_t { Full = 0, Low = 1, Mid = 2, High = 3 };
// Mouse button options use VK codes: 1 left, 2 right, 4 middle, 5 X1, 6 X2.
// Jitter options use the percent as value: 0, 5, 10, 20, 35.

// -------------------------------------------------------------------------------------
//  Named parameter / port indices (must match the table order in node_catalog.cpp)
// -------------------------------------------------------------------------------------

namespace p {
namespace MouseTrigger   { enum : uint16_t { Button, Mode, Device, Suppress, Count }; }
namespace KeyTrigger     { enum : uint16_t { Key, Mode, Device, Suppress, Count }; }
namespace ColorMatch     { enum : uint16_t { Monitor, Anchor, X, Y, TargetColor, Detect, Sampling, ColorModel,
                                             Tolerance, Radius, ConfirmFrames, ReactionMs, Arming, ArmKey, Count }; }
namespace TimerInterval  { enum : uint16_t { IntervalMs, Arming, ArmKey, Count }; }
namespace InputIntercept { enum : uint16_t { Key, Device, Suppress, Layer, Count }; }
namespace AudioLevel     { enum : uint16_t { Band, ThresholdDb, HoldMs, Count }; }

namespace IfElse         { enum : uint16_t { Check, Negate, Key, Layer, GateName, FlowRef, Chance,
                                             Monitor, Anchor, X, Y, TargetColor, Tolerance, Radius, Count }; }
namespace WhileHeld      { enum : uint16_t { Key, Count }; }
namespace LoopCount      { enum : uint16_t { Times, Infinite, Count }; }
namespace StateGate      { enum : uint16_t { Name, Op, Count }; }
namespace RandomChance   { enum : uint16_t { Percent, Count }; }
namespace Cooldown       { enum : uint16_t { DurationMs, Count }; }

namespace MouseClick     { enum : uint16_t { Action, Button, Times, Timing, HoldMs, ReleaseMs, Cps, Duty, Jitter,
                                             DeltaX, DeltaY, Count }; }
namespace Keystroke      { enum : uint16_t { Key, Mode, HoldMs, Times, GapMs, Jitter, Send, Batch, Count }; }
namespace MouseMove      { enum : uint16_t { Mode, Dx, Dy, AbsX, AbsY, DurationMs, Count }; }
namespace MouseScroll    { enum : uint16_t { Direction, Ticks, Count }; }
namespace Delay          { enum : uint16_t { Ms, Jitter, Count }; }
namespace WaitForColor   { enum : uint16_t { Monitor, Anchor, X, Y, TargetColor, Detect, Sampling, ColorModel,
                                             Tolerance, Radius, TimeoutMs, Count }; }
namespace WarpToMonitor  { enum : uint16_t { Monitor, Placement, Count }; }
namespace LaunchApp      { enum : uint16_t { Path, Args, Count }; }
namespace RunCommand     { enum : uint16_t { Command, Count }; }

namespace SwitchLayer    { enum : uint16_t { Layer, Mode, Count }; }
namespace ToggleFlow     { enum : uint16_t { Target, Op, Count }; }
namespace StopHalt       { enum : uint16_t { Scope, Count }; }
} // namespace p

/// Output port indices for kinds with more than one output.
namespace port {
inline constexpr uint8_t kIfTrue = 0, kIfFalse = 1;
inline constexpr uint8_t kLoopBody = 0, kLoopDone = 1;          // LoopCount, WhileHeld
inline constexpr uint8_t kChancePass = 0, kChanceFail = 1;      // RandomChance
inline constexpr uint8_t kWaitMatched = 0, kWaitTimeout = 1;    // WaitForColor
inline constexpr uint8_t kLoopInStart = 0, kLoopInReset = 1;    // LoopCount inputs
} // namespace port

// -------------------------------------------------------------------------------------
//  Queries
// -------------------------------------------------------------------------------------

[[nodiscard]] std::span<const NodeDesc> AllNodeDescs() noexcept;
[[nodiscard]] const NodeDesc* FindNodeDesc(NodeKind kind) noexcept;
/// Never null: falls back to the first catalog entry for unknown kinds.
[[nodiscard]] const NodeDesc& Describe(NodeKind kind) noexcept;
[[nodiscard]] const NodeDesc* FindNodeDescByTypeKey(std::string_view typeKey) noexcept;
[[nodiscard]] const wchar_t* CategoryLabel(NodeCategory category) noexcept; // L"Triggers" ...

[[nodiscard]] std::vector<ParamValue> DefaultParams(NodeKind kind);
/// Pads/truncates `params` to the catalog size, filling missing entries with defaults and
/// clamping numeric values to [min, max]. Safe on untrusted input.
void NormalizeParams(NodeKind kind, std::vector<ParamValue>& params);
[[nodiscard]] int FindParamIndex(NodeKind kind, std::string_view key) noexcept;
[[nodiscard]] bool IsParamVisible(const NodeDesc& desc, const std::vector<ParamValue>& params, uint16_t idx) noexcept;

/// Convenience accessors (return the default when the index is out of range).
[[nodiscard]] double ParamNum(const GraphNode& node, uint16_t idx) noexcept;
[[nodiscard]] const std::string& ParamText(const GraphNode& node, uint16_t idx) noexcept;

/// Card layout shared by the canvas renderer and auto-layout:
/// max(inputs, outputs) * 24 + header + title/summary + preview + bottom padding.
[[nodiscard]] float NodeCardHeight(const GraphNode& node) noexcept;
[[nodiscard]] float NodeCardWidth(const GraphNode& node) noexcept;

/// True when a Mouse Click / Keystroke / Delay node is configured beyond safe limits
/// (CPS > 1000 or hold/release < 0.05 ms): the UI shows the hatched hazard banner.
[[nodiscard]] bool NodeHasTimingHazard(const GraphNode& node) noexcept;

// -------------------------------------------------------------------------------------
//  Human-readable formatting (src/graph/node_format.cpp)
// -------------------------------------------------------------------------------------

/// "Mouse X1", "If key held", "Click left": what the card and the inspector show.
[[nodiscard]] std::wstring NodeTitle(const GraphNode& node);
/// One-line readout on the card: "128 times", "18.0 ms".
[[nodiscard]] std::wstring NodeSummary(const GraphNode& node);
/// Display text for one parameter value ("18.0 ms", "Left", "Monitor 2").
[[nodiscard]] std::wstring FormatParamValue(const NodeDesc& desc, uint16_t idx, const ParamValue& value);
/// "Left Shift", "F8", "Mouse X1" for a virtual-key code.
[[nodiscard]] std::wstring KeyDisplayName(uint16_t vk);
/// Zero-padded display id: 1 -> L"01".
[[nodiscard]] std::wstring NodeDisplayId(NodeId id);

} // namespace mask::graph
