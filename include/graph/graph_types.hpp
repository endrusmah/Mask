#pragma once

// Plain data model of a Mask v3 node graph (one per profile bank).
//
// This header holds data only. Editing with undo/redo lives in graph_document.hpp, the node
// type definitions (ports, parameters, labels) in node_catalog.hpp, compilation to the runtime
// in graph_compiler.hpp, and persistence in graph_store.hpp.
//
// Identity rules:
// - NodeId / LinkId are unique per document, never reused, 0 = invalid.
// - Ports are addressed by index into the node kind's input or output list (node_catalog.hpp).
// - Node parameters are stored positionally: params[i] belongs to catalog param i of that kind.
//   Persistence writes them by stable string key, so catalogs may append params safely.

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace mask::graph {

using NodeId = uint32_t;
using LinkId = uint32_t;
inline constexpr NodeId kInvalidNode = 0U;
inline constexpr LinkId kInvalidLink = 0U;

inline constexpr uint32_t kGraphSchemaVersion = 3U;
inline constexpr size_t   kBankCount          = 3U;
inline constexpr uint8_t  kLayerCount         = 4U;   // L0..L3 exposed in the UI
inline constexpr size_t   kMaxNodesPerGraph   = 1000U;

enum class NodeCategory : uint8_t {
    Trigger = 0,
    Logic   = 1,
    Action  = 2,
    System  = 3
};

// Numeric values are persisted in .bin banks: append only, never renumber.
enum class NodeKind : uint16_t {
    // Triggers
    MouseTrigger   = 0,
    KeyTrigger     = 1,
    ColorMatch     = 2,
    TimerInterval  = 3,
    InputIntercept = 4,
    AudioLevel     = 5,

    // Logic
    IfElse         = 32,
    WhileHeld      = 33,
    LoopCount      = 34,
    StateGate      = 35,
    RandomChance   = 36,
    Cooldown       = 37,

    // Actions
    MouseClick     = 64,
    Keystroke      = 65,
    MouseMove      = 66,
    MouseScroll    = 67,
    Delay          = 68,
    WaitForColor   = 69,
    WarpToMonitor  = 70,
    LaunchApp      = 71,
    RunCommand     = 72,

    // System
    SwitchLayer    = 96,
    ToggleFlow     = 97,
    StopHalt       = 98,
};

/// One parameter value. Interpretation comes from the catalog's ParamType:
/// Bool/Int/Float/Enum/Layer/Monitor/NodeRef -> `num`; Color -> `num` = 0xRRGGBB;
/// Key -> `num` = virtual-key code, `text` = code string ("VK_F8"); Text/Path/Device -> `text`.
struct ParamValue {
    double      num{0.0};
    std::string text{};

    bool operator==(const ParamValue&) const = default;
};

struct GraphNode {
    NodeId                  id{kInvalidNode};
    NodeKind                kind{NodeKind::MouseTrigger};
    float                   x{0.0f};          // Canvas DIPs, top-left of the card
    float                   y{0.0f};
    bool                    disabled{false};  // Bypassed: dashed border, signal passes through
    bool                    collapsed{false}; // Body hidden, header + ports only
    bool                    untrusted{false}; // Imported Launch App / Run Command not yet approved
    std::string             name{};           // Optional label; on trigger nodes it names the flow
    std::vector<ParamValue> params{};

    bool operator==(const GraphNode&) const = default;
};

enum class FlowMode : uint8_t {
    Sequential     = 0, // Target runs after the source completes
    Parallel       = 1, // Target starts immediately alongside other branches
    CancelPrevious = 2  // Restart the target if it is already running
};

enum class EdgeCondition : uint8_t {
    Unconditional = 0,
    LayerIs       = 1, // condArg = layer 0..3
    KeyHeld       = 2, // condArg = vk, condText = code string
    Probability   = 3  // condArg = percent 0..100
};

struct GraphLink {
    LinkId        id{kInvalidLink};
    NodeId        fromNode{kInvalidNode};
    uint8_t       fromPort{0};       // Output port index on fromNode
    NodeId        toNode{kInvalidNode};
    uint8_t       toPort{0};         // Input port index on toNode
    FlowMode      flow{FlowMode::Sequential};
    double        delayMs{0.0};      // Inline pre-transition delay
    uint8_t       delayJitterPct{0}; // 0 = exact
    EdgeCondition condition{EdgeCondition::Unconditional};
    int32_t       condArg{0};
    std::string   condText{};
    std::string   label{};           // Optional pill text on the wire
    bool          muted{false};      // Bypassed: no signal flows

    bool operator==(const GraphLink&) const = default;
};

enum class ReleasePolicy : uint8_t {
    FinishRun      = 0, // Flows finish their current run when the trigger is released
    StopOnRelease  = 1  // Flows stop as soon as the trigger is released
};

enum class FlowPriority : uint8_t {
    Low      = 0,
    Normal   = 1,
    High     = 2,
    Realtime = 3
};

enum class FlowConcurrency : uint8_t {
    Ignore   = 0, // New activations are ignored while running
    Restart  = 1,
    Queue    = 2,
    Parallel = 3
};

/// Profile/flow settings shown in the inspector when nothing is selected.
struct BankSettings {
    std::string                         name{"Profile 1"};
    std::array<std::string, kLayerCount> layerNames{"Default", "Layer 1", "Layer 2", "Layer 3"};
    uint8_t                             startLayer{0};
    ReleasePolicy                       releasePolicy{ReleasePolicy::FinishRun};
    FlowConcurrency                     concurrency{FlowConcurrency::Restart};
    FlowPriority                        priority{FlowPriority::Normal};
    bool                                autoSwitch{false};  // Activate this bank when an app is focused
    std::string                         autoSwitchExe{};

    bool operator==(const BankSettings&) const = default;
};

/// Per-bank editor view state, persisted with the bank so reopening restores the workspace.
struct GraphViewState {
    float camX{0.0f};               // Canvas point shown at the viewport's top-left (DIPs)
    float camY{0.0f};
    float zoom{1.0f};               // 0.25 .. 2.5
    bool  gridSnap{true};
    bool  leftCollapsed{false};
    bool  rightCollapsed{false};
    float leftWidth{240.0f};
    float rightWidth{310.0f};

    bool operator==(const GraphViewState&) const = default;
};

struct GraphData {
    uint32_t               schemaVersion{kGraphSchemaVersion};
    BankSettings           bank{};
    std::vector<GraphNode> nodes{};
    std::vector<GraphLink> links{};
    GraphViewState         view{};
    NodeId                 nextNodeId{1U};
    LinkId                 nextLinkId{1U};

    bool operator==(const GraphData&) const = default;
};

} // namespace mask::graph
