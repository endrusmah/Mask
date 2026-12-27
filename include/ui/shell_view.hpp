#pragma once

// Three-pane collapsible shell: state, animated layout, top bar, node palette, canvas toolbar,
// inspector pane, status bar, and top-level overlays (menus, popovers, tooltips, dialogs).

#include "graph/graph_types.hpp"
#include "ui/theme_monochrome.hpp"
#include "ui/ui_kernel.hpp"
#include "ui/ui_motion.hpp"

#include <algorithm>
#include <cmath>
#include <string>

namespace mask::ui {

/// Transient popovers owned by the shell; at most one is open.
enum class Popover : uint8_t {
    None = 0,
    FileMenu,
    Status,
    Shortcuts,
    NodeMenu,
    LinkMenu
};

struct ShellState {
    bool         leftCollapsed{false};
    bool         rightCollapsed{false};
    bool         leftRail{false};    // Effective: collapsed by the user or by a narrow window
    bool         rightRail{false};
    bool         preferLeft{false};  // Which panel keeps its width when only one fits
    float        leftExpandedW{metrics::kLeftDefaultW};
    float        rightExpandedW{metrics::kRightDefaultW};
    float        leftCurrentW{metrics::kLeftDefaultW};
    float        rightCurrentW{metrics::kRightDefaultW};
    std::wstring paletteFilter{};
    float        paletteScroll{0.0f};
    int          paletteJump{-1};    // Scroll this category into view on the next frame
    bool         sectionOpen[4]{true, true, true, true};
    Popover      popover{Popover::None};
    float        menuX{0.0f};        // Context menu origin
    float        menuY{0.0f};
    int          zoomPct{100};
    bool         gridSnap{true};
    bool         canUndo{false};
    bool         canRedo{false};
    float        inspectorContentH{0.0f};
    float        settingsMaxScroll{0.0f};
    int          dividerDragging{0}; // 0=none, 1=left, 2=right
    bool         zenSavedLeft{false};
    bool         zenSavedRight{false};
    int          dragKind{-1};       // NodeKind being dragged out of the palette, -1 = none

    Cmd          focus{};            // Keyboard focus (Tab); None = no ring
    Cmd          tipTarget{};        // Tooltip hover tracking
    float        tipSince{0.0f};

    void ToggleLeft() noexcept {
        if (leftRail) {
            leftCollapsed = false;
            preferLeft = true;
        } else {
            leftCollapsed = true;
        }
    }

    void ToggleRight() noexcept {
        if (rightRail) {
            rightCollapsed = false;
            preferLeft = false;
        } else {
            rightCollapsed = true;
        }
    }

    void ToggleZen() noexcept {
        if (!leftCollapsed || !rightCollapsed) {
            zenSavedLeft = leftCollapsed;
            zenSavedRight = rightCollapsed;
            leftCollapsed = true;
            rightCollapsed = true;
        } else if (zenSavedLeft && zenSavedRight) {
            leftCollapsed = false;
            rightCollapsed = false;
        } else {
            leftCollapsed = zenSavedLeft;
            rightCollapsed = zenSavedRight;
        }
    }

    void ClampExpandedWidths() noexcept {
        leftExpandedW = std::clamp(leftExpandedW, metrics::kLeftMinW, metrics::kLeftMaxW);
        rightExpandedW = std::clamp(rightExpandedW, metrics::kRightMinW, metrics::kRightMaxW);
    }

    void SyncFromViewState(const mask::graph::GraphViewState& view) noexcept {
        leftCollapsed = view.leftCollapsed;
        rightCollapsed = view.rightCollapsed;
        leftExpandedW = view.leftWidth;
        rightExpandedW = view.rightWidth;
        gridSnap = view.gridSnap;
        zoomPct = static_cast<int>(std::lround(std::clamp(view.zoom, metrics::kZoomMin, metrics::kZoomMax) * 100.0f));
        ClampExpandedWidths();
    }

    void SyncToViewState(mask::graph::GraphViewState& view) const noexcept {
        view.leftCollapsed = leftCollapsed;
        view.rightCollapsed = rightCollapsed;
        view.leftWidth = leftExpandedW;
        view.rightWidth = rightExpandedW;
        view.gridSnap = gridSnap;
    }
};

struct ShellLayout {
    D2D1_RECT_F topBar{};
    D2D1_RECT_F statusBar{};
    D2D1_RECT_F leftPanel{};
    D2D1_RECT_F leftDivider{};
    D2D1_RECT_F canvasHeader{};
    D2D1_RECT_F canvasBody{};
    D2D1_RECT_F rightDivider{};
    D2D1_RECT_F rightPanel{};
    float       leftContentAlpha{1.0f};
    float       leftRailAlpha{0.0f};
    float       rightContentAlpha{1.0f};
    float       rightRailAlpha{0.0f};
};

[[nodiscard]] ShellLayout ComputeShellLayout(const UiFrame& frame, ShellState& state, MotionSystem& motion) noexcept;

void RenderTopBar(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept;
void RenderPalette(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept;
void RenderCanvasHeader(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept;
void RenderInspectorPane(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept;
void RenderStatusBar(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept;
void RenderShellOverlays(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept;

/// Draws top bar, left palette, canvas header, and right inspector pane.
/// App renders the graph canvas into layout.canvasBody, then calls RenderShellOverlays.
void RenderShellChrome(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept;

} // namespace mask::ui
