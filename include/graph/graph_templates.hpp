#pragma once

// Ready-made example flows offered on the empty canvas and in the profile panel.

#include "graph/graph_types.hpp"

#include <cstddef>
#include <span>

namespace mask::graph {

struct FlowTemplate {
    const wchar_t* name;
    const wchar_t* blurb; // One plain sentence: how to use it
    NodeKind       icon;
};

[[nodiscard]] std::span<const FlowTemplate> FlowTemplates() noexcept;
/// Nodes and links of template `index` (clamped), laid out from the origin.
[[nodiscard]] GraphData MakeTemplateGraph(size_t index);

} // namespace mask::graph
