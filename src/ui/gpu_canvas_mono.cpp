// Monochrome v3 GpuCanvas API.
// CONTRACT STUB (lead): minimal working versions built on the existing primitives so every
// view can compile and draw. The UI-foundation specialist replaces these with the real
// implementations (dedicated mono formats, letter spacing, hatch brush, path geometry).

#include "ui/ui_gpu_renderer.hpp"

#include <algorithm>
#include <cmath>

namespace mask::ui {

IDWriteTextFormat* GpuCanvas::Font(UiFont font) const noexcept {
    switch (font) {
    case UiFont::Brand:      return fHeading;
    case UiFont::Header:     return fMini;
    case UiFont::Body:       return fBody;
    case UiFont::BodyStrong: return fBodyStrong;
    case UiFont::Mono:       return fAxis;
    case UiFont::MonoSmall:  return fAxis;
    case UiFont::MonoBold:   return fKey;
    case UiFont::MonoLarge:  return fNum;
    default:                 return fBody;
    }
}

void GpuCanvas::TextEx(const wchar_t* text, UiFont font, const D2D1_RECT_F& r, UINT32 rgb,
                       DWRITE_TEXT_ALIGNMENT h, DWRITE_PARAGRAPH_ALIGNMENT v, float alpha, float) noexcept {
    Text(text, Font(font), r, rgb, h, v, alpha);
}

float GpuCanvas::MeasureTextEx(const wchar_t* text, UiFont font, float) const noexcept {
    return MeasureWidth(text, Font(font));
}

float GpuCanvas::SnapCoord(float dip) const noexcept {
    const float s = EffectiveScale();
    return (std::floor(dip * s) + 0.5f) / s;
}

D2D1_RECT_F GpuCanvas::SnapRectForStroke(const D2D1_RECT_F& r) const noexcept {
    return D2D1::RectF(SnapCoord(r.left), SnapCoord(r.top), SnapCoord(r.right), SnapCoord(r.bottom));
}

void GpuCanvas::FillHatch(const D2D1_RECT_F& r, float radius, UINT32 rgbA, UINT32 rgbB, float, float alpha) noexcept {
    FillRoundRect(r, radius, rgbB, alpha);
    StrokeRoundRect(r, radius, rgbA, 1.0f, alpha);
}

void GpuCanvas::StrokeDashedRect(const D2D1_RECT_F& r, float radius, UINT32 rgb, float width, float alpha) noexcept {
    StrokeRoundRect(r, radius, rgb, width, alpha);
}

void GpuCanvas::StrokeOrthoPath(const float* pts, int pointCount, float, UINT32 rgb, float width, float alpha,
                                bool, float) noexcept {
    for (int i = 0; i + 1 < pointCount; ++i) {
        Line(pts[i * 2], pts[i * 2 + 1], pts[i * 2 + 2], pts[i * 2 + 3], rgb, width, alpha);
    }
}

void GpuCanvas::Clear(UINT32 rgb) noexcept {
    if (ID2D1DeviceContext* ctx = Context()) {
        ctx->Clear(D2D1::ColorF(rgb, 1.0f));
    }
}

} // namespace mask::ui
