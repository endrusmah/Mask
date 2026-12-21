#include "ui/app_view.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <iterator>

namespace mask::app {

namespace {

[[nodiscard]] constexpr D2D1_RECT_F Rc(float l, float t, float r, float b) noexcept {
    return D2D1_RECT_F{ l, t, r, b };
}

[[nodiscard]] constexpr D2D1_RECT_F RcW(float x, float y, float w, float h) noexcept {
    return D2D1_RECT_F{ x, y, x + w, y + h };
}

[[nodiscard]] inline float Snap(float v) noexcept {
    return std::floor(v) + 0.5f;
}

[[nodiscard]] constexpr bool PointInRect(float x, float y, const D2D1_RECT_F& r) noexcept {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

[[nodiscard]] inline bool ContainsCaseInsensitive(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0U; i <= limit; ++i) {
        bool match = true;
        for (size_t j = 0U; j < needle.size(); ++j) {
            if (std::towlower(haystack[i + j]) != std::towlower(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] inline int CompareCaseInsensitive(std::string_view a, std::string_view b) noexcept {
    const size_t n = std::min(a.size(), b.size());
    for (size_t i = 0U; i < n; ++i) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        const int la = (ca >= 'A' && ca <= 'Z') ? (ca + 32) : ca;
        const int lb = (cb >= 'A' && cb <= 'Z') ? (cb + 32) : cb;
        if (la != lb) {
            return (la < lb) ? -1 : 1;
        }
    }
    if (a.size() == b.size()) return 0;
    return (a.size() < b.size()) ? -1 : 1;
}

[[nodiscard]] inline std::wstring TruncateToFit(
    const mask::ui::GpuCanvas& canvas,
    const std::wstring& text,
    IDWriteTextFormat* fmt,
    float maxWidth
) noexcept {
    if (text.empty() || maxWidth <= 8.0f) {
        return {};
    }
    if (canvas.MeasureWidth(text.c_str(), fmt) <= maxWidth) {
        return text;
    }
    std::wstring s = text;
    while (!s.empty()) {
        s.pop_back();
        const std::wstring candidate = s + L"\u2026";
        if (canvas.MeasureWidth(candidate.c_str(), fmt) <= maxWidth) {
            return candidate;
        }
    }
    return L"\u2026";
}

} // namespace

// =====================================================================================
//  Shared Canvas Hit & Widget Helpers
// =====================================================================================

void PushHit(
    mask::ui::GpuCanvas& canvas,
    std::vector<UiHitRegion>& hits,
    const D2D1_RECT_F& r,
    UiAction action,
    bool pointerCursor,
    bool draggable,
    HitRole role
) noexcept {
    if (action.IsNone() && role == HitRole::Action) {
        return;
    }
    D2D1_RECT_F clipped = r;
    D2D1_RECT_F curClip{};
    if (canvas.CurrentClip(curClip)) {
        clipped.left   = std::max(clipped.left, curClip.left);
        clipped.top    = std::max(clipped.top, curClip.top);
        clipped.right  = std::min(clipped.right, curClip.right);
        clipped.bottom = std::min(clipped.bottom, curClip.bottom);
        if (clipped.right <= clipped.left || clipped.bottom <= clipped.top) {
            return;
        }
    }
    hits.push_back(UiHitRegion{ clipped, action, pointerCursor, draggable, role });
}

void DrawGlassButton(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& r,
    const wchar_t* label,
    UiAction action,
    UiBtnStyle style,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    IDWriteTextFormat* fmt,
    float alpha,
    HitRole role
) noexcept {
    const D2D1_RECT_F sr = anim.ApplySqueeze(r, EncodeUiActionKey(action));
    const bool hov = (role == HitRole::Action) ? state.IsHovered(action) : state.IsRoleHovered(role, action);
    const bool isChip = (style == UiBtnStyle::Chip || style == UiBtnStyle::ChipOn);
    const float radius = isChip ? (sr.bottom - sr.top) * 0.5f : 7.0f;
    const auto pal = mask::ui::GetAccentPalette(state.AccentPreset());
    UINT32 textCol = UiTheme::Ice;

    switch (style) {
        case UiBtnStyle::Primary: {
            const float cx = (sr.left + sr.right) * 0.5f;
            const float cy = (sr.top + sr.bottom) * 0.5f;
            canvas.FillRadialGlow(cx, cy, (sr.right - sr.left) * 0.64f, (sr.bottom - sr.top) * 0.95f,
                                  UiTheme::Cyan, (hov ? 0.34f : 0.20f) * alpha, UiTheme::PrimaryBot, 0.0f);
            canvas.FillLinearRect(sr, radius,
                                  hov ? mask::ui::LerpRgb(UiTheme::PrimaryTop, UiTheme::Cyan, 0.35f) : UiTheme::PrimaryTop,
                                  0.98f * alpha,
                                  hov ? UiTheme::PrimaryTop : UiTheme::PrimaryBot,
                                  0.98f * alpha, false);
            canvas.StrokeRoundRect(sr, radius, UiTheme::CyanHi, 1.0f, (hov ? 0.72f : 0.42f) * alpha);
            textCol = UiTheme::White;
            break;
        }
        case UiBtnStyle::Ghost:
            if (hov) {
                canvas.FillRoundRect(sr, radius, UiTheme::Raised, 0.80f * alpha);
                canvas.StrokeRoundRect(sr, radius, UiTheme::SubtleHi, 1.0f, 0.68f * alpha);
            }
            textCol = hov ? UiTheme::Ice : UiTheme::Muted;
            break;
        case UiBtnStyle::Danger:
            canvas.FillRoundRect(sr, radius, UiTheme::Crimson, (hov ? 0.24f : 0.10f) * alpha);
            canvas.StrokeRoundRect(sr, radius, UiTheme::Crimson, 1.0f, (hov ? 0.94f : 0.62f) * alpha);
            textCol = hov ? UiTheme::White : UiTheme::Crimson;
            break;
        case UiBtnStyle::Success:
            canvas.FillLinearRect(sr, radius, 0x10B981U, (hov ? 0.92f : 0.80f) * alpha,
                                  0x059669U, (hov ? 0.96f : 0.86f) * alpha, false);
            canvas.StrokeRoundRect(sr, radius, UiTheme::Emerald, 1.0f, (hov ? 0.90f : 0.60f) * alpha);
            textCol = UiTheme::White;
            break;
        case UiBtnStyle::AmberPill:
            canvas.FillRoundRect(sr, radius, UiTheme::Amber, (hov ? 0.22f : 0.14f) * alpha);
            canvas.StrokeRoundRect(sr, radius, UiTheme::Amber, 1.1f, (hov ? 0.95f : 0.76f) * alpha);
            textCol = UiTheme::Amber;
            break;
        case UiBtnStyle::ChipOn:
            canvas.FillLinearRect(sr, radius, pal.signal, 0.22f * alpha, UiTheme::Violet, 0.12f * alpha, true);
            canvas.StrokeRoundRect(sr, radius, pal.signal, 1.1f, 0.92f * alpha);
            textCol = UiTheme::Ice;
            break;
        case UiBtnStyle::Chip:
            canvas.FillGlassPanel(sr, radius, UiTheme::GlassRgb, 0.72f * alpha, 0.22f * alpha, hov);
            textCol = hov ? UiTheme::Ice : UiTheme::Muted;
            break;
        case UiBtnStyle::Secondary:
        default:
            canvas.FillGlassPanel(sr, radius, UiTheme::GlassRgb, 0.76f * alpha, 0.26f * alpha, hov);
            textCol = hov ? UiTheme::Ice : UiTheme::Muted;
            break;
    }

    if (label != nullptr && label[0] != L'\0') {
        canvas.Text(label, fmt ? fmt : canvas.fBodyStrong, sr, textCol,
                    DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    }
    PushHit(canvas, hits, r, action, true, false, role);
}

void DrawGlassToggle(
    mask::ui::GpuCanvas& canvas,
    float x,
    float y,
    bool on,
    UiAction action,
    uint64_t entityKey,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    bool live,
    float alpha
) noexcept {
    anim.EnsureEntity(entityKey, on, false);
    anim.SetToggle(entityKey, on, false);
    anim.SetToggleGlow(entityKey, live ? 1.0f : (on ? 0.45f : 0.0f), false);

    const float slide = anim.GetToggleSlide(entityKey, on);
    const float glow  = anim.GetToggleGlow(entityKey, on);
    const D2D1_RECT_F track = anim.ApplySqueeze(RcW(x, y, 36.0f, 20.0f), EncodeUiActionKey(action));
    const bool hov = state.IsHovered(action);
    const auto pal = mask::ui::GetAccentPalette(state.AccentPreset());
    const float effectiveGlow = live ? std::max(0.85f, glow) : glow;
    canvas.DrawToggleSwitch(track, slide, effectiveGlow, pal.signal, pal.signalHi, hov, alpha);
    PushHit(canvas, hits, Rc(x - 4.0f, y - 6.0f, x + 40.0f, y + 26.0f), action, true, false, HitRole::Action);
}

void DrawMaskShieldLogo(
    mask::ui::GpuCanvas& canvas,
    float x,
    float y,
    float sz,
    UINT32 accentRgb,
    UINT32 accentHiRgb
) noexcept {
    const float cx = x + sz * 0.5f;
    const float cy = y + sz * 0.5f;

    canvas.FillRadialGlow(cx, cy, sz * 0.85f, sz * 0.85f, accentRgb, 0.25f, UiTheme::Violet, 0.0f);

    ID2D1DeviceContext* ctx = canvas.Context();
    if (ctx != nullptr) {
        mask::ui::detail::ComPtr<ID2D1Factory> factory;
        ctx->GetFactory(factory.Put());
        if (factory) {
            mask::ui::detail::ComPtr<ID2D1PathGeometry> shield;
            if (SUCCEEDED(factory->CreatePathGeometry(shield.Put())) && shield) {
                mask::ui::detail::ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(shield->Open(sink.Put())) && sink) {
                    sink->BeginFigure(D2D1::Point2F(x + sz * 0.16f, y + sz * 0.22f), D2D1_FIGURE_BEGIN_FILLED);
                    const D2D1_POINT_2F pts[] = {
                        D2D1::Point2F(x + sz * 0.50f, y + sz * 0.10f),
                        D2D1::Point2F(x + sz * 0.84f, y + sz * 0.22f),
                        D2D1::Point2F(x + sz * 0.80f, y + sz * 0.64f),
                        D2D1::Point2F(x + sz * 0.50f, y + sz * 0.90f),
                        D2D1::Point2F(x + sz * 0.20f, y + sz * 0.64f)
                    };
                    sink->AddLines(pts, static_cast<UINT32>(std::size(pts)));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    if (SUCCEEDED(sink->Close())) {
                        mask::ui::detail::ComPtr<ID2D1SolidColorBrush> brush;
                        if (SUCCEEDED(ctx->CreateSolidColorBrush(D2D1::ColorF(0x091124U, 0.95f), brush.Put())) && brush) {
                            ctx->FillGeometry(shield.Get(), brush.Get());
                            brush->SetColor(D2D1::ColorF(UiTheme::Violet, 0.85f));
                            ctx->DrawGeometry(shield.Get(), brush.Get(), 1.35f);
                        }
                    }
                }
            }
        }
    }

    const float px[5] = {
        x + sz * 0.25f, x + sz * 0.37f, x + sz * 0.50f, x + sz * 0.63f, x + sz * 0.75f
    };
    const float py[5] = {
        y + sz * 0.58f, y + sz * 0.36f, y + sz * 0.53f, y + sz * 0.36f, y + sz * 0.58f
    };
    for (int i = 0; i < 4; ++i) {
        canvas.DrawGlowSegment(px[i], py[i], px[i + 1], py[i + 1], accentHiRgb, 1.8f, 4.8f, 0.98f);
    }
    canvas.FillCircle(x + sz * 0.50f, y + sz * 0.53f, 1.4f, UiTheme::IceCore, 0.95f);
}

void DrawUiGlyph(
    mask::ui::GpuCanvas& canvas,
    UiGlyph glyph,
    const D2D1_RECT_F& r,
    UINT32 rgb,
    float alpha,
    float strokeW
) noexcept {
    const float w = r.right - r.left;
    const float h = r.bottom - r.top;
    if (w <= 2.0f || h <= 2.0f || alpha <= 0.002f) {
        return;
    }
    const float cx = (r.left + r.right) * 0.5f;
    const float cy = (r.top + r.bottom) * 0.5f;
    const float s  = std::min(w, h);
    const float hs = s * 0.38f;

    switch (glyph) {
        case UiGlyph::ShieldBadge: {
            const float rx = s * 0.32f;
            const float ry = s * 0.38f;
            canvas.Line(cx, cy - ry, cx + rx, cy - ry * 0.55f, rgb, strokeW, alpha);
            canvas.Line(cx + rx, cy - ry * 0.55f, cx + rx * 0.85f, cy + ry * 0.32f, rgb, strokeW, alpha);
            canvas.Line(cx + rx * 0.85f, cy + ry * 0.32f, cx, cy + ry, rgb, strokeW, alpha);
            canvas.Line(cx, cy + ry, cx - rx * 0.85f, cy + ry * 0.32f, rgb, strokeW, alpha);
            canvas.Line(cx - rx * 0.85f, cy + ry * 0.32f, cx - rx, cy - ry * 0.55f, rgb, strokeW, alpha);
            canvas.Line(cx - rx, cy - ry * 0.55f, cx, cy - ry, rgb, strokeW, alpha);
            canvas.FillCircle(cx, cy, s * 0.11f, rgb, alpha * 0.85f);
            break;
        }
        case UiGlyph::Gear: {
            const float rad = s * 0.25f;
            canvas.StrokeCircle(cx, cy, rad, rgb, strokeW, alpha);
            canvas.FillCircle(cx, cy, s * 0.08f, rgb, alpha);
            for (int i = 0; i < 8; ++i) {
                const float ang = static_cast<float>(i) * 0.78539816f;
                const float ca = std::cos(ang);
                const float sa = std::sin(ang);
                canvas.Line(cx + ca * (rad + 0.8f), cy + sa * (rad + 0.8f),
                            cx + ca * (rad + s * 0.14f), cy + sa * (rad + s * 0.14f),
                            rgb, strokeW, alpha);
            }
            break;
        }
        case UiGlyph::Search: {
            const float rad = s * 0.26f;
            const float ox = cx - s * 0.08f;
            const float oy = cy - s * 0.08f;
            canvas.StrokeCircle(ox, oy, rad, rgb, strokeW, alpha);
            canvas.Line(ox + rad * 0.72f, oy + rad * 0.72f,
                        cx + s * 0.34f, cy + s * 0.34f, rgb, strokeW + 0.2f, alpha);
            break;
        }
        case UiGlyph::SortBars: {
            const float y0 = Snap(cy - s * 0.24f);
            const float y1 = Snap(cy);
            const float y2 = Snap(cy + s * 0.24f);
            canvas.Line(cx - hs, y0, cx + hs, y0, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.65f, y1, cx + hs * 0.65f, y1, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.30f, y2, cx + hs * 0.30f, y2, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::Minimize: {
            const float ym = Snap(cy);
            canvas.Line(cx - hs * 0.85f, ym, cx + hs * 0.85f, ym, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::Close:
        case UiGlyph::Cross: {
            const float d = hs * 0.75f;
            canvas.Line(cx - d, cy - d, cx + d, cy + d, rgb, strokeW, alpha);
            canvas.Line(cx + d, cy - d, cx - d, cy + d, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::Check: {
            canvas.Line(cx - hs * 0.85f, cy + hs * 0.05f, cx - hs * 0.18f, cy + hs * 0.65f, rgb, strokeW + 0.2f, alpha);
            canvas.Line(cx - hs * 0.18f, cy + hs * 0.65f, cx + hs * 0.88f, cy - hs * 0.55f, rgb, strokeW + 0.2f, alpha);
            break;
        }
        case UiGlyph::Warning: {
            const float topY = cy - hs * 0.90f;
            const float botY = cy + hs * 0.78f;
            canvas.Line(cx, topY, cx + hs * 0.95f, botY, rgb, strokeW, alpha);
            canvas.Line(cx + hs * 0.95f, botY, cx - hs * 0.95f, botY, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.95f, botY, cx, topY, rgb, strokeW, alpha);
            canvas.Line(cx, cy - hs * 0.35f, cx, cy + hs * 0.22f, rgb, strokeW, alpha);
            canvas.FillCircle(cx, cy + hs * 0.48f, 1.0f, rgb, alpha);
            break;
        }
        case UiGlyph::Pin: {
            // Crisp 45-degree angled pushpin vector geometry
            ID2D1DeviceContext* ctx = canvas.Context();
            bool drewGeo = false;
            if (ctx != nullptr) {
                mask::ui::detail::ComPtr<ID2D1Factory> factory;
                ctx->GetFactory(factory.Put());
                if (factory) {
                    mask::ui::detail::ComPtr<ID2D1PathGeometry> geo;
                    mask::ui::detail::ComPtr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(factory->CreatePathGeometry(geo.Put())) && geo &&
                        SUCCEEDED(geo->Open(sink.Put())) && sink) {
                        const float u = s * 0.08f;
                        // Tilted pushpin head + collar polygon (pointing down-left)
                        sink->BeginFigure(D2D1::Point2F(cx + 0.5f * u, cy - 4.4f * u), D2D1_FIGURE_BEGIN_FILLED);
                        const D2D1_POINT_2F pts[] = {
                            D2D1::Point2F(cx + 4.4f * u, cy - 0.5f * u),
                            D2D1::Point2F(cx + 3.2f * u, cy + 0.7f * u),
                            D2D1::Point2F(cx + 1.8f * u, cy - 0.3f * u),
                            D2D1::Point2F(cx + 0.9f * u, cy + 2.5f * u),
                            D2D1::Point2F(cx - 2.5f * u, cy - 0.9f * u),
                            D2D1::Point2F(cx + 0.3f * u, cy - 1.8f * u),
                            D2D1::Point2F(cx - 0.7f * u, cy - 3.2f * u)
                        };
                        sink->AddLines(pts, static_cast<UINT32>(std::size(pts)));
                        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                        if (SUCCEEDED(sink->Close())) {
                            mask::ui::detail::ComPtr<ID2D1SolidColorBrush> brush;
                            if (SUCCEEDED(ctx->CreateSolidColorBrush(D2D1::ColorF(rgb, alpha), brush.Put())) && brush) {
                                ctx->DrawGeometry(geo.Get(), brush.Get(), std::max(1.1f, strokeW * 0.85f));
                                drewGeo = true;
                            }
                        }
                    }
                }
            }
            if (!drewGeo) {
                canvas.Line(cx, cy - hs * 0.6f, cx + hs * 0.6f, cy, rgb, strokeW, alpha);
            }
            // Diagonal pin needle
            canvas.Line(cx - hs * 0.25f, cy + hs * 0.25f, cx - hs * 0.85f, cy + hs * 0.85f, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::ChevronDown:
            canvas.Line(cx - hs * 0.75f, cy - hs * 0.28f, cx, cy + hs * 0.38f, rgb, strokeW, alpha);
            canvas.Line(cx, cy + hs * 0.38f, cx + hs * 0.75f, cy - hs * 0.28f, rgb, strokeW, alpha);
            break;
        case UiGlyph::ChevronUp:
            canvas.Line(cx - hs * 0.75f, cy + hs * 0.28f, cx, cy - hs * 0.38f, rgb, strokeW, alpha);
            canvas.Line(cx, cy - hs * 0.38f, cx + hs * 0.75f, cy + hs * 0.28f, rgb, strokeW, alpha);
            break;
        case UiGlyph::ChevronLeft:
            canvas.Line(cx + hs * 0.28f, cy - hs * 0.70f, cx - hs * 0.38f, cy, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.38f, cy, cx + hs * 0.28f, cy + hs * 0.70f, rgb, strokeW, alpha);
            break;
        case UiGlyph::ChevronRight:
            canvas.Line(cx - hs * 0.28f, cy - hs * 0.70f, cx + hs * 0.38f, cy, rgb, strokeW, alpha);
            canvas.Line(cx + hs * 0.38f, cy, cx - hs * 0.28f, cy + hs * 0.70f, rgb, strokeW, alpha);
            break;
        case UiGlyph::DragGrip: {
            const float x0 = cx - hs * 0.75f;
            const float x1 = cx + hs * 0.75f;
            canvas.Line(x0, Snap(cy - 3.5f), x1, Snap(cy - 3.5f), rgb, strokeW, alpha);
            canvas.Line(x0, Snap(cy),        x1, Snap(cy),        rgb, strokeW, alpha);
            canvas.Line(x0, Snap(cy + 3.5f), x1, Snap(cy + 3.5f), rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::VerticalGrip: {
            for (int row = -1; row <= 1; ++row) {
                const float dy = static_cast<float>(row) * 4.0f;
                canvas.FillCircle(cx - 2.0f, cy + dy, 1.1f, rgb, alpha);
                canvas.FillCircle(cx + 2.0f, cy + dy, 1.1f, rgb, alpha);
            }
            break;
        }
        case UiGlyph::MenuDots: {
            for (int row = -1; row <= 1; ++row) {
                canvas.FillCircle(cx, cy + static_cast<float>(row) * 4.0f, 1.25f, rgb, alpha);
            }
            break;
        }
        case UiGlyph::RecordDot:
            canvas.StrokeCircle(cx, cy, hs * 0.80f, rgb, strokeW, alpha);
            canvas.FillCircle(cx, cy, hs * 0.42f, rgb, alpha);
            break;
        case UiGlyph::StopSquare:
            canvas.FillRoundRect(Rc(cx - hs * 0.55f, cy - hs * 0.55f, cx + hs * 0.55f, cy + hs * 0.55f),
                                 2.0f, rgb, alpha);
            break;
        case UiGlyph::PopOut: {
            // Open top-right bracket frame + crisp outward arrow (never looks like a closed circle+arrow)
            const float bl = cx - hs * 0.78f;
            const float bt = cy - hs * 0.58f;
            const float br = cx + hs * 0.58f;
            const float bb = cy + hs * 0.78f;
            canvas.Line(cx - hs * 0.12f, bt, bl, bt, rgb, strokeW, alpha);
            canvas.Line(bl, bt, bl, bb, rgb, strokeW, alpha);
            canvas.Line(bl, bb, br, bb, rgb, strokeW, alpha);
            canvas.Line(br, bb, br, cy + hs * 0.12f, rgb, strokeW, alpha);
            const float ax0 = cx - hs * 0.08f;
            const float ay0 = cy + hs * 0.08f;
            const float ax1 = cx + hs * 0.82f;
            const float ay1 = cy - hs * 0.82f;
            canvas.Line(ax0, ay0, ax1, ay1, rgb, strokeW, alpha);
            canvas.Line(ax1 - hs * 0.52f, ay1, ax1, ay1, rgb, strokeW, alpha);
            canvas.Line(ax1, ay1, ax1, ay1 + hs * 0.52f, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::WrapRows: {
            canvas.Line(cx - hs * 0.8f, cy - hs * 0.45f, cx + hs * 0.65f, cy - hs * 0.45f, rgb, strokeW, alpha);
            canvas.Line(cx + hs * 0.65f, cy - hs * 0.45f, cx + hs * 0.65f, cy + hs * 0.25f, rgb, strokeW, alpha);
            canvas.Line(cx + hs * 0.65f, cy + hs * 0.25f, cx - hs * 0.55f, cy + hs * 0.25f, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.20f, cy - hs * 0.05f, cx - hs * 0.55f, cy + hs * 0.25f, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.20f, cy + hs * 0.55f, cx - hs * 0.55f, cy + hs * 0.25f, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::Mouse: {
            const D2D1_RECT_F body = Rc(cx - hs * 0.62f, cy - hs * 0.88f, cx + hs * 0.62f, cy + hs * 0.88f);
            canvas.StrokeRoundRect(body, hs * 0.58f, rgb, strokeW, alpha);
            canvas.Line(cx, cy - hs * 0.58f, cx, cy - hs * 0.14f, rgb, strokeW + 0.2f, alpha);
            break;
        }
        case UiGlyph::Keyboard: {
            const D2D1_RECT_F kb = Rc(cx - hs * 0.92f, cy - hs * 0.58f, cx + hs * 0.92f, cy + hs * 0.58f);
            canvas.StrokeRoundRect(kb, 2.5f, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.55f, cy - hs * 0.15f, cx - hs * 0.25f, cy - hs * 0.15f, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.05f, cy - hs * 0.15f, cx + hs * 0.25f, cy - hs * 0.15f, rgb, strokeW, alpha);
            canvas.Line(cx + hs * 0.45f, cy - hs * 0.15f, cx + hs * 0.65f, cy - hs * 0.15f, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.45f, cy + hs * 0.25f, cx + hs * 0.45f, cy + hs * 0.25f, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::Gamepad: {
            const D2D1_RECT_F pad = Rc(cx - hs * 0.92f, cy - hs * 0.50f, cx + hs * 0.92f, cy + hs * 0.50f);
            canvas.StrokeRoundRect(pad, hs * 0.48f, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.56f, cy, cx - hs * 0.24f, cy, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.40f, cy - hs * 0.16f, cx - hs * 0.40f, cy + hs * 0.16f, rgb, strokeW, alpha);
            canvas.FillCircle(cx + hs * 0.46f, cy - hs * 0.12f, 1.2f, rgb, alpha);
            canvas.FillCircle(cx + hs * 0.32f, cy + hs * 0.12f, 1.2f, rgb, alpha);
            break;
        }
        case UiGlyph::Wheel: {
            canvas.StrokeRoundRect(Rc(cx - hs * 0.40f, cy - hs * 0.68f, cx + hs * 0.40f, cy + hs * 0.68f),
                                   hs * 0.36f, rgb, strokeW, alpha);
            canvas.Line(cx, cy - hs * 0.35f, cx, cy + hs * 0.35f, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::Monitor: {
            canvas.StrokeRoundRect(Rc(cx - hs * 0.88f, cy - hs * 0.68f, cx + hs * 0.88f, cy + hs * 0.40f),
                                   2.5f, rgb, strokeW, alpha);
            canvas.Line(cx, cy + hs * 0.40f, cx, cy + hs * 0.78f, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.48f, cy + hs * 0.78f, cx + hs * 0.48f, cy + hs * 0.78f, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::Camera: {
            canvas.StrokeRoundRect(Rc(cx - hs * 0.88f, cy - hs * 0.56f, cx + hs * 0.88f, cy + hs * 0.68f),
                                   3.0f, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.36f, cy - hs * 0.56f, cx - hs * 0.20f, cy - hs * 0.82f, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.20f, cy - hs * 0.82f, cx + hs * 0.20f, cy - hs * 0.82f, rgb, strokeW, alpha);
            canvas.Line(cx + hs * 0.20f, cy - hs * 0.82f, cx + hs * 0.36f, cy - hs * 0.56f, rgb, strokeW, alpha);
            canvas.StrokeCircle(cx, cy + hs * 0.06f, hs * 0.34f, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::Eyedropper: {
            canvas.Line(cx - hs * 0.65f, cy + hs * 0.65f, cx + hs * 0.35f, cy - hs * 0.35f, rgb, strokeW, alpha);
            canvas.Line(cx + hs * 0.15f, cy - hs * 0.55f, cx + hs * 0.55f, cy - hs * 0.15f, rgb, strokeW, alpha);
            canvas.StrokeCircle(cx + hs * 0.52f, cy - hs * 0.52f, hs * 0.26f, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::AudioWave: {
            canvas.Line(cx - hs * 0.60f, cy - hs * 0.35f, cx - hs * 0.60f, cy + hs * 0.35f, rgb, strokeW + 0.3f, alpha);
            canvas.Line(cx, cy - hs * 0.75f, cx, cy + hs * 0.75f, rgb, strokeW + 0.3f, alpha);
            canvas.Line(cx + hs * 0.60f, cy - hs * 0.50f, cx + hs * 0.60f, cy + hs * 0.50f, rgb, strokeW + 0.3f, alpha);
            break;
        }
        case UiGlyph::StateLogic: {
            canvas.Line(cx, cy - hs * 0.82f, cx + hs * 0.82f, cy, rgb, strokeW, alpha);
            canvas.Line(cx + hs * 0.82f, cy, cx, cy + hs * 0.82f, rgb, strokeW, alpha);
            canvas.Line(cx, cy + hs * 0.82f, cx - hs * 0.82f, cy, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.82f, cy, cx, cy - hs * 0.82f, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::Repeat: {
            canvas.StrokeCircle(cx, cy, hs * 0.68f, rgb, strokeW, alpha);
            canvas.Line(cx + hs * 0.25f, cy - hs * 0.78f, cx + hs * 0.68f, cy - hs * 0.55f, rgb, strokeW, alpha);
            canvas.Line(cx + hs * 0.68f, cy - hs * 0.55f, cx + hs * 0.35f, cy - hs * 0.22f, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::Curve: {
            canvas.Line(cx - hs * 0.82f, cy + hs * 0.65f, cx - hs * 0.15f, cy + hs * 0.20f, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.15f, cy + hs * 0.20f, cx + hs * 0.30f, cy - hs * 0.20f, rgb, strokeW, alpha);
            canvas.Line(cx + hs * 0.30f, cy - hs * 0.20f, cx + hs * 0.82f, cy - hs * 0.65f, rgb, strokeW, alpha);
            canvas.FillCircle(cx + hs * 0.82f, cy - hs * 0.65f, 1.8f, rgb, alpha);
            break;
        }
        case UiGlyph::Clock: {
            canvas.StrokeCircle(cx, cy, hs * 0.78f, rgb, strokeW, alpha);
            canvas.Line(cx, cy, cx, cy - hs * 0.48f, rgb, strokeW, alpha);
            canvas.Line(cx, cy, cx + hs * 0.38f, cy + hs * 0.18f, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::Loop: {
            canvas.StrokeRoundRect(Rc(cx - hs * 0.82f, cy - hs * 0.48f, cx + hs * 0.82f, cy + hs * 0.48f),
                                   hs * 0.44f, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::Branch: {
            canvas.Line(cx - hs * 0.70f, cy + hs * 0.65f, cx - hs * 0.70f, cy - hs * 0.65f, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.70f, cy, cx + hs * 0.65f, cy - hs * 0.45f, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.70f, cy, cx + hs * 0.65f, cy + hs * 0.45f, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::Layers: {
            canvas.Line(cx, cy - hs * 0.75f, cx + hs * 0.80f, cy - hs * 0.25f, rgb, strokeW, alpha);
            canvas.Line(cx + hs * 0.80f, cy - hs * 0.25f, cx, cy + hs * 0.25f, rgb, strokeW, alpha);
            canvas.Line(cx, cy + hs * 0.25f, cx - hs * 0.80f, cy - hs * 0.25f, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.80f, cy - hs * 0.25f, cx, cy - hs * 0.75f, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.80f, cy + hs * 0.25f, cx, cy + hs * 0.75f, rgb, strokeW, alpha);
            canvas.Line(cx, cy + hs * 0.75f, cx + hs * 0.80f, cy + hs * 0.25f, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::Terminal: {
            canvas.Line(cx - hs * 0.72f, cy - hs * 0.48f, cx - hs * 0.16f, cy, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.16f, cy, cx - hs * 0.72f, cy + hs * 0.48f, rgb, strokeW, alpha);
            canvas.Line(cx + hs * 0.04f, cy + hs * 0.48f, cx + hs * 0.76f, cy + hs * 0.48f, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::VarTag: {
            canvas.Line(cx - hs * 0.50f, cy - hs * 0.60f, cx + hs * 0.50f, cy - hs * 0.60f, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.50f, cy + hs * 0.60f, cx + hs * 0.50f, cy + hs * 0.60f, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.22f, cy - hs * 0.78f, cx - hs * 0.40f, cy + hs * 0.78f, rgb, strokeW, alpha);
            canvas.Line(cx + hs * 0.40f, cy - hs * 0.78f, cx + hs * 0.22f, cy + hs * 0.78f, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::Plus: {
            const float d = hs * 0.75f;
            canvas.Line(cx - d, Snap(cy), cx + d, Snap(cy), rgb, strokeW, alpha);
            canvas.Line(Snap(cx), cy - d, Snap(cx), cy + d, rgb, strokeW, alpha);
            break;
        }
        case UiGlyph::Pause: {
            canvas.Line(cx - hs * 0.35f, cy - hs * 0.62f, cx - hs * 0.35f, cy + hs * 0.62f, rgb, strokeW + 0.4f, alpha);
            canvas.Line(cx + hs * 0.35f, cy - hs * 0.62f, cx + hs * 0.35f, cy + hs * 0.62f, rgb, strokeW + 0.4f, alpha);
            break;
        }
        case UiGlyph::Play: {
            canvas.Line(cx - hs * 0.45f, cy - hs * 0.65f, cx + hs * 0.62f, cy, rgb, strokeW, alpha);
            canvas.Line(cx + hs * 0.62f, cy, cx - hs * 0.45f, cy + hs * 0.65f, rgb, strokeW, alpha);
            canvas.Line(cx - hs * 0.45f, cy + hs * 0.65f, cx - hs * 0.45f, cy - hs * 0.65f, rgb, strokeW, alpha);
            break;
        }
    }
}

// =====================================================================================
//  Formatting, Naming & Filtering Utilities
// =====================================================================================

std::wstring FormatVkDisplayName(uint16_t vk, std::string_view codeStr) noexcept {
    if (vk == 0U && !codeStr.empty()) {
        const uint16_t parsed = mask::rules::CodeStringToVk(codeStr);
        if (parsed != 0U) {
            vk = parsed;
        } else {
            return mask::rules::Utf8ToWide(codeStr);
        }
    }
    const uint16_t k = static_cast<uint16_t>(vk & 0xFFU);
    switch (k) {
        case 0:                         return L"Unbound";
        case mask::core::kVkWheelUp:    return L"Scroll Up";
        case mask::core::kVkWheelDown:  return L"Scroll Down";
        case VK_LBUTTON:                return L"Left Click";
        case VK_RBUTTON:                return L"Right Click";
        case VK_MBUTTON:                return L"Middle Click";
        case VK_XBUTTON1:               return L"Mouse 4";
        case VK_XBUTTON2:               return L"Mouse 5";
        case VK_BACK:                   return L"Backspace";
        case VK_TAB:                    return L"Tab";
        case VK_RETURN:                 return L"Enter";
        case VK_SHIFT:                  return L"Shift";
        case VK_CONTROL:                return L"Ctrl";
        case VK_MENU:                   return L"Alt";
        case VK_PAUSE:                  return L"Pause";
        case VK_CAPITAL:                return L"Caps Lock";
        case VK_ESCAPE:                 return L"Esc";
        case VK_SPACE:                  return L"Space";
        case VK_PRIOR:                  return L"Page Up";
        case VK_NEXT:                   return L"Page Down";
        case VK_END:                    return L"End";
        case VK_HOME:                   return L"Home";
        case VK_LEFT:                   return L"Left";
        case VK_UP:                     return L"Up";
        case VK_RIGHT:                  return L"Right";
        case VK_DOWN:                   return L"Down";
        case VK_SNAPSHOT:               return L"PrtSc";
        case VK_INSERT:                 return L"Insert";
        case VK_DELETE:                 return L"Delete";
        case VK_LWIN:                   return L"L-Win";
        case VK_RWIN:                   return L"R-Win";
        case VK_LSHIFT:                 return L"L-Shift";
        case VK_RSHIFT:                 return L"R-Shift";
        case VK_LCONTROL:               return L"L-Ctrl";
        case VK_RCONTROL:               return L"R-Ctrl";
        case VK_LMENU:                  return L"L-Alt";
        case VK_RMENU:                  return L"R-Alt";
        case VK_OEM_1:                  return L";";
        case VK_OEM_PLUS:               return L"=";
        case VK_OEM_COMMA:              return L",";
        case VK_OEM_MINUS:              return L"-";
        case VK_OEM_PERIOD:             return L".";
        case VK_OEM_2:                  return L"/";
        case VK_OEM_3:                  return L"`";
        case VK_OEM_4:                  return L"[";
        case VK_OEM_5:                  return L"\\";
        case VK_OEM_6:                  return L"]";
        case VK_OEM_7:                  return L"'";
        default: break;
    }
    if ((k >= '0' && k <= '9') || (k >= 'A' && k <= 'Z')) {
        return std::wstring(1U, static_cast<wchar_t>(k));
    }
    wchar_t buf[32]{};
    if (k >= VK_F1 && k <= VK_F24) {
        std::swprintf(buf, std::size(buf), L"F%u", static_cast<unsigned>(k - VK_F1 + 1U));
        return buf;
    }
    if (k >= VK_NUMPAD0 && k <= VK_NUMPAD9) {
        std::swprintf(buf, std::size(buf), L"Num %u", static_cast<unsigned>(k - VK_NUMPAD0));
        return buf;
    }
    if (!codeStr.empty()) {
        return mask::rules::Utf8ToWide(codeStr);
    }
    std::swprintf(buf, std::size(buf), L"VK 0x%02X", static_cast<unsigned>(k));
    return buf;
}

const wchar_t* FormatTriggerModeLabel(mask::rules::TriggerMode mode) noexcept {
    switch (mode) {
        case mask::rules::TriggerMode::Hold:         return L"Hold mode";
        case mask::rules::TriggerMode::Toggle:       return L"Toggle mode";
        case mask::rules::TriggerMode::Tap:          return L"Tap";
        case mask::rules::TriggerMode::DoubleTap:    return L"Double-Tap";
        case mask::rules::TriggerMode::TripleTap:    return L"Triple-Tap";
        case mask::rules::TriggerMode::TapHold:      return L"Tap-Hold";
        case mask::rules::TriggerMode::TapThenHold:  return L"Tap+Hold";
        case mask::rules::TriggerMode::Chord:        return L"Chord";
        case mask::rules::TriggerMode::Socd:         return L"SOCD";
        case mask::rules::TriggerMode::AlwaysActive: return L"Always Active";
        default:                                     return L"Hold mode";
    }
}

const wchar_t* FormatCategoryLabel(mask::rules::CategoryHint cat) noexcept {
    switch (cat) {
        case mask::rules::CategoryHint::Remap:    return L"Remap";
        case mask::rules::CategoryHint::Macro:    return L"Macro";
        case mask::rules::CategoryHint::Trigger:  return L"Trigger";
        case mask::rules::CategoryHint::Sequence: return L"Sequence";
        case mask::rules::CategoryHint::Auto:
        default:                                  return L"Auto";
    }
}

std::wstring FormatLayerLabel(const mask::rules::RuleProfile* profile, uint8_t layerId) noexcept {
    if (profile != nullptr) {
        if (const auto* layer = profile->FindLayer(layerId)) {
            if (!layer->name.empty()) {
                wchar_t buf[64]{};
                const std::wstring wname = mask::rules::Utf8ToWide(layer->name);
                std::swprintf(buf, std::size(buf), L"L%u %ls", static_cast<unsigned>(layerId), wname.c_str());
                return buf;
            }
        }
    }
    wchar_t buf[24]{};
    std::swprintf(buf, std::size(buf), layerId == 0U ? L"L0 Base" : L"Layer %u", static_cast<unsigned>(layerId));
    return buf;
}

std::wstring ResolveDeviceLabel(const UiFrameState& state, std::string_view deviceId) noexcept {
    if (deviceId.empty() || deviceId == "any") {
        return L"Any Device";
    }
    if (state.workspace != nullptr) {
        const std::string resolved = state.workspace->ResolveDeviceDisplayName(deviceId, 0U, 0U);
        if (!resolved.empty() && resolved != deviceId) {
            return mask::rules::Utf8ToWide(resolved);
        }
    }
    if (state.physicalDevices != nullptr) {
        for (size_t i = 0U; i < state.physicalDeviceCount; ++i) {
            const auto& dev = state.physicalDevices[i];
            if (deviceId == std::string_view(dev.deviceIdHex)) {
                if (dev.nickname[0] != L'\0') return dev.nickname;
                if (dev.displayName[0] != L'\0') return dev.displayName;
            }
        }
    }
    if (deviceId.size() > 14U) {
        return mask::rules::Utf8ToWide(deviceId.substr(0U, 12U)) + L"\u2026";
    }
    return mask::rules::Utf8ToWide(deviceId);
}

void FormatCompactMs(double ms, wchar_t* buf, size_t cap) noexcept {
    if (buf == nullptr || cap == 0U) return;
    if (ms <= 0.0) {
        std::swprintf(buf, cap, L"0ms");
    } else if (ms < 1.0) {
        std::swprintf(buf, cap, L"%.2fms", ms);
    } else if (ms < 10.0) {
        std::swprintf(buf, cap, L"%.1fms", ms);
    } else {
        std::swprintf(buf, cap, L"%.0fms", ms);
    }
}

void FormatCompactCps(double cps, wchar_t* buf, size_t cap) noexcept {
    if (buf == nullptr || cap == 0U) return;
    if (cps <= 0.0) {
        std::swprintf(buf, cap, L"Max CPS");
    } else if (cps >= 100.0) {
        std::swprintf(buf, cap, L"%.0f CPS", cps);
    } else if (cps >= 10.0) {
        std::swprintf(buf, cap, L"%.1f CPS", cps);
    } else {
        std::swprintf(buf, cap, L"%.2f CPS", cps);
    }
}

bool DoesRuleMatchFilter(const mask::rules::RuleChain& rule, const UiFrameState& state) noexcept {
    if (state.filterEnabledOnly && !rule.enabled) {
        return false;
    }

    if (state.filterCategory != RuleCategoryFilter::All) {
        const auto cat = rule.EffectiveCategory();
        switch (state.filterCategory) {
            case RuleCategoryFilter::Remaps:    if (cat != mask::rules::CategoryHint::Remap) return false; break;
            case RuleCategoryFilter::Macros:    if (cat != mask::rules::CategoryHint::Macro) return false; break;
            case RuleCategoryFilter::Triggers:  if (cat != mask::rules::CategoryHint::Trigger) return false; break;
            case RuleCategoryFilter::Sequences: if (cat != mask::rules::CategoryHint::Sequence) return false; break;
            case RuleCategoryFilter::All:
            default: break;
        }
    }

    if (state.layerFilterIdx >= 0 && state.layerFilterIdx <= 31) {
        const uint32_t bit = 1U << static_cast<uint32_t>(state.layerFilterIdx);
        if ((rule.settings.layerGateMask & bit) == 0U) {
            return false;
        }
    }

    if (!state.filterDeviceId.empty() && state.filterDeviceId != "any") {
        if (rule.settings.deviceId != state.filterDeviceId) {
            return false;
        }
    }

    if (!state.searchQuery.empty()) {
        const std::wstring wName = mask::rules::Utf8ToWide(rule.name);
        if (ContainsCaseInsensitive(wName, state.searchQuery)) {
            return true;
        }
        const std::wstring wTrig = FormatVkDisplayName(rule.trigger.vkCode, rule.trigger.codeStr);
        if (ContainsCaseInsensitive(wTrig, state.searchQuery)) {
            return true;
        }
        const std::wstring wMode = FormatTriggerModeLabel(rule.trigger.mode);
        if (ContainsCaseInsensitive(wMode, state.searchQuery)) {
            return true;
        }
        const std::wstring wCat = FormatCategoryLabel(rule.EffectiveCategory());
        if (ContainsCaseInsensitive(wCat, state.searchQuery)) {
            return true;
        }
        for (const auto& act : rule.actions) {
            using K = mask::rules::ActionNodeKind;
            if (act.kind == K::KeyAction &&
                ContainsCaseInsensitive(FormatVkDisplayName(act.keyAction.vkCode, act.keyAction.codeStr), state.searchQuery)) {
                return true;
            }
            if (act.kind == K::RepeatOutput &&
                ContainsCaseInsensitive(FormatVkDisplayName(act.repeatOutput.vkCode, act.repeatOutput.codeStr), state.searchQuery)) {
                return true;
            }
            if ((act.kind == K::LaunchProgram || act.kind == K::RunCommand) &&
                ContainsCaseInsensitive(mask::rules::Utf8ToWide(act.command.commandText), state.searchQuery)) {
                return true;
            }
            if (act.kind == K::SetVar &&
                ContainsCaseInsensitive(mask::rules::Utf8ToWide(act.setVar.name), state.searchQuery)) {
                return true;
            }
        }
        return false;
    }

    return true;
}

std::vector<int32_t> BuildDisplayRuleOrder(
    const mask::rules::RuleProfile& profile,
    const UiFrameState& state
) noexcept {
    std::vector<int32_t> order;
    order.reserve(profile.rules.size());
    for (size_t i = 0U; i < profile.rules.size(); ++i) {
        if (DoesRuleMatchFilter(profile.rules[i], state)) {
            order.push_back(static_cast<int32_t>(i));
        }
    }

    std::stable_sort(order.begin(), order.end(), [&](int32_t ia, int32_t ib) noexcept {
        const auto& a = profile.rules[static_cast<size_t>(ia)];
        const auto& b = profile.rules[static_cast<size_t>(ib)];
        if (a.pinned != b.pinned) {
            return a.pinned && !b.pinned;
        }
        switch (state.sortOrder) {
            case RuleSortOrder::ActiveFirst:
                if (a.enabled != b.enabled) return a.enabled && !b.enabled;
                break;
            case RuleSortOrder::Name: {
                const int cmp = CompareCaseInsensitive(a.name, b.name);
                if (cmp != 0) return cmp < 0;
                break;
            }
            case RuleSortOrder::Category: {
                const auto ca = static_cast<uint8_t>(a.EffectiveCategory());
                const auto cb = static_cast<uint8_t>(b.EffectiveCategory());
                if (ca != cb) return ca < cb;
                break;
            }
            case RuleSortOrder::Priority:
            default: {
                const auto pa = static_cast<uint8_t>(a.settings.priority);
                const auto pb = static_cast<uint8_t>(b.settings.priority);
                if (pa != pb) return pa > pb;
                break;
            }
        }
        return ia < ib;
    });

    return order;
}

// =====================================================================================
//  UiRenderer Lifecycle & Queries
// =====================================================================================

bool UiRenderer::Initialize(HWND hwnd) noexcept {
    hwnd_ = hwnd;
    if (!gpu_.Initialize(hwnd)) {
        return false;
    }
    dpi_ = gpu_.Dpi();
    if (dpi_ <= 0.0f) dpi_ = 96.0f;
    if (hwnd != nullptr && IsWindow(hwnd)) {
        RECT rc{};
        if (GetClientRect(hwnd, &rc)) {
            pixelW_ = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
            pixelH_ = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));
        }
    }
    hitRegions_.reserve(512U);
    return true;
}

void UiRenderer::Shutdown() noexcept {
    gpu_.Shutdown();
    hwnd_ = nullptr;
}

void UiRenderer::Resize(UINT pixelW, UINT pixelH) noexcept {
    if (pixelW > 0U && pixelH > 0U) {
        pixelW_ = pixelW;
        pixelH_ = pixelH;
        gpu_.Resize(pixelW, pixelH);
    }
}

void UiRenderer::OnResize(UINT widthPx, UINT heightPx) noexcept {
    Resize(widthPx, heightPx);
}

void UiRenderer::SetDpi(float dpi) noexcept {
    dpi_ = (dpi >= 48.0f && dpi <= 480.0f) ? dpi : 96.0f;
    gpu_.SetDpi(dpi_);
}

void UiRenderer::OnDpiChanged(UINT dpi) noexcept {
    SetDpi(static_cast<float>(dpi));
}

void UiRenderer::SetUiScale(float uiScale) noexcept {
    gpu_.SetUiScale(uiScale);
}

void UiRenderer::SetShaderQuality(uint8_t quality) noexcept {
    gpu_.SetShaderQuality(quality);
}

void UiRenderer::TrimGpu() noexcept {
    gpu_.TrimGpu();
}

void UiRenderer::Discard() noexcept {
    gpu_.Shutdown();
}

UiAction UiRenderer::HitTest(float dipX, float dipY) const noexcept {
    if (const UiHitRegion* hr = HitTestRegion(dipX, dipY)) {
        return hr->action;
    }
    return UiAction{};
}

UiAction UiRenderer::HitTestPx(int xPx, int yPx) const noexcept {
    const float s = std::max(0.1f, Scale());
    return HitTest(static_cast<float>(xPx) / s, static_cast<float>(yPx) / s);
}

const UiHitRegion* UiRenderer::HitTestRegion(float dipX, float dipY) const noexcept {
    for (auto it = hitRegions_.rbegin(); it != hitRegions_.rend(); ++it) {
        if (PointInRect(dipX, dipY, it->rect)) {
            return &(*it);
        }
    }
    return nullptr;
}

const UiHitRegion* UiRenderer::HitTestRegionPx(int xPx, int yPx) const noexcept {
    const float s = std::max(0.1f, Scale());
    return HitTestRegion(static_cast<float>(xPx) / s, static_cast<float>(yPx) / s);
}

bool UiRenderer::PointInCanvas(float dipX, float dipY) const noexcept {
    return PointInRect(dipX, dipY, canvasRect_);
}

bool UiRenderer::PointInInspector(float dipX, float dipY) const noexcept {
    return (inspectorRect_.bottom > inspectorRect_.top + 4.0f) && PointInRect(dipX, dipY, inspectorRect_);
}

int32_t UiRenderer::ActionRailRuleAt(float dipX, float dipY) const noexcept {
    for (size_t i = 0U; i < canvasMetrics_.actionRailRects.size(); ++i) {
        if (PointInRect(dipX, dipY, canvasMetrics_.actionRailRects[i])) {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

float UiRenderer::CanvasViewHeight() const noexcept {
    return std::max(100.0f, canvasRect_.bottom - canvasRect_.top);
}

float UiRenderer::ActionRailMaxScroll(int32_t ruleIdx) const noexcept {
    if (ruleIdx < 0 || static_cast<size_t>(ruleIdx) >= canvasMetrics_.actionRailMaxScroll.size()) {
        return 0.0f;
    }
    return canvasMetrics_.actionRailMaxScroll[static_cast<size_t>(ruleIdx)];
}

bool UiRenderer::IsCaptionDragZone(float dipX, float dipY) const noexcept {
    if (!PointInRect(dipX, dipY, topBarRect_)) {
        return false;
    }
    const UiHitRegion* hr = HitTestRegion(dipX, dipY);
    return hr != nullptr && hr->role == HitRole::CaptionDrag;
}

bool UiRenderer::GetRuleCardRect(int32_t ruleIdx, D2D1_RECT_F& outRect) const noexcept {
    if (ruleIdx < 0 || static_cast<size_t>(ruleIdx) >= canvasMetrics_.ruleCardRects.size()) {
        return false;
    }
    outRect = canvasMetrics_.ruleCardRects[static_cast<size_t>(ruleIdx)];
    return outRect.bottom > outRect.top && outRect.right > outRect.left;
}

bool UiRenderer::GetActionNodeRect(int32_t ruleIdx, int32_t actionIdx, D2D1_RECT_F& outRect) const noexcept {
    if (ruleIdx < 0 || actionIdx < 0 ||
        static_cast<size_t>(ruleIdx) >= canvasMetrics_.actionNodeRects.size()) {
        return false;
    }
    const auto& row = canvasMetrics_.actionNodeRects[static_cast<size_t>(ruleIdx)];
    if (static_cast<size_t>(actionIdx) >= row.size()) {
        return false;
    }
    outRect = row[static_cast<size_t>(actionIdx)];
    return outRect.bottom > outRect.top && outRect.right > outRect.left;
}

bool UiRenderer::GetActionRailScrollbarRect(int32_t ruleIdx, D2D1_RECT_F& outRect) const noexcept {
    if (ruleIdx < 0 || static_cast<size_t>(ruleIdx) >= canvasMetrics_.actionRailScrollbarRects.size()) {
        outRect = D2D1_RECT_F{};
        return false;
    }
    outRect = canvasMetrics_.actionRailScrollbarRects[static_cast<size_t>(ruleIdx)];
    return outRect.right > outRect.left && outRect.bottom > outRect.top;
}

float UiRenderer::ActionRailViewportWidth(int32_t ruleIdx) const noexcept {
    if (ruleIdx < 0 || static_cast<size_t>(ruleIdx) >= canvasMetrics_.actionRailViewportW.size()) {
        return 0.0f;
    }
    return canvasMetrics_.actionRailViewportW[static_cast<size_t>(ruleIdx)];
}

float UiRenderer::ActionRailContentWidth(int32_t ruleIdx) const noexcept {
    if (ruleIdx < 0 || static_cast<size_t>(ruleIdx) >= canvasMetrics_.actionRailContentW.size()) {
        return 0.0f;
    }
    return canvasMetrics_.actionRailContentW[static_cast<size_t>(ruleIdx)];
}

// =====================================================================================
//  Main Frame Render Pipeline (4 Horizontal Bands + Sliding Inspector + Overlays)
// =====================================================================================

void UiRenderer::Render(const UiFrameState& state, mask::ui::UiAnimator& anim) noexcept {
    if (hwnd_ == nullptr) {
        return;
    }

    RECT rc{};
    UINT pw = (state.windowPixelW > 0U) ? state.windowPixelW : pixelW_;
    UINT ph = (state.windowPixelH > 0U) ? state.windowPixelH : pixelH_;
    if (IsWindow(hwnd_) && GetClientRect(hwnd_, &rc)) {
        pw = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
        ph = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));
    }
    pixelW_ = std::max<UINT>(1U, pw);
    pixelH_ = std::max<UINT>(1U, ph);

    int shaderQ = -1;
    if (state.settings != nullptr) {
        gpu_.SetUiScale(static_cast<float>(state.settings->uiScalePct) / 100.0f);
        gpu_.SetShaderQuality(state.settings->shaderQuality);
        shaderQ = static_cast<int>(state.settings->shaderQuality);
    }
    if (state.windowDpi >= 48.0f && state.windowDpi <= 480.0f) {
        dpi_ = state.windowDpi;
        gpu_.SetDpi(dpi_);
    }

    const auto pal = mask::ui::GetAccentPalette(state.AccentPreset());
    if (!gpu_.BeginFrame(hwnd_, pixelW_, pixelH_, dpi_, state.windowFocused,
                         anim.ambientPhase, state.cursorX, state.cursorY,
                         state.cursorInside, pal.signal, pal.signalHi, shaderQ)) {
        return;
    }

    hitRegions_.clear();
    canvasMetrics_ = RuleCanvasMetrics{};

    const D2D1_SIZE_F logical = gpu_.LogicalSize();
    const float W = logical.width;
    const float H = logical.height;

    const float openAlpha = anim.AppOpenAlpha();
    const float openY     = anim.AppOpenOffsetY(12.0f);
    if (openY > 0.05f) {
        gpu_.SetTransform(D2D1::Matrix3x2F::Translation(0.0f, openY));
    } else {
        gpu_.ResetTransform();
    }

    // 4-Band Vertical Geometry
    const float topY    = 0.0f;
    const float band2Y  = topY + UiTheme::TopBarHeightPx;
    const float band2B  = band2Y + UiTheme::FilterStripHeightPx;
    const float footerT = std::max(band2B + 120.0f, H - UiTheme::FooterHeightPx);

    anim.SetInspectorOpen(state.inspectorOpen, UiTheme::InspectorDefaultPx, false);
    const float inspH   = std::clamp(anim.InspectorHeight(), 0.0f, std::max(0.0f, footerT - band2B - 80.0f));
    const float inspTop = footerT - inspH;

    topBarRect_      = Rc(0.0f, topY, W, band2Y);
    filterStripRect_ = Rc(0.0f, band2Y, W, band2B);
    canvasRect_      = Rc(UiTheme::OuterMarginPx, band2B + 4.0f, W - UiTheme::OuterMarginPx, inspTop - 6.0f);
    inspectorRect_   = Rc(UiTheme::OuterMarginPx, inspTop, W - UiTheme::OuterMarginPx, footerT - 2.0f);
    footerRect_      = Rc(0.0f, footerT, W, H);

    // Band 1: Top Command Bar (50 px)
    DrawTopCommandBar(state, anim, topBarRect_);

    // Band 2: Filter & Action Strip (44 px)
    DrawFilterStrip(state, anim, filterStripRect_);

    // Band 3: Main Rule Canvas (Flex 100%)
    if (state.ruleViewMode == RuleViewMode::KeymapGrid) {
        RenderKeymapGrid(gpu_, state, anim, hitRegions_, canvasRect_);
    } else {
        RenderRuleChainCanvas(gpu_, state, anim, hitRegions_, canvasRect_, canvasMetrics_);
    }

    // Band 4: Sliding Live Event Inspector Drawer (0 -> 200 px) + Telemetry Footer (36 px)
    if (inspH > 2.0f) {
        DrawInspectorDrawer(state, anim, inspectorRect_, anim.InspectorAlpha());
    }
    DrawTelemetryFooter(state, anim, footerRect_);

    // Status Toast (above footer / inspector)
    DrawStatusToast(state, anim, W, inspTop);

    gpu_.ResetTransform();

    if (openAlpha < 0.995f) {
        gpu_.FillRoundRect(Rc(0.0f, 0.0f, W, H), 0.0f, UiTheme::VoidBg, (1.0f - openAlpha) * 0.85f);
    }

    // Z-Order Overlays: Settings Modal, then Popovers/Context Menus, then Click Ripples
    if (state.settingsOpen || anim.settingsOpen.value > 0.005f) {
        RenderSettingsModal(gpu_, state, anim, hitRegions_, W, H);
    }

    if (state.activePopover != PopoverKind::None || anim.PopoverAlpha() > 0.005f) {
        RenderPopoversAndMenus(gpu_, state, anim, hitRegions_, W, H);
    }

    gpu_.DrawClickRipples(anim.clickRipples);
    (void)gpu_.EndFrame(true);
}

// =====================================================================================
//  Band 1: Top Command Bar (50 px)
// =====================================================================================

void UiRenderer::DrawTopCommandBar(
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    const D2D1_RECT_F& r
) noexcept {
    // Subtle dark obsidian header glass strip + crisp bottom divider
    gpu_.FillLinearRect(r, 0.0f, UiTheme::VoidBg, 0.78f, UiTheme::GlassRgb, 0.56f, false);
    gpu_.Line(r.left, Snap(r.bottom - 0.5f), r.right, Snap(r.bottom - 0.5f), 0xFFFFFFU, 1.0f, 0.06f);

    // Base HTCAPTION drag zone (overridden by interactive buttons pushed after)
    PushHit(gpu_, hitRegions_, r, UiAction{}, false, true, HitRole::CaptionDrag);

    const auto pal = mask::ui::GetAccentPalette(state.AccentPreset());
    const float cy = (r.top + r.bottom) * 0.5f;
    float lx = r.left + UiTheme::OuterMarginPx;

    // 1. Custom Vector Mask Shield Logo + Wordmark
    DrawMaskShieldLogo(gpu_, lx, cy - 14.0f, 28.0f, pal.signal, pal.signalHi);
    lx += 34.0f;
    gpu_.Text(L"MASK", gpu_.fHeading, RcW(lx, r.top, 64.0f, r.bottom - r.top), UiTheme::Ice);
    lx += 64.0f;

    // 2. Profile Switcher Pill: "Profile: <ActiveName/Exe> ▾"
    std::wstring profileDisplay = L"Global Base";
    if (const auto* prof = state.ActiveProfilePtr()) {
        if (prof->autoSwitch.enabled && !prof->autoSwitch.matchExe.empty()) {
            profileDisplay = mask::rules::Utf8ToWide(prof->autoSwitch.matchExe);
        } else if (!prof->name.empty()) {
            profileDisplay = mask::rules::Utf8ToWide(prof->name);
        }
    }
    const std::wstring profileLabel = L"Profile: " + TruncateToFit(gpu_, profileDisplay, gpu_.fBodyStrong, 150.0f);
    const float profTextW = gpu_.MeasureWidth(profileLabel.c_str(), gpu_.fBodyStrong);
    const float profW = std::clamp(profTextW + 52.0f, 126.0f, 240.0f);
    const D2D1_RECT_F profRect = RcW(lx, cy - 15.0f, profW, 30.0f);
    const UiAction profAct{ ActionKind::OpenProfilePopover };
    const bool profHov = state.IsHovered(profAct) || state.activePopover == PopoverKind::ProfilePicker;
    gpu_.FillGlassPanel(profRect, 7.0f, UiTheme::GlassRgb, 0.78f, 0.28f, profHov);
    DrawUiGlyph(gpu_, UiGlyph::ShieldBadge, RcW(profRect.left + 8.0f, cy - 7.0f, 14.0f, 14.0f),
                UiTheme::Crimson, 0.92f, 1.35f);
    gpu_.Text(profileLabel.c_str(), gpu_.fBodyStrong,
              Rc(profRect.left + 26.0f, profRect.top, profRect.right - 22.0f, profRect.bottom),
              UiTheme::Ice);
    DrawUiGlyph(gpu_, UiGlyph::ChevronDown, RcW(profRect.right - 20.0f, cy - 6.0f, 12.0f, 12.0f),
                UiTheme::Muted, 0.90f, 1.3f);
    PushHit(gpu_, hitRegions_, profRect, profAct, true, false, HitRole::Action);
    lx += profW + 8.0f;

    // 3. Settings Gear (⚙)
    const D2D1_RECT_F gearRect = RcW(lx, cy - 15.0f, 30.0f, 30.0f);
    const UiAction gearAct{ ActionKind::ToggleSettings };
    const bool gearHov = state.IsHovered(gearAct) || state.settingsOpen;
    gpu_.FillGlassPanel(gearRect, 7.0f, UiTheme::GlassRgb, state.settingsOpen ? 0.88f : 0.65f, 0.22f, gearHov);
    DrawUiGlyph(gpu_, UiGlyph::Gear, RcW(gearRect.left + 7.0f, cy - 8.0f, 16.0f, 16.0f),
                state.settingsOpen ? pal.signalHi : (gearHov ? UiTheme::Ice : UiTheme::Muted), 0.95f, 1.4f);
    PushHit(gpu_, hitRegions_, gearRect, gearAct, true, false, HitRole::Action);
    lx += 38.0f;

    // 4. Master Engine Toggle Switch
    const UiAction pauseAct{ ActionKind::TogglePause };
    const uint64_t masterKey = mask::ui::HashEntityKey(mask::ui::AnimEntityCategory::Button, 1ULL, 0U);
    DrawGlassToggle(gpu_, lx, cy - 10.0f, !state.enginePaused, pauseAct, masterKey, state, anim, hitRegions_,
                    !state.enginePaused, 1.0f);
    lx += 44.0f;

    if (state.safeStopReason != 0U) {
        const wchar_t* stopTxt = (state.safeStopReason == static_cast<uint8_t>(mask::core::SafeStopReason::PanicChord))
            ? L"PANIC STOP" : L"WATCHDOG STOP";
        const float sw = gpu_.MeasureWidth(stopTxt, gpu_.fMini) + 16.0f;
        const D2D1_RECT_F stopR = RcW(lx, cy - 11.0f, sw, 22.0f);
        gpu_.FillRoundRect(stopR, 11.0f, UiTheme::Crimson, 0.20f);
        gpu_.StrokeRoundRect(stopR, 11.0f, UiTheme::Crimson, 1.0f, 0.85f);
        gpu_.Text(stopTxt, gpu_.fMini, stopR, UiTheme::Crimson, DWRITE_TEXT_ALIGNMENT_CENTER);
        lx += sw + 6.0f;
    }

    // ---- Right Side (Right-to-Left layout) ----
    float rx = r.right - UiTheme::OuterMarginPx;

    // Caption Close (✕) & Minimize-to-Tray (—)
    closeBtnRect_ = Rc(rx - 30.0f, cy - 14.0f, rx, cy + 14.0f);
    const bool closeHov = state.IsRoleHovered(HitRole::CaptionClose);
    if (closeHov) {
        gpu_.FillRoundRect(closeBtnRect_, 6.0f, UiTheme::Crimson, 0.28f);
        gpu_.StrokeRoundRect(closeBtnRect_, 6.0f, UiTheme::Crimson, 1.0f, 0.72f);
    }
    DrawUiGlyph(gpu_, UiGlyph::Close, RcW(closeBtnRect_.left + 8.0f, cy - 7.0f, 14.0f, 14.0f),
                closeHov ? UiTheme::White : UiTheme::Muted, 0.92f, 1.4f);
    PushHit(gpu_, hitRegions_, closeBtnRect_, UiAction{}, true, false, HitRole::CaptionClose);
    rx -= 34.0f;

    minBtnRect_ = Rc(rx - 30.0f, cy - 14.0f, rx, cy + 14.0f);
    const bool minHov = state.IsRoleHovered(HitRole::CaptionMinimize);
    if (minHov) {
        gpu_.FillRoundRect(minBtnRect_, 6.0f, UiTheme::Raised, 0.80f);
        gpu_.StrokeRoundRect(minBtnRect_, 6.0f, UiTheme::SubtleHi, 1.0f, 0.60f);
    }
    DrawUiGlyph(gpu_, UiGlyph::Minimize, RcW(minBtnRect_.left + 8.0f, cy - 7.0f, 14.0f, 14.0f),
                minHov ? UiTheme::Ice : UiTheme::Muted, 0.92f, 1.4f);
    PushHit(gpu_, hitRegions_, minBtnRect_, UiAction{}, true, false, HitRole::CaptionMinimize);
    rx -= 38.0f;

    // Sort / Filter Icon Button (≡)
    const D2D1_RECT_F sortRect = Rc(rx - 30.0f, cy - 15.0f, rx, cy + 15.0f);
    const UiAction sortAct{ ActionKind::FilterCategory, -1, 0 };
    const bool sortOpen = (state.activePopover == PopoverKind::SortFilter) ||
                          (state.sortOrder != RuleSortOrder::Priority) ||
                          state.filterEnabledOnly;
    const bool sortHov = state.IsRoleHovered(HitRole::OpenSortFilterPopover, sortAct) || sortOpen;
    gpu_.FillGlassPanel(sortRect, 7.0f, UiTheme::GlassRgb, sortOpen ? 0.88f : 0.70f, 0.24f, sortHov);
    DrawUiGlyph(gpu_, UiGlyph::SortBars, RcW(sortRect.left + 7.0f, cy - 8.0f, 16.0f, 16.0f),
                sortOpen ? pal.signalHi : (sortHov ? UiTheme::Ice : UiTheme::Muted), 0.95f, 1.5f);
    PushHit(gpu_, hitRegions_, sortRect, sortAct, true, false, HitRole::OpenSortFilterPopover);
    rx -= 36.0f;

    // Global Search Input (Ctrl+F)
    const float searchW = std::clamp((rx - lx) * 0.34f, 130.0f, 196.0f);
    const D2D1_RECT_F searchRect = Rc(rx - searchW, cy - 15.0f, rx, cy + 15.0f);
    const UiAction searchAct{ ActionKind::SearchFocus, 0, 0 };
    const bool searchHov = state.IsHovered(searchAct) || state.searchFocused;
    gpu_.FillRoundRect(searchRect, 7.0f, UiTheme::Inset, 0.85f);
    gpu_.StrokeRoundRect(searchRect, 7.0f,
                         state.searchFocused ? pal.signal : (searchHov ? UiTheme::SubtleHi : UiTheme::SlateLine),
                         state.searchFocused ? 1.4f : 1.0f, 0.85f);
    DrawUiGlyph(gpu_, UiGlyph::Search, RcW(searchRect.left + 8.0f, cy - 6.5f, 13.0f, 13.0f),
                state.searchFocused ? pal.signalHi : UiTheme::Muted, 0.90f, 1.3f);

    const bool hasQuery = !state.searchQuery.empty();
    const float textRightPad = hasQuery ? 24.0f : 8.0f;
    const D2D1_RECT_F sTextRect = Rc(searchRect.left + 25.0f, searchRect.top, searchRect.right - textRightPad, searchRect.bottom);
    if (hasQuery || state.searchFocused) {
        const std::wstring shown = TruncateToFit(gpu_, state.searchQuery, gpu_.fSmall,
                                                 sTextRect.right - sTextRect.left - 4.0f);
        gpu_.Text(shown.c_str(), gpu_.fSmall, sTextRect, UiTheme::Ice);
        if (state.searchFocused) {
            const float tw = gpu_.MeasureWidth(shown.c_str(), gpu_.fSmall);
            const float caretX = Snap(std::min(sTextRect.right - 2.0f, sTextRect.left + tw + 1.0f));
            gpu_.Line(caretX, searchRect.top + 6.0f, caretX, searchRect.bottom - 6.0f, pal.signalHi, 1.5f);
        }
    } else {
        gpu_.Text(L"Search / Filter", gpu_.fSmall, sTextRect, UiTheme::Faint);
        if (searchW >= 166.0f) {
            gpu_.Text(L"Ctrl+F", gpu_.fMini, Rc(searchRect.right - 44.0f, searchRect.top, searchRect.right - 7.0f, searchRect.bottom),
                      UiTheme::Faint, DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
    }
    PushHit(gpu_, hitRegions_, searchRect, searchAct, true, false, HitRole::Action);
    if (hasQuery) {
        const D2D1_RECT_F clrRect = Rc(searchRect.right - 22.0f, cy - 10.0f, searchRect.right - 4.0f, cy + 10.0f);
        const UiAction clrAct{ ActionKind::SearchClear, 0, 0 };
        DrawUiGlyph(gpu_, UiGlyph::Cross, RcW(clrRect.left + 4.0f, cy - 5.0f, 10.0f, 10.0f),
                    state.IsHovered(clrAct) ? UiTheme::Ice : UiTheme::Muted, 0.90f, 1.3f);
        PushHit(gpu_, hitRegions_, clrRect, clrAct, true, false, HitRole::Action);
    }
    rx -= searchW + 10.0f;

    // Single Unified Admin / HID Status Pill (ZERO duplicate bottom admin text)
    if (rx - lx >= 100.0f) {
        const wchar_t* hidLabel = L"Elevate for HID";
        UINT32 pillRgb   = UiTheme::Amber;
        UINT32 iconRgb   = UiTheme::Amber;
        UiGlyph glyph    = UiGlyph::Warning;
        UiAction hidAct{ ActionKind::OutputAction, 0, 0 };

        if (state.isElevated && state.umdf2Live) {
            hidLabel = L"ADMIN / HID";
            pillRgb  = UiTheme::Amber;
            iconRgb  = UiTheme::Emerald;
            glyph    = UiGlyph::Check;
            hidAct   = UiAction{ ActionKind::OpenHardwareTab, 4, 0 };
        } else if (state.isElevated && !state.umdf2Installed) {
            hidLabel = L"Install HID Driver";
            pillRgb  = UiTheme::Amber;
            iconRgb  = UiTheme::Amber;
            glyph    = UiGlyph::Warning;
            hidAct   = UiAction{ ActionKind::OutputAction, 1, 0 };
        } else if (state.isElevated && !state.umdf2Live) {
            hidLabel = L"HID Offline";
            pillRgb  = UiTheme::Crimson;
            iconRgb  = UiTheme::Crimson;
            glyph    = UiGlyph::Warning;
            hidAct   = UiAction{ ActionKind::OutputAction, 2, 0 };
        }

        const float pillW = std::ceil(gpu_.MeasureWidth(hidLabel, gpu_.fSmall)) + 38.0f;
        const D2D1_RECT_F hidRect = Rc(rx - pillW, cy - 14.0f, rx, cy + 14.0f);
        const bool hov = state.IsHovered(hidAct);
        gpu_.FillRoundRect(hidRect, 6.0f, pillRgb, hov ? 0.24f : 0.15f);
        gpu_.StrokeRoundRect(hidRect, 6.0f, pillRgb, 1.15f, hov ? 0.95f : 0.78f);
        DrawUiGlyph(gpu_, glyph, RcW(hidRect.left + 8.0f, cy - 6.0f, 12.0f, 12.0f), iconRgb, 0.96f, 1.5f);
        gpu_.Text(hidLabel, gpu_.fSmall,
                  Rc(hidRect.left + 24.0f, hidRect.top, hidRect.right - 8.0f, hidRect.bottom),
                  pillRgb);
        PushHit(gpu_, hitRegions_, hidRect, hidAct, true, false, HitRole::Action);
    }
}

// =====================================================================================
//  Band 2: Filter & Action Strip (44 px)
// =====================================================================================

void UiRenderer::DrawFilterStrip(
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    const D2D1_RECT_F& r
) noexcept {
    const auto pal = mask::ui::GetAccentPalette(state.AccentPreset());
    const float cy = (r.top + r.bottom) * 0.5f;
    float lx = r.left + UiTheme::OuterMarginPx;

    // Segmented Category Pills: All, Remaps, Macros, Triggers, Sequences
    struct CatTab {
        RuleCategoryFilter cat;
        const wchar_t*     label;
    };
    static constexpr CatTab kCats[5] = {
        { RuleCategoryFilter::All,       L"All"       },
        { RuleCategoryFilter::Remaps,    L"Remaps"    },
        { RuleCategoryFilter::Macros,    L"Macros"    },
        { RuleCategoryFilter::Triggers,  L"Triggers"  },
        { RuleCategoryFilter::Sequences, L"Sequences" },
    };

    for (int i = 0; i < 5; ++i) {
        const float w = std::ceil(gpu_.MeasureWidth(kCats[i].label, gpu_.fSmall)) + 26.0f;
        const D2D1_RECT_F pillR = RcW(lx, cy - 14.0f, w, 28.0f);
        const bool active = (state.filterCategory == kCats[i].cat);
        const UiAction act{ ActionKind::FilterCategory, i, 0 };
        DrawGlassButton(gpu_, pillR, kCats[i].label, act,
                        active ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                        state, anim, hitRegions_, gpu_.fSmall);
        lx += w + 7.0f;
    }

    lx += 4.0f;

    // Layer: All ▾ dropdown
    const auto* prof = state.ActiveProfilePtr();
    std::wstring layerText = L"Layer: All";
    if (state.layerFilterIdx >= 0 && state.layerFilterIdx <= 31) {
        layerText = L"Layer: " + FormatLayerLabel(prof, static_cast<uint8_t>(state.layerFilterIdx));
    }
    const float layerW = std::clamp(gpu_.MeasureWidth(layerText.c_str(), gpu_.fSmall) + 34.0f, 96.0f, 170.0f);
    const D2D1_RECT_F layerRect = RcW(lx, cy - 14.0f, layerW, 28.0f);
    const UiAction layerAct{ ActionKind::FilterLayer, -1, 0 };
    const bool layerActive = (state.layerFilterIdx >= 0) || (state.activePopover == PopoverKind::LayerFilter);
    const bool layerHov = state.IsHovered(layerAct) || layerActive;
    gpu_.FillGlassPanel(layerRect, 14.0f, UiTheme::GlassRgb, layerActive ? 0.84f : 0.70f, 0.24f, layerHov);
    if (layerActive) {
        gpu_.StrokeRoundRect(layerRect, 14.0f, pal.signal, 1.0f, 0.78f);
    }
    gpu_.Text(layerText.c_str(), gpu_.fSmall,
              Rc(layerRect.left + 12.0f, layerRect.top, layerRect.right - 22.0f, layerRect.bottom),
              layerActive ? UiTheme::Ice : UiTheme::Muted);
    DrawUiGlyph(gpu_, UiGlyph::ChevronDown, RcW(layerRect.right - 18.0f, cy - 5.5f, 11.0f, 11.0f),
                UiTheme::Muted, 0.90f, 1.3f);
    PushHit(gpu_, hitRegions_, layerRect, layerAct, true, false, HitRole::Action);
    lx += layerW + 10.0f;

    // Chains | Keymap Grid Segmented View Toggle Pill
    const float chainsW = std::ceil(gpu_.MeasureWidth(L"Chains", gpu_.fSmall)) + 22.0f;
    const float gridW   = std::ceil(gpu_.MeasureWidth(L"Keymap Grid", gpu_.fSmall)) + 24.0f;
    const float totalToggleW = chainsW + gridW;
    const D2D1_RECT_F toggleShell = RcW(lx, cy - 14.0f, totalToggleW, 28.0f);
    const bool remapsHighlight = (state.filterCategory == RuleCategoryFilter::Remaps);
    gpu_.FillRoundRect(toggleShell, 14.0f, UiTheme::Inset, 0.86f);
    gpu_.StrokeRoundRect(toggleShell, 14.0f,
                         remapsHighlight ? pal.signal : UiTheme::Subtle,
                         1.0f, remapsHighlight ? 0.75f : 0.72f);

    const D2D1_RECT_F chainsR = RcW(toggleShell.left + 2.0f, toggleShell.top + 2.0f, chainsW - 2.0f, 24.0f);
    const D2D1_RECT_F gridR   = RcW(toggleShell.left + chainsW, toggleShell.top + 2.0f, gridW - 2.0f, 24.0f);
    const UiAction chainsAct{ ActionKind::KeymapToggleGrid, 0, 0 };
    const UiAction gridAct{ ActionKind::KeymapToggleGrid, 1, 0 };
    const bool isChains = (state.ruleViewMode == RuleViewMode::Chains);
    const bool isGrid   = (state.ruleViewMode == RuleViewMode::KeymapGrid);

    if (isChains) {
        gpu_.FillLinearRect(chainsR, 12.0f, pal.signal, 0.24f, UiTheme::Violet, 0.14f, true);
        gpu_.StrokeRoundRect(chainsR, 12.0f, pal.signal, 1.0f, 0.82f);
    } else if (state.IsHovered(chainsAct)) {
        gpu_.FillRoundRect(chainsR, 12.0f, UiTheme::Raised, 0.65f);
    }
    gpu_.Text(L"Chains", gpu_.fSmall, chainsR,
              isChains ? UiTheme::Ice : UiTheme::Muted, DWRITE_TEXT_ALIGNMENT_CENTER);
    PushHit(gpu_, hitRegions_, chainsR, chainsAct, true, false, HitRole::Action);

    if (isGrid) {
        gpu_.FillLinearRect(gridR, 12.0f, pal.signal, 0.26f, UiTheme::Violet, 0.16f, true);
        gpu_.StrokeRoundRect(gridR, 12.0f, pal.signal, 1.0f, 0.88f);
    } else if (state.IsHovered(gridAct)) {
        gpu_.FillRoundRect(gridR, 12.0f, UiTheme::Raised, 0.65f);
    }
    gpu_.Text(L"Keymap Grid", gpu_.fSmall, gridR,
              isGrid ? UiTheme::Ice : (remapsHighlight ? pal.signalHi : UiTheme::Muted),
              DWRITE_TEXT_ALIGNMENT_CENTER);
    PushHit(gpu_, hitRegions_, gridR, gridAct, true, false, HitRole::Action);

    // Right: Prominent Glowing Primary Button "+ Add New Rule"
    const float addW = 136.0f;
    const D2D1_RECT_F addRect = Rc(r.right - UiTheme::OuterMarginPx - addW, cy - 15.0f,
                                   r.right - UiTheme::OuterMarginPx, cy + 15.0f);
    DrawGlassButton(gpu_, addRect, L"+ Add New Rule",
                    UiAction{ ActionKind::OpenNewRulePicker, -1, 0 },
                    UiBtnStyle::Primary, state, anim, hitRegions_, gpu_.fBodyStrong);
}

// =====================================================================================
//  Band 4: Telemetry Footer (36 px) & Sliding Live Event Inspector Drawer (0 -> 200 px)
// =====================================================================================

void UiRenderer::DrawTelemetryFooter(
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    const D2D1_RECT_F& r
) noexcept {
    gpu_.FillLinearRect(r, 0.0f, UiTheme::GlassRgb, 0.72f, UiTheme::VoidBg, 0.92f, false);
    gpu_.Line(r.left, Snap(r.top + 0.5f), r.right, Snap(r.top + 0.5f), 0xFFFFFFU, 1.0f, 0.07f);

    const auto pal = mask::ui::GetAccentPalette(state.AccentPreset());
    const float cy = (r.top + r.bottom) * 0.5f;
    float lx = r.left + UiTheme::OuterMarginPx;

    // 1. Live Latency Pill (clickable -> ToggleInspector)
    wchar_t latBuf[48]{};
    std::swprintf(latBuf, std::size(latBuf), L"Live Latency: %.1f \u00B5s",
                  std::max(0.0f, static_cast<float>(state.lastLatencyUs)));
    const UiAction latAct{ ActionKind::ToggleInspector, 0, 0 };
    const float latW = std::ceil(gpu_.MeasureWidth(latBuf, gpu_.fNum)) + 26.0f;
    const D2D1_RECT_F latRect = RcW(lx, cy - 12.0f, latW, 24.0f);
    const bool latHov = state.IsHovered(latAct);
    if (latHov) {
        gpu_.FillRoundRect(latRect, 12.0f, UiTheme::Raised, 0.72f);
    }
    const UINT32 latDot = state.enginePaused ? UiTheme::Amber : UiTheme::Emerald;
    gpu_.FillRadialGlow(latRect.left + 9.0f, cy, 7.0f, 7.0f, latDot, 0.35f, latDot, 0.0f);
    gpu_.FillCircle(latRect.left + 9.0f, cy, 3.5f, latDot, 0.98f);
    gpu_.Text(latBuf, gpu_.fNum, Rc(latRect.left + 18.0f, latRect.top, latRect.right - 4.0f, latRect.bottom),
              state.enginePaused ? UiTheme::Amber : UiTheme::Emerald);
    PushHit(gpu_, hitRegions_, latRect, latAct, true, false, HitRole::Action);
    lx += latW + 8.0f;

    gpu_.Line(Snap(lx), cy - 7.0f, Snap(lx), cy + 7.0f, UiTheme::SlateLine, 1.0f, 0.55f);
    lx += 10.0f;

    // 2. Active Watchdog Indicator Pill
    const wchar_t* wdLabel = state.watchdogArmed ? L"Active Watchdog" : L"Watchdog Idle";
    const UINT32 wdCol = state.watchdogArmed ? UiTheme::Emerald : UiTheme::Amber;
    const UiAction wdAct{ ActionKind::SettingsTab, 2, 0 };
    const float wdW = std::ceil(gpu_.MeasureWidth(wdLabel, gpu_.fSmall)) + 24.0f;
    const D2D1_RECT_F wdRect = RcW(lx, cy - 12.0f, wdW, 24.0f);
    if (state.IsHovered(wdAct)) {
        gpu_.FillRoundRect(wdRect, 12.0f, UiTheme::Raised, 0.68f);
    }
    gpu_.Text(wdLabel, gpu_.fSmall, Rc(wdRect.left + 4.0f, wdRect.top, wdRect.right - 16.0f, wdRect.bottom),
              UiTheme::Muted);
    gpu_.FillCircle(wdRect.right - 8.0f, cy, 3.6f, wdCol, 0.95f);
    gpu_.StrokeCircle(wdRect.right - 8.0f, cy, 5.2f, wdCol, 1.0f, 0.35f);
    PushHit(gpu_, hitRegions_, wdRect, wdAct, true, false, HitRole::Action);
    lx += wdW + 10.0f;

    // 3. Simulate Only Toggle Pill
    const UiAction simAct{ ActionKind::ToggleSimulateOnly, 0, 0 };
    const wchar_t* simTxt = state.simulateOnly ? L"Simulate Only: ON" : L"Simulate Only";
    const float simW = std::max(state.simulateOnly ? 124.0f : 96.0f,
                                std::ceil(gpu_.MeasureWidth(simTxt, gpu_.fSmall)) + (state.simulateOnly ? 34.0f : 24.0f));
    const D2D1_RECT_F simRect = RcW(lx, cy - 12.0f, simW, 24.0f);
    const bool simHov = state.IsHovered(simAct);
    if (state.simulateOnly) {
        gpu_.FillLinearRect(simRect, 12.0f, UiTheme::Amber, 0.24f, UiTheme::Cyan, 0.16f, true);
        gpu_.StrokeRoundRect(simRect, 12.0f, UiTheme::Amber, 1.1f, 0.90f);
        gpu_.FillCircle(simRect.left + 10.0f, cy, 3.2f, UiTheme::Amber, 1.0f);
        gpu_.Text(simTxt, gpu_.fSmall, Rc(simRect.left + 18.0f, simRect.top, simRect.right - 8.0f, simRect.bottom),
                  UiTheme::Amber);
    } else {
        gpu_.FillGlassPanel(simRect, 12.0f, UiTheme::GlassRgb, 0.65f, 0.22f, simHov);
        gpu_.Text(simTxt, gpu_.fSmall, simRect, simHov ? UiTheme::Ice : UiTheme::Muted,
                  DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    PushHit(gpu_, hitRegions_, simRect, simAct, true, false, HitRole::Action);
    lx += simW + 8.0f;

    // 4. ▲ Inspector Drawer Toggle Button (vector chevron + label)
    const UiAction inspAct{ ActionKind::ToggleInspector, 0, 0 };
    const wchar_t* inspLabel = L"Inspector";
    const float inspW = std::ceil(gpu_.MeasureWidth(inspLabel, gpu_.fSmall)) + 34.0f;
    const D2D1_RECT_F inspBtnR = RcW(lx, cy - 12.0f, inspW, 24.0f);
    const bool inspHov = state.IsHovered(inspAct);
    if (state.inspectorOpen) {
        gpu_.FillLinearRect(inspBtnR, 12.0f, pal.signal, 0.22f, UiTheme::Violet, 0.12f, true);
        gpu_.StrokeRoundRect(inspBtnR, 12.0f, pal.signal, 1.1f, 0.92f);
    } else {
        gpu_.FillGlassPanel(inspBtnR, 12.0f, UiTheme::GlassRgb, 0.72f, 0.22f, inspHov);
    }
    DrawUiGlyph(gpu_, state.inspectorOpen ? UiGlyph::ChevronDown : UiGlyph::ChevronUp,
                RcW(inspBtnR.left + 9.0f, cy - 5.5f, 11.0f, 11.0f),
                state.inspectorOpen ? UiTheme::Ice : (inspHov ? UiTheme::Ice : UiTheme::Muted), 0.95f, 1.35f);
    gpu_.Text(inspLabel, gpu_.fSmall,
              Rc(inspBtnR.left + 23.0f, inspBtnR.top, inspBtnR.right - 8.0f, inspBtnR.bottom),
              state.inspectorOpen ? UiTheme::Ice : (inspHov ? UiTheme::Ice : UiTheme::Muted));
    PushHit(gpu_, hitRegions_, inspBtnR, inspAct, true, false, HitRole::Action);
    lx += inspW + 10.0f;

    // ---- Right Side: Global Panic & Pause | Sync | Save ----
    float rx = r.right - UiTheme::OuterMarginPx;

    // Save Button
    const float saveBtnW = 58.0f;
    const D2D1_RECT_F saveRect = Rc(rx - saveBtnW, cy - 12.0f, rx, cy + 12.0f);
    const UiBtnStyle saveStyle = state.saveFailed
        ? UiBtnStyle::Danger
        : (state.unsavedChanges ? UiBtnStyle::Success : UiBtnStyle::Success);
    DrawGlassButton(gpu_, saveRect, state.saveFailed ? L"Retry" : L"Save",
                    UiAction{}, saveStyle, state, anim, hitRegions_, gpu_.fSmall,
                    state.unsavedChanges ? 1.0f : 0.88f, HitRole::SaveWorkspace);
    rx -= saveBtnW + 8.0f;

    // Sync Indicator Pill
    const wchar_t* syncLabel = state.saveFailed ? L"Save Err" : (state.unsavedChanges ? L"Unsaved" : L"Synced");
    const UINT32 syncCol = state.saveFailed ? UiTheme::Crimson : (state.unsavedChanges ? UiTheme::Amber : UiTheme::Muted);
    const float syncW = std::ceil(gpu_.MeasureWidth(syncLabel, gpu_.fSmall)) + 20.0f;
    if (rx - syncW > lx + 20.0f) {
        const D2D1_RECT_F syncRect = Rc(rx - syncW, cy - 12.0f, rx, cy + 12.0f);
        gpu_.FillCircle(syncRect.left + 6.0f, cy, 2.8f,
                        state.saveFailed ? UiTheme::Crimson : (state.unsavedChanges ? UiTheme::Amber : UiTheme::Emerald), 0.90f);
        gpu_.Text(syncLabel, gpu_.fSmall, Rc(syncRect.left + 13.0f, syncRect.top, syncRect.right - 2.0f, syncRect.bottom),
                  syncCol);
        rx -= syncW + 10.0f;
    }

    // Panic & Pause Hotkey Hint
    wchar_t hotkeyHint[128]{};
    std::swprintf(hotkeyHint, std::size(hotkeyHint), L"Global Panic: %ls  |  Pause: %ls",
                  state.panicChordLabel.c_str(), state.pauseHotkeyLabel.c_str());
    const float hkW = std::ceil(gpu_.MeasureWidth(hotkeyHint, gpu_.fSmall)) + 6.0f;
    if (rx - hkW > lx + 12.0f) {
        gpu_.Text(hotkeyHint, gpu_.fSmall, Rc(rx - hkW, r.top, rx, r.bottom), UiTheme::Muted,
                  DWRITE_TEXT_ALIGNMENT_TRAILING);
    } else {
        // Compact hint for smaller widths
        std::swprintf(hotkeyHint, std::size(hotkeyHint), L"Pause: %ls", state.pauseHotkeyLabel.c_str());
        const float shortW = std::ceil(gpu_.MeasureWidth(hotkeyHint, gpu_.fSmall)) + 4.0f;
        if (rx - shortW > lx + 8.0f) {
            gpu_.Text(hotkeyHint, gpu_.fSmall, Rc(rx - shortW, r.top, rx, r.bottom), UiTheme::Muted,
                      DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
    }
}

void UiRenderer::DrawInspectorDrawer(
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    const D2D1_RECT_F& r,
    float alpha
) noexcept {
    if (r.bottom <= r.top + 4.0f || alpha <= 0.01f) {
        return;
    }

    const auto pal = mask::ui::GetAccentPalette(state.AccentPreset());
    gpu_.PushClip(r, false);
    gpu_.FillGlassPanel(r, 10.0f, UiTheme::GlassRgb, 0.88f * alpha, 0.30f * alpha, false);
    gpu_.StrokeGradientRoundRect(r, 10.0f, pal.signal, UiTheme::Violet, 1.2f, 0.55f * alpha, 0.14f * alpha);

    // Header Bar (32 px)
    const D2D1_RECT_F hdr = Rc(r.left + 10.0f, r.top + 4.0f, r.right - 10.0f, r.top + 34.0f);
    const float hcy = (hdr.top + hdr.bottom) * 0.5f;
    float hx = hdr.left;

    gpu_.FillCircle(hx + 6.0f, hcy, 3.5f, state.inspectorPaused ? UiTheme::Amber : pal.signalHi, alpha);
    hx += 15.0f;
    gpu_.Text(L"LIVE EVENT INSPECTOR", gpu_.fLabel, RcW(hx, hdr.top, 146.0f, 30.0f), UiTheme::Ice,
              DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    hx += 150.0f;

    // Pause / Resume
    const D2D1_RECT_F pauseR = RcW(hx, hcy - 11.0f, 68.0f, 22.0f);
    DrawGlassButton(gpu_, pauseR, state.inspectorPaused ? L"Resume" : L"Pause",
                    UiAction{ ActionKind::InspectorTogglePause, 0, 0 },
                    state.inspectorPaused ? UiBtnStyle::AmberPill : UiBtnStyle::Chip,
                    state, anim, hitRegions_, gpu_.fMini, alpha);
    hx += 74.0f;

    // Clear
    const D2D1_RECT_F clearR = RcW(hx, hcy - 11.0f, 54.0f, 22.0f);
    DrawGlassButton(gpu_, clearR, L"Clear",
                    UiAction{ ActionKind::InspectorClear, 0, 0 },
                    UiBtnStyle::Chip, state, anim, hitRegions_, gpu_.fMini, alpha);
    hx += 60.0f;

    // Matched Only Toggle
    const D2D1_RECT_F matchR = RcW(hx, hcy - 11.0f, 92.0f, 22.0f);
    DrawGlassButton(gpu_, matchR, L"Matched Only",
                    UiAction{ ActionKind::InspectorToggleFilterMatched, 0, 0 },
                    state.inspectorMatchedOnly ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                    state, anim, hitRegions_, gpu_.fMini, alpha);
    hx += 98.0f;

    // Filter Box (SearchFocus primary=1)
    const D2D1_RECT_F filtR = RcW(hx, hcy - 11.0f, 150.0f, 22.0f);
    const UiAction filtAct{ ActionKind::SearchFocus, 1, 0 };
    gpu_.FillRoundRect(filtR, 6.0f, UiTheme::Inset, 0.90f * alpha);
    gpu_.StrokeRoundRect(filtR, 6.0f,
                         state.inspectorFilterFocused ? pal.signal : UiTheme::SlateLine,
                         1.0f, 0.85f * alpha);
    if (!state.inspectorFilterText.empty() || state.inspectorFilterFocused) {
        const std::wstring shown = TruncateToFit(gpu_, state.inspectorFilterText, gpu_.fMini, 120.0f);
        gpu_.Text(shown.c_str(), gpu_.fMini, Rc(filtR.left + 8.0f, filtR.top, filtR.right - 20.0f, filtR.bottom),
                  UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        if (state.inspectorFilterFocused) {
            const float cxCaret = Snap(filtR.left + 8.0f + gpu_.MeasureWidth(shown.c_str(), gpu_.fMini) + 1.0f);
            gpu_.Line(cxCaret, filtR.top + 4.0f, cxCaret, filtR.bottom - 4.0f, pal.signalHi, 1.3f, alpha);
        }
    } else {
        gpu_.Text(L"Filter trace\u2026", gpu_.fMini, Rc(filtR.left + 8.0f, filtR.top, filtR.right - 8.0f, filtR.bottom),
                  UiTheme::Faint, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    }
    PushHit(gpu_, hitRegions_, filtR, filtAct, true, false, HitRole::InspectorFilterFocus);
    if (!state.inspectorFilterText.empty()) {
        const D2D1_RECT_F fClr = Rc(filtR.right - 18.0f, hcy - 8.0f, filtR.right - 2.0f, hcy + 8.0f);
        DrawUiGlyph(gpu_, UiGlyph::Cross, RcW(fClr.left + 3.0f, hcy - 4.0f, 8.0f, 8.0f), UiTheme::Muted, alpha, 1.2f);
        PushHit(gpu_, hitRegions_, fClr, UiAction{ ActionKind::SearchClear, 1, 0 }, true, false, HitRole::Action);
    }
    hx += 158.0f;

    // Simulate-Only Suppressing Virtual HID Ribbon
    if (state.simulateOnly && hdr.right - hx > 180.0f) {
        const wchar_t* simWarn = L"SIMULATE ONLY \u2014 Virtual HID Output Suppressed";
        const float sw = std::min(hdr.right - hx - 4.0f, gpu_.MeasureWidth(simWarn, gpu_.fMini) + 22.0f);
        const D2D1_RECT_F simBanner = Rc(hdr.right - sw, hcy - 11.0f, hdr.right, hcy + 11.0f);
        gpu_.FillLinearRect(simBanner, 11.0f, UiTheme::Amber, 0.25f * alpha, pal.signal, 0.14f * alpha, true);
        gpu_.StrokeRoundRect(simBanner, 11.0f, UiTheme::Amber, 1.0f, 0.85f * alpha);
        gpu_.Text(simWarn, gpu_.fMini, simBanner, UiTheme::Amber,
                  DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    }

    // Column Headers
    const float colTop = r.top + 36.0f;
    const float colBot = colTop + 20.0f;
    gpu_.FillRoundRect(Rc(r.left + 2.0f, colTop, r.right - 2.0f, colBot), 0.0f, UiTheme::Inset, 0.65f * alpha);
    gpu_.Line(r.left + 2.0f, Snap(colBot), r.right - 2.0f, Snap(colBot), UiTheme::SlateLine, 1.0f, 0.55f * alpha);

    const float cTimeW   = 82.0f;
    const float cDevW    = 146.0f;
    const float cLatW    = 104.0f;
    const float cTimeX   = r.left + 12.0f;
    const float cDevX    = cTimeX + cTimeW;
    const float cTraceX  = cDevX + cDevW;
    const float cLatX    = std::max(cTraceX + 120.0f, r.right - cLatW - 12.0f);

    gpu_.Text(L"TIME", gpu_.fMini, RcW(cTimeX, colTop, cTimeW - 6.0f, 20.0f), UiTheme::Muted,
              DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    gpu_.Text(L"DEVICE", gpu_.fMini, RcW(cDevX, colTop, cDevW - 8.0f, 20.0f), UiTheme::Muted,
              DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    gpu_.Text(L"RAW INPUT \u2192 LAYER & CHAIN \u2192 VIRTUAL HID BATCH", gpu_.fMini,
              Rc(cTraceX, colTop, cLatX - 8.0f, colBot), UiTheme::Muted,
              DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    gpu_.Text(L"LATENCY (\u00B5s)", gpu_.fMini, Rc(cLatX, colTop, r.right - 12.0f, colBot), UiTheme::Muted,
              DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

    // Filter & Collect Visible Rows (newest first)
    const D2D1_RECT_F rowsRect = Rc(r.left + 4.0f, colBot + 2.0f, r.right - 4.0f, r.bottom - 4.0f);
    gpu_.PushClip(rowsRect, false);

    const auto* prof = state.ActiveProfilePtr();
    std::vector<size_t> visibleIndices;
    if (state.inspectorEvents != nullptr && state.inspectorEventCount > 0U) {
        visibleIndices.reserve(state.inspectorEventCount);
        for (size_t rev = state.inspectorEventCount; rev > 0U; --rev) {
            const size_t idx = rev - 1U;
            const auto& ev = state.inspectorEvents[idx];
            if (state.inspectorMatchedOnly && ev.matchedRuleIdx < 0) {
                continue;
            }
            if (!state.inspectorFilterText.empty()) {
                const std::wstring vkW = FormatVkDisplayName(ev.rawVk);
                bool hit = ContainsCaseInsensitive(vkW, state.inspectorFilterText) ||
                           ContainsCaseInsensitive(ev.summaryText, state.inspectorFilterText);
                if (!hit && prof != nullptr && ev.matchedRuleIdx >= 0 &&
                    static_cast<size_t>(ev.matchedRuleIdx) < prof->rules.size()) {
                    const std::wstring rName = mask::rules::Utf8ToWide(prof->rules[static_cast<size_t>(ev.matchedRuleIdx)].name);
                    hit = ContainsCaseInsensitive(rName, state.inspectorFilterText);
                }
                if (!hit) continue;
            }
            visibleIndices.push_back(idx);
        }
    }

    constexpr float kRowH = 22.0f;
    const float viewH = std::max(1.0f, rowsRect.bottom - rowsRect.top);
    const float totalH = static_cast<float>(visibleIndices.size()) * kRowH;
    inspectorMaxScroll_ = std::max(0.0f, totalH - viewH);
    const float scrollY = std::clamp(state.inspectorScrollY, 0.0f, inspectorMaxScroll_);

    if (visibleIndices.empty()) {
        gpu_.Text(L"No events captured yet. Trigger any input or toggle Simulate Only to trace chains.",
                  gpu_.fSmall, rowsRect, UiTheme::Faint,
                  DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        gpu_.PopClip();
        gpu_.PopClip();
        return;
    }

    const uint64_t newestTsc = state.inspectorEvents[visibleIndices.front()].timestampTsc;
    const double tscHz = (state.tscFreqHz > 100000ULL) ? static_cast<double>(state.tscFreqHz) : 3'000'000'000.0;

    float ry = rowsRect.top - scrollY;
    for (size_t v = 0U; v < visibleIndices.size(); ++v) {
        const D2D1_RECT_F rowR = Rc(rowsRect.left, ry, rowsRect.right, ry + kRowH);
        ry += kRowH;
        if (rowR.bottom < rowsRect.top || rowR.top > rowsRect.bottom) {
            continue;
        }

        const size_t evIdx = visibleIndices[v];
        const auto& ev = state.inspectorEvents[evIdx];
        const bool selected = (state.inspectorSelectedRow == static_cast<int32_t>(evIdx));
        const UiAction rowAct{ ActionKind::InspectorSelectEvent, static_cast<int32_t>(evIdx), ev.matchedRuleIdx };
        const bool hov = state.IsHovered(rowAct);

        if (selected) {
            gpu_.FillRoundRect(rowR, 4.0f, pal.signal, 0.16f * alpha);
        } else if (hov) {
            gpu_.FillRoundRect(rowR, 4.0f, UiTheme::Raised, 0.48f * alpha);
        } else if ((v & 1U) == 1U) {
            gpu_.FillRoundRect(rowR, 0.0f, UiTheme::VoidBg, 0.22f * alpha);
        }

        // Time column (relative to newest event)
        wchar_t timeStr[32]{};
        if (newestTsc >= ev.timestampTsc && ev.timestampTsc > 0ULL) {
            const double deltaMs = (static_cast<double>(newestTsc - ev.timestampTsc) * 1000.0) / tscHz;
            if (deltaMs < 1.0) {
                std::swprintf(timeStr, std::size(timeStr), L"-%.0f us", deltaMs * 1000.0);
            } else if (deltaMs < 1000.0) {
                std::swprintf(timeStr, std::size(timeStr), L"-%.1f ms", deltaMs);
            } else {
                std::swprintf(timeStr, std::size(timeStr), L"-%.2f s", deltaMs / 1000.0);
            }
        } else {
            std::swprintf(timeStr, std::size(timeStr), L"#%zu", evIdx);
        }
        gpu_.Text(timeStr, gpu_.fNum, RcW(cTimeX, rowR.top, cTimeW - 6.0f, kRowH), UiTheme::Muted,
                  DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

        // Device column
        wchar_t devStr[48]{};
        if (state.physicalDevices != nullptr && ev.deviceSlot < state.physicalDeviceCount) {
            const auto& d = state.physicalDevices[ev.deviceSlot];
            const wchar_t* dname = (d.nickname[0] != L'\0') ? d.nickname : d.displayName;
            std::swprintf(devStr, std::size(devStr), L"%ls", dname[0] ? dname : L"HID Device");
        } else {
            std::swprintf(devStr, std::size(devStr), L"Slot %u", static_cast<unsigned>(ev.deviceSlot));
        }
        const std::wstring devFit = TruncateToFit(gpu_, devStr, gpu_.fSmall, cDevW - 10.0f);
        gpu_.Text(devFit.c_str(), gpu_.fSmall, RcW(cDevX, rowR.top, cDevW - 8.0f, kRowH), UiTheme::Ice,
                  DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

        // Pipeline trace column
        const std::wstring rawName = FormatVkDisplayName(ev.rawVk);
        const wchar_t* dirArrow = ev.isDown ? L"\u2193" : L"\u2191";
        std::wstring chainLabel = L"Passthrough";
        if (ev.matchedRuleIdx >= 0 && prof != nullptr && static_cast<size_t>(ev.matchedRuleIdx) < prof->rules.size()) {
            chainLabel = mask::rules::Utf8ToWide(prof->rules[static_cast<size_t>(ev.matchedRuleIdx)].name);
        } else if (ev.matchedRuleIdx >= 0) {
            wchar_t rb[24]{};
            std::swprintf(rb, std::size(rb), L"Rule #%d", ev.matchedRuleIdx + 1);
            chainLabel = rb;
        }
        const wchar_t* outDesc = L"None";
        if (ev.outputKind == static_cast<uint8_t>(mask::core::OutputBatchKind::Mouse))         outDesc = L"HID Mouse";
        else if (ev.outputKind == static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard)) outDesc = L"HID Keyboard";
        else if (ev.outputKind == static_cast<uint8_t>(mask::core::OutputBatchKind::Gamepad))  outDesc = L"HID Gamepad";
        else if (ev.outputKind == 0xFFU)                                                       outDesc = L"Blocked";

        wchar_t traceBuf[160]{};
        if (ev.summaryText[0] != L'\0') {
            std::swprintf(traceBuf, std::size(traceBuf), L"%ls %ls \u2192 L%u %ls \u2192 %ls (%ls)",
                          rawName.c_str(), dirArrow, static_cast<unsigned>(ev.activeLayer),
                          chainLabel.c_str(), outDesc, ev.summaryText);
        } else {
            std::swprintf(traceBuf, std::size(traceBuf), L"%ls %ls \u2192 L%u %ls \u2192 %ls [%u]",
                          rawName.c_str(), dirArrow, static_cast<unsigned>(ev.activeLayer),
                          chainLabel.c_str(), outDesc, static_cast<unsigned>(ev.batchCount));
        }

        const float jumpW = (ev.matchedRuleIdx >= 0) ? 26.0f : 0.0f;
        const std::wstring traceFit = TruncateToFit(gpu_, traceBuf, gpu_.fNum, std::max(40.0f, cLatX - cTraceX - jumpW - 10.0f));
        const UINT32 traceCol = (ev.matchedRuleIdx >= 0) ? UiTheme::Ice : UiTheme::Muted;
        gpu_.Text(traceFit.c_str(), gpu_.fNum, Rc(cTraceX, rowR.top, cLatX - jumpW - 6.0f, rowR.bottom),
                  traceCol, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

        PushHit(gpu_, hitRegions_, Rc(rowR.left, rowR.top, cLatX - jumpW, rowR.bottom),
                rowAct, true, false, HitRole::Action);

        if (ev.matchedRuleIdx >= 0) {
            const D2D1_RECT_F jumpR = Rc(cLatX - jumpW, rowR.top + 2.0f, cLatX - 4.0f, rowR.bottom - 2.0f);
            const UiAction jumpAct{ ActionKind::InspectorJumpToRule, ev.matchedRuleIdx, 0 };
            if (state.IsHovered(jumpAct)) {
                gpu_.FillRoundRect(jumpR, 4.0f, pal.signal, 0.24f * alpha);
            }
            DrawUiGlyph(gpu_, UiGlyph::PopOut, RcW(jumpR.left + 5.0f, rowR.top + 5.0f, 12.0f, 12.0f),
                        pal.signalHi, alpha, 1.25f);
            PushHit(gpu_, hitRegions_, jumpR, jumpAct, true, false, HitRole::Action);
        }

        // Latency + Simulated tag
        wchar_t latVal[32]{};
        if (ev.simulated) {
            std::swprintf(latVal, std::size(latVal), L"SIM %.1f \u00B5s", ev.latencyUs);
        } else {
            std::swprintf(latVal, std::size(latVal), L"%.1f \u00B5s", ev.latencyUs);
        }
        const UINT32 latCol = ev.simulated
            ? UiTheme::Amber
            : (ev.latencyUs > 500.0f ? UiTheme::Amber : UiTheme::Emerald);
        gpu_.Text(latVal, gpu_.fNum, Rc(cLatX, rowR.top, r.right - 12.0f, rowR.bottom),
                  latCol, DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    }

    gpu_.PopClip();
    gpu_.PopClip();
}

void UiRenderer::DrawStatusToast(
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    float W,
    float footerTop
) noexcept {
    const float t = (state.toastAlpha > 0.01f) ? state.toastAlpha : std::clamp(anim.toastSlide.value, 0.0f, 1.0f);
    if (state.statusToast.empty() || t <= 0.01f) {
        return;
    }

    const auto pal = mask::ui::GetAccentPalette(state.AccentPreset());
    const float slideY = (1.0f - t) * 12.0f;
    const float msgW = std::min(520.0f, std::ceil(gpu_.MeasureWidth(state.statusToast.c_str(), gpu_.fBody)) + 28.0f);
    const float actW = (!state.statusToastAction.IsNone() && !state.statusToastActionLabel.empty())
        ? (std::ceil(gpu_.MeasureWidth(state.statusToastActionLabel.c_str(), gpu_.fSmall)) + 22.0f)
        : 0.0f;
    const float boxW = std::min(W - 40.0f, msgW + actW + 34.0f);
    const float bx = (W - boxW) * 0.5f;
    const float by = footerTop - 44.0f + slideY;
    const D2D1_RECT_F toastR = RcW(bx, by, boxW, 34.0f);

    gpu_.FillGlassPanel(toastR, 10.0f, UiTheme::GlassRgb, 0.92f * t, 0.34f * t, false);
    gpu_.StrokeRoundRect(toastR, 10.0f, pal.signal, 1.15f, 0.72f * t);
    gpu_.Text(state.statusToast.c_str(), gpu_.fBody,
              Rc(toastR.left + 14.0f, toastR.top, toastR.right - actW - 30.0f, toastR.bottom),
              UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, t);

    if (actW > 0.0f) {
        const D2D1_RECT_F actR = RcW(toastR.right - actW - 28.0f, by + 5.0f, actW, 24.0f);
        DrawGlassButton(gpu_, actR, state.statusToastActionLabel.c_str(),
                        state.statusToastAction, UiBtnStyle::ChipOn, state, anim, hitRegions_, gpu_.fSmall, t);
    }

    const D2D1_RECT_F dismissR = Rc(toastR.right - 24.0f, by + 7.0f, toastR.right - 6.0f, by + 27.0f);
    DrawUiGlyph(gpu_, UiGlyph::Close, RcW(dismissR.left + 4.0f, by + 12.0f, 10.0f, 10.0f),
                UiTheme::Muted, t, 1.25f);
    PushHit(gpu_, hitRegions_, dismissR, UiAction{ ActionKind::ToastDismiss, 0, 0 }, true, false, HitRole::Action);
}

} // namespace mask::app
