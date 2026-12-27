#pragma once

// Public API and state for the interactive monochrome node-graph canvas view.
//
// Owns pan/zoom camera state (smooth exponential glide), selection/hover/drag state,
// port drop ripple rings, Quick-Add node search popover, per-node/per-link live execution
// telemetry trackers, input handlers, and the headless canvas self-test.

#include "graph/graph_types.hpp"
#include "ui/theme_monochrome.hpp"
#include "ui/ui_kernel.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1_1.h>

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace mask::graph {
class GraphDocument;
} // namespace mask::graph

namespace mask::ui {

// =====================================================================================
//  Canvas Actions (returned from input handlers for App-level side effects)
// =====================================================================================

enum class CanvasActionKind : uint8_t {
    None = 0,
    SelectionChanged,
    DocumentChanged,
    OpenInspector,           // Double-click on a node or link
    Undo,
    Redo,
    Copy,
    Paste,
    Duplicate,
    Delete,
    FitView,
    AutoLayout,
    ToggleGridSnap,
    RequestQuickAddTextEdit, // Ask App to focus text edit on CmdKind::QuickAddFilterEdit
    SpawnNodeFromPalette,
    OpenContextMenu          // Right-click on a node or link (nodeId / linkId)
};

struct CanvasAction {
    CanvasActionKind        kind{CanvasActionKind::None};
    mask::graph::NodeId     nodeId{mask::graph::kInvalidNode};
    mask::graph::LinkId     linkId{mask::graph::kInvalidLink};
    mask::graph::NodeKind   spawnKind{mask::graph::NodeKind::MouseTrigger};
    bool                    needsRedraw{false};

    [[nodiscard]] constexpr bool IsNone() const noexcept { return kind == CanvasActionKind::None; }
};

// =====================================================================================
//  Canvas Sub-States
// =====================================================================================

struct CanvasPortRef {
    mask::graph::NodeId node{mask::graph::kInvalidNode};
    uint8_t             port{0};
    bool                isOutput{false};

    [[nodiscard]] constexpr bool Valid() const noexcept { return node != mask::graph::kInvalidNode; }
    [[nodiscard]] constexpr bool operator==(const CanvasPortRef& o) const noexcept {
        return node == o.node && port == o.port && isOutput == o.isOutput;
    }
};

struct CanvasRipple {
    bool    active{false};
    float   worldX{0.0f};
    float   worldY{0.0f};
    float   startSec{0.0f};
};

struct CanvasQuickAddState {
    bool                open{false};
    float               screenX{0.0f};
    float               screenY{0.0f};
    float               worldX{0.0f};
    float               worldY{0.0f};
    std::wstring        filter{};
    int                 selectedIndex{0};
    mask::graph::NodeId pendingFromNode{mask::graph::kInvalidNode};
    uint8_t             pendingFromPort{0};
    bool                pendingIsOutput{true};
    float               scrollY{0.0f};
};

struct CanvasNodeTelemetryTracker {
    uint32_t lastExecCount{0};
    uint64_t lastExecTsc{0};
    float    lastExecTimeSec{-10.0f};
    float    flashStartSec{-10.0f};
    float    rateHz{0.0f};
    bool     initialized{false};
};

struct CanvasLinkPulse {
    float startSec{0.0f};
};

struct CanvasLinkTelemetryTracker {
    static constexpr size_t kMaxPulses = 4U;
    std::array<CanvasLinkPulse, kMaxPulses> pulses{};
    uint8_t                                 nextPulse{0};
    float                                   lastFireSec{-10.0f};
    float                                   rateHz{0.0f};
    float                                   dashOffset{0.0f};
};

struct CanvasDragNodeOrigin {
    mask::graph::NodeId id{mask::graph::kInvalidNode};
    float               startX{0.0f};
    float               startY{0.0f};
};

// =====================================================================================
//  Canvas State (owned by App, passed into RenderCanvas & HandleCanvas*)
// =====================================================================================

struct CanvasState {
    // Camera (top-left world coordinate shown at viewport top-left, logical DIPs)
    float camX{0.0f};
    float camY{0.0f};
    float zoom{1.0f};
    float targetCamX{0.0f};
    float targetCamY{0.0f};
    float targetZoom{1.0f};
    bool  gridSnap{true};
    bool  cameraInitialized{false};

    // Hover state
    mask::graph::NodeId hoveredNode{mask::graph::kInvalidNode};
    CanvasPortRef       hoveredPort{};
    mask::graph::LinkId hoveredLink{mask::graph::kInvalidLink};

    // Last known viewport & cursor (screen DIPs, used by keyboard shortcuts like Shift+A)
    D2D1_RECT_F lastRect{};
    float       lastCursorX{0.0f};
    float       lastCursorY{0.0f};
    float       lastTimeSec{0.0f};

    // Pan drag
    bool  panning{false};
    float panStartScreenX{0.0f};
    float panStartScreenY{0.0f};
    float panStartCamX{0.0f};
    float panStartCamY{0.0f};

    // Node drag (with undo coalescing)
    bool                              draggingNodes{false};
    bool                              nodeDragHasMoved{false};
    float                             nodeDragStartWorldX{0.0f};
    float                             nodeDragStartWorldY{0.0f};
    std::vector<CanvasDragNodeOrigin> draggedNodeOrigins{};

    // Marquee selection drag
    bool  marqueeActive{false};
    float marqueeStartX{0.0f};
    float marqueeStartY{0.0f};
    float marqueeEndX{0.0f};
    float marqueeEndY{0.0f};
    bool  marqueeAdditive{false};

    // Wire drag
    bool          wireDragging{false};
    CanvasPortRef wireFrom{};
    float         wireCursorWorldX{0.0f};
    float         wireCursorWorldY{0.0f};
    CanvasPortRef wireSnapTarget{};

    // Port drop ripple rings (4px -> 12px fading over 180ms)
    static constexpr size_t             kMaxRipples = 8U;
    std::array<CanvasRipple, kMaxRipples> ripples{};
    size_t                              nextRipple{0};

    // Quick-Add node search popover
    CanvasQuickAddState quickAdd{};

    // Live telemetry snapshot trackers
    std::unordered_map<mask::graph::NodeId, CanvasNodeTelemetryTracker> nodeTelemetry{};
    std::unordered_map<mask::graph::LinkId, CanvasLinkTelemetryTracker> linkTelemetry{};
    uint64_t                                                            lastTelemetryDocRev{0};
};

// =====================================================================================
//  Public API
// =====================================================================================

void SyncCanvasFromViewState(CanvasState& state, const mask::graph::GraphViewState& view) noexcept;
void SyncViewStateFromCanvas(const CanvasState& state, mask::graph::GraphViewState& view) noexcept;

void FitCanvasToView(CanvasState& state, const mask::graph::GraphDocument& doc,
                     const D2D1_RECT_F& rect, bool selectedOnly,
                     const std::vector<mask::graph::NodeId>& selected) noexcept;

void RenderCanvas(ViewCtx& ctx, CanvasState& state, const D2D1_RECT_F& rect) noexcept;

void OpenQuickAdd(CanvasState& state, float screenX, float screenY, float worldX, float worldY) noexcept;
void CloseQuickAdd(CanvasState& state) noexcept;
bool QuickAddFilterChanged(CanvasState& state, const std::wstring& filter) noexcept;
bool QuickAddPick(CanvasState& state, mask::graph::GraphDocument& doc,
                  mask::graph::NodeKind kind, mask::graph::NodeId& outNewNode) noexcept;

CanvasAction HandleCanvasMouseDown(CanvasState& state, const UiFrame& frame,
                                   mask::graph::GraphDocument& doc, const D2D1_RECT_F& rect,
                                   float x, float y, int button, bool shift, bool spaceHeld,
                                   std::vector<mask::graph::NodeId>& selNodes,
                                   mask::graph::LinkId& selLink) noexcept;

CanvasAction HandleCanvasMouseMove(CanvasState& state, const UiFrame& frame,
                                   mask::graph::GraphDocument& doc, const D2D1_RECT_F& rect,
                                   float x, float y, bool shift, bool spaceHeld,
                                   std::vector<mask::graph::NodeId>& selNodes,
                                   mask::graph::LinkId& selLink) noexcept;

CanvasAction HandleCanvasMouseUp(CanvasState& state, const UiFrame& frame,
                                 mask::graph::GraphDocument& doc, const D2D1_RECT_F& rect,
                                 float x, float y, int button,
                                 std::vector<mask::graph::NodeId>& selNodes,
                                 mask::graph::LinkId& selLink) noexcept;

CanvasAction HandleCanvasDoubleClick(CanvasState& state, const UiFrame& frame,
                                     mask::graph::GraphDocument& doc, const D2D1_RECT_F& rect,
                                     float x, float y,
                                     std::vector<mask::graph::NodeId>& selNodes,
                                     mask::graph::LinkId& selLink) noexcept;

CanvasAction HandleCanvasWheel(CanvasState& state, const D2D1_RECT_F& rect,
                               float x, float y, float delta) noexcept;

CanvasAction HandleCanvasKeyDown(CanvasState& state, WPARAM vk, bool ctrl, bool shift) noexcept;

bool SpawnPaletteNodeAtScreen(CanvasState& state, mask::graph::GraphDocument& doc,
                              mask::graph::NodeKind kind, const D2D1_RECT_F& rect,
                              float screenX, float screenY,
                              mask::graph::NodeId& outNewNode) noexcept;

bool SpawnPaletteNodeAtCenter(CanvasState& state, mask::graph::GraphDocument& doc,
                              mask::graph::NodeKind kind, const D2D1_RECT_F& rect,
                              mask::graph::NodeId& outNewNode) noexcept;

/// Headless unit test (no GPU): verifies pan/zoom roundtrip, port layout, ortho routing & hit corridor.
[[nodiscard]] bool RunCanvasSelfTest() noexcept;

} // namespace mask::ui
