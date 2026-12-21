#pragma once

// Graph -> runtime compiler.
//
// Turns a GraphDocument's data into a `mask::rules::RuleProfile` (one RuleChain per flow
// entry point) that the existing `RuleCompiler` flattens into the immutable
// `CompiledRuleSnapshot` executed by the real-time engine. The UI never runs nodes directly:
// the app recompiles on every graph revision / RUN / bank switch and publishes the snapshot
// with an atomic generation swap.
//
// The compiler also:
// - validates the graph and returns diagnostics attached to nodes/links (shown inline),
// - assigns a telemetry slot to every node that produces runtime work, so the engine can stamp
//   `EngineSharedState::graphTelemetry` and the UI can flash nodes / pulse wires.

#include "graph/graph_types.hpp"
#include "engine/rule_model.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace mask::graph {

enum class DiagSeverity : uint8_t {
    Info    = 0,
    Warning = 1,
    Error   = 2  // The flow containing this node is not compiled
};

struct GraphDiagnostic {
    DiagSeverity severity{DiagSeverity::Warning};
    NodeId       node{kInvalidNode};
    LinkId       link{kInvalidLink};
    std::wstring message;  // Short, plain English: "Not connected to a trigger"
};

struct NodeSlot {
    NodeId   node{kInvalidNode};
    uint16_t slot{0};      // mask::core::kNoTelemetrySlot when the node produced no work
};

struct GraphCompileResult {
    mask::rules::RuleProfile     profile{};
    std::vector<GraphDiagnostic> diagnostics{};
    std::vector<NodeSlot>        nodeSlots{};       // Sorted by node id
    uint32_t                     flowCount{0};      // Compiled RuleChains
    bool                         hasUntrustedCommands{false};
    bool                         ok{true};          // False when any Error diagnostic exists

    [[nodiscard]] uint16_t SlotFor(NodeId id) const noexcept;
    [[nodiscard]] const GraphDiagnostic* FirstDiagnosticFor(NodeId id) const noexcept;
};

/// Compiles `data` into a RuleProfile named after the bank. Never throws; invalid parts are
/// skipped with diagnostics. `profileId` becomes RuleProfile::profileId.
[[nodiscard]] GraphCompileResult CompileGraph(const GraphData& data, const std::string& profileId);

/// Self-test: compiles representative graphs (autoclicker, color trigger, nested loops,
/// if/else, remap intercept, link delay/condition) and checks the produced RuleChains.
[[nodiscard]] bool RunGraphCompilerSelfTest() noexcept;

} // namespace mask::graph
