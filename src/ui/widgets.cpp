// Monochrome widget library.
// CONTRACT STUB (lead): crude but functional placeholders so views compile and are clickable.
// The UI-foundation specialist replaces this file (and may split it into widgets_*.cpp).

#include "ui/widgets.hpp"
#include "ui/ui_gpu_renderer.hpp"

#include <cstdio>

namespace mask::ui {

D2D1_RECT_F Snap(const GpuCanvas& canvas, const D2D1_RECT_F& r) noexcept { return canvas.SnapRectForStroke(r); }

void DrawIcon(GpuCanvas& canvas, Icon, const D2D1_RECT_F& r, uint32_t rgb, float alpha) noexcept {
    canvas.StrokeRoundRect(r, 1.0f, rgb, 1.0f, alpha * 0.5f);
}

void FillHazard(GpuCanvas& canvas, const D2D1_RECT_F& r, uint32_t a, uint32_t b, float stripe, float radius) noexcept {
    canvas.FillHatch(r, radius, a, b, stripe);
}

void SectionHeader(ViewCtx& ctx, const D2D1_RECT_F& r, const wchar_t* text) noexcept {
    ctx.canvas.TextEx(text, GpuCanvas::UiFont::Header, r, ctx.pal.inkSecondary);
}

void Divider(ViewCtx& ctx, const D2D1_RECT_F& r) noexcept {
    ctx.canvas.FillRoundRect(r, 0.0f, ctx.pal.borderSubtle);
}

void Button(ViewCtx& ctx, const D2D1_RECT_F& r, const wchar_t* label, const Cmd& cmd, ButtonStyle style, bool active, Icon) noexcept {
    const bool inv = active || style == ButtonStyle::Primary;
    ctx.canvas.FillRoundRect(r, 2.0f, inv ? ctx.pal.accentFill : ctx.pal.surfaceElevated);
    ctx.canvas.StrokeRoundRect(r, 2.0f, ctx.pal.inkPrimary);
    ctx.canvas.TextEx(label, GpuCanvas::UiFont::MonoBold, r, inv ? ctx.pal.accentInk : ctx.pal.inkPrimary,
                      DWRITE_TEXT_ALIGNMENT_CENTER);
    ctx.hits.PushClick(r, cmd);
}

void IconButton(ViewCtx& ctx, const D2D1_RECT_F& r, Icon icon, const Cmd& cmd, bool active, const wchar_t*) noexcept {
    DrawIcon(ctx.canvas, icon, r, active ? ctx.pal.inkPrimary : ctx.pal.inkSecondary);
    ctx.hits.PushClick(r, cmd);
}

void Segmented(ViewCtx& ctx, const D2D1_RECT_F& r, const wchar_t* const* labels, const double* values, int count,
               double current, const Cmd& cmd) noexcept {
    if (count <= 0) {
        return;
    }
    const float w = (r.right - r.left) / static_cast<float>(count);
    for (int i = 0; i < count; ++i) {
        const D2D1_RECT_F s = D2D1::RectF(r.left + w * i, r.top, r.left + w * (i + 1), r.bottom);
        Cmd c = cmd;
        c.value = values ? values[i] : static_cast<double>(i);
        Button(ctx, s, labels[i], c, ButtonStyle::Outline, c.value == current);
    }
}

void Slider(ViewCtx& ctx, const D2D1_RECT_F& r, double value, double min, double max, double step, const Cmd& cmd, bool logScale) noexcept {
    ctx.canvas.FillRoundRect(r, 0.0f, ctx.pal.borderSubtle);
    const double t = max > min ? (value - min) / (max - min) : 0.0;
    const float x = r.left + static_cast<float>(t) * (r.right - r.left);
    ctx.canvas.FillRoundRect(D2D1::RectF(x - 3, r.top - 4, x + 3, r.bottom + 4), 0.0f, ctx.pal.accentFill);
    Hit h{};
    h.rect = D2D1::RectF(r.left, r.top - 6, r.right, r.bottom + 6);
    h.cmd = cmd;
    h.kind = HitKind::SliderH;
    h.cursor = HitCursor::SizeWE;
    h.min = min;
    h.max = max;
    h.step = step;
    h.flags = logScale ? kHitLogScale : 0;
    ctx.hits.Push(h);
}

void NumberField(ViewCtx& ctx, const D2D1_RECT_F& r, double value, int decimals, const wchar_t* unit, double min, double max,
                 double step, const Cmd& cmd) noexcept {
    wchar_t buf[64];
    std::swprintf(buf, 64, L"%.*f %s", decimals, value, unit ? unit : L"");
    ctx.canvas.FillRoundRect(r, 2.0f, ctx.pal.surfaceElevated);
    ctx.canvas.StrokeRoundRect(r, 2.0f, ctx.pal.borderSubtle);
    ctx.canvas.TextEx(ctx.frame.IsEditing(cmd) ? ctx.frame.textEdit.buffer.c_str() : buf, GpuCanvas::UiFont::Mono,
                      D2D1::RectF(r.left + 6, r.top, r.right - 6, r.bottom), ctx.pal.inkPrimary);
    Hit h{};
    h.rect = r;
    h.cmd = cmd;
    h.kind = HitKind::NumberField;
    h.cursor = HitCursor::IBeam;
    h.min = min;
    h.max = max;
    h.step = step;
    ctx.hits.Push(h);
}

void TextField(ViewCtx& ctx, const D2D1_RECT_F& r, std::wstring_view value, const wchar_t* placeholder, const Cmd& cmd) noexcept {
    ctx.canvas.FillRoundRect(r, 2.0f, ctx.pal.surfaceElevated);
    ctx.canvas.StrokeRoundRect(r, 2.0f, ctx.pal.borderSubtle);
    std::wstring shown = ctx.frame.IsEditing(cmd) ? ctx.frame.textEdit.buffer : std::wstring(value);
    const bool empty = shown.empty();
    ctx.canvas.TextEx(empty ? (placeholder ? placeholder : L"") : shown.c_str(), GpuCanvas::UiFont::Mono,
                      D2D1::RectF(r.left + 6, r.top, r.right - 6, r.bottom), empty ? ctx.pal.inkMuted : ctx.pal.inkPrimary);
    Hit h{};
    h.rect = r;
    h.cmd = cmd;
    h.kind = HitKind::TextField;
    h.cursor = HitCursor::IBeam;
    ctx.hits.Push(h);
}

void KeyCapture(ViewCtx& ctx, const D2D1_RECT_F& r, uint16_t, std::wstring_view label, const Cmd& cmd) noexcept {
    const bool armed = ctx.frame.IsCapturing(cmd);
    ctx.canvas.FillRoundRect(r, 2.0f, ctx.pal.surfaceElevated);
    ctx.canvas.StrokeRoundRect(r, 2.0f, armed ? ctx.pal.inkPrimary : ctx.pal.borderSubtle);
    const std::wstring text = armed ? std::wstring(L"PRESS A KEY...") : std::wstring(label);
    ctx.canvas.TextEx(text.c_str(), GpuCanvas::UiFont::MonoBold, r, ctx.pal.inkPrimary, DWRITE_TEXT_ALIGNMENT_CENTER);
    Hit h{};
    h.rect = r;
    h.cmd = cmd;
    h.kind = HitKind::KeyCapture;
    ctx.hits.Push(h);
}

void Toggle(ViewCtx& ctx, const D2D1_RECT_F& r, bool on, const Cmd& cmd) noexcept {
    ctx.canvas.StrokeRoundRect(r, 2.0f, ctx.pal.inkSecondary);
    if (on) {
        ctx.canvas.FillRoundRect(D2D1::RectF(r.left + 3, r.top + 3, r.right - 3, r.bottom - 3), 1.0f, ctx.pal.accentFill);
    }
    ctx.hits.PushClick(r, cmd);
}

void Dropdown(ViewCtx& ctx, const D2D1_RECT_F& r, const DropdownOption* options, uint16_t count, double current, const Cmd& cmd) noexcept {
    const wchar_t* label = L"";
    for (uint16_t i = 0; i < count; ++i) {
        if (options[i].value == current) {
            label = options[i].label;
        }
    }
    ctx.canvas.FillRoundRect(r, 2.0f, ctx.pal.surfaceElevated);
    ctx.canvas.StrokeRoundRect(r, 2.0f, ctx.pal.borderSubtle);
    ctx.canvas.TextEx(label, GpuCanvas::UiFont::Mono, D2D1::RectF(r.left + 6, r.top, r.right - 6, r.bottom), ctx.pal.inkPrimary);
    Hit h{};
    h.rect = r;
    h.cmd = cmd;
    h.kind = HitKind::Dropdown;
    h.options = options;
    h.optionCount = count;
    ctx.hits.Push(h);
}

void DropdownPopover(ViewCtx& ctx) noexcept {
    const DropdownState& d = ctx.frame.dropdown;
    if (!d.open || d.options == nullptr) {
        return;
    }
    const float rowH = 24.0f;
    D2D1_RECT_F box = D2D1::RectF(d.anchor.left, d.anchor.bottom + 2, d.anchor.right, d.anchor.bottom + 2 + rowH * d.optionCount);
    ctx.canvas.FillRoundRect(box, 2.0f, ctx.pal.surfaceElevated);
    ctx.canvas.StrokeRoundRect(box, 2.0f, ctx.pal.borderHover);
    for (uint16_t i = 0; i < d.optionCount; ++i) {
        const D2D1_RECT_F row = D2D1::RectF(box.left, box.top + rowH * i, box.right, box.top + rowH * (i + 1));
        ctx.canvas.TextEx(d.options[i].label, GpuCanvas::UiFont::Mono, D2D1::RectF(row.left + 8, row.top, row.right, row.bottom),
                          ctx.pal.inkPrimary);
        Cmd c{CmdKind::DropdownSelect, static_cast<int32_t>(i), -1, d.options[i].value};
        ctx.hits.PushClick(row, c);
    }
}

void HazardBanner(ViewCtx& ctx, const D2D1_RECT_F& r, const wchar_t* text) noexcept {
    ctx.canvas.FillHatch(r, 0.0f, ctx.pal.hazardA, ctx.pal.hazardB);
    ctx.canvas.TextEx(text, GpuCanvas::UiFont::MonoBold, r, ctx.pal.inkPrimary, DWRITE_TEXT_ALIGNMENT_CENTER);
}

D2D1_RECT_F LabeledRow(ViewCtx& ctx, const D2D1_RECT_F& row, const wchar_t* label, float labelWidth) noexcept {
    ctx.canvas.TextEx(label, GpuCanvas::UiFont::Body, D2D1::RectF(row.left, row.top, row.left + labelWidth, row.bottom),
                      ctx.pal.inkSecondary);
    return D2D1::RectF(row.left + labelWidth, row.top, row.right, row.bottom);
}

void ColorSwatch(ViewCtx& ctx, const D2D1_RECT_F& r, uint32_t rgb) noexcept {
    ctx.canvas.FillRoundRect(r, 0.0f, rgb);
    ctx.canvas.StrokeRoundRect(r, 0.0f, ctx.pal.inkPrimary);
}

void ColorLoupe(ViewCtx& ctx, const D2D1_RECT_F& r, const LoupeSample& sample, uint32_t targetRgb, int) noexcept {
    if (sample.valid) {
        ctx.canvas.DrawPixelGridBitmap(r, sample.pixels.data(), 15, 15, 0.0f);
    }
    ctx.canvas.StrokeRoundRect(r, 0.0f, ctx.pal.inkPrimary);
    (void)targetRgb;
}

void PulseWave(GpuCanvas& canvas, const MonoPalette& pal, const D2D1_RECT_F& r, double, double, float alpha) noexcept {
    canvas.FillRoundRect(r, 2.0f, pal.recessBg, alpha);
}

void TimingBar(GpuCanvas& canvas, const MonoPalette& pal, const D2D1_RECT_F& r, double, float alpha) noexcept {
    canvas.FillRoundRect(r, 2.0f, pal.recessBg, alpha);
}

} // namespace mask::ui
