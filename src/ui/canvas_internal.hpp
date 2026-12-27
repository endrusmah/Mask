#pragma once

// Internal helpers shared by canvas_view.cpp, canvas_nodes.cpp, canvas_wires.cpp, and canvas_input.cpp.
// Not part of the public UI header surface.

#include "ui/canvas_view.hpp"
#include "graph/graph_document.hpp"
#include "graph/node_catalog.hpp"
#include "ui/widgets.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace mask::ui::canvas_detail {

// ---- Layout & timing constants -------------------------------------------------------

inline constexpr float kWireStub           = 24.0f;  // Horizontal exit/entry stub before elbow
inline constexpr float kLoopClearance      = 24.0f;  // Clearance above/below node bodies on backward loops
inline constexpr float kPulseDurationSec   = 0.140f; // Crisp traveling pill pulse duration (~140ms)
inline constexpr float kFlashDurationSec   = 0.160f; // Node header white flash duration (160ms)
inline constexpr float kRippleDurationSec  = 0.180f; // Port drop ripple ring duration (180ms)
inline constexpr float kRippleStartRadius  = 4.0f;
inline constexpr float kRippleEndRadius    = 12.0f;
inline constexpr float kHighRateHz         = 60.0f;  // Above this, wires switch to marching-ant current
inline constexpr float kCamGlideRate       = 18.0f;  // ExpDecayAlpha(18.0f, dt)

inline constexpr float kQuickAddW          = 264.0f;
inline constexpr float kQuickAddSearchH    = 32.0f;
inline constexpr float kQuickAddRowH       = 26.0f;
inline constexpr int   kQuickAddMaxVisible = 9;
inline constexpr float kQuickAddPad        = 4.0f;

// ---- Coordinate transforms -----------------------------------------------------------

[[nodiscard]] inline float WorldToScreenX(const CanvasState& s, const D2D1_RECT_F& rect, float wx) noexcept {
    return rect.left + (wx - s.camX) * s.zoom;
}

[[nodiscard]] inline float WorldToScreenY(const CanvasState& s, const D2D1_RECT_F& rect, float wy) noexcept {
    return rect.top + (wy - s.camY) * s.zoom;
}

[[nodiscard]] inline float ScreenToWorldX(const CanvasState& s, const D2D1_RECT_F& rect, float sx) noexcept {
    const float z = std::max(s.zoom, 0.001f);
    return s.camX + (sx - rect.left) / z;
}

[[nodiscard]] inline float ScreenToWorldY(const CanvasState& s, const D2D1_RECT_F& rect, float sy) noexcept {
    const float z = std::max(s.zoom, 0.001f);
    return s.camY + (sy - rect.top) / z;
}

[[nodiscard]] inline D2D1_RECT_F WorldRectToScreen(const CanvasState& s, const D2D1_RECT_F& rect,
                                                   const D2D1_RECT_F& wr) noexcept {
    return D2D1::RectF(
        WorldToScreenX(s, rect, wr.left),
        WorldToScreenY(s, rect, wr.top),
        WorldToScreenX(s, rect, wr.right),
        WorldToScreenY(s, rect, wr.bottom));
}

[[nodiscard]] inline float SnapToGrid(float v, bool enabled) noexcept {
    if (!enabled) {
        return v;
    }
    return std::round(v / metrics::kGridMinor) * metrics::kGridMinor;
}

[[nodiscard]] inline bool PointInRect(float x, float y, const D2D1_RECT_F& r) noexcept {
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

[[nodiscard]] inline bool RectsOverlap(const D2D1_RECT_F& a, const D2D1_RECT_F& b) noexcept {
    return a.left < b.right && a.right > b.left && a.top < b.bottom && a.bottom > b.top;
}

[[nodiscard]] inline D2D1_RECT_F NodeWorldRect(const mask::graph::GraphNode& node) noexcept {
    const float w = mask::graph::NodeCardWidth(node);
    const float h = mask::graph::NodeCardHeight(node);
    return D2D1::RectF(node.x, node.y, node.x + w, node.y + h);
}

// ---- Port geometry (single source of truth for nodes, wires, hit-testing, selftest) --

inline void PortPosWorld(const mask::graph::GraphNode& node, bool isOutput, uint8_t portIdx,
                         float& outX, float& outY) noexcept {
    const float w = mask::graph::NodeCardWidth(node);
    outX = isOutput ? (node.x + w) : node.x;
    outY = node.y + metrics::kNodeHeaderH
         + metrics::kNodePortRowH * (0.5f + static_cast<float>(portIdx));
}

[[nodiscard]] inline Icon CategoryIcon(mask::graph::NodeCategory cat) noexcept {
    switch (cat) {
    case mask::graph::NodeCategory::Trigger: return Icon::CategoryTrigger;
    case mask::graph::NodeCategory::Logic:   return Icon::CategoryLogic;
    case mask::graph::NodeCategory::Action:  return Icon::CategoryAction;
    case mask::graph::NodeCategory::System:  return Icon::CategorySystem;
    }
    return Icon::CategoryAction;
}

[[nodiscard]] inline bool IsNodeSelected(const std::vector<mask::graph::NodeId>& sel,
                                         mask::graph::NodeId id) noexcept {
    for (mask::graph::NodeId n : sel) {
        if (n == id) {
            return true;
        }
    }
    return false;
}

inline void SpawnRipple(CanvasState& state, float worldX, float worldY, float nowSec) noexcept {
    CanvasRipple& r = state.ripples[state.nextRipple % CanvasState::kMaxRipples];
    state.nextRipple = (state.nextRipple + 1U) % CanvasState::kMaxRipples;
    r.active = true;
    r.worldX = worldX;
    r.worldY = worldY;
    r.startSec = nowSec;
}

// ---- Orthogonal Manhattan wire routing & hit corridor --------------------------------

struct WirePoint {
    float x{0.0f};
    float y{0.0f};
};

using WirePolyline = std::array<WirePoint, 8>;

/// Computes a strictly orthogonal (horizontal/vertical only) Manhattan path.
/// Backward loops always route cleanly above or below both source and target node bodies.
int RouteWireOrtho(float fromX, float fromY, float toX, float toY,
                   const D2D1_RECT_F& srcRect, const D2D1_RECT_F& dstRect,
                   WirePolyline& outPts) noexcept;

/// Shortest distance from point (px, py) to the polyline (in the same coordinate space as pts).
[[nodiscard]] float DistanceToOrthoPath(float px, float py,
                                        const WirePolyline& pts, int pointCount) noexcept;

/// Total arc length of the polyline.
[[nodiscard]] float OrthoPathLength(const WirePolyline& pts, int pointCount) noexcept;

/// Evaluates point along the polyline at normalized arc-length t in [0, 1].
WirePoint PointOnOrthoPath(const WirePolyline& pts, int pointCount, float t) noexcept;

/// Builds the screen-space polyline for an existing GraphLink.
int BuildLinkScreenPath(const CanvasState& state, const D2D1_RECT_F& rect,
                        const mask::graph::GraphDocument& doc, const mask::graph::GraphLink& link,
                        WirePolyline& outScreenPts) noexcept;

/// Returns true if a node's specified port has at least one connected link.
[[nodiscard]] bool IsPortConnected(const mask::graph::GraphDocument& doc,
                                   mask::graph::NodeId nodeId, bool isOutput, uint8_t portIdx) noexcept;

// ---- Quick-Add filtering & geometry --------------------------------------------------

[[nodiscard]] std::vector<const mask::graph::NodeDesc*> FilterQuickAddNodes(const std::wstring& filter);
[[nodiscard]] D2D1_RECT_F QuickAddBoxRect(const CanvasState& state, const D2D1_RECT_F& canvasRect,
                                          int itemCount) noexcept;

// ---- Internal render helpers ---------------------------------------------------------

void RenderCanvasWires(ViewCtx& ctx, CanvasState& state, const D2D1_RECT_F& rect) noexcept;
void RenderCanvasDragWire(ViewCtx& ctx, const CanvasState& state, const D2D1_RECT_F& rect) noexcept;
void RenderCanvasNodes(ViewCtx& ctx, const CanvasState& state, const D2D1_RECT_F& rect) noexcept;
void RenderQuickAddPopover(ViewCtx& ctx, CanvasState& state, const D2D1_RECT_F& rect) noexcept;

// ---- Internal hit-test helpers -------------------------------------------------------

[[nodiscard]] bool HitTestPort(const CanvasState& state, const mask::graph::GraphDocument& doc,
                               const D2D1_RECT_F& rect, float sx, float sy,
                               float hitRadiusScreen, CanvasPortRef& outPort) noexcept;

[[nodiscard]] bool FindSnapPort(const CanvasState& state, const mask::graph::GraphDocument& doc,
                                const D2D1_RECT_F& rect, const CanvasPortRef& from,
                                float cursorSx, float cursorSy,
                                CanvasPortRef& outTarget) noexcept;

[[nodiscard]] mask::graph::NodeId HitTestNode(const CanvasState& state,
                                              const mask::graph::GraphDocument& doc,
                                              const D2D1_RECT_F& rect,
                                              float sx, float sy) noexcept;

[[nodiscard]] mask::graph::LinkId HitTestLink(const CanvasState& state,
                                              const mask::graph::GraphDocument& doc,
                                              const D2D1_RECT_F& rect,
                                              float sx, float sy) noexcept;

} // namespace mask::ui::canvas_detail
