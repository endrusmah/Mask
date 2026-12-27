#pragma once

// Monochrome "Swiss instrument" design tokens for the Mask v3 node-graph UI.
//
// Two modes: Obsidian (default, dark) and Paper (inverted light). Everything in the app is
// grayscale except live screen-color previews (the "Single Color Island": Color Match ROI
// thumbnails, the inspector loupe and color swatches), which render true RGB framed by a 1px
// InkPrimary border.
//
// Colors are 0xRRGGBB. Geometry constants are logical DIPs (96 DPI units, before uiScale).

#include <cstdint>

namespace mask::ui {

enum class ThemeMode : uint8_t {
    Obsidian = 0,
    Paper    = 1
};

struct MonoPalette {
    uint32_t canvasBg;        // Infinite node graph viewport
    uint32_t gridMinor;       // 20px dot grid
    uint32_t gridMajor;       // 100px crosshair dots
    uint32_t panelBg;         // Top bar, palette, inspector
    uint32_t surfaceElevated; // Dropdowns, recessed boxes, inputs
    uint32_t borderSubtle;    // Panel dividers, tracks
    uint32_t borderHover;     // Hover borders, inactive ports
    uint32_t borderActive;    // Selected node frame, active wire
    uint32_t inkPrimary;      // Titles, primary values
    uint32_t inkSecondary;    // Labels, section headers
    uint32_t inkMuted;        // Hints, units, counts (still readable: 4.5:1 on every surface)
    uint32_t inkDisabled;     // Disabled controls only
    uint32_t selectFill;      // Chosen segment / tab / list row (quieter than accentFill)
    uint32_t selectInk;       // Text on selectFill
    uint32_t accentFill;      // The one primary action (Run), switched-on toggles, slider thumbs
    uint32_t accentInk;       // Text inside accentFill
    uint32_t hazardA;         // 45-degree hazard hatching, stripe A
    uint32_t hazardB;         // 45-degree hazard hatching, stripe B

    // Node graph specifics
    uint32_t nodeBody;        // Resting node card body
    uint32_t nodeBorder;      // Resting node card border
    uint32_t nodeDivider;     // Header divider
    uint32_t recessBg;        // Inline micro-visualization wells (pulse wave, timing bar)
    uint32_t portInConnected;
    uint32_t portInIdle;
    uint32_t portOutRing;
    uint32_t portOutRingIdle;
    uint32_t portOutCenter;
    uint32_t wireRest;        // 1.5px
    uint32_t wireHover;       // 2.0px
    uint32_t wireSelected;    // 2.5px
};

inline constexpr MonoPalette kObsidian{
    /*canvasBg*/        0x0B0B0BU,
    /*gridMinor*/       0x1F1F1FU,
    /*gridMajor*/       0x2C2C2CU,
    /*panelBg*/         0x131313U,
    /*surfaceElevated*/ 0x1D1D1DU,
    /*borderSubtle*/    0x2A2A2AU,
    /*borderHover*/     0x5C5C5CU,
    /*borderActive*/    0xFFFFFFU,
    /*inkPrimary*/      0xF2F2F2U,
    /*inkSecondary*/    0xB0B0B0U,
    /*inkMuted*/        0x8C8C8CU,
    /*inkDisabled*/     0x5A5A5AU,
    /*selectFill*/      0x363636U,
    /*selectInk*/       0xFFFFFFU,
    /*accentFill*/      0xFFFFFFU,
    /*accentInk*/       0x0B0B0BU,
    /*hazardA*/         0xF2F2F2U,
    /*hazardB*/         0x0B0B0BU,
    /*nodeBody*/        0x181818U,
    /*nodeBorder*/      0x383838U,
    /*nodeDivider*/     0x282828U,
    /*recessBg*/        0x0E0E0EU,
    /*portInConnected*/ 0xFFFFFFU,
    /*portInIdle*/      0x6A6A6AU,
    /*portOutRing*/     0xFFFFFFU,
    /*portOutRingIdle*/ 0x7A7A7AU,
    /*portOutCenter*/   0x131313U,
    /*wireRest*/        0x7C7C7CU,
    /*wireHover*/       0xC8C8C8U,
    /*wireSelected*/    0xFFFFFFU,
};

inline constexpr MonoPalette kPaper{
    /*canvasBg*/        0xF1F1F1U,
    /*gridMinor*/       0xDBDBDBU,
    /*gridMajor*/       0xCACACAU,
    /*panelBg*/         0xFBFBFBU,
    /*surfaceElevated*/ 0xEDEDEDU,
    /*borderSubtle*/    0xDADADAU,
    /*borderHover*/     0x9A9A9AU,
    /*borderActive*/    0x111111U,
    /*inkPrimary*/      0x141414U,
    /*inkSecondary*/    0x4C4C4CU,
    /*inkMuted*/        0x666666U,
    /*inkDisabled*/     0xA6A6A6U,
    /*selectFill*/      0xE1E1E1U,
    /*selectInk*/       0x141414U,
    /*accentFill*/      0x141414U,
    /*accentInk*/       0xFFFFFFU,
    /*hazardA*/         0x141414U,
    /*hazardB*/         0xFFFFFFU,
    /*nodeBody*/        0xFFFFFFU,
    /*nodeBorder*/      0xC6C6C6U,
    /*nodeDivider*/     0xE2E2E2U,
    /*recessBg*/        0xF3F3F3U,
    /*portInConnected*/ 0x141414U,
    /*portInIdle*/      0x9A9A9AU,
    /*portOutRing*/     0x141414U,
    /*portOutRingIdle*/ 0x8A8A8AU,
    /*portOutCenter*/   0xFFFFFFU,
    /*wireRest*/        0x7C7C7CU,
    /*wireHover*/       0x3A3A3AU,
    /*wireSelected*/    0x111111U,
};

[[nodiscard]] constexpr const MonoPalette& Palette(ThemeMode mode) noexcept {
    return mode == ThemeMode::Paper ? kPaper : kObsidian;
}

/// Layout and geometry tokens shared by every view (logical DIPs).
namespace metrics {
inline constexpr float kTopBarH            = 48.0f;
inline constexpr float kRailW              = 40.0f;   // Collapsed side panel width
inline constexpr float kLeftDefaultW       = 240.0f;
inline constexpr float kLeftMinW           = 200.0f;
inline constexpr float kLeftMaxW           = 320.0f;
inline constexpr float kCenterMinW         = 380.0f;  // Below this a side panel becomes a rail
inline constexpr float kRightDefaultW      = 310.0f;
inline constexpr float kRightMinW          = 260.0f;
inline constexpr float kRightMaxW          = 420.0f;
inline constexpr float kDividerHitW        = 4.0f;
inline constexpr float kCanvasHeaderH      = 40.0f;
inline constexpr float kPanelHeaderH       = 40.0f;
inline constexpr float kStatusBarH         = 28.0f;

inline constexpr float kRadiusControl      = 4.0f;    // Buttons, inputs, pills
inline constexpr float kRadiusNode         = 8.0f;    // Node cards
inline constexpr float kStroke             = 1.0f;
inline constexpr float kPixelSnap          = 0.5f;    // Add to 1px stroke coordinates

inline constexpr float kNodeWidth          = 240.0f;
inline constexpr float kNodeHeaderH        = 36.0f;
inline constexpr float kNodePortRowH       = 24.0f;
inline constexpr float kNodePreviewH       = 28.0f;
inline constexpr float kNodeBottomPad      = 8.0f;
inline constexpr float kPortRadius         = 4.5f;
inline constexpr float kPortRadiusHover    = 6.0f;
inline constexpr float kPortLabelInset     = 14.0f;
inline constexpr float kPortSnapRadius     = 18.0f;
inline constexpr float kPortDragScale      = 1.35f;

inline constexpr float kWireRestW          = 1.5f;
inline constexpr float kWireHoverW         = 2.0f;
inline constexpr float kWireSelectedW      = 2.5f;
inline constexpr float kWireElbowRadius    = 6.0f;
inline constexpr float kWireHitCorridor    = 10.0f;

inline constexpr float kGridMinor          = 20.0f;
inline constexpr float kGridMajor          = 100.0f;
inline constexpr float kZoomMin            = 0.25f;
inline constexpr float kZoomMax            = 2.50f;
inline constexpr float kZoomLodThreshold   = 0.50f;   // Below: simplified micro-previews
} // namespace metrics

/// Hazard thresholds that switch a control to the 45-degree hatched warning banner.
namespace hazard {
inline constexpr double kCpsThreshold    = 1000.0; // CPS above this
inline constexpr double kMinPulseMs      = 0.05;   // Hold/release below this
} // namespace hazard

} // namespace mask::ui
