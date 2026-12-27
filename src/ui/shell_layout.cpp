// Animated three-pane shell layout and the RenderShellChrome entry point.

#include "shell_internal.hpp"

namespace mask::ui {

namespace {
constexpr uint64_t kKeyLeftW  = MotionKey("shell", 1, 0);
constexpr uint64_t kKeyRightW = MotionKey("shell", 2, 0);

/// Content fades in once the panel is mostly open; the rail fades in at the end of closing.
void CrossFade(float width, float expanded, float& content, float& rail) noexcept {
    const float t = std::clamp((width - metrics::kRailW) / std::max(1.0f, expanded - metrics::kRailW), 0.0f, 1.0f);
    content = std::clamp((t - 0.18f) / 0.82f, 0.0f, 1.0f);
    rail = std::clamp((0.28f - t) / 0.28f, 0.0f, 1.0f);
}
} // namespace

ShellLayout ComputeShellLayout(const UiFrame& frame, ShellState& state, MotionSystem& motion) noexcept {
    state.ClampExpandedWidths();
    const float winW = std::max(320.0f, frame.windowW);
    const float winH = std::max(metrics::kTopBarH + metrics::kCanvasHeaderH + metrics::kStatusBarH + 40.0f, frame.windowH);

    // Narrow windows keep the canvas usable: first one side panel becomes a rail, then both.
    state.leftRail = state.leftCollapsed;
    state.rightRail = state.rightCollapsed;
    const auto needed = [&] {
        return (state.leftRail ? metrics::kRailW : state.leftExpandedW) +
               (state.rightRail ? metrics::kRailW : state.rightExpandedW) + metrics::kCenterMinW;
    };
    if (needed() > winW && !state.leftRail && !state.rightRail) {
        (state.preferLeft ? state.rightRail : state.leftRail) = true;
    }
    if (needed() > winW + 120.0f) {
        state.leftRail = true;
        state.rightRail = true;
    }

    const auto animate = [&](uint64_t key, bool rail, float expanded, int side) {
        if (state.dividerDragging == side && !rail) {
            motion.Snap(key, expanded);
            return expanded;
        }
        return motion.Animate(key, rail ? metrics::kRailW : expanded, kSpringPanel);
    };
    state.leftCurrentW = animate(kKeyLeftW, state.leftRail, state.leftExpandedW, 1);
    state.rightCurrentW = animate(kKeyRightW, state.rightRail, state.rightExpandedW, 2);
    const float leftW = std::clamp(state.leftCurrentW, metrics::kRailW, metrics::kLeftMaxW);
    const float rightW = std::clamp(state.rightCurrentW, metrics::kRailW, metrics::kRightMaxW);

    const float bodyTop = metrics::kTopBarH;
    const float bodyBot = winH - metrics::kStatusBarH;
    const float canvasTop = bodyTop + metrics::kCanvasHeaderH;
    const float halfDiv = metrics::kDividerHitW * 0.5f;

    ShellLayout l{};
    l.topBar = D2D1::RectF(0.0f, 0.0f, winW, bodyTop);
    l.statusBar = D2D1::RectF(0.0f, bodyBot, winW, winH);
    l.leftPanel = D2D1::RectF(0.0f, bodyTop, leftW, bodyBot);
    l.leftDivider = D2D1::RectF(leftW - halfDiv, bodyTop, leftW + halfDiv, bodyBot);
    l.rightPanel = D2D1::RectF(winW - rightW, bodyTop, winW, bodyBot);
    l.rightDivider = D2D1::RectF(winW - rightW - halfDiv, bodyTop, winW - rightW + halfDiv, bodyBot);
    l.canvasHeader = D2D1::RectF(leftW, bodyTop, winW - rightW, canvasTop);
    l.canvasBody = D2D1::RectF(leftW, canvasTop, winW - rightW, bodyBot);
    CrossFade(leftW, state.leftExpandedW, l.leftContentAlpha, l.leftRailAlpha);
    CrossFade(rightW, state.rightExpandedW, l.rightContentAlpha, l.rightRailAlpha);
    return l;
}

void RenderShellChrome(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept {
    RenderTopBar(ctx, state, layout);
    RenderPalette(ctx, state, layout);
    RenderCanvasHeader(ctx, state, layout);
    RenderInspectorPane(ctx, state, layout);
    RenderStatusBar(ctx, state, layout);
}

} // namespace mask::ui
