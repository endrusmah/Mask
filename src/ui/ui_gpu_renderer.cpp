// Direct3D 11 + DXGI Flip-Model + Direct2D 1.1 + DirectWrite GPU canvas.
// Owner: UI-foundation specialist.
//
// Cosmic HLSL shader, frosted-glass sheen, and glow passes have been stripped. Legacy public
// helpers remain temporarily as crisp flat equivalents until Wave 2 removes legacy views.

#include "ui/ui_gpu_renderer.hpp"

#ifdef _MSC_VER
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <iterator>

namespace mask::ui {

namespace {

detail::ComPtr<ID2D1LinearGradientBrush> MakeLinearBrush(
    ID2D1DeviceContext* ctx,
    const D2D1_POINT_2F& p0,
    const D2D1_POINT_2F& p1,
    const D2D1_GRADIENT_STOP* stops,
    UINT32 stopCount
) noexcept {
    detail::ComPtr<ID2D1GradientStopCollection> stopCol;
    if (FAILED(ctx->CreateGradientStopCollection(
            stops, stopCount, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, stopCol.Put())) || !stopCol) {
        return {};
    }
    detail::ComPtr<ID2D1LinearGradientBrush> brush;
    ctx->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(p0, p1), stopCol.Get(), brush.Put());
    return brush;
}

void FillShape(ID2D1DeviceContext* ctx, const D2D1_RECT_F& r, float radius, ID2D1Brush* brush) noexcept {
    if (radius <= 0.0f) {
        ctx->FillRectangle(r, brush);
    } else {
        ctx->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brush);
    }
}

void DrawInsetShape(ID2D1DeviceContext* ctx, const D2D1_RECT_F& r, float radius,
                    ID2D1Brush* brush, float width, ID2D1StrokeStyle* style = nullptr) noexcept {
    const float h = width * 0.5f;
    const D2D1_RECT_F ri = D2D1::RectF(r.left + h, r.top + h, r.right - h, r.bottom - h);
    if (ri.right <= ri.left || ri.bottom <= ri.top) {
        return;
    }
    const float rr = std::max(0.0f, radius - h);
    if (rr <= 0.0f) {
        ctx->DrawRectangle(ri, brush, width, style);
    } else {
        ctx->DrawRoundedRectangle(D2D1::RoundedRect(ri, rr, rr), brush, width, style);
    }
}

} // namespace

GpuCanvas::~GpuCanvas() noexcept {
    Shutdown();
}

bool GpuCanvas::Initialize(HWND hwnd) noexcept {
    hwnd_ = hwnd;
    if (!EnsureFactoriesAndFonts()) {
        return false;
    }
    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        const UINT winDpi = GetDpiForWindow(hwnd_);
        dpi_ = (winDpi > 0U) ? static_cast<float>(winDpi) : 96.0f;
        RECT rc{};
        if (GetClientRect(hwnd_, &rc)) {
            const UINT pw = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
            const UINT ph = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));
            return EnsureDeviceAndSwapChain(hwnd_, pw, ph);
        }
    }
    return true;
}

void GpuCanvas::Shutdown() noexcept {
    DiscardDeviceResources();
    tabularTypography_.Reset();
    dashedStrokeStyle_.Reset();
    roundStrokeStyle_.Reset();
    ReleaseMonoTextFormats();

    for (IDWriteTextFormat** fmt : AllFormats()) {
        if (*fmt != nullptr) {
            (*fmt)->Release();
            *fmt = nullptr;
        }
    }
    dwriteFactory_.Reset();
    d2dFactory_.Reset();
    hwnd_ = nullptr;
    widthPx_ = 0U;
    heightPx_ = 0U;
    inFrame_ = false;
}

void GpuCanvas::Resize(UINT pixelW, UINT pixelH) noexcept {
    if (pixelW == 0U || pixelH == 0U) {
        return;
    }
    if (pixelW == widthPx_ && pixelH == heightPx_ && swapChain_ && d2dTargetBitmap_) {
        return;
    }
    if (!swapChain_) {
        widthPx_ = pixelW;
        heightPx_ = pixelH;
        return;
    }
    ResizeSwapChainInternal(pixelW, pixelH);
}

void GpuCanvas::ApplyEffectiveDpi() noexcept {
    if (d2dContext_) {
        const float eff = EffectiveDpi();
        d2dContext_->SetDpi(eff, eff);
    }
}

void GpuCanvas::SetDpi(float dpi) noexcept {
    dpi_ = (dpi >= 48.0f && dpi <= 480.0f) ? dpi : 96.0f;
    ApplyEffectiveDpi();
}

void GpuCanvas::SetUiScale(float uiScale) noexcept {
    uiScale_ = std::clamp(uiScale, kMinUiScale, kMaxUiScale);
    ApplyEffectiveDpi();
}

void GpuCanvas::SetShaderQuality(uint8_t quality) noexcept {
    shaderQuality_ = (quality <= static_cast<uint8_t>(ShaderQuality::Static)) ? quality : 0U;
}

void GpuCanvas::TrimGpu() noexcept {
    if (inFrame_) {
        return;
    }
    pixelGridBitmap_.Reset();
    pixelGridW_ = 0U;
    pixelGridH_ = 0U;
    if (d2dContext_) {
        d2dContext_->SetTarget(nullptr);
    }
    if (d3dContext_) {
        ID3D11RenderTargetView* nullRtv = nullptr;
        d3dContext_->OMSetRenderTargets(1U, &nullRtv, nullptr);
        d3dContext_->ClearState();
        d3dContext_->Flush();
    }
    if (dxgiDevice3_) {
        dxgiDevice3_->Trim();
    }
}

bool GpuCanvas::PrepareFrameTarget(HWND hwnd, UINT pixelW, UINT pixelH, float dpi, UINT32 clearRgb) noexcept {
    if (hwnd == nullptr || !IsWindow(hwnd) || pixelW == 0U || pixelH == 0U) {
        return false;
    }
    if (!EnsureFactoriesAndFonts()) {
        return false;
    }

    dpi_ = (dpi >= 48.0f && dpi <= 480.0f) ? dpi : 96.0f;

    if (hwnd_ != hwnd) {
        DiscardSwapChainResources();
        hwnd_ = hwnd;
    }

    if (!EnsureDeviceAndSwapChain(hwnd, pixelW, pixelH)) {
        return false;
    }
    if (pixelW != widthPx_ || pixelH != heightPx_) {
        if (!ResizeSwapChainInternal(pixelW, pixelH)) {
            return false;
        }
    }

    if (!d2dTargetBitmap_ || !d2dContext_ || !solidBrush_) {
        return false;
    }

    // Wait until the display is ready for another frame, so the input read right after this call
    // is as fresh as possible (one queued frame at most).
    if (frameWaitable_ != nullptr) {
        (void)WaitForSingleObjectEx(frameWaitable_, 50U, FALSE);
    }
    TrimTextCaches();
    clipDepth_ = 0U;
    d2dContext_->SetTarget(d2dTargetBitmap_.Get());
    ApplyEffectiveDpi();
    d2dContext_->BeginDraw();
    d2dContext_->SetTransform(D2D1::Matrix3x2F::Identity());
    d2dContext_->Clear(D2D1::ColorF(clearRgb, 1.0f));
    inFrame_ = true;
    return true;
}

bool GpuCanvas::BeginFrameMono(HWND hwnd, UINT pixelW, UINT pixelH, float dpi, UINT32 clearRgb) noexcept {
    return PrepareFrameTarget(hwnd, pixelW, pixelH, dpi, clearRgb);
}

bool GpuCanvas::BeginFrame(HWND hwnd, UINT pixelW, UINT pixelH, float dpi,
                           bool, float, float, float, bool, UINT32, UINT32,
                           int shaderQuality) noexcept {
    if (shaderQuality >= 0) {
        SetShaderQuality(static_cast<uint8_t>(std::clamp(shaderQuality, 0, 2)));
    }
    return PrepareFrameTarget(hwnd, pixelW, pixelH, dpi, 0x000000U);
}

bool GpuCanvas::EndFrame(bool vsync) noexcept {
    if (!inFrame_) {
        return false;
    }
    while (clipDepth_ > 0U) {
        PopClip();
    }
    inFrame_ = false;

    if (!d2dContext_ || !swapChain_) {
        return false;
    }

    const HRESULT d2dHr = d2dContext_->EndDraw();
    d2dContext_->SetTarget(nullptr);

    if (d2dHr == static_cast<HRESULT>(D2DERR_RECREATE_TARGET)) {
        DiscardDeviceResources();
        return false;
    }
    if (FAILED(d2dHr)) {
        return false;
    }

    const HRESULT presHr = swapChain_->Present(vsync ? 1U : 0U, 0U);
    occluded_ = presHr == DXGI_STATUS_OCCLUDED;
    if (occluded_) {
        return true;
    }
    if (presHr == DXGI_ERROR_DEVICE_REMOVED || presHr == DXGI_ERROR_DEVICE_RESET) {
        DiscardDeviceResources();
        return false;
    }
    return SUCCEEDED(presHr);
}

bool GpuCanvas::IsOccluded() noexcept {
    if (occluded_ && swapChain_) {
        occluded_ = swapChain_->Present(0U, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED;
    }
    return occluded_;
}

bool GpuCanvas::CurrentClip(D2D1_RECT_F& out) const noexcept {
    if (clipDepth_ == 0U) {
        return false;
    }
    out = clipStack_[clipDepth_ - 1U];
    return true;
}

void GpuCanvas::SetTransform(const D2D1_MATRIX_3X2_F& m) noexcept {
    if (d2dContext_) {
        d2dContext_->SetTransform(m);
    }
}

void GpuCanvas::ResetTransform() noexcept {
    if (d2dContext_) {
        d2dContext_->SetTransform(D2D1::Matrix3x2F::Identity());
    }
}

void GpuCanvas::PushClip(const D2D1_RECT_F& r, bool antialiased) noexcept {
    if (!d2dContext_) {
        return;
    }
    D2D1_RECT_F effective = r;
    if (clipDepth_ > 0U) {
        const D2D1_RECT_F& prev = clipStack_[clipDepth_ - 1U];
        effective.left   = std::max(effective.left, prev.left);
        effective.top    = std::max(effective.top, prev.top);
        effective.right  = std::min(effective.right, prev.right);
        effective.bottom = std::min(effective.bottom, prev.bottom);
    }
    d2dContext_->PushAxisAlignedClip(
        r,
        antialiased ? D2D1_ANTIALIAS_MODE_PER_PRIMITIVE : D2D1_ANTIALIAS_MODE_ALIASED);
    if (clipDepth_ < clipStack_.size()) {
        clipStack_[clipDepth_++] = effective;
    }
}

void GpuCanvas::PopClip() noexcept {
    if (!d2dContext_ || clipDepth_ == 0U) {
        return;
    }
    d2dContext_->PopAxisAlignedClip();
    --clipDepth_;
}

void GpuCanvas::FillRoundRect(const D2D1_RECT_F& r, float radius, UINT32 rgb, float alpha) noexcept {
    if (!d2dContext_ || !solidBrush_ || r.right <= r.left || r.bottom <= r.top) {
        return;
    }
    solidBrush_->SetColor(D2D1::ColorF(rgb, std::clamp(alpha, 0.0f, 1.0f)));
    FillShape(d2dContext_.Get(), r, radius, solidBrush_.Get());
}

void GpuCanvas::FillRectRgba(const D2D1_RECT_F& r, float radius, UINT32 rgba, float alphaMul) noexcept {
    if (!d2dContext_ || !solidBrush_ || r.right <= r.left || r.bottom <= r.top) {
        return;
    }
    solidBrush_->SetColor(ColorFromRgba(rgba, alphaMul));
    FillShape(d2dContext_.Get(), r, radius, solidBrush_.Get());
}

void GpuCanvas::StrokeRoundRect(const D2D1_RECT_F& r, float radius, UINT32 rgb,
                                float width, float alpha) noexcept {
    if (!d2dContext_ || !solidBrush_ || r.right <= r.left || r.bottom <= r.top) {
        return;
    }
    solidBrush_->SetColor(D2D1::ColorF(rgb, std::clamp(alpha, 0.0f, 1.0f)));
    DrawInsetShape(d2dContext_.Get(), r, radius, solidBrush_.Get(), width);
}

void GpuCanvas::StrokeRectRgba(const D2D1_RECT_F& r, float radius, UINT32 rgba,
                               float width, float alphaMul) noexcept {
    if (!d2dContext_ || !solidBrush_ || r.right <= r.left || r.bottom <= r.top) {
        return;
    }
    solidBrush_->SetColor(ColorFromRgba(rgba, alphaMul));
    DrawInsetShape(d2dContext_.Get(), r, radius, solidBrush_.Get(), width);
}

void GpuCanvas::FillCircle(float cx, float cy, float radius, UINT32 rgb, float alpha) noexcept {
    if (!d2dContext_ || !solidBrush_ || radius <= 0.0f) {
        return;
    }
    solidBrush_->SetColor(D2D1::ColorF(rgb, std::clamp(alpha, 0.0f, 1.0f)));
    d2dContext_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius), solidBrush_.Get());
}

void GpuCanvas::StrokeCircle(float cx, float cy, float radius, UINT32 rgb,
                             float width, float alpha) noexcept {
    if (!d2dContext_ || !solidBrush_ || radius <= 0.0f) {
        return;
    }
    solidBrush_->SetColor(D2D1::ColorF(rgb, std::clamp(alpha, 0.0f, 1.0f)));
    d2dContext_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius), solidBrush_.Get(), width);
}

void GpuCanvas::Line(float x0, float y0, float x1, float y1, UINT32 rgb,
                     float width, float alpha) noexcept {
    if (!d2dContext_ || !solidBrush_) {
        return;
    }
    solidBrush_->SetColor(D2D1::ColorF(rgb, std::clamp(alpha, 0.0f, 1.0f)));
    d2dContext_->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y1), solidBrush_.Get(), width);
}

void GpuCanvas::Text(const wchar_t* text, IDWriteTextFormat* fmt, const D2D1_RECT_F& r, UINT32 rgb,
                     DWRITE_TEXT_ALIGNMENT h, DWRITE_PARAGRAPH_ALIGNMENT v, float alpha) noexcept {
    if (!d2dContext_ || !solidBrush_ || fmt == nullptr || text == nullptr || r.right <= r.left) {
        return;
    }
    const UINT32 len = static_cast<UINT32>(std::wcslen(text));
    if (len == 0U) {
        return;
    }
    fmt->SetTextAlignment(h);
    fmt->SetParagraphAlignment(v);
    solidBrush_->SetColor(D2D1::ColorF(rgb, std::clamp(alpha, 0.0f, 1.0f)));

    if (fmt == fNum && dwriteFactory_ && tabularTypography_) {
        detail::ComPtr<IDWriteTextLayout> layout;
        const float w = std::max(1.0f, r.right - r.left);
        const float ht = std::max(1.0f, r.bottom - r.top);
        if (SUCCEEDED(dwriteFactory_->CreateTextLayout(text, len, fmt, w, ht, layout.Put())) && layout) {
            layout->SetTypography(tabularTypography_.Get(), DWRITE_TEXT_RANGE{ 0U, len });
            d2dContext_->DrawTextLayout(
                D2D1::Point2F(r.left, r.top),
                layout.Get(),
                solidBrush_.Get(),
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
            return;
        }
    }
    d2dContext_->DrawText(text, len, fmt, r, solidBrush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

float GpuCanvas::MeasureWidth(const wchar_t* text, IDWriteTextFormat* fmt) const noexcept {
    if (!dwriteFactory_ || fmt == nullptr || text == nullptr || text[0] == L'\0') {
        return 0.0f;
    }
    const UINT32 len = static_cast<UINT32>(std::wcslen(text));
    detail::ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwriteFactory_->CreateTextLayout(text, len, fmt, 4096.0f, 128.0f, layout.Put())) || !layout) {
        return 0.0f;
    }
    if (fmt == fNum && tabularTypography_) {
        layout->SetTypography(tabularTypography_.Get(), DWRITE_TEXT_RANGE{ 0U, len });
    }
    DWRITE_TEXT_METRICS m{};
    layout->GetMetrics(&m);
    return m.widthIncludingTrailingWhitespace;
}

// =====================================================================================
//  Legacy Compatibility Helpers (crisp flat non-glowing equivalents)
// =====================================================================================

void GpuCanvas::FillLinearRect(const D2D1_RECT_F& r, float radius,
                               UINT32 colorTop, float aTop,
                               UINT32 colorBot, float aBot,
                               bool horizontal) noexcept {
    if (!d2dContext_ || r.right <= r.left || r.bottom <= r.top) {
        return;
    }
    const D2D1_GRADIENT_STOP stops[2] = {
        { 0.0f, D2D1::ColorF(colorTop, std::clamp(aTop, 0.0f, 1.0f)) },
        { 1.0f, D2D1::ColorF(colorBot, std::clamp(aBot, 0.0f, 1.0f)) }
    };
    const auto brush = MakeLinearBrush(
        d2dContext_.Get(),
        D2D1::Point2F(r.left, r.top),
        horizontal ? D2D1::Point2F(r.right, r.top) : D2D1::Point2F(r.left, r.bottom),
        stops, 2U);
    if (brush) {
        FillShape(d2dContext_.Get(), r, radius, brush.Get());
    }
}

void GpuCanvas::FillRadialGlow(float, float, float, float, UINT32, float, UINT32, float) noexcept {
    // Glows are removed in the monochrome Swiss-instrument renderer.
}

void GpuCanvas::StrokeGradientRoundRect(const D2D1_RECT_F& r, float radius,
                                        UINT32 rgbStart, UINT32,
                                        float width, float alpha, float) noexcept {
    if (alpha <= 0.002f || width <= 0.0f) {
        return;
    }
    StrokeRoundRect(r, radius, rgbStart, width, alpha);
}

void GpuCanvas::FillGlassPanel(const D2D1_RECT_F& r, float radius,
                               UINT32 baseRgb, float fillAlpha, float borderAlpha,
                               bool hovered) noexcept {
    FillRoundRect(r, radius, baseRgb, std::clamp(fillAlpha, 0.0f, 1.0f));
    if (borderAlpha > 0.002f) {
        StrokeRoundRect(r, radius, hovered ? 0x5E5E5EU : 0x262626U, 1.0f,
                        std::clamp(borderAlpha * (hovered ? 1.5f : 1.0f), 0.0f, 1.0f));
    }
}

void GpuCanvas::FillGlassCard(const D2D1_RECT_F& r, float radius,
                              UINT32 fillTopRgba, UINT32, UINT32 borderRgba,
                              float, float, float, bool, UINT32) noexcept {
    FillRectRgba(r, radius, fillTopRgba, 1.0f);
    StrokeRectRgba(r, radius, borderRgba, 1.0f, 1.0f);
}

void GpuCanvas::DrawFlowArrow(float x1, float y1, float x2, float y2,
                              UINT32 rgb, float alpha, bool hoveredPlus) noexcept {
    if (!d2dContext_ || !solidBrush_) {
        return;
    }
    const float a = std::clamp(alpha, 0.0f, 1.0f);
    if (a <= 0.002f) {
        return;
    }
    const float dx = x2 - x1;
    const float dy = y2 - y1;
    const float len = std::hypot(dx, dy);
    if (len < 2.0f) {
        return;
    }
    const float ux = dx / len;
    const float uy = dy / len;
    const float nx = -uy;
    const float ny = ux;
    const float headLen = std::clamp(len * 0.24f, 4.5f, 6.5f);
    const float headW   = headLen * 0.58f;

    const D2D1_POINT_2F start    = D2D1::Point2F(x1, y1);
    const D2D1_POINT_2F tip      = D2D1::Point2F(x2, y2);
    const D2D1_POINT_2F shaftEnd = D2D1::Point2F(x2 - ux * 1.0f, y2 - uy * 1.0f);
    const D2D1_POINT_2F wingA    = D2D1::Point2F(x2 - ux * headLen + nx * headW, y2 - uy * headLen + ny * headW);
    const D2D1_POINT_2F wingB    = D2D1::Point2F(x2 - ux * headLen - nx * headW, y2 - uy * headLen - ny * headW);

    solidBrush_->SetColor(D2D1::ColorF(rgb, a));
    ID2D1StrokeStyle* style = roundStrokeStyle_.Get();
    d2dContext_->DrawLine(start, shaftEnd, solidBrush_.Get(), hoveredPlus ? 1.8f : 1.25f, style);
    d2dContext_->DrawLine(wingA, tip, solidBrush_.Get(), 1.25f, style);
    d2dContext_->DrawLine(wingB, tip, solidBrush_.Get(), 1.25f, style);

    if (hoveredPlus) {
        const float mx = (x1 + x2) * 0.5f;
        const float my = (y1 + y2) * 0.5f;
        FillCircle(mx, my, 7.0f, 0x0A0A0AU, a);
        StrokeCircle(mx, my, 7.0f, rgb, 1.0f, a);
        Line(mx - 3.0f, my, mx + 3.0f, my, rgb, 1.2f, a);
        Line(mx, my - 3.0f, mx, my + 3.0f, rgb, 1.2f, a);
    }
}

void GpuCanvas::DrawOscilloscopeWave(const D2D1_RECT_F& r, double cps, double dutyPct,
                                     double, float phaseSec, UINT32 rgb) noexcept {
    if (!d2dContext_ || !d2dFactory_ || !solidBrush_ ||
        r.right <= r.left + 8.0f || r.bottom <= r.top + 8.0f) {
        return;
    }
    FillRoundRect(r, 2.0f, 0x000000U, 1.0f);
    StrokeRoundRect(r, 2.0f, 0x262626U, 1.0f, 1.0f);
    PushClip(D2D1::RectF(r.left + 1.0f, r.top + 1.0f, r.right - 1.0f, r.bottom - 1.0f));

    const float padX  = 4.0f;
    const float plotL = r.left + padX;
    const float plotR = r.right - padX;
    const float plotW = std::max(4.0f, plotR - plotL);
    const float h     = r.bottom - r.top;
    const float topY  = r.top + std::max(4.0f, h * 0.22f);
    const float baseY = r.bottom - std::max(4.0f, h * 0.22f);

    const float visCycles = (cps > 0.0)
        ? std::clamp(3.0f + static_cast<float>(std::log10(std::max(1.0, cps))) * 1.6f, 3.0f, 8.0f)
        : 4.0f;
    const float cycleW = plotW / visCycles;
    const float duty   = std::clamp(static_cast<float>(dutyPct) / 100.0f, 0.08f, 0.92f);
    const float phase  = (phaseSec > 0.0f) ? std::fmod(phaseSec, 1.0f) : 0.0f;
    const int maxCyc   = static_cast<int>(std::ceil(visCycles)) + 2;

    detail::ComPtr<ID2D1PathGeometry> wavePath;
    detail::ComPtr<ID2D1GeometrySink> sink;
    if (SUCCEEDED(d2dFactory_->CreatePathGeometry(wavePath.Put())) && wavePath &&
        SUCCEEDED(wavePath->Open(sink.Put())) && sink) {
        bool started = false;
        for (int k = -1; k <= maxCyc; ++k) {
            const float x0 = plotL + (static_cast<float>(k) - phase) * cycleW;
            const float x1 = x0 + cycleW * duty;
            const float x2 = x0 + cycleW;
            if (!started) {
                sink->BeginFigure(D2D1::Point2F(x0, baseY), D2D1_FIGURE_BEGIN_HOLLOW);
                started = true;
            }
            sink->AddLine(D2D1::Point2F(x0, topY));
            sink->AddLine(D2D1::Point2F(x1, topY));
            sink->AddLine(D2D1::Point2F(x1, baseY));
            sink->AddLine(D2D1::Point2F(x2, baseY));
        }
        if (started) {
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
        }
        if (SUCCEEDED(sink->Close())) {
            solidBrush_->SetColor(D2D1::ColorF(rgb, 1.0f));
            d2dContext_->DrawGeometry(wavePath.Get(), solidBrush_.Get(), 1.25f);
        }
    }
    PopClip();
}

void GpuCanvas::DrawOffsetCurveGraph(const D2D1_RECT_F& r, const float* ptsXY,
                                     int pointCount, UINT32 rgb) noexcept {
    if (!d2dContext_ || !d2dFactory_ || !solidBrush_ ||
        r.right <= r.left + 8.0f || r.bottom <= r.top + 8.0f) {
        return;
    }
    FillRoundRect(r, 2.0f, 0x000000U, 1.0f);
    StrokeRoundRect(r, 2.0f, 0x262626U, 1.0f, 1.0f);
    PushClip(D2D1::RectF(r.left + 1.0f, r.top + 1.0f, r.right - 1.0f, r.bottom - 1.0f));

    const float pL = r.left + 6.0f;
    const float pR = r.right - 6.0f;
    const float pT = r.top + 6.0f;
    const float pB = r.bottom - 6.0f;
    const float pW = std::max(4.0f, pR - pL);
    const float pH = std::max(4.0f, pB - pT);

    static constexpr float kDefaultPts[6] = { 0.0f, 0.0f, 0.5f, 0.3f, 1.0f, 1.0f };
    const float* src = (ptsXY != nullptr && pointCount >= 2) ? ptsXY : kDefaultPts;
    const int count  = (ptsXY != nullptr && pointCount >= 2) ? std::min(pointCount, 64) : 3;

    float minX = src[0], maxX = src[0], minY = src[1], maxY = src[1];
    for (int i = 1; i < count; ++i) {
        minX = std::min(minX, src[i * 2]);
        maxX = std::max(maxX, src[i * 2]);
        minY = std::min(minY, src[i * 2 + 1]);
        maxY = std::max(maxY, src[i * 2 + 1]);
    }
    const float xSpan = (maxX > minX + 1e-4f) ? (maxX - minX) : 1.0f;
    const float ySpan = (maxY > minY + 1e-4f) ? (maxY - minY) : 1.0f;

    std::array<D2D1_POINT_2F, 64> pts{};
    for (int i = 0; i < count; ++i) {
        const float tx = std::clamp((src[i * 2] - minX) / xSpan, 0.0f, 1.0f);
        const float ty = std::clamp((src[i * 2 + 1] - minY) / ySpan, 0.0f, 1.0f);
        pts[static_cast<size_t>(i)] = D2D1::Point2F(pL + tx * pW, pB - ty * pH);
    }

    for (int i = 0; i + 1 < count; ++i) {
        const D2D1_POINT_2F a = pts[static_cast<size_t>(i)];
        const D2D1_POINT_2F b = pts[static_cast<size_t>(i + 1)];
        Line(a.x, a.y, b.x, b.y, rgb, 1.4f, 1.0f);
    }
    for (int i = 0; i < count; ++i) {
        const D2D1_POINT_2F pt = pts[static_cast<size_t>(i)];
        FillCircle(pt.x, pt.y, 2.5f, 0x000000U, 1.0f);
        StrokeCircle(pt.x, pt.y, 2.5f, rgb, 1.0f, 1.0f);
    }
    PopClip();
}

void GpuCanvas::DrawLoopBracket(const D2D1_RECT_F& r, const wchar_t* label, UINT32 rgb) noexcept {
    if (!d2dContext_ || !solidBrush_ || r.right <= r.left + 8.0f || r.bottom <= r.top + 8.0f) {
        return;
    }
    StrokeDashedRect(r, 4.0f, rgb, 1.0f, 0.65f);
    Line(r.left + 1.0f, r.top + 4.0f, r.left + 1.0f, r.bottom - 4.0f, rgb, 2.0f, 0.90f);

    if (label != nullptr && label[0] != L'\0' && fMini != nullptr) {
        const float textW = MeasureWidth(label, fMini);
        const float pillW = std::min(r.right - r.left - 16.0f, std::max(28.0f, textW + 12.0f));
        const D2D1_RECT_F pill = D2D1::RectF(r.left + 8.0f, r.top + 4.0f, r.left + 8.0f + pillW, r.top + 20.0f);
        FillRoundRect(pill, 2.0f, 0x0A0A0AU, 1.0f);
        StrokeRoundRect(pill, 2.0f, rgb, 1.0f, 0.85f);
        Text(label, fMini, pill, rgb, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, 1.0f);
    }
}

void GpuCanvas::DrawPixelGridBitmap(const D2D1_RECT_F& r, const uint32_t* pixelsXrgb,
                                    int texW, int texH, float cornerRadius, float alpha) noexcept {
    if (!d2dContext_ || pixelsXrgb == nullptr || texW <= 0 || texH <= 0 ||
        r.right <= r.left || r.bottom <= r.top) {
        return;
    }
    const UINT uw = static_cast<UINT>(std::min(texW, 256));
    const UINT uh = static_cast<UINT>(std::min(texH, 256));
    const float a = std::clamp(alpha, 0.0f, 1.0f);
    if (a <= 0.002f) {
        return;
    }

    if (!pixelGridBitmap_ || pixelGridW_ != uw || pixelGridH_ != uh) {
        pixelGridBitmap_.Reset();
        pixelGridW_ = 0U;
        pixelGridH_ = 0U;
        const D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f,
            96.0f);
        if (FAILED(d2dContext_->CreateBitmap(D2D1::SizeU(uw, uh), nullptr, 0U, &bp, pixelGridBitmap_.Put())) ||
            !pixelGridBitmap_) {
            return;
        }
        pixelGridW_ = uw;
        pixelGridH_ = uh;
    }

    const size_t total = static_cast<size_t>(uw) * static_cast<size_t>(uh);
    pixelStaging_.resize(total);
    for (size_t i = 0; i < total; ++i) {
        pixelStaging_[i] = pixelsXrgb[i] | 0xFF000000U;
    }

    if (FAILED(pixelGridBitmap_->CopyFromMemory(nullptr, pixelStaging_.data(), uw * 4U))) {
        return;
    }

    const D2D1_RECT_F src = D2D1::RectF(0.0f, 0.0f, static_cast<float>(uw), static_cast<float>(uh));
    d2dContext_->DrawBitmap(
        pixelGridBitmap_.Get(),
        &r,
        a,
        D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
        &src,
        nullptr);

    if (cornerRadius > 0.0f) {
        StrokeRoundRect(r, cornerRadius, 0x262626U, 1.0f, a);
    }
}

void GpuCanvas::DrawColorSwatchAndLoupe(const D2D1_RECT_F& r, UINT32 targetRgb,
                                        const uint32_t* loupePixels,
                                        const uint8_t* loupeMatchMask,
                                        int loupeSize, int sampleRadius,
                                        UINT32 accentRgb, bool matched,
                                        bool showGridAndReticle) noexcept {
    if (!d2dContext_ || !solidBrush_ || r.right <= r.left + 4.0f || r.bottom <= r.top + 4.0f) {
        return;
    }
    const UINT32 borderCol = matched ? 0xFFFFFFU : accentRgb;
    FillRoundRect(r, 0.0f, 0x000000U, 1.0f);

    const float inset = (r.right - r.left >= 64.0f) ? 2.0f : 1.0f;
    const D2D1_RECT_F inner = D2D1::RectF(r.left + inset, r.top + inset, r.right - inset, r.bottom - inset);

    if (loupePixels == nullptr || loupeSize <= 0) {
        FillRoundRect(inner, 0.0f, targetRgb, 1.0f);
        StrokeRoundRect(r, 0.0f, borderCol, 1.0f, 1.0f);
        return;
    }

    const int n = std::clamp(loupeSize, 1, 64);
    const size_t total = static_cast<size_t>(n) * static_cast<size_t>(n);

    if (!pixelGridBitmap_ || pixelGridW_ != static_cast<UINT>(n) || pixelGridH_ != static_cast<UINT>(n)) {
        pixelGridBitmap_.Reset();
        pixelGridW_ = 0U;
        pixelGridH_ = 0U;
        const D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f,
            96.0f);
        if (SUCCEEDED(d2dContext_->CreateBitmap(
                D2D1::SizeU(static_cast<UINT>(n), static_cast<UINT>(n)),
                nullptr, 0U, &bp, pixelGridBitmap_.Put())) && pixelGridBitmap_) {
            pixelGridW_ = static_cast<UINT>(n);
            pixelGridH_ = static_cast<UINT>(n);
        }
    }

    if (pixelGridBitmap_) {
        pixelStaging_.resize(total);
        for (size_t i = 0; i < total; ++i) {
            uint32_t rgb = loupePixels[i] & 0x00FFFFFFU;
            if (loupeMatchMask != nullptr && (loupeMatchMask[i] & 1U) == 0U) {
                rgb = LerpRgb(rgb, 0x000000U, 0.45f);
            }
            pixelStaging_[i] = rgb | 0xFF000000U;
        }
        if (SUCCEEDED(pixelGridBitmap_->CopyFromMemory(nullptr, pixelStaging_.data(), static_cast<UINT>(n) * 4U))) {
            const D2D1_RECT_F src = D2D1::RectF(0.0f, 0.0f, static_cast<float>(n), static_cast<float>(n));
            d2dContext_->DrawBitmap(
                pixelGridBitmap_.Get(),
                &inner,
                1.0f,
                D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
                &src,
                nullptr);
        }
    }

    const float cellW = (inner.right - inner.left) / static_cast<float>(n);
    const float cellH = (inner.bottom - inner.top) / static_cast<float>(n);

    if (showGridAndReticle && cellW >= 3.5f) {
        const D2D1_ANTIALIAS_MODE prevAA = d2dContext_->GetAntialiasMode();
        d2dContext_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        for (int g = 1; g < n; ++g) {
            const float gx = inner.left + static_cast<float>(g) * cellW;
            const float gy = inner.top + static_cast<float>(g) * cellH;
            Line(gx, inner.top, gx, inner.bottom, 0x000000U, 1.0f, 0.25f);
            Line(inner.left, gy, inner.right, gy, 0x000000U, 1.0f, 0.25f);
        }
        const int half = n / 2;
        const int sr = std::clamp(sampleRadius, 0, half);
        if (sr > 0) {
            const D2D1_RECT_F roiR = D2D1::RectF(
                inner.left + static_cast<float>(half - sr) * cellW,
                inner.top + static_cast<float>(half - sr) * cellH,
                inner.left + static_cast<float>(half + sr + 1) * cellW,
                inner.top + static_cast<float>(half + sr + 1) * cellH);
            StrokeRoundRect(roiR, 0.0f, 0xFFFFFFU, 1.0f, 0.85f);
        }
        const D2D1_RECT_F cCell = D2D1::RectF(
            inner.left + static_cast<float>(half) * cellW,
            inner.top + static_cast<float>(half) * cellH,
            inner.left + static_cast<float>(half + 1) * cellW,
            inner.top + static_cast<float>(half + 1) * cellH);
        StrokeRoundRect(cCell, 0.0f, 0xFFFFFFU, 1.0f, 1.0f);
        d2dContext_->SetAntialiasMode(prevAA);
    }

    StrokeRoundRect(r, 0.0f, borderCol, 1.0f, 1.0f);
}

void GpuCanvas::DrawGlowSegment(float x0, float y0, float x1, float y1,
                                UINT32 color, float coreWidth, float, float alpha) noexcept {
    Line(x0, y0, x1, y1, color, coreWidth, alpha);
}

void GpuCanvas::DrawToggleSwitch(const D2D1_RECT_F& r, float slideT, float,
                                 UINT32 accentRgb, UINT32,
                                 bool hovered, float alpha) noexcept {
    if (!d2dContext_ || !solidBrush_ || r.right <= r.left || r.bottom <= r.top) {
        return;
    }
    const float st = std::clamp(slideT, 0.0f, 1.0f);
    const float a  = std::clamp(alpha, 0.0f, 1.0f);
    const float w  = r.right - r.left;
    const float h  = r.bottom - r.top;

    FillRoundRect(r, 2.0f, st > 0.5f ? accentRgb : 0x121212U, a);
    StrokeRoundRect(r, 2.0f, hovered ? 0xFFFFFFU : (st > 0.5f ? accentRgb : 0x5E5E5EU), 1.0f, a);

    const float pad = 3.0f;
    const float knobW = std::max(4.0f, h - pad * 2.0f);
    const float travel = std::max(0.0f, w - pad * 2.0f - knobW);
    const float kx = r.left + pad + st * travel;
    const D2D1_RECT_F knob = D2D1::RectF(kx, r.top + pad, kx + knobW, r.bottom - pad);
    FillRoundRect(knob, 1.0f, st > 0.5f ? 0x000000U : 0x8C8C8CU, a);
}

// =====================================================================================
//  Factories, Text Formats, Device & SwapChain
// =====================================================================================

std::array<IDWriteTextFormat**, 11> GpuCanvas::AllFormats() noexcept {
    return {
        &fHero, &fTitle, &fHeading, &fBody, &fBodyStrong,
        &fSmall, &fLabel, &fNum, &fKey, &fAxis, &fMini
    };
}

bool GpuCanvas::EnsureFactoriesAndFonts() noexcept {
    if (!d2dFactory_) {
        if (FAILED(D2D1CreateFactory(
                D2D1_FACTORY_TYPE_SINGLE_THREADED,
                __uuidof(ID2D1Factory1),
                nullptr,
                d2dFactory_.PutVoid())) || !d2dFactory_) {
            return false;
        }
    }
    if (!dwriteFactory_) {
        if (FAILED(DWriteCreateFactory(
                DWRITE_FACTORY_TYPE_SHARED,
                __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(dwriteFactory_.Put()))) || !dwriteFactory_) {
            return false;
        }
    }
    if (!roundStrokeStyle_) {
        const D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND,
            D2D1_CAP_STYLE_ROUND,
            D2D1_CAP_STYLE_ROUND,
            D2D1_LINE_JOIN_ROUND,
            10.0f,
            D2D1_DASH_STYLE_SOLID,
            0.0f);
        d2dFactory_->CreateStrokeStyle(sp, nullptr, 0U, roundStrokeStyle_.Put());
    }
    if (!dashedStrokeStyle_) {
        const FLOAT dashes[2] = { 4.0f, 3.0f };
        const D2D1_STROKE_STYLE_PROPERTIES dp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_FLAT,
            D2D1_CAP_STYLE_FLAT,
            D2D1_CAP_STYLE_FLAT,
            D2D1_LINE_JOIN_MITER,
            10.0f,
            D2D1_DASH_STYLE_CUSTOM,
            0.0f);
        d2dFactory_->CreateStrokeStyle(dp, dashes, 2U, dashedStrokeStyle_.Put());
    }
    if (!tabularTypography_ && dwriteFactory_) {
        if (SUCCEEDED(dwriteFactory_->CreateTypography(tabularTypography_.Put())) && tabularTypography_) {
            tabularTypography_->AddFontFeature(DWRITE_FONT_FEATURE{ DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1U });
        }
    }
    if (fBody == nullptr) {
        CreateTextFormats();
    }
    if (monoFormats_[0] == nullptr) {
        CreateMonoTextFormats();
    }
    return fBody != nullptr;
}

bool GpuCanvas::FontExists(const wchar_t* family) const noexcept {
    if (!dwriteFactory_ || family == nullptr) {
        return false;
    }
    detail::ComPtr<IDWriteFontCollection> collection;
    if (FAILED(dwriteFactory_->GetSystemFontCollection(collection.Put(), FALSE)) || !collection) {
        return false;
    }
    UINT32 index = 0U;
    BOOL exists = FALSE;
    collection->FindFamilyName(family, &index, &exists);
    return exists != FALSE;
}

IDWriteTextFormat* GpuCanvas::MakeFormat(const wchar_t* family, float size, DWRITE_FONT_WEIGHT weight,
                                         DWRITE_FONT_STRETCH stretch) noexcept {
    if (!dwriteFactory_) {
        return nullptr;
    }
    detail::ComPtr<IDWriteTextFormat> fmt;
    if (FAILED(dwriteFactory_->CreateTextFormat(
            family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, stretch, size, L"en-us", fmt.Put())) || !fmt) {
        return nullptr;
    }
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    DWRITE_TRIMMING trimming{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0U, 0U };
    detail::ComPtr<IDWriteInlineObject> ellipsis;
    if (SUCCEEDED(dwriteFactory_->CreateEllipsisTrimmingSign(fmt.Get(), ellipsis.Put())) && ellipsis) {
        fmt->SetTrimming(&trimming, ellipsis.Get());
    }
    return fmt.Detach();
}

void GpuCanvas::CreateTextFormats() noexcept {
    const wchar_t* uiText = FontExists(L"Segoe UI Variable Text") ? L"Segoe UI Variable Text" : L"Segoe UI";
    const wchar_t* uiDisp = FontExists(L"Segoe UI Variable Display") ? L"Segoe UI Variable Display" : uiText;
    const wchar_t* mono   = FontExists(L"Cascadia Mono") ? L"Cascadia Mono"
                          : (FontExists(L"JetBrains Mono") ? L"JetBrains Mono"
                          : (FontExists(L"Consolas") ? L"Consolas" : uiText));

    fHero       = MakeFormat(uiDisp, 26.0f, DWRITE_FONT_WEIGHT_BOLD);
    fTitle      = MakeFormat(uiDisp, 22.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    fHeading    = MakeFormat(uiDisp, 15.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    fBody       = MakeFormat(uiText, 13.0f, DWRITE_FONT_WEIGHT_NORMAL);
    fBodyStrong = MakeFormat(uiText, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    fSmall      = MakeFormat(uiText, 11.8f, DWRITE_FONT_WEIGHT_NORMAL);
    fLabel      = MakeFormat(uiText, 12.5f, DWRITE_FONT_WEIGHT_NORMAL);
    fNum        = MakeFormat(uiText, 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    fKey        = MakeFormat(mono,   12.8f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    fAxis       = MakeFormat(mono,   11.0f, DWRITE_FONT_WEIGHT_NORMAL);
    fMini       = MakeFormat(uiText, 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
}

bool GpuCanvas::EnsureDeviceAndSwapChain(HWND hwnd, UINT pixelW, UINT pixelH) noexcept {
    if (d3dDevice_ && d2dContext_ && swapChain_ && d2dTargetBitmap_) {
        return true;
    }
    if (!d3dDevice_) {
        if (!CreateDeviceResources()) {
            return false;
        }
    }
    if (!swapChain_) {
        if (!CreateSwapChainForWindow(hwnd, pixelW, pixelH)) {
            return false;
        }
    }
    if (!d2dTargetBitmap_) {
        return CreateBackBufferTargets();
    }
    return true;
}

bool GpuCanvas::CreateDeviceResources() noexcept {
    DiscardDeviceResources();

    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    static constexpr D3D_FEATURE_LEVEL kLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0
    };

    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        flags,
        kLevels,
        static_cast<UINT>(std::size(kLevels)),
        D3D11_SDK_VERSION,
        d3dDevice_.Put(),
        nullptr,
        d3dContext_.Put());

    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            flags,
            kLevels,
            static_cast<UINT>(std::size(kLevels)),
            D3D11_SDK_VERSION,
            d3dDevice_.Put(),
            nullptr,
            d3dContext_.Put());
    }
    if (FAILED(hr) || !d3dDevice_ || !d3dContext_) {
        DiscardDeviceResources();
        return false;
    }

    if (FAILED(d3dDevice_->QueryInterface(__uuidof(IDXGIDevice3), dxgiDevice3_.PutVoid())) || !dxgiDevice3_) {
        DiscardDeviceResources();
        return false;
    }
    dxgiDevice3_->SetMaximumFrameLatency(1U);

    if (FAILED(d2dFactory_->CreateDevice(dxgiDevice3_.Get(), d2dDevice_.Put())) || !d2dDevice_) {
        DiscardDeviceResources();
        return false;
    }
    if (FAILED(d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, d2dContext_.Put())) || !d2dContext_) {
        DiscardDeviceResources();
        return false;
    }
    d2dContext_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    d2dContext_->SetUnitMode(D2D1_UNIT_MODE_DIPS);
    ApplyEffectiveDpi();

    if (FAILED(d2dContext_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), solidBrush_.Put())) || !solidBrush_) {
        DiscardDeviceResources();
        return false;
    }
    return true;
}

bool GpuCanvas::CreateSwapChainForWindow(HWND hwnd, UINT pixelW, UINT pixelH) noexcept {
    if (!dxgiDevice3_ || !d3dDevice_) {
        return false;
    }
    detail::ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDevice3_->GetAdapter(adapter.Put())) || !adapter) {
        return false;
    }
    detail::ComPtr<IDXGIFactory2> factory;
    if (FAILED(adapter->GetParent(__uuidof(IDXGIFactory2), factory.PutVoid())) || !factory) {
        return false;
    }
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width       = std::max(1U, pixelW);
    scDesc.Height      = std::max(1U, pixelH);
    scDesc.Format      = DXGI_FORMAT_B8G8R8A8_UNORM;
    scDesc.Stereo      = FALSE;
    scDesc.SampleDesc  = { 1U, 0U };
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 2U;
    scDesc.Scaling     = DXGI_SCALING_STRETCH;
    scDesc.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scDesc.AlphaMode   = DXGI_ALPHA_MODE_IGNORE;
    scDesc.Flags       = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

    if (FAILED(factory->CreateSwapChainForHwnd(
            d3dDevice_.Get(), hwnd, &scDesc, nullptr, nullptr, swapChain_.Put())) || !swapChain_) {
        return false;
    }
    detail::ComPtr<IDXGISwapChain2> sc2;
    if (SUCCEEDED(swapChain_->QueryInterface(__uuidof(IDXGISwapChain2), sc2.PutVoid())) && sc2) {
        (void)sc2->SetMaximumFrameLatency(1U);
        frameWaitable_ = sc2->GetFrameLatencyWaitableObject();
    }
    widthPx_  = scDesc.Width;
    heightPx_ = scDesc.Height;
    return CreateBackBufferTargets();
}

bool GpuCanvas::CreateBackBufferTargets() noexcept {
    if (!swapChain_ || !d2dContext_) {
        return false;
    }
    d2dTargetBitmap_.Reset();

    detail::ComPtr<IDXGISurface> dxgiSurface;
    if (FAILED(swapChain_->GetBuffer(0U, __uuidof(IDXGISurface), dxgiSurface.PutVoid())) || !dxgiSurface) {
        return false;
    }
    const float effDpi = EffectiveDpi();
    const D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
        effDpi,
        effDpi);
    return SUCCEEDED(d2dContext_->CreateBitmapFromDxgiSurface(dxgiSurface.Get(), &bp, d2dTargetBitmap_.Put())) &&
           d2dTargetBitmap_;
}

bool GpuCanvas::ResizeSwapChainInternal(UINT pixelW, UINT pixelH) noexcept {
    if (!swapChain_ || pixelW == 0U || pixelH == 0U) {
        return false;
    }
    if (d2dContext_) {
        d2dContext_->SetTarget(nullptr);
    }
    d2dTargetBitmap_.Reset();
    if (d3dContext_) {
        ID3D11RenderTargetView* nullRtv = nullptr;
        d3dContext_->OMSetRenderTargets(1U, &nullRtv, nullptr);
        d3dContext_->ClearState();
        d3dContext_->Flush();
    }

    const HRESULT hr = swapChain_->ResizeBuffers(0U, pixelW, pixelH, DXGI_FORMAT_UNKNOWN,
                                                DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        DiscardDeviceResources();
        return EnsureDeviceAndSwapChain(hwnd_, pixelW, pixelH);
    }
    if (FAILED(hr)) {
        return false;
    }
    widthPx_  = pixelW;
    heightPx_ = pixelH;
    return CreateBackBufferTargets();
}

void GpuCanvas::DiscardSwapChainResources() noexcept {
    if (d2dContext_) {
        d2dContext_->SetTarget(nullptr);
    }
    d2dTargetBitmap_.Reset();
    if (frameWaitable_ != nullptr) {
        CloseHandle(frameWaitable_);
        frameWaitable_ = nullptr;
    }
    occluded_ = false;
    swapChain_.Reset();
    widthPx_ = 0U;
    heightPx_ = 0U;
}

void GpuCanvas::DiscardDeviceResources() noexcept {
    inFrame_ = false;
    clipDepth_ = 0U;
    pixelGridBitmap_.Reset();
    pixelGridW_ = 0U;
    pixelGridH_ = 0U;
    DiscardSwapChainResources();
    solidBrush_.Reset();
    d2dContext_.Reset();
    d2dDevice_.Reset();
    dxgiDevice3_.Reset();
    d3dContext_.Reset();
    d3dDevice_.Reset();
}

} // namespace mask::ui
