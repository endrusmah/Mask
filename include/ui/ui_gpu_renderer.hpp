#pragma once

// Windows 11 GPU-Accelerated Monochrome UI Rendering Engine for Mask.
// Owner: UI-foundation specialist.
//
// Pipeline:
// - Direct3D 11 (D3D11_CREATE_DEVICE_BGRA_SUPPORT) + DXGI 1.2/1.3 Flip-Model SwapChain
//   (DXGI_SWAP_EFFECT_FLIP_DISCARD, BufferCount = 2, DXGI_ALPHA_MODE_IGNORE, DXGI_SCALING_STRETCH)
// - Direct2D 1.1 (ID2D1DeviceContext) + DirectWrite (Segoe UI Variable / Inter / Segoe UI and
//   Cascadia Mono / JetBrains Mono / Consolas with OpenType tabular figures) composited directly
//   onto the DXGI backbuffer.
// - No HLSL background shader, no glow passes, no frosted glass; BeginFrameMono clears flat to
//   the active palette background. Legacy BeginFrame/glass/glow signatures remain temporarily
//   for Wave 1 callers and render crisp flat equivalents until Wave 2 removes legacy views.
// - TrimGpu() calls IDXGIDevice3::Trim() on minimize / tray hide for near-zero idle GPU footprint.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <d2d1_1.h>
#include <dwrite.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace mask::ui {

[[nodiscard]] inline UINT32 LerpRgb(UINT32 a, UINT32 b, float t) noexcept {
    t = std::clamp(t, 0.0f, 1.0f);
    const float ar = static_cast<float>((a >> 16) & 0xFFU);
    const float ag = static_cast<float>((a >> 8) & 0xFFU);
    const float ab = static_cast<float>(a & 0xFFU);
    const float br = static_cast<float>((b >> 16) & 0xFFU);
    const float bg = static_cast<float>((b >> 8) & 0xFFU);
    const float bb = static_cast<float>(b & 0xFFU);
    const UINT32 r  = static_cast<UINT32>(std::clamp(ar + (br - ar) * t + 0.5f, 0.0f, 255.0f));
    const UINT32 g  = static_cast<UINT32>(std::clamp(ag + (bg - ag) * t + 0.5f, 0.0f, 255.0f));
    const UINT32 bl = static_cast<UINT32>(std::clamp(ab + (bb - ab) * t + 0.5f, 0.0f, 255.0f));
    return (r << 16) | (g << 8) | bl;
}

[[nodiscard]] inline D2D1_COLOR_F ColorFromRgba(UINT32 rgba, float alphaMul = 1.0f) noexcept {
    const float r = static_cast<float>((rgba >> 24) & 0xFFU) / 255.0f;
    const float g = static_cast<float>((rgba >> 16) & 0xFFU) / 255.0f;
    const float b = static_cast<float>((rgba >> 8) & 0xFFU) / 255.0f;
    const float a = (static_cast<float>(rgba & 0xFFU) / 255.0f) * std::clamp(alphaMul, 0.0f, 1.0f);
    return D2D1::ColorF(r, g, b, a);
}

enum class ShaderQuality : uint8_t {
    Full    = 0,
    Reduced = 1,
    Static  = 2
};

namespace detail {

template <typename T>
class ComPtr {
public:
    constexpr ComPtr() noexcept = default;
    constexpr ComPtr(std::nullptr_t) noexcept {}
    ~ComPtr() noexcept { Reset(); }

    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;

    ComPtr(ComPtr&& other) noexcept : ptr_(other.ptr_) { other.ptr_ = nullptr; }
    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            Reset();
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
        }
        return *this;
    }

    void Reset(T* p = nullptr) noexcept {
        if (ptr_ != nullptr) {
            ptr_->Release();
        }
        ptr_ = p;
    }

    [[nodiscard]] T* Get() const noexcept { return ptr_; }
    [[nodiscard]] T** Put() noexcept { Reset(); return &ptr_; }
    [[nodiscard]] void** PutVoid() noexcept { Reset(); return reinterpret_cast<void**>(&ptr_); }
    [[nodiscard]] T* operator->() const noexcept { return ptr_; }
    [[nodiscard]] explicit operator bool() const noexcept { return ptr_ != nullptr; }

    [[nodiscard]] T* Detach() noexcept {
        T* p = ptr_;
        ptr_ = nullptr;
        return p;
    }

private:
    T* ptr_{nullptr};
};

} // namespace detail

// =====================================================================================
//  GpuCanvas: Direct3D 11 + DXGI Flip-Model + Direct2D 1.1 + DirectWrite Canvas
// =====================================================================================

class GpuCanvas {
public:
    static constexpr float kMinUiScale = 0.90f;
    static constexpr float kMaxUiScale = 1.25f;

    // Legacy DirectWrite Text Formats kept for Wave 1 caller compatibility
    IDWriteTextFormat* fHero{nullptr};
    IDWriteTextFormat* fTitle{nullptr};
    IDWriteTextFormat* fHeading{nullptr};
    IDWriteTextFormat* fBody{nullptr};
    IDWriteTextFormat* fBodyStrong{nullptr};
    IDWriteTextFormat* fSmall{nullptr};
    IDWriteTextFormat* fLabel{nullptr};
    IDWriteTextFormat* fNum{nullptr};
    IDWriteTextFormat* fKey{nullptr};
    IDWriteTextFormat* fAxis{nullptr};
    IDWriteTextFormat* fMini{nullptr};

    GpuCanvas() noexcept = default;
    ~GpuCanvas() noexcept;

    GpuCanvas(const GpuCanvas&) = delete;
    GpuCanvas& operator=(const GpuCanvas&) = delete;

    bool Initialize(HWND hwnd) noexcept;
    void Shutdown() noexcept;
    void Resize(UINT pixelW, UINT pixelH) noexcept;
    void SetDpi(float dpi) noexcept;
    void SetUiScale(float uiScale) noexcept;
    void SetShaderQuality(uint8_t quality) noexcept;

    /// Drops DXGI/D3D11 staging and intermediate buffers when window minimizes or hides to tray.
    void TrimGpu() noexcept;

    /// Monochrome v3 frame entry point: flat clear to clearRgb, no shader pass.
    [[nodiscard]] bool BeginFrameMono(HWND hwnd, UINT pixelW, UINT pixelH, float dpi,
                                      UINT32 clearRgb) noexcept;

    /// Legacy entry point kept for Wave 1 callers; clears flat to 0x000000 (no shader pass).
    [[nodiscard]] bool BeginFrame(HWND hwnd, UINT pixelW, UINT pixelH, float dpi,
                                  bool focused, float ambientSec,
                                  float cursorX, float cursorY, bool cursorIn,
                                  UINT32 accentRgb, UINT32 accentHiRgb,
                                  int shaderQuality = -1) noexcept;
    bool EndFrame(bool vsync = true) noexcept;

    // ---------------------------------------------------------------------------------
    //  State / Metrics Queries
    // ---------------------------------------------------------------------------------

    [[nodiscard]] float Dpi() const noexcept { return dpi_; }
    [[nodiscard]] float UiScale() const noexcept { return uiScale_; }
    [[nodiscard]] float EffectiveScale() const noexcept { return (dpi_ / 96.0f) * uiScale_; }
    [[nodiscard]] float Scale() const noexcept { return EffectiveScale(); }
    [[nodiscard]] uint8_t ShaderQuality() const noexcept { return shaderQuality_; }
    [[nodiscard]] UINT PixelWidth() const noexcept { return widthPx_; }
    [[nodiscard]] UINT PixelHeight() const noexcept { return heightPx_; }
    [[nodiscard]] D2D1_SIZE_F LogicalSize() const noexcept {
        const float s = EffectiveScale();
        return D2D1::SizeF(static_cast<float>(widthPx_) / s, static_cast<float>(heightPx_) / s);
    }
    [[nodiscard]] bool IsDeviceReady() const noexcept { return d3dDevice_ && d2dContext_ && swapChain_ && d2dTargetBitmap_; }
    [[nodiscard]] bool IsShaderActive() const noexcept { return false; }
    [[nodiscard]] ID2D1DeviceContext* Context() const noexcept { return d2dContext_.Get(); }
    [[nodiscard]] IDWriteFactory* DWriteFactory() const noexcept { return dwriteFactory_.Get(); }
    [[nodiscard]] ID3D11Device* D3DDevice() const noexcept { return d3dDevice_.Get(); }
    [[nodiscard]] ID3D11DeviceContext* D3DContext() const noexcept { return d3dContext_.Get(); }
    [[nodiscard]] IDXGISwapChain1* SwapChain() const noexcept { return swapChain_.Get(); }

    [[nodiscard]] bool CurrentClip(D2D1_RECT_F& out) const noexcept;
    void SetTransform(const D2D1_MATRIX_3X2_F& m) noexcept;
    void ResetTransform() noexcept;

    // ---------------------------------------------------------------------------------
    //  Core Primitives
    // ---------------------------------------------------------------------------------

    void PushClip(const D2D1_RECT_F& r, bool antialiased = false) noexcept;
    void PopClip() noexcept;

    void FillRoundRect(const D2D1_RECT_F& r, float radius, UINT32 rgb, float alpha = 1.0f) noexcept;
    void FillRectRgba(const D2D1_RECT_F& r, float radius, UINT32 rgba, float alphaMul = 1.0f) noexcept;
    void StrokeRoundRect(const D2D1_RECT_F& r, float radius, UINT32 rgb,
                         float width = 1.0f, float alpha = 1.0f) noexcept;
    void StrokeRectRgba(const D2D1_RECT_F& r, float radius, UINT32 rgba,
                        float width = 1.0f, float alphaMul = 1.0f) noexcept;

    void FillCircle(float cx, float cy, float radius, UINT32 rgb, float alpha = 1.0f) noexcept;
    void StrokeCircle(float cx, float cy, float radius, UINT32 rgb,
                      float width = 1.0f, float alpha = 1.0f) noexcept;
    void Line(float x0, float y0, float x1, float y1, UINT32 rgb,
              float width = 1.0f, float alpha = 1.0f) noexcept;

    void Text(const wchar_t* text, IDWriteTextFormat* fmt, const D2D1_RECT_F& r, UINT32 rgb,
              DWRITE_TEXT_ALIGNMENT h = DWRITE_TEXT_ALIGNMENT_LEADING,
              DWRITE_PARAGRAPH_ALIGNMENT v = DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
              float alpha = 1.0f) noexcept;
    [[nodiscard]] float MeasureWidth(const wchar_t* text, IDWriteTextFormat* fmt) const noexcept;

    // ---------------------------------------------------------------------------------
    //  Legacy Compatibility Helpers (simplified flat non-glowing equivalents)
    // ---------------------------------------------------------------------------------

    void FillLinearRect(const D2D1_RECT_F& r, float radius,
                        UINT32 colorTop, float aTop,
                        UINT32 colorBot, float aBot,
                        bool horizontal = false) noexcept;
    void FillRadialGlow(float cx, float cy, float rx, float ry,
                        UINT32 centerColor, float centerAlpha,
                        UINT32 edgeColor, float edgeAlpha) noexcept;

    void StrokeGradientRoundRect(const D2D1_RECT_F& r, float radius,
                                 UINT32 rgbStart, UINT32 rgbEnd,
                                 float width = 1.5f, float alpha = 1.0f,
                                 float outerGlowAlpha = 0.25f) noexcept;

    void FillGlassPanel(const D2D1_RECT_F& r, float radius,
                        UINT32 baseRgb = 0x0A0A0AU,
                        float fillAlpha = 0.92f, float borderAlpha = 0.22f,
                        bool hovered = false) noexcept;

    void FillGlassCard(const D2D1_RECT_F& r, float radius,
                       UINT32 fillTopRgba, UINT32 fillBotRgba, UINT32 borderRgba,
                       float topSpecularAlpha, float cursorX, float cursorY,
                       bool hoverHighlight, UINT32 glowRgb) noexcept;

    void DrawFlowArrow(float x1, float y1, float x2, float y2,
                       UINT32 rgb, float alpha = 1.0f, bool hoveredPlus = false) noexcept;

    void DrawOscilloscopeWave(const D2D1_RECT_F& r, double cps, double dutyPct,
                              double jitterPct, float phaseSec, UINT32 rgb) noexcept;

    void DrawOffsetCurveGraph(const D2D1_RECT_F& r, const float* ptsXY, int pointCount,
                              UINT32 rgb) noexcept;

    void DrawLoopBracket(const D2D1_RECT_F& r, const wchar_t* label, UINT32 rgb) noexcept;

    /// Draws an NxM XRGB/BGRA pixel buffer using a cached ID2D1Bitmap1 and nearest-neighbor sampling.
    void DrawPixelGridBitmap(const D2D1_RECT_F& r, const uint32_t* pixelsXrgb,
                             int texW, int texH, float cornerRadius = 4.0f,
                             float alpha = 1.0f) noexcept;

    /// Renders a sharp loupeSize x loupeSize screen ROI thumbnail or color swatch with nearest-neighbor sampling.
    void DrawColorSwatchAndLoupe(const D2D1_RECT_F& r, UINT32 targetRgb,
                                 const uint32_t* loupePixels = nullptr,
                                 const uint8_t* loupeMatchMask = nullptr,
                                 int loupeSize = 15, int sampleRadius = 2,
                                 UINT32 accentRgb = 0xFFFFFFU, bool matched = false,
                                 bool showGridAndReticle = true) noexcept;

    void DrawGlowSegment(float x0, float y0, float x1, float y1,
                         UINT32 color, float coreWidth = 1.8f,
                         float glowWidth = 7.0f, float alpha = 1.0f) noexcept;

    void DrawToggleSwitch(const D2D1_RECT_F& r, float slideT, float glowT,
                          UINT32 accentRgb, UINT32 accentHiRgb,
                          bool hovered = false, float alpha = 1.0f) noexcept;

    // ---------------------------------------------------------------------------------
    //  Monochrome v3 API (src/ui/gpu_canvas_mono.cpp)
    // ---------------------------------------------------------------------------------

    enum class UiFont : uint8_t {
        Brand = 0,     // Display semibold 15 (wordmark)
        Header,        // Semibold 12, section and panel headers (sentence case)
        Body,          // 13, labels and running text
        BodyStrong,    // 13 semibold, node titles and buttons
        Small,         // 11.5, hints, units, port labels
        Title,         // Display semibold 18, dialog and empty-state titles
        Mono,          // 12, values and key names (tabular figures)
        MonoSmall,     // Mono 11
        MonoBold,      // Mono 12 bold
        MonoLarge,     // Mono 16 semibold (big numeric readouts)
        Glyph,         // Segoe Fluent Icons 16 (node kind symbols)
        Count
    };

    /// Monochrome text format (never null after Initialize; falls back to an existing format).
    [[nodiscard]] IDWriteTextFormat* Font(UiFont font) const noexcept;
    /// Text with optional letter spacing (em) and tabular numerals; supports ellipsis trimming.
    void TextEx(const wchar_t* text, UiFont font, const D2D1_RECT_F& r, UINT32 rgb,
                DWRITE_TEXT_ALIGNMENT h = DWRITE_TEXT_ALIGNMENT_LEADING,
                DWRITE_PARAGRAPH_ALIGNMENT v = DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                float alpha = 1.0f, float letterSpacingEm = 0.0f) noexcept;
    [[nodiscard]] float MeasureTextEx(const wchar_t* text, UiFont font, float letterSpacingEm = 0.0f) const noexcept;
    /// Scales the glyphs of following TextEx calls (graph canvas zoom). Rects stay in screen DIPs
    /// and MeasureTextEx stays unscaled. Always restore to 1.
    void SetTextScale(float scale) noexcept { textScale_ = std::clamp(scale, 0.1f, 8.0f); }
    [[nodiscard]] float TextScale() const noexcept { return textScale_; }
    /// Small square dots, one per (x, y) pair, drawn with a single brush set-up (canvas grid).
    void FillDots(const float* xy, size_t count, float half, UINT32 rgb) noexcept;
    /// True while the window is fully covered; callers skip rendering until it is visible again.
    [[nodiscard]] bool IsOccluded() noexcept;
    /// Device-pixel snapping helpers: SnapCoord(x) puts a 1px stroke on a pixel center.
    [[nodiscard]] float SnapCoord(float dip) const noexcept;
    [[nodiscard]] D2D1_RECT_F SnapRectForStroke(const D2D1_RECT_F& r) const noexcept;
    /// 45-degree diagonal hatch fill (hazard stripes), clipped to a rounded rect.
    void FillHatch(const D2D1_RECT_F& r, float radius, UINT32 rgbA, UINT32 rgbB, float stripeDip = 6.0f,
                   float alpha = 1.0f) noexcept;
    /// Dashed 1px rect stroke (marquee selection, bypassed nodes).
    void StrokeDashedRect(const D2D1_RECT_F& r, float radius, UINT32 rgb, float width = 1.0f,
                          float alpha = 1.0f) noexcept;
    /// Fills closed figures (even-odd, so inner figures are holes). ops is a flat list of commands:
    /// 0,x,y starts a figure; 1,x,y adds a line; 2,x1,y1,x2,y2,x,y adds a cubic curve.
    /// Each point is drawn at (ox + x * scale, oy + y * scale).
    void FillFigures(const float* ops, int opCount, float ox, float oy, float scale,
                     UINT32 rgb, float alpha = 1.0f) noexcept;
    /// Orthogonal polyline with rounded elbows (wires). pts are interleaved x,y DIPs.
    void StrokeOrthoPath(const float* pts, int pointCount, float elbowRadius, UINT32 rgb, float width,
                         float alpha = 1.0f, bool dashed = false, float dashOffset = 0.0f) noexcept;
    /// Plain clear of the whole target.
    void Clear(UINT32 rgb) noexcept;

private:
    std::array<IDWriteTextFormat**, 11> AllFormats() noexcept;

    [[nodiscard]] float EffectiveDpi() const noexcept { return dpi_ * uiScale_; }
    void ApplyEffectiveDpi() noexcept;

    bool EnsureFactoriesAndFonts() noexcept;
    bool FontExists(const wchar_t* family) const noexcept;
    IDWriteTextFormat* MakeFormat(const wchar_t* family, float size, DWRITE_FONT_WEIGHT weight,
                                  DWRITE_FONT_STRETCH stretch = DWRITE_FONT_STRETCH_NORMAL) noexcept;
    void CreateTextFormats() noexcept;
    void CreateMonoTextFormats() noexcept;
    void ReleaseMonoTextFormats() noexcept;
    bool EnsureDeviceAndSwapChain(HWND hwnd, UINT pixelW, UINT pixelH) noexcept;
    bool CreateDeviceResources() noexcept;
    bool CreateSwapChainForWindow(HWND hwnd, UINT pixelW, UINT pixelH) noexcept;
    bool CreateBackBufferTargets() noexcept;
    bool ResizeSwapChainInternal(UINT pixelW, UINT pixelH) noexcept;
    bool PrepareFrameTarget(HWND hwnd, UINT pixelW, UINT pixelH, float dpi, UINT32 clearRgb) noexcept;
    void DiscardSwapChainResources() noexcept;
    void DiscardDeviceResources() noexcept;

    HWND    hwnd_{nullptr};
    float   dpi_{96.0f};
    float   uiScale_{1.0f};
    uint8_t shaderQuality_{0U};
    UINT    widthPx_{0U};
    UINT    heightPx_{0U};
    bool    inFrame_{false};

    std::array<D2D1_RECT_F, 8> clipStack_{};
    size_t                     clipDepth_{0U};

    // Device-independent resources
    detail::ComPtr<ID2D1Factory1>     d2dFactory_{};
    detail::ComPtr<IDWriteFactory>    dwriteFactory_{};
    detail::ComPtr<ID2D1StrokeStyle>  roundStrokeStyle_{};
    detail::ComPtr<ID2D1StrokeStyle>  dashedStrokeStyle_{};
    detail::ComPtr<IDWriteTypography> tabularTypography_{};
    std::array<IDWriteTextFormat*, static_cast<size_t>(UiFont::Count)> monoFormats_{};

    // Text layouts and widths are reused between frames; entries unused for a while are dropped.
    struct CachedLayout {
        std::wstring                      text{};
        detail::ComPtr<IDWriteTextLayout> layout{};
        uint64_t                          lastFrame{0U};
    };
    struct CachedWidth {
        std::wstring text{};
        float        width{0.0f};
        uint64_t     lastFrame{0U};
    };
    void TrimTextCaches() noexcept;
    std::unordered_map<uint64_t, CachedLayout>        layoutCache_{};
    mutable std::unordered_map<uint64_t, CachedWidth> widthCache_{};
    std::array<detail::ComPtr<IDWriteInlineObject>, static_cast<size_t>(UiFont::Count)> ellipsis_{};
    uint64_t frameNo_{0U};
    float    textScale_{1.0f};
    bool     occluded_{false};
    HANDLE   frameWaitable_{nullptr};

    // Device-dependent resources
    detail::ComPtr<ID3D11Device>         d3dDevice_{};
    detail::ComPtr<ID3D11DeviceContext>  d3dContext_{};
    detail::ComPtr<IDXGIDevice3>         dxgiDevice3_{};
    detail::ComPtr<IDXGISwapChain1>      swapChain_{};
    detail::ComPtr<ID2D1Device>          d2dDevice_{};
    detail::ComPtr<ID2D1DeviceContext>   d2dContext_{};
    detail::ComPtr<ID2D1Bitmap1>         d2dTargetBitmap_{};
    detail::ComPtr<ID2D1SolidColorBrush> solidBrush_{};
    detail::ComPtr<ID2D1Bitmap1>         pixelGridBitmap_{};
    UINT                                 pixelGridW_{0U};
    UINT                                 pixelGridH_{0U};
    std::vector<uint32_t>                pixelStaging_{};
};

} // namespace mask::ui
