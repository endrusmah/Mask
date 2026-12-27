// Monochrome widget controls and layout primitives.
//
// Zero shadows or glows, strictly grayscale (except ColorSwatch/ColorLoupe in widgets_visuals.cpp),
// metrics::kRadiusControl corners, pixel-snapped 1px strokes, deterministic MotionSystem animations.

#include "widgets_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace mask::ui {

namespace {

void DrawCaretAndEditText(ViewCtx& ctx, const D2D1_RECT_F& textR, GpuCanvas::UiFont font,
                          const TextEditState& edit, uint32_t textRgb) noexcept {
    ctx.motion.RequestFrames(0.15f);
    const std::wstring& buf = edit.buffer;
    if (edit.selectAll && !buf.empty()) {
        const float tw = std::min(textR.right - textR.left, ctx.canvas.MeasureTextEx(buf.c_str(), font));
        const float cy = (textR.top + textR.bottom) * 0.5f;
        const D2D1_RECT_F selR = D2D1::RectF(textR.left - 1.0f, cy - 7.5f, textR.left + tw + 1.0f, cy + 7.5f);
        ctx.canvas.FillRoundRect(selR, 0.0f, ctx.pal.accentFill, 1.0f);
        ctx.canvas.TextEx(buf.c_str(), font, textR, ctx.pal.accentInk);
    } else {
        ctx.canvas.TextEx(buf.c_str(), font, textR, textRgb);
    }

    const bool blinkOn = std::fmod(ctx.frame.timeSec, 1.0f) < 0.55f;
    if (blinkOn && !edit.selectAll) {
        const size_t caretIdx = std::min(edit.caret, buf.size());
        const std::wstring prefix = buf.substr(0, caretIdx);
        const float px = ctx.canvas.MeasureTextEx(prefix.c_str(), font);
        const float cx = ctx.canvas.SnapCoord(std::min(textR.right - 1.0f, textR.left + px));
        const float cy = (textR.top + textR.bottom) * 0.5f;
        ctx.canvas.Line(cx, cy - 6.5f, cx, cy + 6.5f, textRgb, 1.0f, 1.0f);
    }
}

} // namespace

// =====================================================================================
//  Primitives
// =====================================================================================

D2D1_RECT_F Snap(const GpuCanvas& canvas, const D2D1_RECT_F& r) noexcept {
    return canvas.SnapRectForStroke(r);
}

void FillHazard(GpuCanvas& canvas, const D2D1_RECT_F& r, uint32_t a, uint32_t b,
                float stripe, float radius) noexcept {
    canvas.FillHatch(r, radius, a, b, stripe);
}

void SectionHeader(ViewCtx& ctx, const D2D1_RECT_F& r, const wchar_t* text) noexcept {
    if (text == nullptr || !widgets_detail::IsValidRect(r)) {
        return;
    }
    ctx.canvas.TextEx(text, GpuCanvas::UiFont::Header, r, ctx.pal.inkPrimary);
}

void Divider(ViewCtx& ctx, const D2D1_RECT_F& r) noexcept {
    if (!widgets_detail::IsValidRect(r)) {
        return;
    }
    const float w = r.right - r.left;
    const float h = r.bottom - r.top;
    if (w >= h) {
        const float y = ctx.canvas.SnapCoord((r.top + r.bottom) * 0.5f);
        ctx.canvas.Line(r.left, y, r.right, y, ctx.pal.borderSubtle, 1.0f, 1.0f);
    } else {
        const float x = ctx.canvas.SnapCoord((r.left + r.right) * 0.5f);
        ctx.canvas.Line(x, r.top, x, r.bottom, ctx.pal.borderSubtle, 1.0f, 1.0f);
    }
}

// =====================================================================================
//  Controls
// =====================================================================================

void Button(ViewCtx& ctx, const D2D1_RECT_F& r, const wchar_t* label, const Cmd& cmd,
            ButtonStyle style, bool active, Icon icon, const wchar_t* tip) noexcept {
    if (!widgets_detail::IsValidRect(r)) {
        return;
    }
    const MonoPalette& pal = ctx.pal;
    const bool pressed = ctx.frame.IsPressed(cmd);
    const float hovT = ctx.motion.Fade(widgets_detail::CmdMotionKey("btnH", cmd), ctx.frame.IsHovered(cmd), 0.08f);
    const float rad = metrics::kRadiusControl;

    uint32_t fg = pal.inkPrimary;
    if (style == ButtonStyle::Primary) {
        ctx.canvas.FillRoundRect(r, rad, LerpRgb(pal.accentFill, pal.accentInk, pressed ? 0.24f : hovT * 0.10f));
        fg = pal.accentInk;
    } else if (active) {
        ctx.canvas.FillRoundRect(r, rad, pal.selectFill);
        fg = pal.selectInk;
    } else if (style == ButtonStyle::Ghost) {
        if (hovT > 0.01f || pressed) {
            ctx.canvas.FillRoundRect(r, rad, pressed ? pal.selectFill : pal.surfaceElevated, pressed ? 1.0f : hovT);
        }
        fg = LerpRgb(pal.inkSecondary, pal.inkPrimary, pressed ? 1.0f : hovT);
    } else if (style == ButtonStyle::Hazard) {
        ctx.canvas.FillRoundRect(r, rad, LerpRgb(pal.panelBg, pal.accentFill, pressed ? 0.85f : hovT));
        widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad, pal.inkSecondary);
        fg = LerpRgb(pal.inkPrimary, pal.accentInk, pressed ? 1.0f : hovT);
    } else {
        ctx.canvas.FillRoundRect(r, rad, pressed ? pal.selectFill : LerpRgb(pal.panelBg, pal.surfaceElevated, hovT));
        widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad, LerpRgb(pal.borderHover, pal.inkSecondary, hovT));
    }

    constexpr auto kFont = GpuCanvas::UiFont::BodyStrong;
    const bool hasText = label != nullptr && label[0] != L'\0';
    const float cy = (r.top + r.bottom) * 0.5f;
    if (icon != Icon::None && hasText) {
        constexpr float kIcon = 14.0f;
        constexpr float kGap = 7.0f;
        const float total = kIcon + kGap + ctx.canvas.MeasureTextEx(label, kFont);
        const float x = std::max(r.left + 8.0f, (r.left + r.right - total) * 0.5f);
        DrawIcon(ctx.canvas, icon, D2D1::RectF(x, cy - kIcon * 0.5f, x + kIcon, cy + kIcon * 0.5f), fg);
        ctx.canvas.TextEx(label, kFont, D2D1::RectF(x + kIcon + kGap, r.top, r.right - 4.0f, r.bottom), fg);
    } else if (icon != Icon::None) {
        const float cx = (r.left + r.right) * 0.5f;
        DrawIcon(ctx.canvas, icon, D2D1::RectF(cx - 8.0f, cy - 8.0f, cx + 8.0f, cy + 8.0f), fg);
    } else if (hasText) {
        ctx.canvas.TextEx(label, kFont, widgets_detail::PadRect(r, 6.0f, 0.0f), fg, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    ctx.hits.PushClick(r, cmd, HitCursor::Hand, tip);
}

void IconButton(ViewCtx& ctx, const D2D1_RECT_F& r, Icon icon, const Cmd& cmd,
                bool active, const wchar_t* tooltip) noexcept {
    if (!widgets_detail::IsValidRect(r)) {
        return;
    }
    const MonoPalette& pal = ctx.pal;
    const bool pressed = ctx.frame.IsPressed(cmd);
    const float hovT = ctx.motion.Fade(widgets_detail::CmdMotionKey("ibH", cmd), ctx.frame.IsHovered(cmd), 0.08f);
    uint32_t fg = LerpRgb(pal.inkSecondary, pal.inkPrimary, hovT);
    if (active || pressed) {
        ctx.canvas.FillRoundRect(r, metrics::kRadiusControl, pal.selectFill);
        fg = pal.selectInk;
    } else if (hovT > 0.01f) {
        ctx.canvas.FillRoundRect(r, metrics::kRadiusControl, pal.surfaceElevated, hovT);
    }
    const float half = std::min(8.0f, std::min(r.right - r.left, r.bottom - r.top) * 0.29f);
    const float cx = (r.left + r.right) * 0.5f;
    const float cy = (r.top + r.bottom) * 0.5f;
    DrawIcon(ctx.canvas, icon, D2D1::RectF(cx - half, cy - half, cx + half, cy + half), fg);
    ctx.hits.PushClick(r, cmd, HitCursor::Hand, tooltip);
}

void Segmented(ViewCtx& ctx, const D2D1_RECT_F& r, const wchar_t* const* labels,
               const double* values, int count, double current, const Cmd& cmd) noexcept {
    if (count <= 0 || labels == nullptr || !widgets_detail::IsValidRect(r)) {
        return;
    }
    const float rad = metrics::kRadiusControl;
    ctx.canvas.FillRoundRect(r, rad, ctx.pal.recessBg, 1.0f);
    widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad, ctx.pal.borderSubtle, 1.0f);

    int activeIdx = 0;
    for (int i = 0; i < count; ++i) {
        const double v = (values != nullptr) ? values[i] : static_cast<double>(i);
        if (std::fabs(v - current) < 1e-9) {
            activeIdx = i;
            break;
        }
    }

    const float segW = (r.right - r.left) / static_cast<float>(count);
    const float animIdx = std::clamp(
        ctx.motion.Animate(widgets_detail::CmdMotionKey("seg", cmd),
                           static_cast<float>(activeIdx), kSpringPill),
        0.0f,
        static_cast<float>(count - 1));
    const D2D1_RECT_F pillR = D2D1::RectF(
        r.left + animIdx * segW + 1.0f,
        r.top + 1.0f,
        r.left + (animIdx + 1.0f) * segW - 1.0f,
        r.bottom - 1.0f);
    ctx.canvas.FillRoundRect(pillR, rad - 1.0f, ctx.pal.selectFill, 1.0f);
    widgets_detail::DrawCrispRectStroke(ctx.canvas, pillR, rad - 1.0f, ctx.pal.borderHover, 1.0f);

    for (int i = 0; i < count; ++i) {
        const D2D1_RECT_F s = D2D1::RectF(r.left + segW * static_cast<float>(i), r.top,
                                          r.left + segW * static_cast<float>(i + 1), r.bottom);
        if (i > 0 && i != activeIdx && (i - 1) != activeIdx) {
            const float dx = ctx.canvas.SnapCoord(s.left);
            ctx.canvas.Line(dx, r.top + 5.0f, dx, r.bottom - 5.0f, ctx.pal.borderSubtle, 1.0f, 1.0f);
        }

        Cmd c = cmd;
        c.value = (values != nullptr) ? values[i] : static_cast<double>(i);
        // Segments share one target, so the hovered one is found by position.
        const bool hov = ctx.frame.IsHovered(c) && ctx.frame.cursorX >= s.left && ctx.frame.cursorX < s.right;
        const bool isActive = (i == activeIdx);

        uint32_t fg = isActive ? ctx.pal.selectInk : (hov ? ctx.pal.inkPrimary : ctx.pal.inkSecondary);
        // Smooth ink crossfade as the pill slides across segments.
        const float dist = std::fabs(animIdx - static_cast<float>(i));
        if (dist < 1.0f) {
            fg = LerpRgb(ctx.pal.selectInk, hov ? ctx.pal.inkPrimary : ctx.pal.inkSecondary, dist);
        }

        ctx.canvas.TextEx(labels[i], isActive ? GpuCanvas::UiFont::BodyStrong : GpuCanvas::UiFont::Body, widgets_detail::PadRect(s, 3.0f, 0.0f), fg,
                          DWRITE_TEXT_ALIGNMENT_CENTER);
        ctx.hits.PushClick(s, c);
    }
}

void Slider(ViewCtx& ctx, const D2D1_RECT_F& r, double value, double min, double max, double step,
            const Cmd& cmd, bool logScale) noexcept {
    if (!widgets_detail::IsValidRect(r)) {
        return;
    }
    const bool hovered = ctx.frame.IsHovered(cmd);
    const bool pressed = ctx.frame.IsPressed(cmd);
    const float trackL = r.left;
    const float trackR = r.right;
    const float trackW = std::max(1.0f, trackR - trackL);
    const float cy = ctx.canvas.SnapCoord((r.top + r.bottom) * 0.5f);

    // Track line
    ctx.canvas.Line(trackL, cy, trackR, cy, ctx.pal.borderHover, 2.0f, 1.0f);

    const double norm = widgets_detail::ValueToNorm(value, min, max, logScale);
    const float thumbX = trackL + static_cast<float>(norm) * trackW;

    // Active filled portion
    if (thumbX > trackL) {
        ctx.canvas.Line(trackL, cy, thumbX, cy, ctx.pal.inkPrimary, 2.0f, 1.0f);
    }

    // Upright thumb that widens on hover and drag
    const float targetW = pressed ? 10.0f : (hovered ? 8.0f : 6.0f);
    const float thumbW = ctx.motion.Animate(widgets_detail::CmdMotionKey("sldW", cmd), targetW, kSpringPill);
    const float thumbH = std::max(12.0f, std::min(16.0f, (r.bottom - r.top) + 4.0f));
    const D2D1_RECT_F thumbR = D2D1::RectF(
        thumbX - thumbW * 0.5f,
        cy - thumbH * 0.5f,
        thumbX + thumbW * 0.5f,
        cy + thumbH * 0.5f);

    ctx.canvas.FillRoundRect(thumbR, std::min(3.0f, thumbW * 0.5f), ctx.pal.accentFill, 1.0f);
    Hit h{};
    h.rect = D2D1::RectF(r.left - 4.0f, std::min(r.top, cy - 9.0f), r.right + 4.0f, std::max(r.bottom, cy + 9.0f));
    h.cmd = cmd;
    h.kind = HitKind::SliderH;
    h.cursor = HitCursor::SizeWE;
    h.min = min;
    h.max = max;
    h.step = step;
    h.flags = logScale ? kHitLogScale : 0U;
    ctx.hits.Push(h);
}

void NumberField(ViewCtx& ctx, const D2D1_RECT_F& r, double value, int decimals, const wchar_t* unit,
                 double min, double max, double step, const Cmd& cmd) noexcept {
    if (!widgets_detail::IsValidRect(r)) {
        return;
    }
    const bool editing = ctx.frame.IsEditing(cmd);
    const bool hovered = ctx.frame.IsHovered(cmd);
    const float rad = metrics::kRadiusControl;

    ctx.canvas.FillRoundRect(r, rad, ctx.pal.recessBg, 1.0f);
    const uint32_t border = editing ? ctx.pal.borderActive : (hovered ? ctx.pal.inkMuted : ctx.pal.borderHover);
    widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad, border, 1.0f);

    const D2D1_RECT_F inner = widgets_detail::PadRect(r, 8.0f, 0.0f);
    if (editing) {
        DrawCaretAndEditText(ctx, inner, GpuCanvas::UiFont::Mono, ctx.frame.textEdit, ctx.pal.inkPrimary);
    } else {
        wchar_t numBuf[64];
        std::swprintf(numBuf, 64, L"%.*f", std::max(0, decimals), value);
        const bool hasUnit = (unit != nullptr && unit[0] != L'\0');
        if (hasUnit) {
            const float unitW = ctx.canvas.MeasureTextEx(unit, GpuCanvas::UiFont::Small) + 4.0f;
            ctx.canvas.TextEx(numBuf, GpuCanvas::UiFont::Mono,
                              D2D1::RectF(inner.left, inner.top, std::max(inner.left, inner.right - unitW), inner.bottom),
                              ctx.pal.inkPrimary, DWRITE_TEXT_ALIGNMENT_LEADING);
            ctx.canvas.TextEx(unit, GpuCanvas::UiFont::Small, inner,
                              ctx.pal.inkMuted, DWRITE_TEXT_ALIGNMENT_TRAILING);
        } else {
            ctx.canvas.TextEx(numBuf, GpuCanvas::UiFont::Mono, inner, ctx.pal.inkPrimary, DWRITE_TEXT_ALIGNMENT_LEADING);
        }
    }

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

void TextField(ViewCtx& ctx, const D2D1_RECT_F& r, std::wstring_view value, const wchar_t* placeholder,
               const Cmd& cmd) noexcept {
    if (!widgets_detail::IsValidRect(r)) {
        return;
    }
    const bool editing = ctx.frame.IsEditing(cmd);
    const bool hovered = ctx.frame.IsHovered(cmd);
    const float rad = metrics::kRadiusControl;

    ctx.canvas.FillRoundRect(r, rad, ctx.pal.recessBg, 1.0f);
    const uint32_t border = editing ? ctx.pal.borderActive : (hovered ? ctx.pal.inkMuted : ctx.pal.borderHover);
    widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad, border, 1.0f);

    const D2D1_RECT_F inner = widgets_detail::PadRect(r, 8.0f, 0.0f);
    if (editing) {
        DrawCaretAndEditText(ctx, inner, GpuCanvas::UiFont::Body, ctx.frame.textEdit, ctx.pal.inkPrimary);
    } else if (value.empty()) {
        ctx.canvas.TextEx(placeholder != nullptr ? placeholder : L"", GpuCanvas::UiFont::Body,
                          inner, ctx.pal.inkMuted, DWRITE_TEXT_ALIGNMENT_LEADING);
    } else {
        const std::wstring shown(value);
        ctx.canvas.TextEx(shown.c_str(), GpuCanvas::UiFont::Body, inner, ctx.pal.inkPrimary,
                          DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    Hit h{};
    h.rect = r;
    h.cmd = cmd;
    h.kind = HitKind::TextField;
    h.cursor = HitCursor::IBeam;
    ctx.hits.Push(h);
}

void SearchField(ViewCtx& ctx, const D2D1_RECT_F& r, std::wstring_view value, const wchar_t* placeholder,
                 const Cmd& cmd) noexcept {
    if (!widgets_detail::IsValidRect(r)) {
        return;
    }
    const bool editing = ctx.frame.IsEditing(cmd);
    const float rad = metrics::kRadiusControl;
    ctx.canvas.FillRoundRect(r, rad, ctx.pal.recessBg, 1.0f);
    widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad,
                                        editing ? ctx.pal.borderActive : (ctx.frame.IsHovered(cmd) ? ctx.pal.inkMuted : ctx.pal.borderHover));
    const float cy = (r.top + r.bottom) * 0.5f;
    DrawIcon(ctx.canvas, Icon::Search, D2D1::RectF(r.left + 8.0f, cy - 6.5f, r.left + 21.0f, cy + 6.5f), ctx.pal.inkSecondary);
    const bool filled = !value.empty();
    const D2D1_RECT_F inner = D2D1::RectF(r.left + 28.0f, r.top, r.right - (filled ? 28.0f : 8.0f), r.bottom);

    Hit h{};
    h.rect = r;
    h.cmd = cmd;
    h.kind = HitKind::TextField;
    h.cursor = HitCursor::IBeam;
    ctx.hits.Push(h);

    if (editing) {
        DrawCaretAndEditText(ctx, inner, GpuCanvas::UiFont::Body, ctx.frame.textEdit, ctx.pal.inkPrimary);
    } else if (filled) {
        const std::wstring shown(value);
        ctx.canvas.TextEx(shown.c_str(), GpuCanvas::UiFont::Body, inner, ctx.pal.inkPrimary);
    }
    if (!filled && (!editing || ctx.frame.textEdit.buffer.empty())) {
        ctx.canvas.TextEx(placeholder != nullptr ? placeholder : L"", GpuCanvas::UiFont::Body, inner, ctx.pal.inkMuted);
    }
    if (filled) {
        IconButton(ctx, D2D1::RectF(r.right - 25.0f, cy - 11.0f, r.right - 3.0f, cy + 11.0f), Icon::Close,
                   Cmd{cmd.kind, 1, cmd.b, 0.0}, false, L"Clear");
    }
}

void KeyCapture(ViewCtx& ctx, const D2D1_RECT_F& r, uint16_t vk, std::wstring_view label, const Cmd& cmd) noexcept {
    if (!widgets_detail::IsValidRect(r)) {
        return;
    }
    const bool armed = ctx.frame.IsCapturing(cmd);
    const bool hovered = ctx.frame.IsHovered(cmd);
    const bool safety = !armed && widgets_detail::IsSafetyKey(vk);
    const float rad = metrics::kRadiusControl;

    if (armed) {
        ctx.motion.RequestFrames(0.15f);
        ctx.canvas.FillRoundRect(r, rad, ctx.pal.accentFill, 1.0f);
        widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad, ctx.pal.borderActive, 1.0f);
        ctx.canvas.TextEx(L"Press a key\u2026", GpuCanvas::UiFont::BodyStrong, widgets_detail::PadRect(r, 4.0f, 0.0f),
                          ctx.pal.accentInk, DWRITE_TEXT_ALIGNMENT_CENTER);
    } else {
        // Looks like a keycap: raised fill, key name in the value font.
        ctx.canvas.FillRoundRect(r, rad, ctx.pal.surfaceElevated, 1.0f);
        widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad, hovered ? ctx.pal.inkSecondary : ctx.pal.borderHover, 1.0f);
        if (safety) { // Pause and Esc are protected keys
            const float cy = (r.top + r.bottom) * 0.5f;
            DrawIcon(ctx.canvas, Icon::Lock, D2D1::RectF(r.right - 20.0f, cy - 6.0f, r.right - 8.0f, cy + 6.0f), ctx.pal.inkSecondary);
        }
        const std::wstring text(label);
        const bool unset = text.empty() || vk == 0U;
        ctx.canvas.TextEx(text.empty() ? L"Click to set" : text.c_str(),
                          unset ? GpuCanvas::UiFont::Body : GpuCanvas::UiFont::MonoBold,
                          widgets_detail::PadRect(r, safety ? 22.0f : 4.0f, 0.0f),
                          unset ? ctx.pal.inkSecondary : ctx.pal.inkPrimary,
                          DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    Hit h{};
    h.rect = r;
    h.cmd = cmd;
    h.kind = HitKind::KeyCapture;
    h.cursor = HitCursor::Hand;
    ctx.hits.Push(h);
}

void Toggle(ViewCtx& ctx, const D2D1_RECT_F& r, bool on, const Cmd& cmd) noexcept {
    if (!widgets_detail::IsValidRect(r)) {
        return;
    }
    const bool hovered = ctx.frame.IsHovered(cmd);
    const float slideT = ctx.motion.Animate(widgets_detail::CmdMotionKey("tgl", cmd), on ? 1.0f : 0.0f, kSpringPill);
    const float clampedT = std::clamp(slideT, 0.0f, 1.0f);

    const float rad = (r.bottom - r.top) * 0.5f;
    const uint32_t bg = LerpRgb(ctx.pal.recessBg, ctx.pal.accentFill, clampedT);
    const uint32_t border = hovered ? ctx.pal.borderActive : (on ? ctx.pal.accentFill : ctx.pal.inkMuted);

    ctx.canvas.FillRoundRect(r, rad, bg, 1.0f);
    widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad, border, 1.0f);

    const float pad = 3.0f;
    const float w = r.right - r.left;
    const float h = r.bottom - r.top;
    const float knobW = std::max(4.0f, std::min(h - pad * 2.0f, w * 0.45f));
    const float travel = std::max(0.0f, w - pad * 2.0f - knobW);
    const float kx = r.left + pad + clampedT * travel;
    const D2D1_RECT_F knobR = D2D1::RectF(kx, r.top + pad, kx + knobW, r.bottom - pad);
    const uint32_t knobCol = LerpRgb(hovered ? ctx.pal.inkPrimary : ctx.pal.inkSecondary, ctx.pal.accentInk, clampedT);
    ctx.canvas.FillRoundRect(knobR, knobW * 0.5f, knobCol, 1.0f);

    ctx.hits.PushClick(r, cmd);
}

void Dropdown(ViewCtx& ctx, const D2D1_RECT_F& r, const DropdownOption* options, uint16_t count,
              double current, const Cmd& cmd) noexcept {
    if (!widgets_detail::IsValidRect(r)) {
        return;
    }
    const bool open = ctx.frame.dropdown.open && ctx.frame.dropdown.target.SameTarget(cmd);
    const bool hovered = ctx.frame.IsHovered(cmd);
    const float rad = metrics::kRadiusControl;

    const wchar_t* label = L"";
    if (options != nullptr) {
        for (uint16_t i = 0U; i < count; ++i) {
            if (std::fabs(options[i].value - current) < 1e-9) {
                label = options[i].label != nullptr ? options[i].label : L"";
                break;
            }
        }
    }

    ctx.canvas.FillRoundRect(r, rad, ctx.pal.recessBg, 1.0f);
    widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad,
                                        open ? ctx.pal.borderActive : (hovered ? ctx.pal.inkMuted : ctx.pal.borderHover),
                                        1.0f);
    ctx.canvas.TextEx(label, GpuCanvas::UiFont::Body,
                      D2D1::RectF(r.left + 8.0f, r.top, std::max(r.left + 8.0f, r.right - 22.0f), r.bottom),
                      ctx.pal.inkPrimary, DWRITE_TEXT_ALIGNMENT_LEADING);

    const float cy = (r.top + r.bottom) * 0.5f;
    DrawIcon(ctx.canvas, open ? Icon::ChevronUp : Icon::ChevronDown,
             D2D1::RectF(r.right - 18.0f, cy - 6.0f, r.right - 6.0f, cy + 6.0f),
             open || hovered ? ctx.pal.inkPrimary : ctx.pal.inkSecondary, 1.0f);

    Hit h{};
    h.rect = r;
    h.cmd = cmd;
    h.kind = HitKind::Dropdown;
    h.cursor = HitCursor::Hand;
    h.options = options;
    h.optionCount = count;
    ctx.hits.Push(h);
}

void DropdownPopover(ViewCtx& ctx) noexcept {
    const DropdownState& d = ctx.frame.dropdown;
    if (!d.open || d.options == nullptr || d.optionCount == 0U) {
        return;
    }
    constexpr float kRowH = 28.0f;
    const float totalH = kRowH * static_cast<float>(d.optionCount) + 8.0f;
    float top = d.anchor.bottom + 2.0f;
    if (top + totalH > ctx.frame.windowH - 6.0f && d.anchor.top - 2.0f - totalH >= 6.0f) {
        top = d.anchor.top - 2.0f - totalH;
    }
    // Wide enough for the longest option, kept inside the window.
    float w = d.anchor.right - d.anchor.left;
    for (uint16_t i = 0U; i < d.optionCount; ++i) {
        if (d.options[i].label != nullptr) {
            w = std::max(w, ctx.canvas.MeasureTextEx(d.options[i].label, GpuCanvas::UiFont::BodyStrong) + 48.0f);
        }
    }
    const float right = std::min(ctx.frame.windowW - 6.0f, d.anchor.left + w);
    const D2D1_RECT_F box = D2D1::RectF(std::max(6.0f, right - w), top, right, top + totalH);
    const float rad = metrics::kRadiusControl;

    ctx.hits.PushPassive(box);
    ctx.canvas.FillRoundRect(box, 6.0f, ctx.pal.surfaceElevated, 1.0f);
    widgets_detail::DrawCrispRectStroke(ctx.canvas, box, 6.0f, ctx.pal.borderHover, 1.0f);

    for (uint16_t i = 0U; i < d.optionCount; ++i) {
        const D2D1_RECT_F row = D2D1::RectF(
            box.left + 4.0f,
            box.top + 4.0f + kRowH * static_cast<float>(i),
            box.right - 4.0f,
            box.top + 4.0f + kRowH * static_cast<float>(i + 1));
        Cmd c{ CmdKind::DropdownSelect, static_cast<int32_t>(i), -1, d.options[i].value };
        const bool hov = ctx.frame.IsHovered(c);
        const bool selected = std::fabs(d.options[i].value - d.current) < 1e-9;

        if (hov) {
            ctx.canvas.FillRoundRect(row, rad, ctx.pal.selectFill, 1.0f);
        }
        const uint32_t fg = (hov || selected) ? ctx.pal.inkPrimary : ctx.pal.inkSecondary;
        if (selected) {
            ctx.canvas.FillCircle(row.left + 11.0f, (row.top + row.bottom) * 0.5f, 2.5f, ctx.pal.inkPrimary);
        }
        const wchar_t* text = d.options[i].label != nullptr ? d.options[i].label : L"";
        ctx.canvas.TextEx(text, selected ? GpuCanvas::UiFont::BodyStrong : GpuCanvas::UiFont::Body,
                          D2D1::RectF(row.left + 22.0f, row.top, row.right - 6.0f, row.bottom), fg);
        ctx.hits.PushClick(row, c);
    }
}

void HazardBanner(ViewCtx& ctx, const D2D1_RECT_F& r, const wchar_t* text) noexcept {
    if (!widgets_detail::IsValidRect(r)) {
        return;
    }
    ctx.canvas.FillRoundRect(r, metrics::kRadiusControl, ctx.pal.surfaceElevated, 1.0f);
    ctx.canvas.FillHatch(D2D1::RectF(r.left, r.top, r.left + 8.0f, r.bottom), 0.0f, ctx.pal.hazardA, ctx.pal.hazardB, 3.0f, 1.0f);
    widgets_detail::DrawCrispRectStroke(ctx.canvas, r, metrics::kRadiusControl, ctx.pal.inkSecondary, 1.0f);
    const float cy = (r.top + r.bottom) * 0.5f;
    DrawIcon(ctx.canvas, Icon::Warning, D2D1::RectF(r.left + 16.0f, cy - 7.0f, r.left + 30.0f, cy + 7.0f), ctx.pal.inkPrimary, 1.0f);
    ctx.canvas.TextEx(text != nullptr ? text : L"", GpuCanvas::UiFont::BodyStrong,
                      D2D1::RectF(r.left + 38.0f, r.top, r.right - 6.0f, r.bottom), ctx.pal.inkPrimary);
}

D2D1_RECT_F LabeledRow(ViewCtx& ctx, const D2D1_RECT_F& row, const wchar_t* label, float labelWidth) noexcept {
    const float lw = std::clamp(labelWidth, 0.0f, std::max(0.0f, row.right - row.left - 24.0f));
    if (label != nullptr && label[0] != L'\0') {
        ctx.canvas.TextEx(label, GpuCanvas::UiFont::Body,
                          D2D1::RectF(row.left, row.top, row.left + lw, row.bottom),
                          ctx.pal.inkSecondary, DWRITE_TEXT_ALIGNMENT_LEADING);
    }
    const float rightStart = std::min(row.right, row.left + lw + 6.0f);
    return D2D1::RectF(rightStart, row.top, row.right, row.bottom);
}

} // namespace mask::ui
