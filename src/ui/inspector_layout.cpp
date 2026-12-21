// Layout helpers for the context inspector and the Settings modal: row flow, wrapped text,
// adaptive choice rows (segmented -> full-width segmented -> dropdown), slider + number rows,
// stable dropdown option storage and small text utilities.

#include "inspector_internal.hpp"

#include "engine/rule_model.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <cwctype>

namespace mask::ui::insp {

// ---- Flow ---------------------------------------------------------------------------------

D2D1_RECT_F Flow::Take(float h, float gap) noexcept {
    const D2D1_RECT_F r = D2D1::RectF(left, y, right, y + h);
    y += h + gap;
    return r;
}

bool Flow::Visible(const D2D1_RECT_F& r) const noexcept {
    return r.bottom > clip.top && r.top < clip.bottom;
}

D2D1_RECT_F CenterCtl(const D2D1_RECT_F& area, float h) noexcept {
    const float cy = (area.top + area.bottom) * 0.5f;
    return D2D1::RectF(area.left, std::floor(cy - h * 0.5f), area.right, std::floor(cy - h * 0.5f) + h);
}

void Section(Flow& f, const wchar_t* title) {
    f.Space(f.firstSection ? 6.0f : 14.0f);
    f.firstSection = false;
    const D2D1_RECT_F r = f.Take(18.0f, 0.0f);
    if (f.Visible(r)) {
        SectionHeader(f.ctx, r, title);
        Divider(f.ctx, D2D1::RectF(r.left, r.bottom + 2.0f, r.right, r.bottom + 3.0f));
    }
    f.Space(8.0f);
}

RowArea Row(Flow& f, const wchar_t* label) {
    const D2D1_RECT_F r = f.Take(f.rowH);
    RowArea out{};
    out.visible = f.Visible(r);
    D2D1_RECT_F area = D2D1::RectF(r.left + f.labelW, r.top, r.right, r.bottom);
    if (out.visible) {
        area = LabeledRow(f.ctx, r, label, f.labelW);
    }
    out.ctl = CenterCtl(area);
    return out;
}

void LabelLine(Flow& f, const wchar_t* label) {
    const D2D1_RECT_F r = f.Take(18.0f, 0.0f);
    if (f.Visible(r)) {
        f.ctx.canvas.TextEx(label, GpuCanvas::UiFont::Body, r, f.ctx.pal.inkSecondary);
    }
}

RowArea FullRow(Flow& f) {
    const D2D1_RECT_F r = f.Take(f.rowH);
    RowArea out{};
    out.visible = f.Visible(r);
    out.ctl = CenterCtl(r);
    return out;
}

// ---- Text ---------------------------------------------------------------------------------

std::vector<std::wstring> WrapText(GpuCanvas& canvas, std::wstring_view text, GpuCanvas::UiFont font, float width) {
    std::vector<std::wstring> lines;
    std::wstring line;
    size_t i = 0;
    while (i < text.size()) {
        if (text[i] == L'\n') {
            lines.push_back(line);
            line.clear();
            ++i;
            continue;
        }
        size_t j = i;
        while (j < text.size() && text[j] != L' ' && text[j] != L'\n') {
            ++j;
        }
        const std::wstring word(text.substr(i, j - i));
        std::wstring candidate = line.empty() ? word : line + L" " + word;
        if (!line.empty() && canvas.MeasureTextEx(candidate.c_str(), font) > width) {
            lines.push_back(line);
            line = word;
        } else {
            line = std::move(candidate);
        }
        i = j;
        while (i < text.size() && text[i] == L' ') {
            ++i;
        }
    }
    if (!line.empty()) {
        lines.push_back(line);
    }
    return lines;
}

int Paragraph(Flow& f, std::wstring_view text, uint32_t rgb, GpuCanvas::UiFont font, float lineH) {
    const std::vector<std::wstring> lines = WrapText(f.ctx.canvas, text, font, f.Width());
    for (const std::wstring& l : lines) {
        const D2D1_RECT_F r = f.Take(lineH, 0.0f);
        if (f.Visible(r)) {
            f.ctx.canvas.TextEx(l.c_str(), font, r, rgb);
        }
    }
    f.Space(kRowGap);
    return static_cast<int>(lines.size());
}

// ---- Rows ---------------------------------------------------------------------------------

void ToggleRow(Flow& f, const wchar_t* label, bool on, const Cmd& cmd) {
    const D2D1_RECT_F r = f.Take(f.rowH);
    if (!f.Visible(r)) {
        return;
    }
    const float labelW = std::max(0.0f, f.Width() - kToggleW - 8.0f);
    (void)LabeledRow(f.ctx, r, label, labelW);
    const float cy = std::floor((r.top + r.bottom) * 0.5f - kToggleH * 0.5f);
    const D2D1_RECT_F t = D2D1::RectF(r.right - kToggleW, cy, r.right, cy + kToggleH);
    Toggle(f.ctx, t, on, cmd);
}

void ValueRow(Flow& f, const wchar_t* label, std::wstring_view value) {
    const D2D1_RECT_F r = f.Take(22.0f, 0.0f);
    if (!f.Visible(r)) {
        return;
    }
    const D2D1_RECT_F area = LabeledRow(f.ctx, r, label, f.labelW);
    const std::wstring v(value);
    f.ctx.canvas.TextEx(v.c_str(), GpuCanvas::UiFont::MonoBold, area, f.ctx.pal.inkPrimary,
                        DWRITE_TEXT_ALIGNMENT_TRAILING);
}

double LogSliderMin(double min, double step) noexcept {
    if (min > 0.0) {
        return min;
    }
    return std::max(step, 0.01);
}

void NumberRow(Flow& f, const wchar_t* label, const NumberSpec& s, const Cmd& cmd) {
    const double sliderMin = s.logScale ? LogSliderMin(s.min, s.step) : s.min;
    const double sliderVal = std::clamp(s.value, sliderMin, s.max);
    const float cw = f.ControlWidth();
    if (!s.slider) {
        const RowArea a = Row(f, label);
        if (a.visible) {
            const float w = std::min(cw, kNumFieldW + 24.0f);
            NumberField(f.ctx, D2D1::RectF(a.ctl.right - w, a.ctl.top, a.ctl.right, a.ctl.bottom), s.value, s.decimals,
                        s.unit, s.min, s.max, s.step, cmd);
        }
        return;
    }
    if (cw >= kSideBySideMin) {
        const RowArea a = Row(f, label);
        if (a.visible) {
            const D2D1_RECT_F num = D2D1::RectF(a.ctl.right - kNumFieldW, a.ctl.top, a.ctl.right, a.ctl.bottom);
            const float cy = (a.ctl.top + a.ctl.bottom) * 0.5f;
            const D2D1_RECT_F track = D2D1::RectF(a.ctl.left, std::floor(cy) - 2.0f, num.left - 10.0f, std::floor(cy) + 2.0f);
            Slider(f.ctx, track, sliderVal, sliderMin, s.max, s.step, cmd, s.logScale);
            NumberField(f.ctx, num, s.value, s.decimals, s.unit, s.min, s.max, s.step, cmd);
        }
        return;
    }
    // Narrow: number in the label row, slider on its own full-width row.
    const RowArea a = Row(f, label);
    if (a.visible) {
        const float w = std::min(cw, kNumFieldW + 8.0f);
        NumberField(f.ctx, D2D1::RectF(a.ctl.right - w, a.ctl.top, a.ctl.right, a.ctl.bottom), s.value, s.decimals,
                    s.unit, s.min, s.max, s.step, cmd);
    }
    const D2D1_RECT_F r = f.Take(18.0f);
    if (f.Visible(r)) {
        const float cy = std::floor((r.top + r.bottom) * 0.5f);
        Slider(f.ctx, D2D1::RectF(r.left + 4.0f, cy - 2.0f, r.right - 4.0f, cy + 2.0f), sliderVal, sliderMin, s.max,
               s.step, cmd, s.logScale);
    }
}

bool SegmentsFit(GpuCanvas& canvas, const wchar_t* const* labels, int count, float width) {
    if (labels == nullptr || count <= 0) {
        return false;
    }
    const float seg = width / static_cast<float>(count);
    for (int i = 0; i < count; ++i) {
        if (canvas.MeasureTextEx(labels[i], GpuCanvas::UiFont::MonoBold) + kSegPad > seg) {
            return false;
        }
    }
    return true;
}

void ChoiceRow(Flow& f, const wchar_t* label, const ChoiceSpec& s, const Cmd& cmd) {
    GpuCanvas& cv = f.ctx.canvas;
    const float cw = f.ControlWidth();
    const float fw = f.Width();
    const wchar_t* const* tries[2] = {s.labels, s.shortLabels};
    for (const wchar_t* const* labels : tries) {
        if (labels == nullptr) {
            continue;
        }
        if (s.count > 4 && s.allowDropdown && s.options != nullptr) {
            break; // More than four options always use a dropdown
        }
        if (SegmentsFit(cv, labels, s.count, cw)) {
            const RowArea a = Row(f, label);
            if (a.visible) {
                Segmented(f.ctx, a.ctl, labels, s.values, s.count, s.current, cmd);
            }
            return;
        }
        if (s.count <= 4 && SegmentsFit(cv, labels, s.count, fw)) {
            LabelLine(f, label);
            const RowArea a = FullRow(f);
            if (a.visible) {
                Segmented(f.ctx, a.ctl, labels, s.values, s.count, s.current, cmd);
            }
            return;
        }
    }
    if (s.allowDropdown && s.options != nullptr) {
        const RowArea a = Row(f, label);
        if (a.visible) {
            Dropdown(f.ctx, a.ctl, s.options, s.optionCount, s.current, cmd);
        }
        return;
    }
    // Last resort: full-width segmented with the shortest labels available.
    LabelLine(f, label);
    const RowArea a = FullRow(f);
    if (a.visible) {
        Segmented(f.ctx, a.ctl, s.shortLabels != nullptr ? s.shortLabels : s.labels, s.values, s.count, s.current, cmd);
    }
}

void ButtonPair(Flow& f, const wchar_t* a, const Cmd& ca, ButtonStyle sa, Icon ia,
                const wchar_t* b, const Cmd& cb, ButtonStyle sb, Icon ib) {
    const D2D1_RECT_F r = f.Take(f.rowH);
    if (!f.Visible(r)) {
        return;
    }
    const float half = std::floor((r.right - r.left - 8.0f) * 0.5f);
    const D2D1_RECT_F ra = CenterCtl(D2D1::RectF(r.left, r.top, r.left + half, r.bottom), f.rowH - 4.0f);
    const D2D1_RECT_F rb = CenterCtl(D2D1::RectF(r.right - half, r.top, r.right, r.bottom), f.rowH - 4.0f);
    Button(f.ctx, ra, a, ca, sa, false, ia);
    Button(f.ctx, rb, b, cb, sb, false, ib);
}

// ---- OptionCache --------------------------------------------------------------------------

const DropdownOption* OptionCache::Update(const std::vector<std::wstring>& labels, const std::vector<double>& values,
                                          uint16_t& outCount) {
    if (gens_.empty() || gens_.back()->labels != labels || gens_.back()->values != values) {
        auto g = std::make_unique<Gen>();
        g->labels = labels;
        g->values = values;
        g->opts.reserve(labels.size());
        for (size_t i = 0; i < labels.size(); ++i) {
            g->opts.push_back(DropdownOption{g->labels[i].c_str(), i < values.size() ? values[i] : static_cast<double>(i)});
        }
        gens_.push_back(std::move(g));
        constexpr size_t kKeep = 8;
        if (gens_.size() > kKeep) {
            gens_.erase(gens_.begin());
        }
    }
    outCount = static_cast<uint16_t>(gens_.back()->opts.size());
    return gens_.back()->opts.data();
}

const std::vector<std::string>& OptionCache::Payload() const noexcept { return payload_; }
void OptionCache::SetPayload(std::vector<std::string> payload) { payload_ = std::move(payload); }

SharedUiState& Shared() noexcept {
    static SharedUiState s{};
    return s;
}

// ---- Text helpers -------------------------------------------------------------------------

std::wstring Widen(std::string_view utf8) { return mask::rules::Utf8ToWide(utf8); }
std::string Narrow(std::wstring_view wide) { return mask::rules::WideToUtf8(wide); }

std::wstring UpperCopy(std::wstring_view s) {
    std::wstring out(s);
    for (wchar_t& c : out) {
        c = static_cast<wchar_t>(std::towupper(c));
    }
    return out;
}

std::wstring Thousands(double v, int decimals) {
    wchar_t buf[64];
    std::swprintf(buf, 64, L"%.*f", std::clamp(decimals, 0, 6), std::fabs(v));
    std::wstring s = buf;
    const size_t dot = s.find(L'.');
    std::wstring intPart = dot == std::wstring::npos ? s : s.substr(0, dot);
    const std::wstring frac = dot == std::wstring::npos ? std::wstring() : s.substr(dot);
    std::wstring grouped;
    const size_t n = intPart.size();
    for (size_t i = 0; i < n; ++i) {
        grouped.push_back(intPart[i]);
        const size_t left = n - 1 - i;
        if (left > 0 && left % 3 == 0) {
            grouped.push_back(L',');
        }
    }
    return (v < 0.0 ? L"-" : L"") + grouped + frac;
}

bool ParseNumber(const std::wstring& text, double& out) noexcept {
    std::wstring clean;
    clean.reserve(text.size());
    for (wchar_t c : text) {
        if (c == L',' || c == L' ' || c == L'\u00A0') {
            continue;
        }
        clean.push_back(c);
    }
    if (clean.empty()) {
        return false;
    }
    const wchar_t* begin = clean.c_str();
    wchar_t* end = nullptr;
    const double v = std::wcstod(begin, &end);
    if (end == begin || !std::isfinite(v)) {
        return false;
    }
    out = v;
    return true;
}

bool ParseHexColor(const std::wstring& text, uint32_t& out) noexcept {
    std::wstring s;
    for (wchar_t c : text) {
        if (c != L' ') {
            s.push_back(c);
        }
    }
    if (!s.empty() && s[0] == L'#') {
        s.erase(0, 1);
    } else if (s.size() > 2 && s[0] == L'0' && (s[1] == L'x' || s[1] == L'X')) {
        s.erase(0, 2);
    }
    if (s.size() != 6 && s.size() != 3) {
        return false;
    }
    uint32_t v = 0;
    for (wchar_t c : s) {
        uint32_t d = 0;
        if (c >= L'0' && c <= L'9') {
            d = static_cast<uint32_t>(c - L'0');
        } else if (c >= L'a' && c <= L'f') {
            d = static_cast<uint32_t>(c - L'a') + 10U;
        } else if (c >= L'A' && c <= L'F') {
            d = static_cast<uint32_t>(c - L'A') + 10U;
        } else {
            return false;
        }
        v = (v << 4U) | d;
        if (s.size() == 3) {
            v = (v << 4U) | d; // #RGB -> #RRGGBB
        }
    }
    out = v & 0xFFFFFFU;
    return true;
}

std::wstring HexColor(uint32_t rgb) {
    wchar_t buf[16];
    std::swprintf(buf, 16, L"#%06X", static_cast<unsigned>(rgb & 0xFFFFFFU));
    return buf;
}

std::wstring LayerCaption(const mask::graph::BankSettings& bank, int layer) {
    const int l = std::clamp(layer, 0, static_cast<int>(mask::graph::kLayerCount) - 1);
    wchar_t buf[16];
    std::swprintf(buf, 16, L"L%d", l);
    const std::string& name = bank.layerNames[static_cast<size_t>(l)];
    if (name.empty()) {
        return buf;
    }
    return std::wstring(buf) + L" \u00B7 " + Widen(name);
}

} // namespace mask::ui::insp
