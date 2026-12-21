#pragma once

// Keymap Grid & Layer Editor view for Mask v3.
// Renders the 0..31 Layer Selector Bar, Legend, Glassmorphic ANSI 104-Key Keyboard,
// Virtual Mouse Diagram (LMB/RMB/MMB/Wheel Up/Down/M4/M5), and Selected-Key Inspector.

#include "ui/app_view.hpp"

#include <cstdint>
#include <vector>

namespace mask::app {

/// Renders the complete Keymap Grid sub-view inside `contentRect`.
void RenderKeymapGrid(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const D2D1_RECT_F& contentRect
) noexcept;

} // namespace mask::app
