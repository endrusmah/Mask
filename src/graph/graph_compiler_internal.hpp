#pragma once

// Private building blocks of the graph compiler (graph_compiler*.cpp): the link/port index over a
// GraphData, per-node condition builders and the flow body emitter that linearises the node graph
// into RuleChain action lists (IfCheck/Else/EndIf, LoopStart/LoopEnd...). Not a public API.

#include "graph/graph_compiler.hpp"
#include "graph/node_catalog.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mask::graph::compiler_detail {

inline constexpr size_t   kMaxNesting        = 8U;     // Loops and branches (runtime limit)
inline constexpr size_t   kMaxFlowActions    = 8192U;  // Guard against exponential duplication

/// Valid, non-muted links of a graph, grouped by source port and ordered top-to-bottom by the
/// target node's y (then link id) so "multiple wires from one port" run in a stable order.
class GraphIndex {
public:
    explicit GraphIndex(const GraphData& data);

    [[nodiscard]] const GraphData& Data() const noexcept { return data_; }
    [[nodiscard]] const GraphNode* Node(NodeId id) const noexcept;
    [[nodiscard]] const std::vector<const GraphLink*>& Outs(NodeId id, uint8_t port) const noexcept;
    /// Targets of every output port of `id` (reachability).
    void Successors(NodeId id, std::vector<NodeId>& out) const;

private:
    const GraphData&                                              data_;
    std::unordered_map<NodeId, size_t>                            nodeIdx_;
    std::unordered_map<uint64_t, std::vector<const GraphLink*>>   outs_;
    std::vector<const GraphLink*>                                 empty_;
};

[[nodiscard]] inline bool IsTriggerKind(NodeKind k) noexcept {
    return (Describe(k).flags & kNodeIsTrigger) != 0U;
}

[[nodiscard]] bool IsMouseButtonVk(uint16_t vk) noexcept;

/// Screen-spot condition from the shared "where / what" parameter set.
struct RoiParams {
    int      monitor{0};
    int      anchor{0};
    int      x{0};
    int      y{0};
    uint32_t rgb{0xFF3232U};
    int      detect{0};
    int      sampling{0};
    int      model{0};
    double   tolerance{28.0};
    int      radius{2};
    uint32_t confirmFrames{1};
    double   reactionMs{0.0};
};
[[nodiscard]] mask::rules::ConditionNode MakeRoiCondition(const RoiParams& p);
[[nodiscard]] mask::rules::ConditionNode MakeStateCondition(mask::rules::StateCheckKind kind);
[[nodiscard]] mask::rules::ConditionNode MakeVarCondition(const std::string& var, mask::rules::CompareOp op, double v);
[[nodiscard]] std::string FlowOffVar(NodeId triggerId);
[[nodiscard]] std::string GateVar(const std::string& gateName);

/// What the emitter needs to know about the flow's trigger.
struct FlowTraits {
    NodeId                    trigger{kInvalidNode};
    mask::rules::TriggerMode  mode{mask::rules::TriggerMode::Hold};
    bool                      hasKey{false};       // A physical key/button starts the flow
    bool                      hasCondition{false}; // Screen/audio condition drives the flow
};

/// Linearises the body of one RuleChain. One instance per chain; the flow-level error flag is
/// shared by all chains of the same trigger.
class FlowEmitter {
public:
    FlowEmitter(const GraphIndex& index, GraphCompileResult& result, const FlowTraits& traits, bool& flowError);

    void EmitTargets(const std::vector<const GraphLink*>& links, const std::vector<NodeId>& stop);
    void EmitLink(const GraphLink& link, const std::vector<NodeId>& stop);
    void Push(mask::rules::ActionNode a, NodeId owner);

    std::vector<mask::rules::ActionNode> actions;
    std::vector<NodeId>                  owners;       // Parallel to actions (0 = no node)
    std::unordered_set<NodeId>           touched;      // Nodes reached by this chain
    std::unordered_set<NodeId>           toggledFlows; // Trigger ids targeted by Toggle Flow
    bool                                 restart{false};        // A Cancel previous wire was used
    bool                                 releaseToAbort{false}; // "until released" needs abort
    size_t                               loopDepth{0};
    size_t                               ifDepth{0};

private:
    void EmitNode(NodeId id, const GraphLink* via, const std::vector<NodeId>& stop);
    void Continue(NodeId id, uint8_t port, const std::vector<NodeId>& stop);
    void EmitBranches(NodeId owner, mask::rules::ConditionNode cond, uint8_t truePort, uint8_t falsePort,
                      const std::vector<NodeId>& stop);
    void EmitLoop(const GraphNode& n, mask::rules::LoopStartData data, const std::vector<NodeId>& stop);
    void EmitGuarded(NodeId owner, mask::rules::ConditionNode cond, std::vector<mask::rules::ActionNode> pre,
                     const std::vector<NodeId>& stop);
    void EmitAction(const GraphNode& n);
    void EmitMouseClick(const GraphNode& n);
    void EmitKeystroke(const GraphNode& n);
    [[nodiscard]] mask::rules::ConditionNode IfElseCondition(const GraphNode& n);
    [[nodiscard]] mask::rules::ConditionNode LinkCondition(const GraphLink& l) const;
    [[nodiscard]] NodeId FindJoin(const std::vector<std::vector<NodeId>>& groups, const std::vector<NodeId>& stop) const;
    [[nodiscard]] bool RangeWaits(size_t from, size_t to) const noexcept;
    [[nodiscard]] bool RangeFloods(size_t from, size_t to) const noexcept;
    [[nodiscard]] bool OnPath(NodeId id) const noexcept;
    void Diag(DiagSeverity sev, NodeId node, LinkId link, const wchar_t* msg);
    void Fail(NodeId node, LinkId link, const wchar_t* msg);

    const GraphIndex&   index_;
    GraphCompileResult& result_;
    FlowTraits          traits_;
    bool&               flowError_;
    std::vector<NodeId> path_;
    bool                tooLarge_{false};
};

[[nodiscard]] inline bool Contains(const std::vector<NodeId>& v, NodeId id) noexcept {
    for (NodeId x : v) {
        if (x == id) {
            return true;
        }
    }
    return false;
}

} // namespace mask::graph::compiler_detail
