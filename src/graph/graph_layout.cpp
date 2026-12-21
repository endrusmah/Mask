// Layered auto-layout for node graphs (see include/graph/graph_layout.hpp).

#include "graph/graph_layout.hpp"

#include "graph/node_catalog.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mask::graph {
namespace {

float Snap(float v) noexcept {
    return std::round(v / kLayoutGrid) * kLayoutGrid;
}

// Stacking positions round up so snapping never eats into the row gap.
float SnapUp(float v) noexcept {
    return std::ceil(v / kLayoutGrid - 1.0e-4f) * kLayoutGrid;
}

constexpr size_t kUnattachedPerRow = 6U;

struct Layouter {
    GraphData&                                   d;
    size_t                                       n{0};
    std::vector<std::vector<std::pair<uint8_t, size_t>>> out; // (fromPort, target) per node
    std::vector<std::vector<size_t>>             undirected;
    std::vector<int>                             flowOf;
    std::vector<size_t>                          sortedIdx;   // Nodes in (y, x, id) order
    float                                        originX{0.0f};
    float                                        top{0.0f};
    int                                          flowCount{0};

    explicit Layouter(GraphData& data) : d(data), n(data.nodes.size()) {}

    void Build() {
        std::unordered_map<NodeId, size_t> idx;
        idx.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            idx.emplace(d.nodes[i].id, i);
        }
        out.assign(n, {});
        undirected.assign(n, {});
        flowOf.assign(n, -1);
        for (const GraphLink& l : d.links) {
            const auto a = idx.find(l.fromNode);
            const auto b = idx.find(l.toNode);
            if (a == idx.end() || b == idx.end() || a->second == b->second) {
                continue;
            }
            out[a->second].emplace_back(l.fromPort, b->second);
            undirected[a->second].push_back(b->second);
            undirected[b->second].push_back(a->second);
        }
        for (auto& o : out) {
            std::stable_sort(o.begin(), o.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
        }
        sortedIdx.resize(n);
        for (size_t i = 0; i < n; ++i) {
            sortedIdx[i] = i;
        }
        std::stable_sort(sortedIdx.begin(), sortedIdx.end(), [&](size_t a, size_t b) {
            const GraphNode& na = d.nodes[a];
            const GraphNode& nb = d.nodes[b];
            if (na.y != nb.y) { return na.y < nb.y; }
            if (na.x != nb.x) { return na.x < nb.x; }
            return na.id < nb.id;
        });
    }

    // Lays out every unassigned node reachable from `roots` as one flow block starting at `top`.
    void LayoutFlow(const std::vector<size_t>& roots) {
        const int flow = flowCount++;
        std::vector<size_t> members;     // Preorder
        std::vector<uint8_t> state(n, 0); // 0 white, 1 on stack, 2 done
        std::vector<std::pair<size_t, size_t>> dagEdges;
        struct Frame { size_t node; size_t next; };
        std::vector<Frame> stack;
        for (const size_t r : roots) {
            if (flowOf[r] != -1) {
                continue;
            }
            flowOf[r] = flow;
            state[r] = 1;
            members.push_back(r);
            stack.push_back({r, 0});
            while (!stack.empty()) {
                Frame& f = stack.back();
                if (f.next >= out[f.node].size()) {
                    state[f.node] = 2;
                    stack.pop_back();
                    continue;
                }
                const size_t u = f.node;
                const size_t v = out[u][f.next++].second;
                if (flowOf[v] == -1) {
                    flowOf[v] = flow;
                    state[v] = 1;
                    members.push_back(v);
                    dagEdges.emplace_back(u, v);
                    stack.push_back({v, 0}); // Invalidates `f`; loop re-reads back()
                } else if (flowOf[v] == flow && state[v] == 2) {
                    dagEdges.emplace_back(u, v); // Forward / cross edge inside the flow
                }
                // state 1 (on stack) = back edge of a loop: ignored for depth.
                // Other flows' nodes: ignored.
            }
        }
        if (members.empty()) {
            return;
        }

        // Longest path over the DAG (Kahn order).
        std::unordered_map<size_t, size_t> local;
        local.reserve(members.size());
        for (size_t i = 0; i < members.size(); ++i) {
            local.emplace(members[i], i);
        }
        const size_t m = members.size();
        std::vector<std::vector<size_t>> succ(m);
        std::vector<size_t> indeg(m, 0);
        for (const auto& [u, v] : dagEdges) {
            const size_t lu = local[u];
            const size_t lv = local[v];
            succ[lu].push_back(lv);
            ++indeg[lv];
        }
        std::vector<size_t> depth(m, 0);
        std::vector<size_t> queue;
        queue.reserve(m);
        for (size_t i = 0; i < m; ++i) {
            if (indeg[i] == 0) {
                queue.push_back(i);
            }
        }
        for (size_t qi = 0; qi < queue.size(); ++qi) {
            const size_t u = queue[qi];
            for (const size_t v : succ[u]) {
                depth[v] = std::max(depth[v], depth[u] + 1U);
                if (--indeg[v] == 0) {
                    queue.push_back(v);
                }
            }
        }

        // Columns: preorder within each depth.
        size_t maxDepth = 0;
        for (const size_t dep : depth) {
            maxDepth = std::max(maxDepth, dep);
        }
        std::vector<float> colY(maxDepth + 1U, top);
        float bottom = top;
        for (size_t i = 0; i < m; ++i) {
            GraphNode& node = d.nodes[members[i]];
            const size_t col = depth[i];
            node.x = Snap(originX + static_cast<float>(col) * kLayoutColumnStep);
            node.y = SnapUp(colY[col]);
            const float h = NodeCardHeight(node);
            colY[col] = node.y + h + kLayoutRowGap;
            bottom = std::max(bottom, node.y + h);
        }
        top = SnapUp(bottom + kLayoutFlowGap);
    }

    void Run() {
        Build();
        // 1) Flows rooted at triggers, in their current top-to-bottom order.
        for (const size_t i : sortedIdx) {
            if ((Describe(d.nodes[i].kind).flags & kNodeIsTrigger) != 0U) {
                LayoutFlow({i});
            }
        }
        // 2) Connected groups without a trigger: roots are nodes with no incoming link from
        //    another unassigned node of the same group.
        for (const size_t i : sortedIdx) {
            if (flowOf[i] != -1 || undirected[i].empty()) {
                continue;
            }
            std::vector<size_t> comp;
            std::vector<uint8_t> seen(n, 0);
            std::vector<size_t> todo{i};
            seen[i] = 1;
            while (!todo.empty()) {
                const size_t u = todo.back();
                todo.pop_back();
                comp.push_back(u);
                for (const size_t v : undirected[u]) {
                    if (!seen[v] && flowOf[v] == -1) {
                        seen[v] = 1;
                        todo.push_back(v);
                    }
                }
            }
            std::vector<uint8_t> hasIn(n, 0);
            for (const size_t u : comp) {
                for (const auto& e : out[u]) {
                    if (seen[e.second] && e.second != u) {
                        hasIn[e.second] = 1;
                    }
                }
            }
            std::vector<size_t> roots;
            for (const size_t u : sortedIdx) {
                if (seen[u] && !hasIn[u]) {
                    roots.push_back(u);
                }
            }
            if (roots.empty()) {
                roots.push_back(i);
            }
            LayoutFlow(roots);
        }
        // 3) Unattached nodes in a wrapped row.
        size_t col = 0;
        float rowH = 0.0f;
        for (const size_t i : sortedIdx) {
            if (flowOf[i] != -1) {
                continue;
            }
            GraphNode& node = d.nodes[i];
            node.x = Snap(originX + static_cast<float>(col) * kLayoutColumnStep);
            node.y = SnapUp(top);
            rowH = std::max(rowH, NodeCardHeight(node));
            if (++col == kUnattachedPerRow) {
                col = 0;
                top = SnapUp(top + rowH + kLayoutRowGap);
                rowH = 0.0f;
            }
        }
    }
};

} // namespace

void ComputeAutoLayout(GraphData& data, float originX, float originY) {
    if (data.nodes.empty()) {
        return;
    }
    Layouter l(data);
    l.originX = Snap(originX);
    l.top = Snap(originY);
    l.Run();
}

void ComputeAutoLayout(GraphData& data) {
    if (data.nodes.empty()) {
        return;
    }
    float minX = std::numeric_limits<float>::max();
    float minY = std::numeric_limits<float>::max();
    for (const GraphNode& n : data.nodes) {
        minX = std::min(minX, n.x);
        minY = std::min(minY, n.y);
    }
    ComputeAutoLayout(data, minX, minY);
}

} // namespace mask::graph
