#pragma once

// Reusable monochrome Direct2D widgets (owner: UI-foundation specialist).
//
// Every widget draws with the active MonoPalette, pixel-snaps 1px strokes (+0.5 DIP), uses
// metrics::kRadiusControl, never draws shadows or glows, and registers its own Hit(s) in ctx.hits.
// Labels use the interface font; the monospaced font is only for values and key names.
// Animated state (sliding pill highlight, slider thumb widen, toggle knob, hover fades) is
// keyed through ctx.motion with MotionKey(..., cmd.a, cmd.b) so views stay stateless.

#include "graph/node_catalog.hpp"
#include "ui/ui_kernel.hpp"

#include <cstdint>
#include <string_view>

namespace mask::ui {

enum class ButtonStyle : uint8_t {
    Primary = 0,  // Solid accentFill: the one main action of a view
    Outline,      // 1px outline: every ordinary action
    Ghost,        // Text only, hover shows surfaceElevated
    Hazard        // Destructive: bright outline that inverts on hover
};

enum class Icon : uint8_t {
    None = 0,
    Gear,
    File,
    ChevronLeft,
    ChevronRight,
    ChevronDown,
    ChevronUp,
    Sidebar,
    Minimize,
    Maximize,
    Restore,
    Close,
    Search,
    Plus,
    Trash,
    Duplicate,
    Undo,
    Redo,
    Fit,
    Layout,
    Zen,
    Grid,
    Eyedropper,
    Crosshair,
    Play,
    Pause,
    Stop,
    Warning,
    Lock,
    Folder,
    CategoryTrigger,
    CategoryLogic,
    CategoryAction,
    CategorySystem,
    MaskGlyph,
    Minus,
    EmergencyStop
};

// ---- Primitives ----------------------------------------------------------------------

/// Snaps a rect so 1px strokes land on pixel centers at the current scale.
[[nodiscard]] D2D1_RECT_F Snap(const GpuCanvas& canvas, const D2D1_RECT_F& r) noexcept;
void DrawIcon(GpuCanvas& canvas, Icon icon, const D2D1_RECT_F& r, uint32_t rgb, float alpha = 1.0f) noexcept;
/// The symbol of one node kind (palette rows, node cards, Quick-Add), centered in r.
void DrawNodeGlyph(GpuCanvas& canvas, mask::graph::NodeKind kind, const D2D1_RECT_F& r, uint32_t rgb,
                   float alpha = 1.0f) noexcept;
/// 45-degree diagonal stripes of a/b clipped to r (stripe width in DIPs).
void FillHazard(GpuCanvas& canvas, const D2D1_RECT_F& r, uint32_t a, uint32_t b, float stripe = 6.0f, float radius = 0.0f) noexcept;
/// Section header (12px semibold, inkPrimary).
void SectionHeader(ViewCtx& ctx, const D2D1_RECT_F& r, const wchar_t* text) noexcept;
/// Thin 1px divider (horizontal if r is wider than tall).
void Divider(ViewCtx& ctx, const D2D1_RECT_F& r) noexcept;

// ---- Controls ------------------------------------------------------------------------

void Button(ViewCtx& ctx, const D2D1_RECT_F& r, const wchar_t* label, const Cmd& cmd,
            ButtonStyle style = ButtonStyle::Outline, bool active = false, Icon icon = Icon::None,
            const wchar_t* tip = nullptr) noexcept;
void IconButton(ViewCtx& ctx, const D2D1_RECT_F& r, Icon icon, const Cmd& cmd, bool active = false,
                const wchar_t* tooltip = nullptr) noexcept;

/// Segmented control. Each segment dispatches `cmd` with value = values[i] (or i when null).
/// The inverted highlight slides between segments with a 140 ms spring.
void Segmented(ViewCtx& ctx, const D2D1_RECT_F& r, const wchar_t* const* labels, const double* values,
               int count, double current, const Cmd& cmd) noexcept;

/// Mechanical notched slider (rectangular accentFill thumb that widens while dragging).
void Slider(ViewCtx& ctx, const D2D1_RECT_F& r, double value, double min, double max, double step,
            const Cmd& cmd, bool logScale = false) noexcept;

/// Tabular numeric box with unit suffix; click to type, wheel to step.
void NumberField(ViewCtx& ctx, const D2D1_RECT_F& r, double value, int decimals, const wchar_t* unit,
                 double min, double max, double step, const Cmd& cmd) noexcept;

/// Text box with a magnifier and, once filled, a clear button (dispatches `cmd` with a = 1).
void SearchField(ViewCtx& ctx, const D2D1_RECT_F& r, std::wstring_view value, const wchar_t* placeholder,
                 const Cmd& cmd) noexcept;

/// Single-line text box; shows frame.textEdit.buffer + caret while editing this cmd.
void TextField(ViewCtx& ctx, const D2D1_RECT_F& r, std::wstring_view value, const wchar_t* placeholder,
               const Cmd& cmd) noexcept;

/// Click-to-capture key box ("Press a key..." while armed, warning mark on protected keys).
void KeyCapture(ViewCtx& ctx, const D2D1_RECT_F& r, uint16_t vk, std::wstring_view label, const Cmd& cmd) noexcept;

/// On/off switch with a sliding knob.
void Toggle(ViewCtx& ctx, const D2D1_RECT_F& r, bool on, const Cmd& cmd) noexcept;

/// Closed dropdown box; opening is handled by the App via the Dropdown hit.
void Dropdown(ViewCtx& ctx, const D2D1_RECT_F& r, const DropdownOption* options, uint16_t count,
              double current, const Cmd& cmd) noexcept;
/// Draws frame.dropdown when open. Call last so it sits above everything.
void DropdownPopover(ViewCtx& ctx) noexcept;

/// Full-width warning banner: hatched edge, warning icon, one line of text.
void HazardBanner(ViewCtx& ctx, const D2D1_RECT_F& r, const wchar_t* text) noexcept;

/// Label on the left, control area returned on the right (standard inspector row).
[[nodiscard]] D2D1_RECT_F LabeledRow(ViewCtx& ctx, const D2D1_RECT_F& row, const wchar_t* label,
                                     float labelWidth = 104.0f) noexcept;

// ---- Visualizations ------------------------------------------------------------------

/// True-RGB swatch framed by 1px inkPrimary (part of the Single Color Island).
void ColorSwatch(ViewCtx& ctx, const D2D1_RECT_F& r, uint32_t rgb) noexcept;
/// 15x15 live loupe: "Seeing now" grid vs "Target color" swatch and the match state.
void ColorLoupe(ViewCtx& ctx, const D2D1_RECT_F& r, const LoupeSample& sample, uint32_t targetRgb,
                int sampleRadius) noexcept;
/// Recessed square-wave thumbnail: hold vs release duty (Mouse Click / Keystroke cards).
void PulseWave(GpuCanvas& canvas, const MonoPalette& pal, const D2D1_RECT_F& r, double holdMs,
               double releaseMs, float alpha = 1.0f) noexcept;
/// Recessed horizontal timing bar with tick marks (Delay / Timer / Cooldown cards).
void TimingBar(GpuCanvas& canvas, const MonoPalette& pal, const D2D1_RECT_F& r, double ms,
               float alpha = 1.0f) noexcept;

} // namespace mask::ui
