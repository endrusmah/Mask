// Monochrome v3 GpuCanvas Direct2D 1.1 + DirectWrite primitives.
// Owner: UI-foundation specialist.
//
// Owns dedicated UiFont formats (sans + tabular mono), TextEx/MeasureTextEx with cached layouts, device-pixel snapping, 45-degree diagonal hatching,
// dashed rects, and rounded-elbow orthogonal wire paths with optional animated marching ants.

#include "ui/ui_gpu_renderer.hpp"

#include <dwrite_1.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cwchar>
#include <string_view>
#include <vector>

namespace mask::ui {

namespace {

[[nodiscard]] bool IsMonoFont(GpuCanvas::UiFont font) noexcept {
    switch (font) {
    case GpuCanvas::UiFont::Mono:
    case GpuCanvas::UiFont::MonoSmall:
    case GpuCanvas::UiFont::MonoBold:
    case GpuCanvas::UiFont::MonoLarge:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] uint64_t HashMix(uint64_t h, uint64_t v) noexcept {
    h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6U) + (h >> 2U);
    return h * 0xFF51AFD7ED558CCDULL;
}

[[nodiscard]] uint64_t HashText(const wchar_t* text, UINT32 len) noexcept {
    uint64_t h = 0xCBF29CE484222325ULL;
    for (UINT32 i = 0U; i < len; ++i) {
        h = (h ^ static_cast<uint64_t>(text[i])) * 0x100000001B3ULL;
    }
    return h;
}

[[nodiscard]] D2D1_RECT_F InsetStrokeRect(const D2D1_RECT_F& r, float width) noexcept {
    const float h = width * 0.5f;
    return D2D1::RectF(r.left + h, r.top + h, r.right - h, r.bottom - h);
}

void ApplyLayoutFeatures(IDWriteTextLayout* layout, UINT32 len, float fontSize,
                         float letterSpacingEm, bool tabular, IDWriteTypography* typo) noexcept {
    if (layout == nullptr || len == 0U) {
        return;
    }
    if (tabular && typo != nullptr) {
        layout->SetTypography(typo, DWRITE_TEXT_RANGE{ 0U, len });
    }
    if (std::fabs(letterSpacingEm) > 0.0001f) {
        detail::ComPtr<IDWriteTextLayout1> layout1;
        if (SUCCEEDED(layout->QueryInterface(__uuidof(IDWriteTextLayout1), layout1.PutVoid())) && layout1) {
            const float spacingPx = letterSpacingEm * fontSize;
            // Apply between glyphs so centered tracked headers stay optically centered.
            const UINT32 rangeLen = (len > 1U) ? (len - 1U) : 1U;
            layout1->SetCharacterSpacing(0.0f, spacingPx, 0.0f, DWRITE_TEXT_RANGE{ 0U, rangeLen });
        }
    }
}

} // namespace

void GpuCanvas::CreateMonoTextFormats() noexcept {
    ReleaseMonoTextFormats();

    const wchar_t* disp = FontExists(L"Segoe UI Variable Display") ? L"Segoe UI Variable Display"
                        : (FontExists(L"Inter") ? L"Inter" : L"Segoe UI");
    const wchar_t* text = FontExists(L"Segoe UI Variable Text") ? L"Segoe UI Variable Text"
                        : (FontExists(L"Inter") ? L"Inter" : L"Segoe UI");
    const wchar_t* mono = FontExists(L"Cascadia Mono") ? L"Cascadia Mono"
                        : (FontExists(L"JetBrains Mono") ? L"JetBrains Mono"
                        : (FontExists(L"Consolas") ? L"Consolas" : text));

    const wchar_t* glyph = FontExists(L"Segoe Fluent Icons") ? L"Segoe Fluent Icons" : L"Segoe MDL2 Assets";
    const auto set = [this](UiFont f, const wchar_t* family, float size, DWRITE_FONT_WEIGHT weight) {
        monoFormats_[static_cast<size_t>(f)] = MakeFormat(family, size, weight);
    };
    set(UiFont::Brand,      disp,  15.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    set(UiFont::Header,     text,  12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    set(UiFont::Body,       text,  13.0f, DWRITE_FONT_WEIGHT_NORMAL);
    set(UiFont::BodyStrong, text,  13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    set(UiFont::Small,      text,  11.5f, DWRITE_FONT_WEIGHT_NORMAL);
    set(UiFont::Title,      disp,  18.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    set(UiFont::Mono,       mono,  12.0f, DWRITE_FONT_WEIGHT_NORMAL);
    set(UiFont::MonoSmall,  mono,  11.0f, DWRITE_FONT_WEIGHT_NORMAL);
    set(UiFont::MonoBold,   mono,  12.0f, DWRITE_FONT_WEIGHT_BOLD);
    set(UiFont::MonoLarge,  mono,  16.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    set(UiFont::Glyph,      glyph, 16.0f, DWRITE_FONT_WEIGHT_NORMAL);
}

void GpuCanvas::ReleaseMonoTextFormats() noexcept {
    layoutCache_.clear();
    widthCache_.clear();
    for (auto& e : ellipsis_) {
        e.Reset();
    }
    for (IDWriteTextFormat*& fmt : monoFormats_) {
        if (fmt != nullptr) {
            fmt->Release();
            fmt = nullptr;
        }
    }
}

void GpuCanvas::TrimTextCaches() noexcept {
    ++frameNo_;
    constexpr size_t   kMaxEntries = 768U;
    constexpr uint64_t kKeepFrames = 60U;
    if (layoutCache_.size() > kMaxEntries) {
        std::erase_if(layoutCache_, [this](const auto& e) { return e.second.lastFrame + kKeepFrames < frameNo_; });
    }
    if (widthCache_.size() > kMaxEntries) {
        std::erase_if(widthCache_, [this](const auto& e) { return e.second.lastFrame + kKeepFrames < frameNo_; });
    }
}

IDWriteTextFormat* GpuCanvas::Font(UiFont font) const noexcept {
    const size_t idx = static_cast<size_t>(font);
    if (idx < monoFormats_.size() && monoFormats_[idx] != nullptr) {
        return monoFormats_[idx];
    }
    return fBody;
}

void GpuCanvas::TextEx(const wchar_t* text, UiFont font, const D2D1_RECT_F& r, UINT32 rgb,
                       DWRITE_TEXT_ALIGNMENT h, DWRITE_PARAGRAPH_ALIGNMENT v,
                       float alpha, float letterSpacingEm) noexcept {
    if (!d2dContext_ || !solidBrush_ || !dwriteFactory_ || text == nullptr || r.right <= r.left || r.bottom <= r.top) {
        return;
    }
    const UINT32 len = static_cast<UINT32>(std::wcslen(text));
    if (len == 0U) {
        return;
    }
    IDWriteTextFormat* fmt = Font(font);
    if (fmt == nullptr) {
        return;
    }
    const float a = std::clamp(alpha, 0.0f, 1.0f);
    if (a <= 0.002f) {
        return;
    }

    const bool  useTabular = IsMonoFont(font) && static_cast<bool>(tabularTypography_);
    const float scale = textScale_;
    // Sizes are kept to a quarter DIP so a panel being resized does not create a layout per frame.
    const float boxW = std::max(1.0f, std::round((r.right - r.left) / scale * 4.0f) * 0.25f);
    const float boxH = std::max(1.0f, std::round((r.bottom - r.top) / scale * 4.0f) * 0.25f);

    uint64_t key = HashText(text, len);
    key = HashMix(key, static_cast<uint64_t>(font) | (static_cast<uint64_t>(h) << 8U) | (static_cast<uint64_t>(v) << 16U));
    key = HashMix(key, std::bit_cast<uint32_t>(boxW));
    key = HashMix(key, (static_cast<uint64_t>(std::bit_cast<uint32_t>(boxH)) << 32U) | std::bit_cast<uint32_t>(letterSpacingEm));

    CachedLayout& entry = layoutCache_[key];
    if (!entry.layout || entry.text != std::wstring_view(text, len)) {
        entry.text.assign(text, len);
        if (FAILED(dwriteFactory_->CreateTextLayout(text, len, fmt, boxW, boxH, entry.layout.Put())) || !entry.layout) {
            layoutCache_.erase(key);
            return;
        }
        IDWriteTextLayout* layout = entry.layout.Get();
        layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        layout->SetTextAlignment(h);
        layout->SetParagraphAlignment(v);
        auto& ellipsis = ellipsis_[static_cast<size_t>(font)];
        if (!ellipsis) {
            (void)dwriteFactory_->CreateEllipsisTrimmingSign(fmt, ellipsis.Put());
        }
        if (ellipsis && font != UiFont::Glyph) {
            const DWRITE_TRIMMING trimming{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0U, 0U };
            layout->SetTrimming(&trimming, ellipsis.Get());
        }
        ApplyLayoutFeatures(layout, len, fmt->GetFontSize(), letterSpacingEm, useTabular, tabularTypography_.Get());
    }
    entry.lastFrame = frameNo_;

    solidBrush_->SetColor(D2D1::ColorF(rgb, a));
    const D2D1_POINT_2F origin = D2D1::Point2F(r.left, r.top);
    if (std::fabs(scale - 1.0f) < 0.001f) {
        d2dContext_->DrawTextLayout(origin, entry.layout.Get(), solidBrush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        return;
    }
    D2D1_MATRIX_3X2_F prev{};
    d2dContext_->GetTransform(&prev);
    d2dContext_->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale, origin) * *D2D1::Matrix3x2F::ReinterpretBaseType(&prev));
    d2dContext_->DrawTextLayout(origin, entry.layout.Get(), solidBrush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    d2dContext_->SetTransform(prev);
}

void GpuCanvas::FillDots(const float* xy, size_t count, float half, UINT32 rgb) noexcept {
    if (!d2dContext_ || !solidBrush_ || xy == nullptr) {
        return;
    }
    solidBrush_->SetColor(D2D1::ColorF(rgb, 1.0f));
    const D2D1_ANTIALIAS_MODE prevAA = d2dContext_->GetAntialiasMode();
    d2dContext_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    for (size_t i = 0U; i < count; ++i) {
        const float x = xy[i * 2U];
        const float y = xy[i * 2U + 1U];
        d2dContext_->FillRectangle(D2D1::RectF(x - half, y - half, x + half, y + half), solidBrush_.Get());
    }
    d2dContext_->SetAntialiasMode(prevAA);
}

float GpuCanvas::MeasureTextEx(const wchar_t* text, UiFont font, float letterSpacingEm) const noexcept {
    if (!dwriteFactory_ || text == nullptr || text[0] == L'\0') {
        return 0.0f;
    }
    IDWriteTextFormat* fmt = Font(font);
    if (fmt == nullptr) {
        return 0.0f;
    }
    const UINT32 len = static_cast<UINT32>(std::wcslen(text));
    const uint64_t key = HashMix(HashText(text, len),
                                 (static_cast<uint64_t>(font) << 32U) | std::bit_cast<uint32_t>(letterSpacingEm));
    CachedWidth& entry = widthCache_[key];
    entry.lastFrame = frameNo_;
    if (entry.width > 0.0f && entry.text == std::wstring_view(text, len)) {
        return entry.width;
    }
    detail::ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwriteFactory_->CreateTextLayout(text, len, fmt, 4096.0f, 128.0f, layout.Put())) || !layout) {
        return 0.0f;
    }
    layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    ApplyLayoutFeatures(layout.Get(), len, fmt->GetFontSize(), letterSpacingEm,
                        IsMonoFont(font) && static_cast<bool>(tabularTypography_), tabularTypography_.Get());
    DWRITE_TEXT_METRICS m{};
    layout->GetMetrics(&m);
    entry.text.assign(text, len);
    entry.width = m.widthIncludingTrailingWhitespace;
    return entry.width;
}

float GpuCanvas::SnapCoord(float dip) const noexcept {
    const float s = std::max(EffectiveScale(), 0.25f);
    return (std::floor(dip * s) + 0.5f) / s;
}

D2D1_RECT_F GpuCanvas::SnapRectForStroke(const D2D1_RECT_F& r) const noexcept {
    return D2D1::RectF(SnapCoord(r.left), SnapCoord(r.top), SnapCoord(r.right), SnapCoord(r.bottom));
}

void GpuCanvas::FillHatch(const D2D1_RECT_F& r, float radius, UINT32 rgbA, UINT32 rgbB,
                          float stripeDip, float alpha) noexcept {
    if (!d2dContext_ || !solidBrush_ || r.right <= r.left || r.bottom <= r.top) {
        return;
    }
    const float a = std::clamp(alpha, 0.0f, 1.0f);
    if (a <= 0.002f) {
        return;
    }
    const float w = std::max(1.5f, stripeDip);
    const float rr = std::max(0.0f, radius);
    const bool useLayer = (rr > 0.01f) && static_cast<bool>(d2dFactory_);

    detail::ComPtr<ID2D1RoundedRectangleGeometry> clipGeom;
    bool layerPushed = false;
    if (useLayer) {
        if (SUCCEEDED(d2dFactory_->CreateRoundedRectangleGeometry(D2D1::RoundedRect(r, rr, rr), clipGeom.Put())) &&
            clipGeom) {
            d2dContext_->PushLayer(
                D2D1::LayerParameters1(r, clipGeom.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                       D2D1::Matrix3x2F::Identity(), 1.0f, nullptr, D2D1_LAYER_OPTIONS1_NONE),
                nullptr);
            layerPushed = true;
        }
    }
    if (!layerPushed) {
        PushClip(r, true);
    }

    // Solid base (stripe B)
    solidBrush_->SetColor(D2D1::ColorF(rgbB, a));
    d2dContext_->FillRectangle(r, solidBrush_.Get());

    // Exact 45-degree diagonal stripes (stripe A) with perpendicular width = w, gap = w.
    const D2D1_ANTIALIAS_MODE prevAA = d2dContext_->GetAntialiasMode();
    d2dContext_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    solidBrush_->SetColor(D2D1::ColorF(rgbA, a));

    constexpr float kSqrt2 = 1.41421356f;
    const float pitchX = w * 2.0f * kSqrt2;
    const float pad    = w * 2.0f;
    const float height = (r.bottom - r.top) + pad * 2.0f;
    const float startX = r.left - height - pitchX;
    const float endX   = r.right + pitchX;
    const float yBot   = r.bottom + pad;
    const float yTop   = r.top - pad;

    for (float x0 = startX; x0 <= endX; x0 += pitchX) {
        d2dContext_->DrawLine(
            D2D1::Point2F(x0, yBot),
            D2D1::Point2F(x0 + height, yTop),
            solidBrush_.Get(),
            w);
    }

    d2dContext_->SetAntialiasMode(prevAA);

    if (layerPushed) {
        d2dContext_->PopLayer();
    } else {
        PopClip();
    }
}

void GpuCanvas::StrokeDashedRect(const D2D1_RECT_F& r, float radius, UINT32 rgb,
                                 float width, float alpha) noexcept {
    if (!d2dContext_ || !solidBrush_ || r.right <= r.left || r.bottom <= r.top || width <= 0.0f) {
        return;
    }
    const float a = std::clamp(alpha, 0.0f, 1.0f);
    if (a <= 0.002f) {
        return;
    }
    const D2D1_RECT_F ri = InsetStrokeRect(r, width);
    if (ri.right <= ri.left || ri.bottom <= ri.top) {
        return;
    }
    const float rr = std::max(0.0f, radius - width * 0.5f);
    solidBrush_->SetColor(D2D1::ColorF(rgb, a));
    ID2D1StrokeStyle* style = dashedStrokeStyle_.Get();
    if (rr <= 0.0f) {
        d2dContext_->DrawRectangle(ri, solidBrush_.Get(), width, style);
    } else {
        d2dContext_->DrawRoundedRectangle(D2D1::RoundedRect(ri, rr, rr), solidBrush_.Get(), width, style);
    }
}

void GpuCanvas::FillFigures(const float* ops, int opCount, float ox, float oy, float scale,
                            UINT32 rgb, float alpha) noexcept {
    const float a = std::clamp(alpha, 0.0f, 1.0f);
    if (!d2dContext_ || !d2dFactory_ || !solidBrush_ || ops == nullptr || scale <= 0.0f || a <= 0.002f) {
        return;
    }
    detail::ComPtr<ID2D1PathGeometry> path;
    detail::ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(d2dFactory_->CreatePathGeometry(path.Put())) || !path ||
        FAILED(path->Open(sink.Put())) || !sink) {
        return;
    }
    sink->SetFillMode(D2D1_FILL_MODE_ALTERNATE);
    const auto pt = [&](int i) noexcept { return D2D1::Point2F(ox + ops[i] * scale, oy + ops[i + 1] * scale); };
    bool open = false;
    for (int i = 0; i < opCount;) {
        const int op = static_cast<int>(ops[i]);
        const int len = op == 2 ? 7 : 3;
        if (i + len > opCount || (op != 0 && !open)) {
            break;
        }
        if (op == 0) {
            if (open) {
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            }
            sink->BeginFigure(pt(i + 1), D2D1_FIGURE_BEGIN_FILLED);
            open = true;
        } else if (op == 2) {
            sink->AddBezier(D2D1::BezierSegment(pt(i + 1), pt(i + 3), pt(i + 5)));
        } else {
            sink->AddLine(pt(i + 1));
        }
        i += len;
    }
    if (open) {
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    }
    if (FAILED(sink->Close())) {
        return;
    }
    solidBrush_->SetColor(D2D1::ColorF(rgb, a));
    d2dContext_->FillGeometry(path.Get(), solidBrush_.Get());
}

void GpuCanvas::StrokeOrthoPath(const float* pts, int pointCount, float elbowRadius,
                                UINT32 rgb, float width, float alpha,
                                bool dashed, float dashOffset) noexcept {
    if (!d2dContext_ || !d2dFactory_ || !solidBrush_ || pts == nullptr || pointCount < 2 || width <= 0.0f) {
        return;
    }
    const float a = std::clamp(alpha, 0.0f, 1.0f);
    if (a <= 0.002f) {
        return;
    }

    // Deduplicate consecutive coincident points so elbow tangents never degenerate.
    std::array<D2D1_POINT_2F, 64> stackPts{};
    std::vector<D2D1_POINT_2F> heapPts;
    D2D1_POINT_2F* clean = stackPts.data();
    size_t cap = stackPts.size();
    if (static_cast<size_t>(pointCount) > cap) {
        heapPts.resize(static_cast<size_t>(pointCount));
        clean = heapPts.data();
    }

    int count = 0;
    for (int i = 0; i < pointCount; ++i) {
        const D2D1_POINT_2F p = D2D1::Point2F(pts[i * 2], pts[i * 2 + 1]);
        if (count > 0) {
            const float dx = p.x - clean[count - 1].x;
            const float dy = p.y - clean[count - 1].y;
            if (dx * dx + dy * dy < 0.0001f) {
                continue;
            }
        }
        clean[count++] = p;
    }
    if (count < 2) {
        return;
    }

    detail::ComPtr<ID2D1PathGeometry> path;
    detail::ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(d2dFactory_->CreatePathGeometry(path.Put())) || !path ||
        FAILED(path->Open(sink.Put())) || !sink) {
        return;
    }

    sink->BeginFigure(clean[0], D2D1_FIGURE_BEGIN_HOLLOW);
    for (int i = 1; i + 1 < count; ++i) {
        const D2D1_POINT_2F pPrev = clean[i - 1];
        const D2D1_POINT_2F pCurr = clean[i];
        const D2D1_POINT_2F pNext = clean[i + 1];

        const float dx0 = pCurr.x - pPrev.x;
        const float dy0 = pCurr.y - pPrev.y;
        const float dx1 = pNext.x - pCurr.x;
        const float dy1 = pNext.y - pCurr.y;
        const float len0 = std::hypot(dx0, dy0);
        const float len1 = std::hypot(dx1, dy1);

        if (elbowRadius > 0.25f && len0 > 0.5f && len1 > 0.5f) {
            const float ux0 = dx0 / len0;
            const float uy0 = dy0 / len0;
            const float ux1 = dx1 / len1;
            const float uy1 = dy1 / len1;
            const float cross = std::fabs(ux0 * uy1 - uy0 * ux1);
            if (cross > 0.01f) {
                const float r = std::min({ elbowRadius, len0 * 0.5f, len1 * 0.5f });
                const D2D1_POINT_2F enter = D2D1::Point2F(pCurr.x - ux0 * r, pCurr.y - uy0 * r);
                const D2D1_POINT_2F exit  = D2D1::Point2F(pCurr.x + ux1 * r, pCurr.y + uy1 * r);
                sink->AddLine(enter);
                sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(pCurr, exit));
                continue;
            }
        }
        sink->AddLine(pCurr);
    }
    sink->AddLine(clean[count - 1]);
    sink->EndFigure(D2D1_FIGURE_END_OPEN);

    if (FAILED(sink->Close())) {
        return;
    }

    detail::ComPtr<ID2D1StrokeStyle> customDash;
    ID2D1StrokeStyle* style = roundStrokeStyle_.Get();
    if (dashed) {
        const FLOAT dashes[2] = { 6.0f, 4.0f };
        const D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_FLAT,
            D2D1_CAP_STYLE_FLAT,
            D2D1_CAP_STYLE_FLAT,
            D2D1_LINE_JOIN_ROUND,
            10.0f,
            D2D1_DASH_STYLE_CUSTOM,
            dashOffset);
        if (SUCCEEDED(d2dFactory_->CreateStrokeStyle(props, dashes, 2U, customDash.Put())) && customDash) {
            style = customDash.Get();
        } else {
            style = dashedStrokeStyle_.Get();
        }
    }

    solidBrush_->SetColor(D2D1::ColorF(rgb, a));
    d2dContext_->DrawGeometry(path.Get(), solidBrush_.Get(), width, style);
}

void GpuCanvas::Clear(UINT32 rgb) noexcept {
    if (d2dContext_) {
        d2dContext_->Clear(D2D1::ColorF(rgb, 1.0f));
    }
}

} // namespace mask::ui
