#pragma once

// Automatic graph layout shared by GraphDocument::AutoLayout and the legacy importer.
//
// Each flow (a trigger plus everything reachable from it that no earlier flow claimed) is laid
// out left to right in columns by longest-path depth from the trigger (back edges of loops are
// ignored), ~320 DIP apart. Nodes in a column are ordered by depth-first discovery from the
// trigger (so `true` sits above `false`, `body` above `done`) and stacked by NodeCardHeight + 40.
// Independent flows are stacked vertically with a gap; connected groups without a trigger come
// next, then unattached nodes in a wrapped row. Every position is snapped to the 20 px grid.

#include "graph/graph_types.hpp"

namespace mask::graph {

inline constexpr float kLayoutColumnStep = 320.0f;
inline constexpr float kLayoutRowGap     = 40.0f;
inline constexpr float kLayoutFlowGap    = 80.0f;
inline constexpr float kLayoutGrid       = 20.0f;

/// Lays out every node with its bounding box top-left kept at the current top-left of the graph
/// (snapped to the grid). Only node positions change.
void ComputeAutoLayout(GraphData& data);
/// Same, with an explicit origin for the first flow.
void ComputeAutoLayout(GraphData& data, float originX, float originY);

} // namespace mask::graph
