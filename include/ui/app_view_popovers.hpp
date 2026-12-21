#pragma once

// Floating Anchored Popovers, Right-Click Context Menus, Quick-Start Template Picker,
// Profile Switcher, and 780 x 520 px Pop-Out Sequence Editor Modal for Mask v3.

#include "ui/app_view.hpp"

#include <cstdint>
#include <vector>

namespace mask::app {

/// Packs `(op, idx)` into `UiAction::secondary` for Condition popovers (`condIdx` 0..3).
[[nodiscard]] constexpr int32_t PackCondOp(int32_t op, int32_t condIdx) noexcept {
    return (op << 8) | (condIdx & 0xFF);
}

/// Packs `(op, nodeIdx)` into `UiAction::secondary` for Action / Insert / Curve popovers.
[[nodiscard]] constexpr int32_t PackNodeOp(int32_t op, int32_t nodeIdx) noexcept {
    return (op << 10) | (nodeIdx & 0x3FF);
}

/// Computes an anchored popover rectangle below (or flipped above) `anchorRect`, clamped cleanly to the viewport.
[[nodiscard]] D2D1_RECT_F ComputeAnchoredPopoverRect(
    const D2D1_RECT_F& anchorRect,
    float popW,
    float popH,
    float winW,
    float winH
) noexcept;

/// Renders the active popover, context menu, or Pop-Out Sequence Editor Modal.
void RenderPopoversAndMenus(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    float winW,
    float winH
) noexcept;

} // namespace mask::app
