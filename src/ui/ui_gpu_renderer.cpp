#include "ui/ui_gpu_renderer.hpp"

#include <d3dcompiler.h>

#ifdef _MSC_VER
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "d3dcompiler.lib")
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwchar>

namespace mask::ui {

namespace {

inline constexpr const char kCosmicNebulaHlsl[] = R"hlsl(
cbuffer NebulaParams : register(b0) {
    float2 uResolution;
    float  uTime;
    float  uFocus;
    float2 uCursorNorm;
    float  uCursorIn;
    float  uQuality; // 0 = Full, 1 = Reduced, 2 = Static
    float4 uAccent;
    float4 uAccentHi;
};

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint vid : SV_VertexID) {
    VSOut o;
    float2 p = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
    o.uv  = p;
    return o;
}

float Hash21(float2 p) {
    float3 p3 = frac(float3(p.xyx) * float3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}

float2 Hash22(float2 p) {
    float3 p3 = frac(float3(p.xyx) * float3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.xx + p3.yz) * p3.zy);
}

float Noise2D(float2 p) {
    float2 i = floor(p);
    float2 f = frac(p);
    float2 u = f * f * (3.0 - 2.0 * f);
    float a = Hash21(i);
    float b = Hash21(i + float2(1.0, 0.0));
    float c = Hash21(i + float2(0.0, 1.0));
    float d = Hash21(i + float2(1.0, 1.0));
    return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
}

float Fbm2(float2 p) {
    float2x2 rot = float2x2(0.80, -0.60, 0.60, 0.80);
    float sum = 0.54 * Noise2D(p);
    p = mul(rot, p) * 2.09 + float2(13.7, 9.2);
    sum += 0.28 * Noise2D(p);
    return sum / 0.82;
}

float Fbm4(float2 p) {
    float sum = 0.0;
    float amp = 0.5;
    float2x2 rot = float2x2(0.80, -0.60, 0.60, 0.80);
    [unroll]
    for (int i = 0; i < 4; ++i) {
        sum += amp * Noise2D(p);
        p = mul(rot, p) * 2.07 + float2(13.7, 9.2);
        amp *= 0.5;
    }
    return sum;
}

float StarLayer(float2 uv, float2 aspect, float scale, float timeSec, float animWeight,
                float density, float haloSize, float bandWeight, out float outTintMix) {
    float2 g = uv * aspect * scale;
    float2 cell = floor(g);
    float2 local = frac(g);
    float2 rnd = Hash22(cell);
    float prob = Hash21(cell + float2(19.3, 47.1));
    outTintMix = rnd.x;
    if (prob > density * lerp(0.55, 1.30, bandWeight)) {
        return 0.0;
    }

    float2 center = 0.20 + 0.60 * rnd;
    float d = length(local - center);
    float core = smoothstep(0.105, 0.012, d);
    float halo = exp(-d * haloSize) * 0.45;

    float phase = prob * 62.831853 + rnd.x * 17.0;
    float twinkleSpeed = 1.3 + rnd.y * 2.1;
    float twinkle = lerp(0.92, 0.70 + 0.30 * sin(timeSec * twinkleSpeed + phase), animWeight);
    float brightness = (0.34 + 0.66 * pow(rnd.y, 1.9)) * twinkle;
    return (core + halo) * brightness;
}

float4 PSMain(VSOut input) : SV_Target {
    float invH = 1.0 / max(uResolution.y, 1.0);
    float aspectX = uResolution.x * invH;
    float2 aspect = float2(aspectX, 1.0);
    float2 p = (input.uv - float2(0.49, 0.51)) * aspect;

    bool isStatic  = (uQuality > 1.5);
    bool isReduced = (uQuality > 0.5 && !isStatic);
    float animWeight = isStatic ? 0.0 : uFocus;
    float timeSec = isStatic ? 0.0 : uTime;
    float drift = timeSec * 0.020;

    // Diagonal cosmic nebula frame: bottom-left -> center -> top-right
    float along  =  p.x * 0.76 - p.y * 0.65;
    float across =  p.x * 0.65 + p.y * 0.76;
    float2 np = float2(along, across);

    float warp   = 0.5;
    float detail = 0.5;
    float violetField = 0.5;

    if (isStatic || isReduced) {
        float2 q2 = float2(
            Fbm2(np * 2.15 + float2(drift, -drift * 0.50)),
            Fbm2(np * 2.15 + float2(4.7 - drift * 0.40, 2.3))
        );
        warp        = Fbm2(np * 3.30 + q2 * 1.45);
        detail      = warp * 0.65 + 0.35 * Noise2D(np * 6.80 - q2);
        violetField = Fbm2(np * 2.55 - q2 * 1.10 + float2(8.1, -3.4));
    } else {
        float2 q = float2(
            Fbm4(np * 2.15 + float2(drift, -drift * 0.55)),
            Fbm4(np * 2.15 + float2(5.2 - drift * 0.45, 1.7))
        );
        warp        = Fbm4(np * 3.45 + q * 1.65 + float2(0.0, drift * 0.30));
        detail      = Fbm4(np * 8.20 - q * 1.35);
        violetField = Fbm4(np * 2.75 - q * 1.25 + float2(7.3, -2.6 + drift * 0.20));
    }

    // Main diagonal nebula cloud + billowing upper-right / mid-right cosmic plumes
    float warpedAcross = across + (warp - 0.5) * 0.36 + (detail - 0.5) * 0.11;
    float ribbon = exp(-pow(abs(warpedAcross), 1.72) * 8.4) * exp(-along * along * 0.56);

    float2 cyanCoreDelta = float2((along - 0.02) * 1.10, (across + 0.04) * 1.50);
    float cyanCoreEnv = exp(-dot(cyanCoreDelta, cyanCoreDelta) * 6.4);

    float2 plumeRightDelta = float2((along - 0.22) * 0.96, (across - 0.08) * 1.16);
    float plumeRight = exp(-dot(plumeRightDelta, plumeRightDelta) * 3.1) * (0.34 + 0.66 * violetField);

    float2 plumeLowDelta = float2((along + 0.24) * 1.10, (across - 0.10) * 1.24);
    float plumeLow = exp(-dot(plumeLowDelta, plumeLowDelta) * 3.8) * (0.30 + 0.70 * warp);

    // Asymmetric dark dust lanes carving 3D depth across the glowing nebula
    float ridgeSigned = across - 0.015 + (warp - 0.5) * 0.26 + (detail - 0.5) * 0.13;
    float dustMask = smoothstep(-0.03, 0.075, ridgeSigned) * exp(-max(0.0, ridgeSigned) * 5.6);
    float dustTendrils = smoothstep(0.45, 0.76, detail) * exp(-abs(ridgeSigned) * 12.0);
    float dustOcclusion = saturate(1.0 - max(dustMask * 0.84, dustTendrils * 0.65));

    float cliffBacklight = exp(-pow(max(0.0, -ridgeSigned + 0.01) * 10.5, 1.4)) *
                           smoothstep(-0.07, 0.02, ridgeSigned) *
                           (0.35 + 0.65 * detail) * exp(-along * along * 0.75);

    // Palette matched to Cosmic Nebula design:
    // #040712 void -> #121536 deep indigo -> #38BDF8 electric cyan -> #A855F7 / #C026D3 magenta-violet
    float3 voidBlack      = float3(0.0157, 0.0275, 0.0706); // #040712
    float3 cornerVoid     = float3(0.0070, 0.0118, 0.0314);
    float3 deepIndigo     = float3(0.0627, 0.0706, 0.2078);
    float3 electricCyan   = lerp(float3(0.2196, 0.7412, 0.9725), uAccent.rgb, 0.25);   // #38BDF8
    float3 cyanHi         = lerp(float3(0.4902, 0.8275, 0.9882), uAccentHi.rgb, 0.32); // #7DD3FC
    float3 nebulaViolet   = float3(0.6588, 0.3333, 0.9686); // #A855F7
    float3 nebulaMagenta  = float3(0.7529, 0.1490, 0.8275); // #C026D3

    float cloudDensity = saturate((ribbon * 0.72 + plumeRight * 0.66 + plumeLow * 0.56) * (0.28 + 0.72 * warp));
    float3 col = lerp(voidBlack, deepIndigo, saturate(pow(cloudDensity, 1.32) * 1.15));

    // Outer magenta-violet filaments & billowing dust clouds (stronger rim contrast around cyan core)
    float outerRim = smoothstep(0.04, 0.30, abs(warpedAcross));
    float violetShare = saturate((plumeRight * 1.05 + plumeLow * 0.72 + ribbon * outerRim * 0.68) *
                                 smoothstep(0.24, 0.82, violetField));
    float3 violetGlow = lerp(nebulaViolet, nebulaMagenta, smoothstep(0.40, 0.84, detail));
    col += violetGlow * (pow(violetShare, 1.18) * 0.52 * lerp(0.32, 1.0, dustOcclusion));

    // Sculpt foreground cosmic dust silhouettes
    col = lerp(voidBlack * 0.86, col, lerp(0.22, 1.0, dustOcclusion));

    // Electric cyan core & backlit plasma ridges
    float coreTex = saturate((cyanCoreEnv * 0.95 + ribbon * (1.0 - outerRim * 0.45) * 0.32) *
                             (0.30 + 0.70 * warp) *
                             (0.54 + 0.46 * detail) *
                             lerp(0.24, 1.0, dustOcclusion));
    col += electricCyan * (pow(coreTex, 1.12) * 0.44 + cliffBacklight * 0.24);
    col += cyanHi * (pow(coreTex, 2.35) * 0.24 + pow(saturate(cliffBacklight), 2.4) * 0.11);

    // Smooth dark vignette keeping edges/corners void-black (#040712) for crisp UI contrast
    float vig = 1.0 - 0.84 * smoothstep(0.30, 1.06, length(p));
    col = lerp(cornerVoid, col, saturate(vig));

    // Multi-depth starfield
    float bandWeight = saturate(cloudDensity * 1.15 + cyanCoreEnv * 0.65 + plumeRight * 0.55);
    float tFar = 0.0, tMid = 0.0, tHero = 0.0;
    float sFar = StarLayer(input.uv, aspect, 124.0, timeSec, animWeight, isStatic ? 0.11 : 0.16, 21.0, bandWeight, tFar);
    float sMid = StarLayer(input.uv + float2(0.17, 0.41), aspect, 54.0, timeSec, animWeight, isStatic ? 0.08 : 0.11, 14.0, bandWeight, tMid);
    float sHero = isReduced
        ? 0.0
        : StarLayer(input.uv + float2(0.63, 0.29), aspect, 22.0, timeSec, animWeight, isStatic ? 0.045 : 0.072, 9.0, bandWeight, tHero);

    float3 starTintMid  = lerp(float3(0.70, 0.88, 1.0), lerp(electricCyan, nebulaViolet, tMid), 0.32);
    float3 starTintHero = lerp(float3(0.90, 0.96, 1.0), lerp(cyanHi, nebulaViolet, tHero * 0.7), 0.28);
    col += float3(0.56, 0.76, 0.96) * (sFar * 0.34);
    col += starTintMid * (sMid * 0.54);
    col += starTintHero * (sHero * 0.78);

    // Interactive cursor nebula aura in Full quality while focused
    if (!isStatic && !isReduced && uCursorIn > 0.001 && uFocus > 0.001) {
        float2 cDelta = (input.uv - uCursorNorm) * aspect;
        float cAura = exp(-dot(cDelta, cDelta) * 11.0) * uCursorIn * uFocus;
        float3 auraTint = lerp(electricCyan, nebulaViolet, 0.32);
        col += auraTint * (cAura * 0.075);
    }

    // Triangular Interleaved Gradient Noise micro-dither to prevent 8-bit dark-navy banding
    float ign = frac(52.9829189 * frac(dot(input.pos.xy, float2(0.06711056, 0.00583715))));
    col += (ign - 0.5) / 255.0;

    return float4(saturate(col), 1.0);
}
)hlsl";

struct alignas(16) NebulaConstantBuffer {
    float resolution[2]{};
    float timeSec{0.0f};
    float focus{1.0f};
    float cursorNorm[2]{};
    float cursorIn{0.0f};
    float quality{0.0f};
    float accent[4]{};
    float accentHi[4]{};
};
static_assert((sizeof(NebulaConstantBuffer) % 16) == 0, "Constant buffer must be 16-byte aligned.");

void UnpackRgbFloat(UINT32 rgb, float out[4]) noexcept {
    out[0] = static_cast<float>((rgb >> 16) & 0xFFU) / 255.0f;
    out[1] = static_cast<float>((rgb >> 8) & 0xFFU) / 255.0f;
    out[2] = static_cast<float>(rgb & 0xFFU) / 255.0f;
    out[3] = 1.0f;
}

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
    CompileShadersOnce();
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
    vsBlob_.Reset();
    psBlob_.Reset();
    tabularTypography_.Reset();
    dashedStrokeStyle_.Reset();
    roundStrokeStyle_.Reset();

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
    if (pixelW == widthPx_ && pixelH == heightPx_ && swapChain_ && d3dRtv_ && d2dTargetBitmap_) {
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

bool GpuCanvas::BeginFrame(HWND hwnd, UINT pixelW, UINT pixelH, float dpi,
                           bool focused, float ambientSec,
                           float cursorX, float cursorY, bool cursorIn,
                           UINT32 accentRgb, UINT32 accentHiRgb,
                           int shaderQuality) noexcept {
    if (hwnd == nullptr || !IsWindow(hwnd) || pixelW == 0U || pixelH == 0U) {
        return false;
    }
    if (!EnsureFactoriesAndFonts()) {
        return false;
    }
    if (!vsBlob_ || !psBlob_) {
        CompileShadersOnce();
    }

    dpi_ = (dpi >= 48.0f && dpi <= 480.0f) ? dpi : 96.0f;
    if (shaderQuality >= 0) {
        SetShaderQuality(static_cast<uint8_t>(std::clamp(shaderQuality, 0, 2)));
    }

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

    if (!d3dRtv_ || !d2dTargetBitmap_ || !d2dContext_ || !solidBrush_) {
        return false;
    }

    frameFocused_     = focused;
    frameCursorX_     = cursorX;
    frameCursorY_     = cursorY;
    frameCursorIn_    = cursorIn;
    frameAccentRgb_   = accentRgb;
    frameAccentHiRgb_ = accentHiRgb;
    clipDepth_        = 0U;

    const float scale    = EffectiveScale();
    const float logicalW = static_cast<float>(widthPx_) / scale;
    const float logicalH = static_cast<float>(heightPx_) / scale;

    // Pass 1: Direct3D 11 Cosmic Nebula & Starfield HLSL fullscreen shader
    if (shaderReady_ && d3dContext_ && vs_ && ps_ && cb_) {
        d2dContext_->SetTarget(nullptr);

        NebulaConstantBuffer params{};
        params.resolution[0] = static_cast<float>(widthPx_);
        params.resolution[1] = static_cast<float>(heightPx_);
        params.timeSec       = (shaderQuality_ == static_cast<uint8_t>(ShaderQuality::Static)) ? 0.0f : ambientSec;
        params.focus         = focused ? 1.0f : 0.0f;
        params.cursorNorm[0] = std::clamp(cursorX / std::max(logicalW, 1.0f), 0.0f, 1.0f);
        params.cursorNorm[1] = std::clamp(cursorY / std::max(logicalH, 1.0f), 0.0f, 1.0f);
        params.cursorIn      = cursorIn ? 1.0f : 0.0f;
        params.quality       = static_cast<float>(shaderQuality_);
        UnpackRgbFloat(accentRgb, params.accent);
        UnpackRgbFloat(accentHiRgb, params.accentHi);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(d3dContext_->Map(cb_.Get(), 0U, D3D11_MAP_WRITE_DISCARD, 0U, &mapped))) {
            std::memcpy(mapped.pData, &params, sizeof(params));
            d3dContext_->Unmap(cb_.Get(), 0U);
        }

        D3D11_VIEWPORT vp{};
        vp.TopLeftX = 0.0f;
        vp.TopLeftY = 0.0f;
        vp.Width    = static_cast<float>(widthPx_);
        vp.Height   = static_cast<float>(heightPx_);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;

        ID3D11RenderTargetView* rtv = d3dRtv_.Get();
        d3dContext_->OMSetRenderTargets(1U, &rtv, nullptr);
        d3dContext_->RSSetViewports(1U, &vp);
        d3dContext_->RSSetState(rasterState_.Get());
        d3dContext_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFU);
        d3dContext_->OMSetDepthStencilState(nullptr, 0U);
        d3dContext_->IASetInputLayout(nullptr);
        d3dContext_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        d3dContext_->VSSetShader(vs_.Get(), nullptr, 0U);
        d3dContext_->PSSetShader(ps_.Get(), nullptr, 0U);
        ID3D11Buffer* cbs[1] = { cb_.Get() };
        d3dContext_->PSSetConstantBuffers(0U, 1U, cbs);
        d3dContext_->Draw(3U, 0U);

        ID3D11RenderTargetView* nullRtv = nullptr;
        d3dContext_->OMSetRenderTargets(1U, &nullRtv, nullptr);
    }

    // Pass 2: Direct2D 1.1 UI Layer (with combined system DPI * uiScale)
    d2dContext_->SetTarget(d2dTargetBitmap_.Get());
    ApplyEffectiveDpi();
    d2dContext_->BeginDraw();
    d2dContext_->SetTransform(D2D1::Matrix3x2F::Identity());

    if (!shaderReady_) {
        DrawFallbackBackground(logicalW, logicalH, accentRgb);
    }

    inFrame_ = true;
    return true;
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
    if (presHr == DXGI_STATUS_OCCLUDED) {
        return true;
    }
    if (presHr == DXGI_ERROR_DEVICE_REMOVED || presHr == DXGI_ERROR_DEVICE_RESET) {
        DiscardDeviceResources();
        return false;
    }
    return SUCCEEDED(presHr);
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

void GpuCanvas::FillRadialGlow(float cx, float cy, float rx, float ry,
                               UINT32 centerColor, float centerAlpha,
                               UINT32 edgeColor, float edgeAlpha) noexcept {
    if (!d2dContext_ || rx <= 0.0f || ry <= 0.0f) {
        return;
    }
    const float ca = std::clamp(centerAlpha, 0.0f, 1.0f);
    const float ea = std::clamp(edgeAlpha, 0.0f, 1.0f);
    const float ma = ea + (ca - ea) * 0.36f;
    const UINT32 midColor = LerpRgb(centerColor, edgeColor, 0.50f);
    const D2D1_GRADIENT_STOP stops[3] = {
        { 0.0f,  D2D1::ColorF(centerColor, ca) },
        { 0.45f, D2D1::ColorF(midColor, ma) },
        { 1.0f,  D2D1::ColorF(edgeColor, ea) }
    };
    detail::ComPtr<ID2D1GradientStopCollection> stopCol;
    if (FAILED(d2dContext_->CreateGradientStopCollection(
            stops, 3U, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, stopCol.Put())) || !stopCol) {
        return;
    }
    const D2D1_RADIAL_GRADIENT_BRUSH_PROPERTIES props =
        D2D1::RadialGradientBrushProperties(D2D1::Point2F(cx, cy), D2D1::Point2F(0.0f, 0.0f), rx, ry);
    detail::ComPtr<ID2D1RadialGradientBrush> brush;
    if (FAILED(d2dContext_->CreateRadialGradientBrush(props, stopCol.Get(), brush.Put())) || !brush) {
        return;
    }
    d2dContext_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rx, ry), brush.Get());
}

void GpuCanvas::StrokeGradientRoundRect(const D2D1_RECT_F& r, float radius,
                                        UINT32 rgbStart, UINT32 rgbEnd,
                                        float width, float alpha,
                                        float outerGlowAlpha) noexcept {
    if (!d2dContext_ || r.right <= r.left || r.bottom <= r.top || width <= 0.0f) {
        return;
    }
    const float a = std::clamp(alpha, 0.0f, 1.0f);
    const float glowA = std::clamp(outerGlowAlpha, 0.0f, 1.0f) * a;
    if (a <= 0.002f && glowA <= 0.002f) {
        return;
    }

    const UINT32 rgbMid = LerpRgb(rgbStart, rgbEnd, 0.50f);
    const D2D1_POINT_2F p0 = D2D1::Point2F(r.left, r.top);
    const D2D1_POINT_2F p1 = D2D1::Point2F(r.right, r.bottom);

    auto drawGlowPass = [&](float strokeW, float passAlpha) noexcept {
        if (passAlpha <= 0.002f) {
            return;
        }
        const D2D1_GRADIENT_STOP gStops[3] = {
            { 0.0f, D2D1::ColorF(rgbStart, passAlpha) },
            { 0.5f, D2D1::ColorF(rgbMid,   passAlpha) },
            { 1.0f, D2D1::ColorF(rgbEnd,   passAlpha) }
        };
        const auto gBrush = MakeLinearBrush(d2dContext_.Get(), p0, p1, gStops, 3U);
        if (!gBrush) {
            return;
        }
        const float h = width * 0.5f;
        const D2D1_RECT_F rr = D2D1::RectF(r.left + h, r.top + h, r.right - h, r.bottom - h);
        if (rr.right <= rr.left || rr.bottom <= rr.top) {
            return;
        }
        const float rad = std::max(0.0f, radius - h);
        if (rad <= 0.0f) {
            d2dContext_->DrawRectangle(rr, gBrush.Get(), strokeW);
        } else {
            d2dContext_->DrawRoundedRectangle(D2D1::RoundedRect(rr, rad, rad), gBrush.Get(), strokeW);
        }
    };

    if (glowA > 0.002f) {
        drawGlowPass(width + 7.5f, glowA * 0.22f);
        drawGlowPass(width + 3.0f, glowA * 0.50f);
    }

    if (a > 0.002f) {
        const D2D1_GRADIENT_STOP stops[3] = {
            { 0.0f, D2D1::ColorF(rgbStart, a) },
            { 0.5f, D2D1::ColorF(rgbMid,   a) },
            { 1.0f, D2D1::ColorF(rgbEnd,   a) }
        };
        const auto brush = MakeLinearBrush(d2dContext_.Get(), p0, p1, stops, 3U);
        if (brush) {
            DrawInsetShape(d2dContext_.Get(), r, radius, brush.Get(), width);
        }
    }
}

void GpuCanvas::FillGlassPanel(const D2D1_RECT_F& r, float radius,
                               UINT32 baseRgb, float fillAlpha, float borderAlpha,
                               bool hovered) noexcept {
    if (!d2dContext_ || r.right <= r.left || r.bottom <= r.top) {
        return;
    }
    const float fa = std::clamp(fillAlpha + (hovered ? 0.07f : 0.0f), 0.0f, 1.0f);
    const float ba = std::clamp(borderAlpha * (hovered ? 1.85f : 1.0f), 0.0f, 1.0f);

    const UINT32 topCol = LerpRgb(baseRgb, hovered ? 0x25324DU : 0x182135U, hovered ? 0.30f : 0.18f);
    const UINT32 botCol = baseRgb;
    FillLinearRect(r, radius, topCol, fa, botCol, std::min(1.0f, fa + 0.06f), false);

    // Subtle top glass specular fade + crisp 1px inner top highlight
    const float specAlpha = hovered ? 0.22f : 0.11f;
    const UINT32 specTint = hovered ? 0x7DD3FCU : 0xE2E8F0U;
    const D2D1_GRADIENT_STOP specStops[3] = {
        { 0.0f,  D2D1::ColorF(specTint, specAlpha * 0.34f) },
        { 0.22f, D2D1::ColorF(specTint, 0.0f) },
        { 1.0f,  D2D1::ColorF(specTint, 0.0f) }
    };
    const auto specBrush = MakeLinearBrush(
        d2dContext_.Get(), D2D1::Point2F(r.left, r.top), D2D1::Point2F(r.left, r.bottom), specStops, 3U);
    if (specBrush) {
        FillShape(d2dContext_.Get(), r, radius, specBrush.Get());
    }

    const float w = r.right - r.left;
    if (w > radius * 2.0f + 8.0f && solidBrush_) {
        const float inset = std::max(4.0f, radius);
        const float lineY = std::floor(r.top + 1.0f) + 0.5f;
        solidBrush_->SetColor(D2D1::ColorF(specTint, specAlpha));
        d2dContext_->DrawLine(
            D2D1::Point2F(r.left + inset, lineY),
            D2D1::Point2F(r.right - inset, lineY),
            solidBrush_.Get(),
            1.0f);
    }

    if (ba > 0.002f) {
        const UINT32 borderRgb = hovered ? 0x7DD3FCU : 0x94A3B8U;
        StrokeRoundRect(r, radius, borderRgb, 1.0f, ba);
    }
}

void GpuCanvas::FillGlassCard(const D2D1_RECT_F& r, float radius,
                              UINT32 fillTopRgba, UINT32 fillBotRgba, UINT32 borderRgba,
                              float topSpecularAlpha, float cursorX, float cursorY,
                              bool hoverHighlight, UINT32 glowRgb) noexcept {
    if (!d2dContext_ || r.right <= r.left || r.bottom <= r.top) {
        return;
    }
    const float w = r.right - r.left;
    const float h = r.bottom - r.top;

    // 1. Dark obsidian translucent vertical gradient fill
    {
        const D2D1_GRADIENT_STOP stops[2] = {
            { 0.0f, ColorFromRgba(fillTopRgba) },
            { 1.0f, ColorFromRgba(fillBotRgba) }
        };
        const auto brush = MakeLinearBrush(
            d2dContext_.Get(), D2D1::Point2F(r.left, r.top), D2D1::Point2F(r.left, r.bottom), stops, 2U);
        if (brush) {
            FillShape(d2dContext_.Get(), r, radius, brush.Get());
        }
    }

    // 2. Subtle top glass specular reflection + top edge highlight
    const float specA = std::clamp(topSpecularAlpha, 0.0f, 1.0f);
    if (specA > 0.001f) {
        const UINT32 specTint = LerpRgb(glowRgb, 0xE0F7FFU, 0.55f);
        const D2D1_GRADIENT_STOP specStops[3] = {
            { 0.0f,  D2D1::ColorF(specTint, specA * 0.30f) },
            { 0.18f, D2D1::ColorF(specTint, 0.0f) },
            { 1.0f,  D2D1::ColorF(specTint, 0.0f) }
        };
        const auto specBrush = MakeLinearBrush(
            d2dContext_.Get(), D2D1::Point2F(r.left, r.top), D2D1::Point2F(r.left, r.bottom), specStops, 3U);
        if (specBrush) {
            FillShape(d2dContext_.Get(), r, radius, specBrush.Get());
        }
        if (w > radius * 2.0f + 8.0f && solidBrush_) {
            const float inset = std::max(4.0f, radius);
            const float lineY = std::floor(r.top + 1.0f) + 0.5f;
            solidBrush_->SetColor(D2D1::ColorF(specTint, specA * 0.85f));
            d2dContext_->DrawLine(
                D2D1::Point2F(r.left + inset, lineY),
                D2D1::Point2F(r.right - inset, lineY),
                solidBrush_.Get(),
                1.0f);
        }
    }

    // 3. Base crisp 1px border
    StrokeRectRgba(r, radius, borderRgba, 1.0f);

    // 4. Interactive cursor spotlight on surface + luminous border sheen when focused
    const bool showCursor = frameFocused_ && (hoverHighlight || frameCursorIn_);
    if (showCursor) {
        const float nearX = std::clamp(cursorX, r.left, r.right);
        const float nearY = std::clamp(cursorY, r.top, r.bottom);
        const float dx = cursorX - nearX;
        const float dy = cursorY - nearY;
        const float distSq = dx * dx + dy * dy;
        const float sheenR = std::clamp(std::max(w, h) * 0.55f, 110.0f, 230.0f);
        if (distSq < sheenR * sheenR) {
            const UINT32 sheenCol = LerpRgb(glowRgb, 0xE0F7FFU, 0.35f);

            if (hoverHighlight) {
                const D2D1_GRADIENT_STOP fillStops[3] = {
                    { 0.0f,  D2D1::ColorF(sheenCol, 0.085f) },
                    { 0.55f, D2D1::ColorF(glowRgb,  0.024f) },
                    { 1.0f,  D2D1::ColorF(glowRgb,  0.0f) }
                };
                detail::ComPtr<ID2D1GradientStopCollection> stopCol;
                if (SUCCEEDED(d2dContext_->CreateGradientStopCollection(
                        fillStops, 3U, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, stopCol.Put())) && stopCol) {
                    detail::ComPtr<ID2D1RadialGradientBrush> radFill;
                    if (SUCCEEDED(d2dContext_->CreateRadialGradientBrush(
                            D2D1::RadialGradientBrushProperties(
                                D2D1::Point2F(cursorX, cursorY), D2D1::Point2F(0.0f, 0.0f), sheenR, sheenR),
                            stopCol.Get(), radFill.Put())) && radFill) {
                        FillShape(d2dContext_.Get(), r, radius, radFill.Get());
                    }
                }
            }

            const float borderPeak = hoverHighlight ? 0.68f : 0.36f;
            const D2D1_GRADIENT_STOP bStops[3] = {
                { 0.0f,  D2D1::ColorF(sheenCol, borderPeak) },
                { 0.50f, D2D1::ColorF(glowRgb,  borderPeak * 0.32f) },
                { 1.0f,  D2D1::ColorF(glowRgb,  0.0f) }
            };
            detail::ComPtr<ID2D1GradientStopCollection> bStopCol;
            if (SUCCEEDED(d2dContext_->CreateGradientStopCollection(
                    bStops, 3U, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, bStopCol.Put())) && bStopCol) {
                detail::ComPtr<ID2D1RadialGradientBrush> bBrush;
                if (SUCCEEDED(d2dContext_->CreateRadialGradientBrush(
                        D2D1::RadialGradientBrushProperties(
                            D2D1::Point2F(cursorX, cursorY), D2D1::Point2F(0.0f, 0.0f), sheenR * 0.90f, sheenR * 0.90f),
                        bStopCol.Get(), bBrush.Put())) && bBrush) {
                    DrawInsetShape(d2dContext_.Get(), r, radius, bBrush.Get(), 1.15f);
                }
            }
        }
    }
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

    const D2D1_POINT_2F start = D2D1::Point2F(x1, y1);
    const D2D1_POINT_2F tip   = D2D1::Point2F(x2, y2);
    const D2D1_POINT_2F shaftEnd = D2D1::Point2F(x2 - ux * 1.2f, y2 - uy * 1.2f);
    const D2D1_POINT_2F wingA = D2D1::Point2F(x2 - ux * headLen + nx * headW, y2 - uy * headLen + ny * headW);
    const D2D1_POINT_2F wingB = D2D1::Point2F(x2 - ux * headLen - nx * headW, y2 - uy * headLen - ny * headW);

    ID2D1StrokeStyle* style = roundStrokeStyle_.Get();
    if (hoveredPlus || a > 0.65f) {
        solidBrush_->SetColor(D2D1::ColorF(rgb, (hoveredPlus ? 0.26f : 0.14f) * a));
        d2dContext_->DrawLine(start, shaftEnd, solidBrush_.Get(), 3.6f, style);
    }

    const UINT32 lineRgb = hoveredPlus ? LerpRgb(rgb, 0xECFEFFU, 0.30f) : rgb;
    solidBrush_->SetColor(D2D1::ColorF(lineRgb, a));
    d2dContext_->DrawLine(start, shaftEnd, solidBrush_.Get(), 1.35f, style);
    d2dContext_->DrawLine(wingA, tip, solidBrush_.Get(), 1.35f, style);
    d2dContext_->DrawLine(wingB, tip, solidBrush_.Get(), 1.35f, style);

    if (hoveredPlus) {
        const float mx = (x1 + x2) * 0.5f;
        const float my = (y1 + y2) * 0.5f;
        const float rBadge = 7.5f;
        FillRadialGlow(mx, my, 12.0f, 12.0f, rgb, 0.30f * a, rgb, 0.0f);
        FillCircle(mx, my, rBadge, 0x0E111AU, 0.96f * a);
        StrokeCircle(mx, my, rBadge, LerpRgb(rgb, 0xECFEFFU, 0.35f), 1.25f, 0.92f * a);
        solidBrush_->SetColor(D2D1::ColorF(0xF8FAFCU, 0.96f * a));
        d2dContext_->DrawLine(D2D1::Point2F(mx - 3.0f, my), D2D1::Point2F(mx + 3.0f, my), solidBrush_.Get(), 1.35f, style);
        d2dContext_->DrawLine(D2D1::Point2F(mx, my - 3.0f), D2D1::Point2F(mx, my + 3.0f), solidBrush_.Get(), 1.35f, style);
    }
}

void GpuCanvas::DrawOscilloscopeWave(const D2D1_RECT_F& r, double cps, double dutyPct,
                                     double jitterPct, float phaseSec, UINT32 rgb) noexcept {
    if (!d2dContext_ || !d2dFactory_ || !solidBrush_ ||
        r.right <= r.left + 8.0f || r.bottom <= r.top + 8.0f) {
        return;
    }

    const float w = r.right - r.left;
    const float h = r.bottom - r.top;

    // Inset scope well
    FillLinearRect(r, 6.0f, 0x060A13U, 0.88f, 0x090F1CU, 0.82f, false);
    StrokeRoundRect(r, 6.0f, 0x334155U, 1.0f, 0.45f);

    PushClip(D2D1::RectF(r.left + 1.0f, r.top + 1.0f, r.right - 1.0f, r.bottom - 1.0f));

    const float padX = 6.0f;
    const float plotL = r.left + padX;
    const float plotR = r.right - padX;
    const float plotW = std::max(4.0f, plotR - plotL);
    const float topY  = r.top + std::max(5.0f, h * 0.22f);
    const float baseY = r.bottom - std::max(5.0f, h * 0.22f);
    const float midY  = (topY + baseY) * 0.5f;

    // Subtle mid grid line + baseline + division ticks
    Line(plotL, midY, plotR, midY, 0x334155U, 1.0f, 0.24f);
    Line(plotL, baseY, plotR, baseY, 0x475569U, 1.0f, 0.40f);

    const float visCycles = (cps > 0.0)
        ? std::clamp(3.2f + static_cast<float>(std::log10(std::max(1.0, cps))) * 1.75f, 3.2f, 8.5f)
        : 4.5f;
    const float cycleW = plotW / visCycles;
    const float duty   = std::clamp(static_cast<float>(dutyPct) / 100.0f, 0.08f, 0.92f);
    const float phaseWrapped = (phaseSec > 0.0f) ? std::fmod(phaseSec * 1.35f, 1.0f) : 0.0f;
    const int maxCycles = static_cast<int>(std::ceil(visCycles)) + 2;

    // Baseline tick marks
    for (int k = 0; k <= maxCycles; ++k) {
        const float tx = plotL + (static_cast<float>(k) - phaseWrapped) * cycleW;
        if (tx >= plotL && tx <= plotR) {
            Line(tx, baseY - 2.0f, tx, baseY + 3.0f, 0x64748BU, 1.0f, 0.45f);
        }
    }

    const float jitterFrac = std::clamp(static_cast<float>(jitterPct) / 100.0f, 0.0f, 0.50f);
    const float jitterBand = (jitterFrac > 0.005f) ? std::clamp(cycleW * jitterFrac * 0.35f, 1.5f, 7.0f) : 0.0f;

    // Build continuous square-wave path + fill gradient under HIGH crests
    detail::ComPtr<ID2D1PathGeometry> wavePath;
    detail::ComPtr<ID2D1GeometrySink> sink;
    bool pathValid = false;
    if (SUCCEEDED(d2dFactory_->CreatePathGeometry(wavePath.Put())) && wavePath &&
        SUCCEEDED(wavePath->Open(sink.Put())) && sink) {
        sink->SetFillMode(D2D1_FILL_MODE_WINDING);
        bool started = false;
        for (int k = -1; k <= maxCycles; ++k) {
            const float x0 = plotL + (static_cast<float>(k) - phaseWrapped) * cycleW;
            const float x1 = x0 + cycleW * duty;
            const float x2 = x0 + cycleW;

            const float fx0 = std::max(x0, plotL);
            const float fx1 = std::min(x1, plotR);
            if (fx1 > fx0) {
                FillLinearRect(D2D1::RectF(fx0, topY, fx1, baseY), 0.0f, rgb, 0.24f, rgb, 0.02f, false);
                if (jitterBand > 0.5f) {
                    if (x0 >= plotL && x0 <= plotR) {
                        FillRoundRect(D2D1::RectF(x0 - jitterBand, topY, x0 + jitterBand, baseY), 0.0f, rgb, 0.11f);
                    }
                    if (x1 >= plotL && x1 <= plotR) {
                        FillRoundRect(D2D1::RectF(x1 - jitterBand, topY, x1 + jitterBand, baseY), 0.0f, rgb, 0.11f);
                    }
                }
            }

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
        pathValid = SUCCEEDED(sink->Close());
    }

    if (pathValid && wavePath) {
        ID2D1StrokeStyle* style = roundStrokeStyle_.Get();
        solidBrush_->SetColor(D2D1::ColorF(rgb, 0.20f));
        d2dContext_->DrawGeometry(wavePath.Get(), solidBrush_.Get(), 5.2f, style);

        solidBrush_->SetColor(D2D1::ColorF(rgb, 0.42f));
        d2dContext_->DrawGeometry(wavePath.Get(), solidBrush_.Get(), 2.8f, style);

        const UINT32 coreRgb = LerpRgb(rgb, 0xECFEFFU, 0.36f);
        solidBrush_->SetColor(D2D1::ColorF(coreRgb, 0.96f));
        d2dContext_->DrawGeometry(wavePath.Get(), solidBrush_.Get(), 1.45f, style);
    }

    // Subtle traveling shimmer highlight across crests
    const float shimmerT = (phaseSec > 0.0f) ? std::fmod(phaseSec * 0.45f, 1.0f) : 0.62f;
    const float shimmerX = plotL + shimmerT * plotW;
    FillRadialGlow(shimmerX, (topY + baseY) * 0.5f, std::max(18.0f, w * 0.18f), h * 0.46f,
                   LerpRgb(rgb, 0xECFEFFU, 0.55f), 0.16f, rgb, 0.0f);

    PopClip();
}

void GpuCanvas::DrawOffsetCurveGraph(const D2D1_RECT_F& r, const float* ptsXY,
                                     int pointCount, UINT32 rgb) noexcept {
    if (!d2dContext_ || !d2dFactory_ || !solidBrush_ ||
        r.right <= r.left + 8.0f || r.bottom <= r.top + 8.0f) {
        return;
    }

    // Inset chart glass well
    FillLinearRect(r, 6.0f, 0x060A13U, 0.88f, 0x090F1CU, 0.82f, false);
    StrokeRoundRect(r, 6.0f, 0x334155U, 1.0f, 0.45f);

    PushClip(D2D1::RectF(r.left + 1.0f, r.top + 1.0f, r.right - 1.0f, r.bottom - 1.0f));

    const float padX = 8.0f;
    const float padY = 7.0f;
    const float pL = r.left + padX;
    const float pR = r.right - padX;
    const float pT = r.top + padY;
    const float pB = r.bottom - padY;
    const float pW = std::max(4.0f, pR - pL);
    const float pH = std::max(4.0f, pB - pT);

    // Subtle 4x3 grid + reference hairline
    for (int gx = 1; gx < 4; ++gx) {
        const float x = pL + pW * (static_cast<float>(gx) * 0.25f);
        Line(x, pT, x, pB, 0x334155U, 1.0f, 0.22f);
    }
    for (int gy = 1; gy < 3; ++gy) {
        const float y = pT + pH * (static_cast<float>(gy) / 3.0f);
        Line(pL, y, pR, y, 0x334155U, 1.0f, 0.22f);
    }
    Line(pL, pB, pR, pT, 0x64748BU, 1.0f, 0.20f);

    // Fallback curve when no points provided
    static constexpr float kDefaultPts[6] = { 0.0f, 0.0f, 0.48f, 0.30f, 1.0f, 1.0f };
    const float* srcPts = (ptsXY != nullptr && pointCount >= 2) ? ptsXY : kDefaultPts;
    const int    count  = (ptsXY != nullptr && pointCount >= 2) ? std::min(pointCount, 64) : 3;

    float minX = srcPts[0], maxX = srcPts[0];
    float minY = srcPts[1], maxY = srcPts[1];
    for (int i = 1; i < count; ++i) {
        minX = std::min(minX, srcPts[i * 2]);
        maxX = std::max(maxX, srcPts[i * 2]);
        minY = std::min(minY, srcPts[i * 2 + 1]);
        maxY = std::max(maxY, srcPts[i * 2 + 1]);
    }
    const bool normUnitX = (minX >= -0.01f && maxX <= 1.01f);
    const bool normUnitY = (minY >= -0.01f && maxY <= 1.01f);
    const float xLo = normUnitX ? 0.0f : minX;
    const float xHi = normUnitX ? 1.0f : (maxX > minX + 1e-4f ? maxX : minX + 1.0f);
    float yLo = normUnitY ? 0.0f : minY;
    float yHi = normUnitY ? 1.0f : (maxY > minY + 1e-4f ? maxY : minY + 1.0f);
    if (!normUnitY && minY < 0.0f) {
        const float maxAbs = std::max(std::fabs(minY), std::fabs(maxY));
        yLo = -maxAbs;
        yHi =  maxAbs;
        const float zeroY = pB - ((0.0f - yLo) / (yHi - yLo)) * pH;
        Line(pL, zeroY, pR, zeroY, 0x64748BU, 1.0f, 0.35f);
    }

    std::array<D2D1_POINT_2F, 64> screenPts{};
    for (int i = 0; i < count; ++i) {
        const float tx = std::clamp((srcPts[i * 2] - xLo) / (xHi - xLo), 0.0f, 1.0f);
        const float ty = std::clamp((srcPts[i * 2 + 1] - yLo) / (yHi - yLo), 0.0f, 1.0f);
        screenPts[static_cast<size_t>(i)] = D2D1::Point2F(pL + tx * pW, pB - ty * pH);
    }

    // Build smooth Catmull-Rom cubic Bezier stroke path & closed area fill path
    detail::ComPtr<ID2D1PathGeometry> strokePath;
    detail::ComPtr<ID2D1PathGeometry> fillPath;
    bool strokeOk = false;
    bool fillOk   = false;

    auto appendSpline = [&](ID2D1GeometrySink* sink) noexcept {
        sink->BeginFigure(screenPts[0], D2D1_FIGURE_BEGIN_FILLED);
        for (int i = 0; i < count - 1; ++i) {
            const D2D1_POINT_2F p0 = screenPts[static_cast<size_t>(std::max(0, i - 1))];
            const D2D1_POINT_2F p1 = screenPts[static_cast<size_t>(i)];
            const D2D1_POINT_2F p2 = screenPts[static_cast<size_t>(i + 1)];
            const D2D1_POINT_2F p3 = screenPts[static_cast<size_t>(std::min(count - 1, i + 2))];

            const D2D1_POINT_2F c1 = D2D1::Point2F(
                p1.x + (p2.x - p0.x) / 6.0f,
                std::clamp(p1.y + (p2.y - p0.y) / 6.0f, pT - 2.0f, pB + 2.0f));
            const D2D1_POINT_2F c2 = D2D1::Point2F(
                p2.x - (p3.x - p1.x) / 6.0f,
                std::clamp(p2.y - (p3.y - p1.y) / 6.0f, pT - 2.0f, pB + 2.0f));
            sink->AddBezier(D2D1::BezierSegment(c1, c2, p2));
        }
    };

    {
        detail::ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(d2dFactory_->CreatePathGeometry(strokePath.Put())) && strokePath &&
            SUCCEEDED(strokePath->Open(sink.Put())) && sink) {
            appendSpline(sink.Get());
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            strokeOk = SUCCEEDED(sink->Close());
        }
    }
    {
        detail::ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(d2dFactory_->CreatePathGeometry(fillPath.Put())) && fillPath &&
            SUCCEEDED(fillPath->Open(sink.Put())) && sink) {
            sink->SetFillMode(D2D1_FILL_MODE_WINDING);
            appendSpline(sink.Get());
            sink->AddLine(D2D1::Point2F(screenPts[static_cast<size_t>(count - 1)].x, pB));
            sink->AddLine(D2D1::Point2F(screenPts[0].x, pB));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            fillOk = SUCCEEDED(sink->Close());
        }
    }

    if (fillOk && fillPath) {
        const D2D1_GRADIENT_STOP fillStops[2] = {
            { 0.0f, D2D1::ColorF(rgb, 0.25f) },
            { 1.0f, D2D1::ColorF(rgb, 0.02f) }
        };
        const auto fillBrush = MakeLinearBrush(
            d2dContext_.Get(), D2D1::Point2F(pL, pT), D2D1::Point2F(pL, pB), fillStops, 2U);
        if (fillBrush) {
            d2dContext_->FillGeometry(fillPath.Get(), fillBrush.Get());
        }
    }

    if (strokeOk && strokePath) {
        ID2D1StrokeStyle* style = roundStrokeStyle_.Get();
        solidBrush_->SetColor(D2D1::ColorF(rgb, 0.24f));
        d2dContext_->DrawGeometry(strokePath.Get(), solidBrush_.Get(), 5.0f, style);

        const UINT32 endCol = LerpRgb(rgb, kCosmicVioletRgb, 0.45f);
        const D2D1_GRADIENT_STOP lineStops[2] = {
            { 0.0f, D2D1::ColorF(LerpRgb(rgb, 0xECFEFFU, 0.25f), 0.96f) },
            { 1.0f, D2D1::ColorF(LerpRgb(endCol, 0xECFEFFU, 0.20f), 0.96f) }
        };
        const auto lineBrush = MakeLinearBrush(
            d2dContext_.Get(), D2D1::Point2F(pL, pB), D2D1::Point2F(pR, pT), lineStops, 2U);
        if (lineBrush) {
            d2dContext_->DrawGeometry(strokePath.Get(), lineBrush.Get(), 1.9f, style);
        } else {
            solidBrush_->SetColor(D2D1::ColorF(rgb, 0.95f));
            d2dContext_->DrawGeometry(strokePath.Get(), solidBrush_.Get(), 1.9f, style);
        }
    }

    // Control handles
    const UINT32 handleRim = LerpRgb(rgb, 0xECFEFFU, 0.48f);
    for (int i = 0; i < count; ++i) {
        const D2D1_POINT_2F pt = screenPts[static_cast<size_t>(i)];
        FillRadialGlow(pt.x, pt.y, 6.5f, 6.5f, rgb, 0.26f, rgb, 0.0f);
        FillCircle(pt.x, pt.y, 3.0f, 0x090E1AU, 0.96f);
        StrokeCircle(pt.x, pt.y, 3.0f, handleRim, 1.35f, 0.95f);
    }

    PopClip();
}

void GpuCanvas::DrawLoopBracket(const D2D1_RECT_F& r, const wchar_t* label, UINT32 rgb) noexcept {
    if (!d2dContext_ || !solidBrush_ || r.right <= r.left + 8.0f || r.bottom <= r.top + 8.0f) {
        return;
    }

    const float rad = 8.0f;
    FillRoundRect(r, rad, rgb, 0.045f);

    // Enclosing dashed container border
    solidBrush_->SetColor(D2D1::ColorF(rgb, 0.56f));
    DrawInsetShape(d2dContext_.Get(), r, rad, solidBrush_.Get(), 1.25f, dashedStrokeStyle_.Get());

    // Solid glowing left accent rail
    const float railX = r.left + 1.5f;
    const float railTop = r.top + rad;
    const float railBot = r.bottom - rad;
    if (railBot > railTop) {
        DrawGlowSegment(railX, railTop, railX, railBot, rgb, 2.2f, 5.5f, 0.86f);
    }

    // Clean top-left badge
    if (label != nullptr && label[0] != L'\0') {
        const float textW = (fMini != nullptr) ? MeasureWidth(label, fMini) : 40.0f;
        const float pillW = std::min(r.right - r.left - 16.0f, std::max(28.0f, textW + 14.0f));
        const D2D1_RECT_F pill = D2D1::RectF(r.left + 8.0f, r.top + 5.0f, r.left + 8.0f + pillW, r.top + 23.0f);
        FillLinearRect(pill, 5.0f, LerpRgb(0x0E111AU, rgb, 0.28f), 0.94f, 0x0B101EU, 0.94f, true);
        StrokeRoundRect(pill, 5.0f, LerpRgb(rgb, 0xECFEFFU, 0.25f), 1.0f, 0.78f);
        if (fMini != nullptr) {
            Text(label, fMini, pill, LerpRgb(rgb, 0xF8FAFCU, 0.55f),
                 DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, 0.98f);
        }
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
        StrokeRoundRect(r, cornerRadius, 0x0B111EU, 1.0f, 0.55f * a);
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

    const float rad = std::min(7.0f, (r.right - r.left) * 0.16f);
    const UINT32 borderCol = matched ? 0x22C55EU : accentRgb;

    FillRoundRect(r, rad, 0x060A13U, 0.96f);

    const float inset = (r.right - r.left >= 64.0f) ? 3.0f : 2.0f;
    const D2D1_RECT_F inner = D2D1::RectF(r.left + inset, r.top + inset, r.right - inset, r.bottom - inset);

    if (loupePixels == nullptr || loupeSize <= 0) {
        FillLinearRect(inner, std::max(2.0f, rad - 1.5f), targetRgb, 1.0f,
                       LerpRgb(targetRgb, 0x040712U, 0.25f), 1.0f, false);
        StrokeRoundRect(r, rad, borderCol, matched ? 1.6f : 1.0f, 0.88f);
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
                rgb = LerpRgb(rgb, 0x040712U, 0.48f);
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

        if (loupeMatchMask != nullptr) {
            const UINT32 hitCol = matched ? 0x22C55EU : LerpRgb(accentRgb, 0xECFEFFU, 0.35f);
            for (int ly = 0; ly < n; ++ly) {
                for (int lx = 0; lx < n; ++lx) {
                    if ((loupeMatchMask[static_cast<size_t>(ly * n + lx)] & 2U) != 0U) {
                        const D2D1_RECT_F pxR = D2D1::RectF(
                            inner.left + static_cast<float>(lx) * cellW + 0.6f,
                            inner.top + static_cast<float>(ly) * cellH + 0.6f,
                            inner.left + static_cast<float>(lx + 1) * cellW - 0.6f,
                            inner.top + static_cast<float>(ly + 1) * cellH - 0.6f);
                        StrokeRoundRect(pxR, 0.0f, hitCol, 1.1f, 0.90f);
                    }
                }
            }
        }

        for (int g = 1; g < n; ++g) {
            const float gx = inner.left + static_cast<float>(g) * cellW;
            const float gy = inner.top + static_cast<float>(g) * cellH;
            Line(gx, inner.top, gx, inner.bottom, 0x000000U, 1.0f, 0.22f);
            Line(inner.left, gy, inner.right, gy, 0x000000U, 1.0f, 0.22f);
        }

        const int half = n / 2;
        const int sr = std::clamp(sampleRadius, 0, half);
        if (sr > 0) {
            const D2D1_RECT_F roiR = D2D1::RectF(
                inner.left + static_cast<float>(half - sr) * cellW,
                inner.top + static_cast<float>(half - sr) * cellH,
                inner.left + static_cast<float>(half + sr + 1) * cellW,
                inner.top + static_cast<float>(half + sr + 1) * cellH);
            StrokeRoundRect(roiR, 0.0f, LerpRgb(accentRgb, 0xECFEFFU, 0.35f), 1.2f, 0.80f);
        }

        const D2D1_RECT_F cCell = D2D1::RectF(
            inner.left + static_cast<float>(half) * cellW,
            inner.top + static_cast<float>(half) * cellH,
            inner.left + static_cast<float>(half + 1) * cellW,
            inner.top + static_cast<float>(half + 1) * cellH);
        StrokeRoundRect(cCell, 0.0f, 0xF8FAFCU, 1.2f, 0.95f);

        d2dContext_->SetAntialiasMode(prevAA);
    } else if (showGridAndReticle) {
        // Compact inline thumbnail crosshair
        const float cx = (inner.left + inner.right) * 0.5f;
        const float cy = (inner.top + inner.bottom) * 0.5f;
        StrokeCircle(cx, cy, std::max(2.5f, cellW * 1.4f), 0xF8FAFCU, 1.0f, 0.85f);
    }

    StrokeRoundRect(r, rad, borderCol, matched ? 1.8f : 1.1f, matched ? 0.96f : 0.82f);
}

void GpuCanvas::DrawGlowSegment(float x0, float y0, float x1, float y1,
                                UINT32 color, float coreWidth, float glowWidth, float alpha) noexcept {
    if (!d2dContext_ || !solidBrush_) {
        return;
    }
    const float a = std::clamp(alpha, 0.0f, 1.0f);
    if (a <= 0.002f) {
        return;
    }
    const D2D1_POINT_2F p0 = D2D1::Point2F(x0, y0);
    const D2D1_POINT_2F p1 = D2D1::Point2F(x1, y1);
    ID2D1StrokeStyle* style = roundStrokeStyle_.Get();

    if (glowWidth > coreWidth) {
        solidBrush_->SetColor(D2D1::ColorF(color, 0.14f * a));
        d2dContext_->DrawLine(p0, p1, solidBrush_.Get(), glowWidth, style);

        solidBrush_->SetColor(D2D1::ColorF(color, 0.30f * a));
        d2dContext_->DrawLine(p0, p1, solidBrush_.Get(), std::max(coreWidth + 0.5f, glowWidth * 0.48f), style);
    }

    const UINT32 coreCol = LerpRgb(color, 0xECFEFFU, 0.20f);
    solidBrush_->SetColor(D2D1::ColorF(coreCol, a));
    d2dContext_->DrawLine(p0, p1, solidBrush_.Get(), coreWidth, style);
}

void GpuCanvas::DrawToggleSwitch(const D2D1_RECT_F& r, float slideT, float glowT,
                                 UINT32 accentRgb, UINT32 accentHiRgb,
                                 bool hovered, float alpha) noexcept {
    if (!d2dContext_ || !solidBrush_ || r.right <= r.left || r.bottom <= r.top) {
        return;
    }
    const float st = std::clamp(slideT, 0.0f, 1.0f);
    const float gt = std::clamp(glowT, 0.0f, 1.0f);
    const float a  = std::clamp(alpha, 0.0f, 1.0f);
    const float w  = r.right - r.left;
    const float h  = r.bottom - r.top;
    const float rad = h * 0.5f;

    const float haloStrength = std::max(gt * 0.28f, st * 0.16f) * a;
    if (haloStrength > 0.01f) {
        const float cx = (r.left + r.right) * 0.5f;
        const float cy = (r.top + r.bottom) * 0.5f;
        FillRadialGlow(cx, cy, w * 0.78f, h * 1.10f, accentRgb, haloStrength, accentRgb, 0.0f);
    }

    const UINT32 offTop = hovered ? 0x16243DU : 0x0C1526U;
    const UINT32 offBot = hovered ? 0x111C30U : 0x080F1DU;
    const UINT32 onTop  = LerpRgb(accentRgb, accentHiRgb, 0.35f);
    const UINT32 onBot  = accentRgb;
    const UINT32 topCol = LerpRgb(offTop, onTop, st);
    const UINT32 botCol = LerpRgb(offBot, onBot, st);
    FillLinearRect(r, rad, topCol, (0.92f + 0.08f * st) * a, botCol, (0.95f + 0.05f * st) * a, true);

    const UINT32 offBorder = hovered ? 0x395580U : 0x223452U;
    const UINT32 borderCol = LerpRgb(offBorder, accentHiRgb, st);
    StrokeRoundRect(r, rad, borderCol, 1.0f, (0.72f + 0.24f * st) * a);

    const float travel = std::max(0.0f, w - h);
    const float thumbX = r.left + rad + st * travel;
    const float thumbY = (r.top + r.bottom) * 0.5f;
    const float thumbR = std::max(2.0f, rad - 3.2f) + st * 0.65f;

    FillCircle(thumbX, thumbY + 1.0f, thumbR + 0.8f, 0x02050BU, 0.48f * a);
    if (st > 0.15f) {
        FillRadialGlow(thumbX, thumbY, thumbR * 1.85f, thumbR * 1.85f, accentHiRgb, 0.30f * st * a, accentRgb, 0.0f);
    }
    const UINT32 thumbOff = hovered ? 0xB8C9DFU : 0x7A8FA9U;
    const UINT32 thumbOn  = 0xECFEFFU;
    FillCircle(thumbX, thumbY, thumbR, LerpRgb(thumbOff, thumbOn, st), a);
    StrokeCircle(thumbX, thumbY, thumbR, 0xFFFFFFU, 0.75f, (0.12f + 0.38f * st) * a);
}

void GpuCanvas::DrawClickRipples(const std::array<ClickRipple, UiAnimator::kRippleCount>& ripples) noexcept {
    DrawClickRipples(ripples.data(), ripples.size());
}

void GpuCanvas::DrawClickRipples(const ClickRipple* ripples, size_t count) noexcept {
    if (!d2dContext_ || !solidBrush_ || ripples == nullptr || count == 0U) {
        return;
    }
    for (size_t i = 0U; i < count; ++i) {
        const auto& rp = ripples[i];
        if (!rp.active) {
            continue;
        }
        const float t = std::clamp(rp.progress, 0.0f, 1.0f);
        const float easeOut = 1.0f - (1.0f - t) * (1.0f - t);
        const float radius = 4.0f + easeOut * 34.0f;
        const float fade = (1.0f - t) * (1.0f - t);

        if (t < 0.35f) {
            const float flashA = 0.22f * (1.0f - t / 0.35f);
            FillRadialGlow(rp.x, rp.y, radius * 0.75f, radius * 0.75f, rp.rgb, flashA, rp.rgb, 0.0f);
        }
        StrokeCircle(rp.x, rp.y, radius, rp.rgb, 3.0f, 0.22f * fade);
        StrokeCircle(rp.x, rp.y, radius, LerpRgb(rp.rgb, 0xE0F7FFU, 0.45f), 1.3f, 0.65f * fade);
    }
}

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
        const FLOAT dashes[2] = { 4.5f, 3.5f };
        const D2D1_STROKE_STYLE_PROPERTIES dp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND,
            D2D1_CAP_STYLE_ROUND,
            D2D1_CAP_STYLE_FLAT,
            D2D1_LINE_JOIN_ROUND,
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
                          : (FontExists(L"Consolas") ? L"Consolas" : uiText);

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

void GpuCanvas::CompileShadersOnce() noexcept {
    if (vsBlob_ && psBlob_) {
        return;
    }
    constexpr UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
    const size_t srcLen = sizeof(kCosmicNebulaHlsl) - 1U;

    detail::ComPtr<ID3DBlob> err;
    if (!vsBlob_) {
        D3DCompile(kCosmicNebulaHlsl, srcLen, "MaskCosmicNebula.hlsl",
                   nullptr, nullptr, "VSMain", "vs_4_0", flags, 0U, vsBlob_.Put(), err.Put());
    }
    err.Reset();
    if (!psBlob_) {
        D3DCompile(kCosmicNebulaHlsl, srcLen, "MaskCosmicNebula.hlsl",
                   nullptr, nullptr, "PSMain", "ps_4_0", flags, 0U, psBlob_.Put(), err.Put());
    }
}

bool GpuCanvas::EnsureDeviceAndSwapChain(HWND hwnd, UINT pixelW, UINT pixelH) noexcept {
    if (d3dDevice_ && d2dContext_ && swapChain_ && d3dRtv_ && d2dTargetBitmap_) {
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
    if (!d3dRtv_ || !d2dTargetBitmap_) {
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

    shaderReady_ = false;
    if (vsBlob_ && psBlob_) {
        const HRESULT vsHr = d3dDevice_->CreateVertexShader(
            vsBlob_->GetBufferPointer(), vsBlob_->GetBufferSize(), nullptr, vs_.Put());
        const HRESULT psHr = d3dDevice_->CreatePixelShader(
            psBlob_->GetBufferPointer(), psBlob_->GetBufferSize(), nullptr, ps_.Put());

        D3D11_BUFFER_DESC cbDesc{};
        cbDesc.ByteWidth      = sizeof(NebulaConstantBuffer);
        cbDesc.Usage          = D3D11_USAGE_DYNAMIC;
        cbDesc.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
        cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        const HRESULT cbHr = d3dDevice_->CreateBuffer(&cbDesc, nullptr, cb_.Put());

        D3D11_RASTERIZER_DESC rsDesc{};
        rsDesc.FillMode = D3D11_FILL_SOLID;
        rsDesc.CullMode = D3D11_CULL_NONE;
        rsDesc.DepthClipEnable = FALSE;
        const HRESULT rsHr = d3dDevice_->CreateRasterizerState(&rsDesc, rasterState_.Put());

        shaderReady_ = SUCCEEDED(vsHr) && SUCCEEDED(psHr) && SUCCEEDED(cbHr) && SUCCEEDED(rsHr) &&
                       vs_ && ps_ && cb_ && rasterState_;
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
    scDesc.Flags       = 0U;

    if (FAILED(factory->CreateSwapChainForHwnd(
            d3dDevice_.Get(), hwnd, &scDesc, nullptr, nullptr, swapChain_.Put())) || !swapChain_) {
        return false;
    }
    widthPx_  = scDesc.Width;
    heightPx_ = scDesc.Height;
    return CreateBackBufferTargets();
}

bool GpuCanvas::CreateBackBufferTargets() noexcept {
    if (!swapChain_ || !d3dDevice_ || !d2dContext_) {
        return false;
    }
    d2dTargetBitmap_.Reset();
    d3dRtv_.Reset();

    detail::ComPtr<ID3D11Texture2D> d3dBackBuffer;
    if (FAILED(swapChain_->GetBuffer(0U, __uuidof(ID3D11Texture2D), d3dBackBuffer.PutVoid())) || !d3dBackBuffer) {
        return false;
    }
    if (FAILED(d3dDevice_->CreateRenderTargetView(d3dBackBuffer.Get(), nullptr, d3dRtv_.Put())) || !d3dRtv_) {
        return false;
    }

    detail::ComPtr<IDXGISurface> dxgiSurface;
    if (FAILED(swapChain_->GetBuffer(0U, __uuidof(IDXGISurface), dxgiSurface.PutVoid())) || !dxgiSurface) {
        d3dRtv_.Reset();
        return false;
    }
    const float effDpi = EffectiveDpi();
    const D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
        effDpi,
        effDpi);
    if (FAILED(d2dContext_->CreateBitmapFromDxgiSurface(dxgiSurface.Get(), &bp, d2dTargetBitmap_.Put())) ||
        !d2dTargetBitmap_) {
        d3dRtv_.Reset();
        return false;
    }
    return true;
}

bool GpuCanvas::ResizeSwapChainInternal(UINT pixelW, UINT pixelH) noexcept {
    if (!swapChain_ || pixelW == 0U || pixelH == 0U) {
        return false;
    }
    if (d2dContext_) {
        d2dContext_->SetTarget(nullptr);
    }
    d2dTargetBitmap_.Reset();
    d3dRtv_.Reset();
    if (d3dContext_) {
        ID3D11RenderTargetView* nullRtv = nullptr;
        d3dContext_->OMSetRenderTargets(1U, &nullRtv, nullptr);
        d3dContext_->ClearState();
        d3dContext_->Flush();
    }

    const HRESULT hr = swapChain_->ResizeBuffers(0U, pixelW, pixelH, DXGI_FORMAT_UNKNOWN, 0U);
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

void GpuCanvas::DrawFallbackBackground(float logicalW, float logicalH, UINT32 accentRgb) noexcept {
    if (!d2dContext_) {
        return;
    }
    d2dContext_->Clear(D2D1::ColorF(kCosmicVoidRgb));
    FillLinearRect(D2D1::RectF(0.0f, 0.0f, logicalW, logicalH), 0.0f, kCosmicVoidRgb, 1.0f, 0x0A1128U, 0.90f, false);
    FillRadialGlow(logicalW * 0.42f, logicalH * 0.52f, logicalW * 0.40f, logicalH * 0.34f,
                   LerpRgb(0x0E4D92U, accentRgb, 0.42f), 0.36f, kCosmicVoidRgb, 0.0f);
    FillRadialGlow(logicalW * 0.66f, logicalH * 0.44f, logicalW * 0.34f, logicalH * 0.30f,
                   kCosmicVioletRgb, 0.24f, kCosmicVoidRgb, 0.0f);
}

void GpuCanvas::DiscardSwapChainResources() noexcept {
    if (d2dContext_) {
        d2dContext_->SetTarget(nullptr);
    }
    d2dTargetBitmap_.Reset();
    d3dRtv_.Reset();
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
    rasterState_.Reset();
    cb_.Reset();
    ps_.Reset();
    vs_.Reset();
    dxgiDevice3_.Reset();
    d3dContext_.Reset();
    d3dDevice_.Reset();
    shaderReady_ = false;
}

} // namespace mask::ui
