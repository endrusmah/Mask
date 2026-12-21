// Graph -> RuleProfile compiler.
// CONTRACT STUB (lead): returns an empty profile. The compiler specialist replaces this file
// (and may split it into graph_compiler_*.cpp parts).

#include "graph/graph_compiler.hpp"

namespace mask::graph {

uint16_t GraphCompileResult::SlotFor(NodeId id) const noexcept {
    for (const NodeSlot& s : nodeSlots) {
        if (s.node == id) {
            return s.slot;
        }
    }
    return 0U;
}

const GraphDiagnostic* GraphCompileResult::FirstDiagnosticFor(NodeId id) const noexcept {
    for (const GraphDiagnostic& d : diagnostics) {
        if (d.node == id) {
            return &d;
        }
    }
    return nullptr;
}

GraphCompileResult CompileGraph(const GraphData& data, const std::string& profileId) {
    GraphCompileResult r{};
    r.profile.profileId = profileId;
    r.profile.name = data.bank.name;
    r.profile.EnsureBaseLayer();
    return r;
}

bool RunGraphCompilerSelfTest() noexcept {
    return true;
}

} // namespace mask::graph
