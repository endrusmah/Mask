// Monochrome Swiss-instrument widget controls and layout primitives.
// Owner: UI-foundation specialist.
//
// Zero shadows or glows, strictly grayscale (except ColorSwatch/ColorLoupe in widgets_visuals.cpp),
// 2px control radii, pixel-snapped 1px strokes, deterministic MotionSystem animations.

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
    const std::wstring upper = widgets_detail::ToUpperAscii(text);
    ctx.canvas.TextEx(upper.c_str(), GpuCanvas::UiFont::Header, r, ctx.pal.inkSecondary,
                      DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                      1.0f, metrics::kHeaderLetterSpacingEm);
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
            ButtonStyle style, bool active, Icon icon) noexcept {
    if (!widgets_detail::IsValidRect(r)) {
        return;
    }
    const bool hovered = ctx.frame.IsHovered(cmd);
    const bool pressed = ctx.frame.IsPressed(cmd);
    const float hovT = ctx.motion.Fade(widgets_detail::CmdMotionKey("btnH", cmd), hovered, 0.08f);
    const float rad = metrics::kRadiusControl;

    uint32_t fg = ctx.pal.inkPrimary;

    if (style == ButtonStyle::Hazard) {
        ctx.canvas.FillHatch(r, rad, ctx.pal.hazardA, ctx.pal.hazardB, 5.0f, pressed ? 0.85f : 1.0f);
        widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad, ctx.pal.inkPrimary, 1.0f);

        // Inverted center plate keeps label crisp and legible above 45-degree stripes.
        const bool hasText = (label != nullptr && label[0] != L'\0');
        const bool hasIcon = (icon != Icon::None);
        const float textW = hasText ? ctx.canvas.MeasureTextEx(label, GpuCanvas::UiFont::MonoBold) : 0.0f;
        const float iconW = hasIcon ? 14.0f : 0.0f;
        const float gap = (hasText && hasIcon) ? 5.0f : 0.0f;
        const float plateW = std::min(r.right - r.left - 6.0f, textW + iconW + gap + 12.0f);
        const float plateH = std::min(r.bottom - r.top - 6.0f, 18.0f);
        if (plateW > 8.0f && plateH > 8.0f) {
            const float cx = (r.left + r.right) * 0.5f;
            const float cy = (r.top + r.bottom) * 0.5f;
            const D2D1_RECT_F plate = D2D1::RectF(cx - plateW * 0.5f, cy - plateH * 0.5f,
                                                  cx + plateW * 0.5f, cy + plateH * 0.5f);
            const uint32_t plateBg = (hovered || active) ? ctx.pal.accentFill : ctx.pal.accentInk;
            fg = (hovered || active) ? ctx.pal.accentInk : ctx.pal.inkPrimary;
            ctx.canvas.FillRoundRect(plate, 1.0f, plateBg, 1.0f);
            if (!hovered && !active) {
                widgets_detail::DrawCrispRectStroke(ctx.canvas, plate, 1.0f, ctx.pal.inkPrimary, 1.0f);
            }
        }
    } else if (style == ButtonStyle::Primary || active) {
        const uint32_t fill = pressed ? LerpRgb(ctx.pal.accentFill, ctx.pal.accentInk, 0.16f) : ctx.pal.accentFill;
        ctx.canvas.FillRoundRect(r, rad, fill, 1.0f);
        widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad, ctx.pal.accentFill, 1.0f);
        fg = ctx.pal.accentInk;
    } else if (style == ButtonStyle::Ghost) {
        if (hovT > 0.01f || pressed) {
            ctx.canvas.FillRoundRect(r, rad, ctx.pal.surfaceElevated, pressed ? 1.0f : hovT);
        }
        fg = LerpRgb(ctx.pal.inkSecondary, ctx.pal.inkPrimary, std::max(hovT, pressed ? 1.0f : 0.0f));
    } else {
        // Outline
        const uint32_t bg = pressed
            ? LerpRgb(ctx.pal.surfaceElevated, ctx.pal.inkPrimary, 0.12f)
            : LerpRgb(ctx.pal.panelBg, ctx.pal.surfaceElevated, hovT);
        const uint32_t border = hovered ? ctx.pal.borderActive : ctx.pal.borderHover;
        ctx.canvas.FillRoundRect(r, rad, bg, 1.0f);
        widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad, border, 1.0f);
        fg = ctx.pal.inkPrimary;
    }

    const bool hasText = (label != nullptr && label[0] != L'\0');
    const bool hasIcon = (icon != Icon::None);
    if (hasIcon && hasText) {
        const float textW = ctx.canvas.MeasureTextEx(label, GpuCanvas::UiFont::MonoBold);
        const float iconSz = 12.0f;
        const float gap = 5.0f;
        const float total = iconSz + gap + textW;
        const float startX = std::max(r.left + 6.0f, (r.left + r.right - total) * 0.5f);
        const float cy = (r.top + r.bottom) * 0.5f;
        DrawIcon(ctx.canvas, icon, D2D1::RectF(startX, cy - iconSz * 0.5f, startX + iconSz, cy + iconSz * 0.5f), fg, 1.0f);
        ctx.canvas.TextEx(label, GpuCanvas::UiFont::MonoBold,
                          D2D1::RectF(startX + iconSz + gap, r.top, r.right - 6.0f, r.bottom), fg,
                          DWRITE_TEXT_ALIGNMENT_LEADING);
    } else if (hasIcon) {
        const float pad = std::min(6.0f, (r.bottom - r.top) * 0.22f);
        DrawIcon(ctx.canvas, icon, widgets_detail::PadRect(r, pad, pad), fg, 1.0f);
    } else if (hasText) {
        ctx.canvas.TextEx(label, GpuCanvas::UiFont::MonoBold, widgets_detail::PadRect(r, 4.0f, 0.0f), fg,
                          DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    ctx.hits.PushClick(r, cmd);
}

void IconButton(ViewCtx& ctx, const D2D1_RECT_F& r, Icon icon, const Cmd& cmd,
                bool active, const wchar_t*) noexcept {
    if (!widgets_detail::IsValidRect(r)) {
        return;
    }
    const bool hovered = ctx.frame.IsHovered(cmd);
    const bool pressed = ctx.frame.IsPressed(cmd);
    const float hovT = ctx.motion.Fade(widgets_detail::CmdMotionKey("ibH", cmd), hovered, 0.08f);
    const float rad = metrics::kRadiusControl;

    uint32_t fg = ctx.pal.inkSecondary;
    if (active) {
        ctx.canvas.FillRoundRect(r, rad, ctx.pal.accentFill, 1.0f);
        fg = ctx.pal.accentInk;
    } else if (hovT > 0.01f || pressed) {
        ctx.canvas.FillRoundRect(r, rad, ctx.pal.surfaceElevated, pressed ? 1.0f : hovT);
        widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad, pressed ? ctx.pal.borderActive : ctx.pal.borderHover, hovT);
        fg = ctx.pal.inkPrimary;
    }

    const float pad = std::min(5.0f, std::min(r.right - r.left, r.bottom - r.top) * 0.22f);
    DrawIcon(ctx.canvas, icon, widgets_detail::PadRect(r, pad, pad), fg, 1.0f);
    ctx.hits.PushClick(r, cmd);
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
    ctx.canvas.FillRoundRect(pillR, 1.5f, ctx.pal.accentFill, 1.0f);

    for (int i = 0; i < count; ++i) {
        const D2D1_RECT_F s = D2D1::RectF(r.left + segW * static_cast<float>(i), r.top,
                                          r.left + segW * static_cast<float>(i + 1), r.bottom);
        if (i > 0 && i != activeIdx && (i - 1) != activeIdx) {
            const float dx = ctx.canvas.SnapCoord(s.left);
            ctx.canvas.Line(dx, r.top + 5.0f, dx, r.bottom - 5.0f, ctx.pal.borderSubtle, 1.0f, 1.0f);
        }

        Cmd c = cmd;
        c.value = (values != nullptr) ? values[i] : static_cast<double>(i);
        const bool hov = ctx.frame.IsHovered(c);
        const bool isActive = (i == activeIdx);

        uint32_t fg = isActive ? ctx.pal.accentInk : (hov ? ctx.pal.inkPrimary : ctx.pal.inkSecondary);
        // Smooth ink crossfade as the pill slides across segments.
        const float dist = std::fabs(animIdx - static_cast<float>(i));
        if (dist < 1.0f) {
            fg = LerpRgb(ctx.pal.accentInk, hov ? ctx.pal.inkPrimary : ctx.pal.inkSecondary, dist);
        }

        ctx.canvas.TextEx(labels[i], GpuCanvas::UiFont::MonoBold, widgets_detail::PadRect(s, 3.0f, 0.0f), fg,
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

    // Subtle mechanical notch marks (5 divisions)
    for (int i = 0; i <= 4; ++i) {
        const float tx = ctx.canvas.SnapCoord(trackL + trackW * (static_cast<float>(i) * 0.25f));
        const float tickH = (i == 0 || i == 4) ? 5.0f : 3.0f;
        ctx.canvas.Line(tx, cy - tickH, tx, cy + tickH, ctx.pal.borderSubtle, 1.0f, 1.0f);
    }

    // Track line
    ctx.canvas.Line(trackL, cy, trackR, cy, ctx.pal.borderSubtle, 2.0f, 1.0f);

    const double norm = widgets_detail::ValueToNorm(value, min, max, logScale);
    const float thumbX = trackL + static_cast<float>(norm) * trackW;

    // Active filled portion
    if (thumbX > trackL) {
        ctx.canvas.Line(trackL, cy, thumbX, cy, ctx.pal.inkPrimary, 2.0f, 1.0f);
    }

    // Mechanical rectangular thumb that widens on hover/drag
    const float targetW = pressed ? 11.0f : (hovered ? 9.0f : 6.0f);
    const float thumbW = ctx.motion.Animate(widgets_detail::CmdMotionKey("sldW", cmd), targetW, kSpringPill);
    const float thumbH = std::max(12.0f, std::min(16.0f, (r.bottom - r.top) + 4.0f));
    const D2D1_RECT_F thumbR = D2D1::RectF(
        thumbX - thumbW * 0.5f,
        cy - thumbH * 0.5f,
        thumbX + thumbW * 0.5f,
        cy + thumbH * 0.5f);

    ctx.canvas.FillRoundRect(thumbR, 1.0f, ctx.pal.accentFill, 1.0f);
    if (thumbW >= 7.0f) {
        const float scX = ctx.canvas.SnapCoord(thumbX);
        ctx.canvas.Line(scX, thumbR.top + 3.0f, scX, thumbR.bottom - 3.0f, ctx.pal.accentInk, 1.0f, 0.85f);
    }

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

    ctx.canvas.FillRoundRect(r, rad, ctx.pal.surfaceElevated, 1.0f);
    const uint32_t border = editing ? ctx.pal.borderActive : (hovered ? ctx.pal.borderHover : ctx.pal.borderSubtle);
    widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad, border, 1.0f);

    const D2D1_RECT_F inner = widgets_detail::PadRect(r, 6.0f, 0.0f);
    if (editing) {
        DrawCaretAndEditText(ctx, inner, GpuCanvas::UiFont::Mono, ctx.frame.textEdit, ctx.pal.inkPrimary);
    } else {
        wchar_t numBuf[64];
        std::swprintf(numBuf, 64, L"%.*f", std::max(0, decimals), value);
        const bool hasUnit = (unit != nullptr && unit[0] != L'\0');
        if (hasUnit) {
            const float unitW = ctx.canvas.MeasureTextEx(unit, GpuCanvas::UiFont::MonoSmall) + 3.0f;
            ctx.canvas.TextEx(numBuf, GpuCanvas::UiFont::Mono,
                              D2D1::RectF(inner.left, inner.top, std::max(inner.left, inner.right - unitW), inner.bottom),
                              ctx.pal.inkPrimary, DWRITE_TEXT_ALIGNMENT_LEADING);
            ctx.canvas.TextEx(unit, GpuCanvas::UiFont::MonoSmall, inner,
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

    ctx.canvas.FillRoundRect(r, rad, ctx.pal.surfaceElevated, 1.0f);
    const uint32_t border = editing ? ctx.pal.borderActive : (hovered ? ctx.pal.borderHover : ctx.pal.borderSubtle);
    widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad, border, 1.0f);

    const D2D1_RECT_F inner = widgets_detail::PadRect(r, 6.0f, 0.0f);
    if (editing) {
        DrawCaretAndEditText(ctx, inner, GpuCanvas::UiFont::Mono, ctx.frame.textEdit, ctx.pal.inkPrimary);
    } else if (value.empty()) {
        ctx.canvas.TextEx(placeholder != nullptr ? placeholder : L"", GpuCanvas::UiFont::Mono,
                          inner, ctx.pal.inkMuted, DWRITE_TEXT_ALIGNMENT_LEADING);
    } else {
        const std::wstring shown(value);
        ctx.canvas.TextEx(shown.c_str(), GpuCanvas::UiFont::Mono, inner, ctx.pal.inkPrimary,
                          DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    Hit h{};
    h.rect = r;
    h.cmd = cmd;
    h.kind = HitKind::TextField;
    h.cursor = HitCursor::IBeam;
    ctx.hits.Push(h);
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
        ctx.canvas.TextEx(L"PRESS A KEY...", GpuCanvas::UiFont::MonoBold, widgets_detail::PadRect(r, 4.0f, 0.0f),
                          ctx.pal.accentInk, DWRITE_TEXT_ALIGNMENT_CENTER);
    } else if (safety) {
        ctx.canvas.FillHatch(r, rad, ctx.pal.hazardA, ctx.pal.hazardB, 4.0f, 1.0f);
        const D2D1_RECT_F plate = widgets_detail::PadRect(r, 3.0f, 3.0f);
        ctx.canvas.FillRoundRect(plate, 1.0f, ctx.pal.surfaceElevated, 1.0f);
        widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad, ctx.pal.inkPrimary, 1.0f);
        const std::wstring text(label);
        ctx.canvas.TextEx(text.empty() ? L"UNBOUND" : text.c_str(), GpuCanvas::UiFont::MonoBold,
                          widgets_detail::PadRect(plate, 3.0f, 0.0f), ctx.pal.inkPrimary,
                          DWRITE_TEXT_ALIGNMENT_CENTER);
    } else {
        ctx.canvas.FillRoundRect(r, rad, ctx.pal.surfaceElevated, 1.0f);
        widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad, hovered ? ctx.pal.borderHover : ctx.pal.borderSubtle, 1.0f);
        const std::wstring text(label);
        ctx.canvas.TextEx(text.empty() ? L"CLICK TO BIND" : text.c_str(), GpuCanvas::UiFont::MonoBold,
                          widgets_detail::PadRect(r, 4.0f, 0.0f),
                          text.empty() ? ctx.pal.inkMuted : ctx.pal.inkPrimary,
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

    const float rad = metrics::kRadiusControl;
    const uint32_t bg = LerpRgb(ctx.pal.surfaceElevated, ctx.pal.accentFill, clampedT);
    const uint32_t border = hovered ? ctx.pal.borderActive : (on ? ctx.pal.accentFill : ctx.pal.borderHover);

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
    ctx.canvas.FillRoundRect(knobR, 1.0f, knobCol, 1.0f);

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

    ctx.canvas.FillRoundRect(r, rad, ctx.pal.surfaceElevated, 1.0f);
    widgets_detail::DrawCrispRectStroke(ctx.canvas, r, rad,
                                        open ? ctx.pal.borderActive : (hovered ? ctx.pal.borderHover : ctx.pal.borderSubtle),
                                        1.0f);
    ctx.canvas.TextEx(label, GpuCanvas::UiFont::Mono,
                      D2D1::RectF(r.left + 6.0f, r.top, std::max(r.left + 6.0f, r.right - 22.0f), r.bottom),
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
    constexpr float kRowH = 24.0f;
    const float totalH = kRowH * static_cast<float>(d.optionCount) + 2.0f;
    float top = d.anchor.bottom + 2.0f;
    if (top + totalH > ctx.frame.windowH - 6.0f && d.anchor.top - 2.0f - totalH >= 6.0f) {
        top = d.anchor.top - 2.0f - totalH;
    }
    const D2D1_RECT_F box = D2D1::RectF(d.anchor.left, top, d.anchor.right, top + totalH);
    const float rad = metrics::kRadiusControl;

    ctx.hits.PushPassive(box);
    ctx.canvas.FillRoundRect(box, rad, ctx.pal.panelBg, 1.0f);
    widgets_detail::DrawCrispRectStroke(ctx.canvas, box, rad, ctx.pal.borderActive, 1.0f);

    for (uint16_t i = 0U; i < d.optionCount; ++i) {
        const D2D1_RECT_F row = D2D1::RectF(
            box.left + 1.0f,
            box.top + 1.0f + kRowH * static_cast<float>(i),
            box.right - 1.0f,
            box.top + 1.0f + kRowH * static_cast<float>(i + 1));
        Cmd c{ CmdKind::DropdownSelect, static_cast<int32_t>(i), -1, d.options[i].value };
        const bool hov = ctx.frame.IsHovered(c);
        const bool selected = std::fabs(d.options[i].value - d.current) < 1e-9;

        if (hov) {
            ctx.canvas.FillRoundRect(row, 0.0f, ctx.pal.accentFill, 1.0f);
        } else if (selected) {
            ctx.canvas.FillRoundRect(row, 0.0f, ctx.pal.surfaceElevated, 1.0f);
        }

        const uint32_t fg = hov ? ctx.pal.accentInk : (selected ? ctx.pal.inkPrimary : ctx.pal.inkSecondary);
        if (selected) {
            const float cy = (row.top + row.bottom) * 0.5f;
            ctx.canvas.FillRoundRect(D2D1::RectF(row.left + 5.0f, cy - 2.0f, row.left + 9.0f, cy + 2.0f), 0.0f, fg, 1.0f);
        }
        const wchar_t* text = d.options[i].label != nullptr ? d.options[i].label : L"";
        ctx.canvas.TextEx(text, GpuCanvas::UiFont::Mono,
                          D2D1::RectF(row.left + 14.0f, row.top, row.right - 6.0f, row.bottom), fg);
        ctx.hits.PushClick(row, c);
    }
}

void HazardBanner(ViewCtx& ctx, const D2D1_RECT_F& r, const wchar_t* text) noexcept {
    if (!widgets_detail::IsValidRect(r)) {
        return;
    }
    ctx.canvas.FillHatch(r, 0.0f, ctx.pal.hazardA, ctx.pal.hazardB, 5.0f, 1.0f);
    widgets_detail::DrawCrispRectStroke(ctx.canvas, r, 0.0f, ctx.pal.inkPrimary, 1.0f);

    if (text == nullptr || text[0] == L'\0') {
        return;
    }
    const std::wstring upper = widgets_detail::ToUpperAscii(text);
    const float iconSz = 11.0f;
    const float gap = 5.0f;
    const float tw = ctx.canvas.MeasureTextEx(upper.c_str(), GpuCanvas::UiFont::MonoBold);
    const float plateW = std::min(r.right - r.left - 8.0f, iconSz + gap + tw + 14.0f);
    const float plateH = std::min(r.bottom - r.top - 4.0f, 18.0f);
    if (plateW <= 8.0f || plateH <= 4.0f) {
        return;
    }
    const float cx = (r.left + r.right) * 0.5f;
    const float cy = (r.top + r.bottom) * 0.5f;
    const D2D1_RECT_F plate = D2D1::RectF(cx - plateW * 0.5f, cy - plateH * 0.5f,
                                          cx + plateW * 0.5f, cy + plateH * 0.5f);

    ctx.canvas.FillRoundRect(plate, 1.0f, ctx.pal.accentInk, 1.0f);
    widgets_detail::DrawCrispRectStroke(ctx.canvas, plate, 1.0f, ctx.pal.inkPrimary, 1.0f);

    const float contentL = plate.left + 7.0f;
    DrawIcon(ctx.canvas, Icon::Warning,
             D2D1::RectF(contentL, cy - iconSz * 0.5f, contentL + iconSz, cy + iconSz * 0.5f),
             ctx.pal.inkPrimary, 1.0f);
    ctx.canvas.TextEx(upper.c_str(), GpuCanvas::UiFont::MonoBold,
                      D2D1::RectF(contentL + iconSz + gap, plate.top, plate.right - 6.0f, plate.bottom),
                      ctx.pal.inkPrimary, DWRITE_TEXT_ALIGNMENT_LEADING);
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
