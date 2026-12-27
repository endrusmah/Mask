#pragma once

// Private helpers shared by the inspector / settings modal translation units
// (inspector_view.cpp, inspector_layout.cpp, inspector_node.cpp, inspector_link.cpp,
// inspector_profile.cpp, settings_modal.cpp). Not part of the public UI contract.

#include "ui/inspector_view.hpp"
#include "ui/ui_gpu_renderer.hpp"
#include "graph/graph_document.hpp"
#include "graph/node_catalog.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace mask::ui::insp {

// ---- Layout tokens (logical DIPs) ---------------------------------------------------------
inline constexpr float kRowH      = 30.0f;  // Standard inspector row
inline constexpr float kCtlH      = 26.0f;  // Control height inside a row (2px air above/below)
inline constexpr float kSidePad   = 12.0f;  // Inspector side padding
inline constexpr float kLabelW    = 112.0f; // LabeledRow label column
inline constexpr float kRowGap    = 2.0f;   // Space between rows
inline constexpr float kToggleW   = 36.0f;  // Toggle switch box
inline constexpr float kToggleH   = 20.0f;
inline constexpr float kIconBtn   = 26.0f;  // Square icon button
inline constexpr float kNumFieldW = 76.0f;  // Number field next to a slider
inline constexpr float kSideBySideMin = 168.0f; // Control width needed for slider + number side by side
inline constexpr float kSegPad    = 14.0f;  // Horizontal padding assumed inside one segment
inline constexpr float kLineH     = 16.0f;  // Wrapped paragraph line height

/// Vertical layout cursor. All rows are placed inside [left, right]; `clip` is the visible
/// region used to cull widgets (and their hits) that are entirely scrolled out of view.
struct Flow {
    ViewCtx&    ctx;
    D2D1_RECT_F clip{};
    float       left{0.0f};
    float       right{0.0f};
    float       y{0.0f};
    float       labelW{kLabelW};
    float       rowH{kRowH};
    bool        firstSection{true};

    [[nodiscard]] float Width() const noexcept { return right - left; }
    [[nodiscard]] float ControlWidth() const noexcept { return Width() - labelW; }
    /// Takes a full-width band of height h and advances by h + gap.
    D2D1_RECT_F Take(float h, float gap = kRowGap) noexcept;
    void Space(float h) noexcept { y += h; }
    [[nodiscard]] bool Visible(const D2D1_RECT_F& r) const noexcept;
};

/// Control rect of height kCtlH vertically centered in `area`.
[[nodiscard]] D2D1_RECT_F CenterCtl(const D2D1_RECT_F& area, float h = kCtlH) noexcept;

struct RowArea {
    D2D1_RECT_F ctl{};   // Control rect (kCtlH tall, right of the label)
    bool        visible{false};
};

/// Section header; every section after the first starts with a hairline.
void Section(Flow& f, const wchar_t* title);
/// Label + control row. Returns the control rect.
RowArea Row(Flow& f, const wchar_t* label);
/// Label line only (used when the control goes on its own full-width row below).
void LabelLine(Flow& f, const wchar_t* label);
/// Full-width control row (no label).
RowArea FullRow(Flow& f);

/// Greedy word wrap with the canvas' text measurement.
[[nodiscard]] std::vector<std::wstring> WrapText(GpuCanvas& canvas, std::wstring_view text,
                                                 GpuCanvas::UiFont font, float width);
/// Wrapped paragraph; returns lines drawn.
int Paragraph(Flow& f, std::wstring_view text, uint32_t rgb,
              GpuCanvas::UiFont font = GpuCanvas::UiFont::Body, float lineH = kLineH);

/// Toggle row: label gets the full width minus the switch.
void ToggleRow(Flow& f, const wchar_t* label, bool on, const Cmd& cmd);

/// Read-only "label ...... value" row (value right aligned, mono).
void ValueRow(Flow& f, const wchar_t* label, std::wstring_view value);

/// Slider + NumberField. Side by side when the control column is wide enough, otherwise the
/// number goes into the label row and the slider gets its own full-width row below.
struct NumberSpec {
    double         value{0.0};
    double         min{0.0};
    double         max{1.0};
    double         step{1.0};
    int            decimals{0};
    const wchar_t* unit{nullptr};
    bool           logScale{false};
    bool           slider{true};
};
void NumberRow(Flow& f, const wchar_t* label, const NumberSpec& spec, const Cmd& cmd);
/// Slider lower bound used for log sliders whose real minimum is <= 0.
[[nodiscard]] double LogSliderMin(double min, double step) noexcept;

/// Choice between a few options: segmented inline in the control column if the labels fit,
/// else segmented on a full-width row under the label, else (short labels, same two tries),
/// else a dropdown in the control column.
struct ChoiceSpec {
    const wchar_t* const* labels{nullptr};       // Segment labels
    const wchar_t* const* shortLabels{nullptr};  // Optional abbreviated labels
    const double*         values{nullptr};       // nullptr = index
    int                   count{0};
    double                current{0.0};
    const DropdownOption* options{nullptr};      // Dropdown fallback (static storage)
    uint16_t              optionCount{0};
    bool                  allowDropdown{true};
};
void ChoiceRow(Flow& f, const wchar_t* label, const ChoiceSpec& spec, const Cmd& cmd);
/// True when every label fits into count equal segments of `width`.
[[nodiscard]] bool SegmentsFit(GpuCanvas& canvas, const wchar_t* const* labels, int count, float width);

/// Two buttons sharing a row.
void ButtonPair(Flow& f, const wchar_t* a, const Cmd& ca, ButtonStyle sa, Icon ia,
                const wchar_t* b, const Cmd& cb, ButtonStyle sb, Icon ib);

/// Dropdown option storage that stays valid across frames: a new generation is created only
/// when the content changes, and the last few generations are kept alive so an open popover
/// never points at freed memory.
class OptionCache {
public:
    const DropdownOption* Update(const std::vector<std::wstring>& labels, const std::vector<double>& values,
                                 uint16_t& outCount);
    [[nodiscard]] const std::vector<std::string>& Payload() const noexcept;
    void SetPayload(std::vector<std::string> payload);

private:
    struct Gen {
        std::vector<std::wstring>   labels;
        std::vector<double>         values;
        std::vector<DropdownOption> opts;
    };
    std::vector<std::unique_ptr<Gen>> gens_{};
    std::vector<std::string>          payload_{};
};

/// State captured at render time that the command handlers need but EditorServices does not
/// expose (handlers always run on the UI thread right after the frame that produced the hit).
struct SharedUiState {
    std::vector<mask::graph::NodeId> selection{};
    int                              bankIndex{0};
    std::vector<std::string>         deviceIds{};   // Device dropdown: value k -> deviceIds[k - 1]
    std::wstring                     diagnostics{};
    bool                             layersOpen{false}; // Layers group of the profile panel
};
[[nodiscard]] SharedUiState& Shared() noexcept;

// ---- Text helpers -------------------------------------------------------------------------
[[nodiscard]] std::wstring Widen(std::string_view utf8);
[[nodiscard]] std::string Narrow(std::wstring_view wide);
/// "1,250" / "1,250.5".
[[nodiscard]] std::wstring Thousands(double v, int decimals);
/// Parses a number out of an edited field ("18.5", "18.5 ms", "1,250"). False if none.
[[nodiscard]] bool ParseNumber(const std::wstring& text, double& out) noexcept;
/// Parses "#RRGGBB", "RRGGBB", "#RGB" or "0xRRGGBB".
[[nodiscard]] bool ParseHexColor(const std::wstring& text, uint32_t& out) noexcept;
[[nodiscard]] std::wstring HexColor(uint32_t rgb);
/// Display name of layer i: the user's name, or "Layer 1".
[[nodiscard]] std::wstring LayerCaption(const mask::graph::BankSettings& bank, int layer);

// ---- Mode renderers -----------------------------------------------------------------------
void RenderNodeMode(Flow& f, const mask::graph::GraphDocument& doc, const mask::graph::GraphNode& node);
void RenderMultiNodeMode(Flow& f, size_t count);
void RenderLinkMode(Flow& f, const mask::graph::GraphDocument& doc, const mask::graph::GraphLink& link);
void RenderProfileMode(Flow& f, const mask::graph::GraphDocument* doc);

// ---- Command handlers ---------------------------------------------------------------------
bool HandleNodeCmd(EditorServices& svc, const Cmd& cmd, const std::wstring* text);
bool HandleLinkCmd(EditorServices& svc, const Cmd& cmd, const std::wstring* text);
bool HandleBankCmd(EditorServices& svc, const Cmd& cmd, const std::wstring* text);

} // namespace mask::ui::insp
