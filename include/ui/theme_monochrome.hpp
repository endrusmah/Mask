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
    uint32_t inkMuted;        // Disabled, grid readouts
    uint32_t accentFill;      // Active buttons, selected pills, slider thumbs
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
    /*canvasBg*/        0x000000U,
    /*gridMinor*/       0x1C1C1CU,
    /*gridMajor*/       0x2E2E2EU,
    /*panelBg*/         0x0A0A0AU,
    /*surfaceElevated*/ 0x121212U,
    /*borderSubtle*/    0x262626U,
    /*borderHover*/     0x5E5E5EU,
    /*borderActive*/    0xFFFFFFU,
    /*inkPrimary*/      0xFFFFFFU,
    /*inkSecondary*/    0x8C8C8CU,
    /*inkMuted*/        0x4D4D4DU,
    /*accentFill*/      0xFFFFFFU,
    /*accentInk*/       0x000000U,
    /*hazardA*/         0xFFFFFFU,
    /*hazardB*/         0x000000U,
    /*nodeBody*/        0x0E0E0EU,
    /*nodeBorder*/      0x3A3A3AU,
    /*nodeDivider*/     0x262626U,
    /*recessBg*/        0x000000U,
    /*portInConnected*/ 0xFFFFFFU,
    /*portInIdle*/      0x4A4A4AU,
    /*portOutRing*/     0xFFFFFFU,
    /*portOutRingIdle*/ 0x5A5A5AU,
    /*portOutCenter*/   0x000000U,
    /*wireRest*/        0x888888U,
    /*wireHover*/       0xCCCCCCU,
    /*wireSelected*/    0xFFFFFFU,
};

inline constexpr MonoPalette kPaper{
    /*canvasBg*/        0xF5F5F5U,
    /*gridMinor*/       0xDCDCDCU,
    /*gridMajor*/       0xBDBDBDU,
    /*panelBg*/         0xFFFFFFU,
    /*surfaceElevated*/ 0xEBEBEBU,
    /*borderSubtle*/    0xD4D4D4U,
    /*borderHover*/     0x8A8A8AU,
    /*borderActive*/    0x000000U,
    /*inkPrimary*/      0x000000U,
    /*inkSecondary*/    0x5C5C5CU,
    /*inkMuted*/        0x9E9E9EU,
    /*accentFill*/      0x000000U,
    /*accentInk*/       0xFFFFFFU,
    /*hazardA*/         0x000000U,
    /*hazardB*/         0xFFFFFFU,
    /*nodeBody*/        0xFFFFFFU,
    /*nodeBorder*/      0xBDBDBDU,
    /*nodeDivider*/     0xD4D4D4U,
    /*recessBg*/        0xEBEBEBU,
    /*portInConnected*/ 0x000000U,
    /*portInIdle*/      0xB0B0B0U,
    /*portOutRing*/     0x000000U,
    /*portOutRingIdle*/ 0xA0A0A0U,
    /*portOutCenter*/   0xFFFFFFU,
    /*wireRest*/        0x7A7A7AU,
    /*wireHover*/       0x3A3A3AU,
    /*wireSelected*/    0x000000U,
};

[[nodiscard]] constexpr const MonoPalette& Palette(ThemeMode mode) noexcept {
    return mode == ThemeMode::Paper ? kPaper : kObsidian;
}

/// Layout and geometry tokens shared by every view (logical DIPs).
namespace metrics {
inline constexpr float kTopBarH            = 44.0f;
inline constexpr float kRailW              = 32.0f;   // Collapsed side panel width
inline constexpr float kLeftDefaultW       = 240.0f;
inline constexpr float kLeftMinW           = 200.0f;
inline constexpr float kLeftMaxW           = 320.0f;
inline constexpr float kRightDefaultW      = 310.0f;
inline constexpr float kRightMinW          = 260.0f;
inline constexpr float kRightMaxW          = 420.0f;
inline constexpr float kDividerHitW        = 4.0f;
inline constexpr float kCanvasHeaderH      = 28.0f;
inline constexpr float kPanelHeaderH       = 32.0f;
inline constexpr float kTelemetryStripH    = 28.0f;
inline constexpr float kInspectorFooterH   = 64.0f;

inline constexpr float kRadiusControl      = 2.0f;    // Buttons, inputs, pills
inline constexpr float kRadiusNode         = 6.0f;    // Node cards
inline constexpr float kStroke             = 1.0f;
inline constexpr float kPixelSnap          = 0.5f;    // Add to 1px stroke coordinates

inline constexpr float kNodeWidth          = 200.0f;
inline constexpr float kNodeHeaderH        = 24.0f;
inline constexpr float kNodePortRowH       = 24.0f;
inline constexpr float kNodeTitleH         = 22.0f;
inline constexpr float kNodeSummaryH       = 18.0f;
inline constexpr float kNodePreviewH       = 28.0f;
inline constexpr float kNodeBottomPad      = 8.0f;
inline constexpr float kNodeSelectHalo     = 3.0f;    // Outer white halo offset
inline constexpr float kPortRadius         = 4.0f;
inline constexpr float kPortRadiusHover    = 6.0f;
inline constexpr float kPortLabelInset     = 8.0f;
inline constexpr float kPortLabelColumnGap = 24.0f;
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

inline constexpr float kHeaderLetterSpacingEm = 0.08f;
} // namespace metrics

/// Hazard thresholds that switch a control to the 45-degree hatched warning banner.
namespace hazard {
inline constexpr double kCpsThreshold    = 1000.0; // CPS above this
inline constexpr double kMinPulseMs      = 0.05;   // Hold/release below this
} // namespace hazard

} // namespace mask::ui
