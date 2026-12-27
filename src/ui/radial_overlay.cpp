#include "ui/radial_overlay.hpp"

#include <d2d1_1.h>
#include <dwrite.h>

#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#endif

#include <algorithm>
#include <cmath>
#include <cstring>

namespace mask::ui {

namespace {

inline constexpr UINT_PTR kRadialTimerId       = 3101U;
inline constexpr UINT     kRadialTimerMs       = 16U;
inline constexpr const wchar_t* kOverlayClass  = L"MaskRadialOverlayWindow";
inline constexpr float    kPi                  = 3.14159265358979323846f;
inline constexpr float    kTwoPi               = 6.28318530717958647692f;
inline constexpr float    kAnimRestEpsilon     = 0.001f;
inline constexpr float    kAnimMaxDtSec        = 0.05f;
inline constexpr UINT32   kCosmicVoidRgb       = 0x050507U;
inline constexpr UINT32   kCosmicGlassRgb      = 0x101014U;
inline constexpr UINT32   kCosmicCyanRgb       = 0xE5E5E5U;
inline constexpr UINT32   kCosmicVioletRgb     = 0x8C8C8CU;

[[nodiscard]] constexpr UINT32 LerpRgb(UINT32 a, UINT32 b, float t) noexcept {
    const float u = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
    const auto ch = [u](UINT32 x, UINT32 y, unsigned shift) constexpr noexcept -> UINT32 {
        const float fx = static_cast<float>((x >> shift) & 0xFFU);
        const float fy = static_cast<float>((y >> shift) & 0xFFU);
        const float v = fx + (fy - fx) * u;
        return static_cast<UINT32>(v < 0.0f ? 0.0f : (v > 255.0f ? 255.0f : v + 0.5f)) << shift;
    };
    return ch(a, b, 16U) | ch(a, b, 8U) | ch(a, b, 0U);
}

template <typename T>
class LocalComPtr {
public:
    constexpr LocalComPtr() noexcept = default;
    ~LocalComPtr() noexcept { Reset(); }

    LocalComPtr(const LocalComPtr&) = delete;
    LocalComPtr& operator=(const LocalComPtr&) = delete;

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

private:
    T* ptr_{nullptr};
};

[[nodiscard]] double QueryClockSeconds() noexcept {
    static const double kInvFreq = []() noexcept -> double {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        return (freq.QuadPart > 0) ? (1.0 / static_cast<double>(freq.QuadPart)) : 0.0;
    }();
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return static_cast<double>(counter.QuadPart) * kInvFreq;
}

[[nodiscard]] bool IsSpringAtRest(float value, float target, float velocity) noexcept {
    return std::fabs(value - target) <= kAnimRestEpsilon && std::fabs(velocity) <= kAnimRestEpsilon;
}

[[nodiscard]] bool IsSmoothAtRest(float value, float target) noexcept {
    return std::fabs(value - target) <= kAnimRestEpsilon;
}

bool StepSpring(float& value, float target, float& velocity, float dt, float stiffness, float damping) noexcept {
    if (IsSpringAtRest(value, target, velocity)) {
        value = target;
        velocity = 0.0f;
        return false;
    }
    dt = std::clamp(dt, 0.0f, kAnimMaxDtSec);
    if (dt <= 0.0f) {
        return true;
    }
    constexpr float kMaxSubDt = 0.004f;
    float remaining = dt;
    while (remaining > 0.0f) {
        const float step = std::min(remaining, kMaxSubDt);
        const float accel = -stiffness * (value - target) - damping * velocity;
        velocity += accel * step;
        value += velocity * step;
        remaining -= step;
    }
    if (IsSpringAtRest(value, target, velocity)) {
        value = target;
        velocity = 0.0f;
        return false;
    }
    return true;
}

bool StepSmooth(float& value, float target, float dt, float speed) noexcept {
    if (IsSmoothAtRest(value, target)) {
        value = target;
        return false;
    }
    dt = std::clamp(dt, 0.0f, kAnimMaxDtSec);
    if (dt <= 0.0f) {
        return true;
    }
    const float alpha = 1.0f - std::exp(-speed * dt);
    value += (target - value) * alpha;
    if (IsSmoothAtRest(value, target)) {
        value = target;
        return false;
    }
    return true;
}

[[nodiscard]] float QueryMonitorDpiAtPoint(int screenX, int screenY) noexcept {
    HMONITOR mon = MonitorFromPoint(POINT{ screenX, screenY }, MONITOR_DEFAULTTONEAREST);
    if (mon != nullptr) {
        using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        HMODULE shcore = GetModuleHandleW(L"shcore.dll");
        bool freeAfter = false;
        if (shcore == nullptr) {
            shcore = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            freeAfter = (shcore != nullptr);
        }
        float foundDpi = 0.0f;
        if (shcore != nullptr) {
            auto fn = reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"));
            if (fn != nullptr) {
                UINT dpiX = 96U;
                UINT dpiY = 96U;
                if (SUCCEEDED(fn(mon, 0 /* MDT_EFFECTIVE_DPI */, &dpiX, &dpiY)) && dpiX >= 48U && dpiX <= 480U) {
                    foundDpi = static_cast<float>(dpiX);
                }
            }
            if (freeAfter) {
                FreeLibrary(shcore);
            }
            if (foundDpi > 0.0f) {
                return foundDpi;
            }
        }
    }
    const UINT sysDpi = GetDpiForSystem();
    return (sysDpi >= 48U && sysDpi <= 480U) ? static_cast<float>(sysDpi) : 96.0f;
}

[[nodiscard]] D2D1_POINT_2F PolarPoint(float cx, float cy, float radius, float thetaClockwiseFromTop) noexcept {
    return D2D1::Point2F(
        cx + radius * std::sin(thetaClockwiseFromTop),
        cy - radius * std::cos(thetaClockwiseFromTop));
}

bool AppendRingSector(
    ID2D1GeometrySink* sink,
    float cx,
    float cy,
    float rInner,
    float rOuter,
    float startTheta,
    float endTheta
) noexcept {
    if (sink == nullptr || rOuter <= rInner || endTheta <= startTheta) {
        return false;
    }
    const float sweep = endTheta - startTheta;
    const D2D1_ARC_SIZE arcSize = (sweep > kPi) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL;

    sink->BeginFigure(PolarPoint(cx, cy, rOuter, startTheta), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddArc(D2D1::ArcSegment(
        PolarPoint(cx, cy, rOuter, endTheta),
        D2D1::SizeF(rOuter, rOuter),
        0.0f,
        D2D1_SWEEP_DIRECTION_CLOCKWISE,
        arcSize));
    sink->AddLine(PolarPoint(cx, cy, rInner, endTheta));
    sink->AddArc(D2D1::ArcSegment(
        PolarPoint(cx, cy, rInner, startTheta),
        D2D1::SizeF(rInner, rInner),
        0.0f,
        D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE,
        arcSize));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    return true;
}

bool BuildSectorGeometry(
    ID2D1Factory1* factory,
    float cx,
    float cy,
    float rInner,
    float rOuter,
    float startTheta,
    float endTheta,
    LocalComPtr<ID2D1PathGeometry>& outGeo
) noexcept {
    if (factory == nullptr) {
        return false;
    }
    if (FAILED(factory->CreatePathGeometry(outGeo.Put())) || !outGeo) {
        return false;
    }
    LocalComPtr<ID2D1GeometrySink> sink;
    if (FAILED(outGeo->Open(sink.Put())) || !sink) {
        outGeo.Reset();
        return false;
    }
    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    const float sweep = endTheta - startTheta;
    if (sweep >= (kTwoPi - 0.02f)) {
        // Split full-circle annulus into two 180-degree halves so D2D arcs never collapse.
        const float midTheta = startTheta + kPi;
        (void)AppendRingSector(sink.Get(), cx, cy, rInner, rOuter, startTheta, midTheta);
        (void)AppendRingSector(sink.Get(), cx, cy, rInner, rOuter, midTheta, endTheta);
    } else {
        (void)AppendRingSector(sink.Get(), cx, cy, rInner, rOuter, startTheta, endTheta);
    }
    return SUCCEEDED(sink->Close());
}

} // namespace

struct RadialOverlay::Backend {
    LocalComPtr<ID2D1Factory1>       d2dFactory{};
    LocalComPtr<IDWriteFactory>      dwriteFactory{};
    LocalComPtr<ID2D1DCRenderTarget> dcTarget{};
    LocalComPtr<ID2D1SolidColorBrush> solidBrush{};
    LocalComPtr<IDWriteTextFormat>   labelFormat{};
    LocalComPtr<IDWriteTextFormat>   iconFormat{};
    LocalComPtr<IDWriteTextFormat>   centerFormat{};

    HDC       memDc{nullptr};
    HBITMAP   dibBitmap{nullptr};
    HGDIOBJ   oldBitmap{nullptr};
    uint32_t* dibPixels{nullptr};
    int       dibWidth{0};
    int       dibHeight{0};

    ~Backend() noexcept {
        DestroySurface();
        solidBrush.Reset();
        dcTarget.Reset();
        centerFormat.Reset();
        iconFormat.Reset();
        labelFormat.Reset();
        dwriteFactory.Reset();
        d2dFactory.Reset();
    }

    void DestroySurface() noexcept {
        if (memDc != nullptr && oldBitmap != nullptr) {
            SelectObject(memDc, oldBitmap);
            oldBitmap = nullptr;
        }
        if (dibBitmap != nullptr) {
            DeleteObject(dibBitmap);
            dibBitmap = nullptr;
        }
        if (memDc != nullptr) {
            DeleteDC(memDc);
            memDc = nullptr;
        }
        dibPixels = nullptr;
        dibWidth  = 0;
        dibHeight = 0;
    }

    [[nodiscard]] bool EnsureFactories() noexcept {
        if (!d2dFactory) {
            if (FAILED(D2D1CreateFactory(
                    D2D1_FACTORY_TYPE_SINGLE_THREADED,
                    __uuidof(ID2D1Factory1),
                    nullptr,
                    d2dFactory.PutVoid())) || !d2dFactory) {
                return false;
            }
        }
        if (!dwriteFactory) {
            if (FAILED(DWriteCreateFactory(
                    DWRITE_FACTORY_TYPE_SHARED,
                    __uuidof(IDWriteFactory),
                    reinterpret_cast<IUnknown**>(dwriteFactory.Put()))) || !dwriteFactory) {
                return false;
            }
        }
        if (!dcTarget) {
            const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f,
                96.0f,
                D2D1_RENDER_TARGET_USAGE_NONE,
                D2D1_FEATURE_LEVEL_DEFAULT);
            if (FAILED(d2dFactory->CreateDCRenderTarget(&props, dcTarget.Put())) || !dcTarget) {
                return false;
            }
            dcTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        }
        if (!solidBrush && dcTarget) {
            if (FAILED(dcTarget->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), solidBrush.Put())) ||
                !solidBrush) {
                return false;
            }
        }

        auto makeCenteredFmt = [&](const wchar_t* family, float size, DWRITE_FONT_WEIGHT weight,
                                   LocalComPtr<IDWriteTextFormat>& outFmt) noexcept {
            if (outFmt) return;
            if (SUCCEEDED(dwriteFactory->CreateTextFormat(
                    family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                    size, L"en-us", outFmt.Put())) && outFmt) {
                outFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                outFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                outFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0U, 0U };
                LocalComPtr<IDWriteInlineObject> ellipsis;
                if (SUCCEEDED(dwriteFactory->CreateEllipsisTrimmingSign(outFmt.Get(), ellipsis.Put())) && ellipsis) {
                    outFmt->SetTrimming(&trim, ellipsis.Get());
                }
            }
        };

        auto fontExists = [&](const wchar_t* family) noexcept -> bool {
            LocalComPtr<IDWriteFontCollection> col;
            if (!dwriteFactory || FAILED(dwriteFactory->GetSystemFontCollection(col.Put(), FALSE)) || !col) {
                return false;
            }
            UINT32 idx = 0U;
            BOOL exists = FALSE;
            col->FindFamilyName(family, &idx, &exists);
            return exists != FALSE;
        };

        const wchar_t* uiFont = fontExists(L"Segoe UI Variable Text") ? L"Segoe UI Variable Text" : L"Segoe UI";
        const wchar_t* dispFont = fontExists(L"Segoe UI Variable Display") ? L"Segoe UI Variable Display" : uiFont;
        makeCenteredFmt(uiFont, 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, labelFormat);
        makeCenteredFmt(dispFont, 14.0f, DWRITE_FONT_WEIGHT_BOLD, iconFormat);
        makeCenteredFmt(uiFont, 9.5f, DWRITE_FONT_WEIGHT_BOLD, centerFormat);

        return dcTarget && solidBrush && labelFormat && iconFormat && centerFormat;
    }

    [[nodiscard]] bool EnsureDibSurface(int widthPx, int heightPx) noexcept {
        if (widthPx <= 0 || heightPx <= 0) {
            return false;
        }
        if (memDc != nullptr && dibBitmap != nullptr && dibPixels != nullptr &&
            dibWidth == widthPx && dibHeight == heightPx) {
            return true;
        }
        DestroySurface();

        HDC screenDc = GetDC(nullptr);
        memDc = CreateCompatibleDC(screenDc);
        if (screenDc != nullptr) {
            ReleaseDC(nullptr, screenDc);
        }
        if (memDc == nullptr) {
            return false;
        }

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = widthPx;
        bmi.bmiHeader.biHeight      = -heightPx; // Top-down DIB
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        dibBitmap = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0U);
        if (dibBitmap == nullptr || bits == nullptr) {
            DestroySurface();
            return false;
        }
        oldBitmap = SelectObject(memDc, dibBitmap);
        dibPixels = static_cast<uint32_t*>(bits);
        dibWidth  = widthPx;
        dibHeight = heightPx;
        std::memset(dibPixels, 0, static_cast<size_t>(widthPx) * static_cast<size_t>(heightPx) * sizeof(uint32_t));
        return true;
    }
};

RadialOverlay::RadialOverlay() noexcept = default;

RadialOverlay::~RadialOverlay() noexcept {
    Shutdown();
}

LRESULT CALLBACK RadialOverlay::OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        if (cs != nullptr) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        return TRUE;
    }

    auto* self = reinterpret_cast<RadialOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self != nullptr) {
        if (msg == WM_TIMER && wParam == kRadialTimerId) {
            const double nowSec = QueryClockSeconds();
            float dt = (self->lastTickSec_ > 0.0)
                ? static_cast<float>(nowSec - self->lastTickSec_)
                : (1.0f / 60.0f);
            self->lastTickSec_ = nowSec;
            dt = std::clamp(dt, 0.0f, kAnimMaxDtSec);
            (void)self->Tick(dt);
            return 0;
        }
        if (msg == WM_MOUSEACTIVATE) {
            return MA_NOACTIVATE;
        }
        if (msg == WM_NCDESTROY) {
            self->timerActive_ = false;
            self->hwnd_ = nullptr;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool RadialOverlay::EnsureWindowAndBackend() noexcept {
    if (!backend_) {
        backend_ = std::make_unique<Backend>();
    }
    if (!backend_->EnsureFactories()) {
        return false;
    }

    if (hwnd_ == nullptr || !IsWindow(hwnd_)) {
        const HINSTANCE hInst = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{};
        if (GetClassInfoExW(hInst, kOverlayClass, &wc) == FALSE) {
            wc.cbSize        = sizeof(WNDCLASSEXW);
            wc.lpfnWndProc   = &RadialOverlay::OverlayWndProc;
            wc.hInstance     = hInst;
            wc.hCursor       = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); // IDC_ARROW
            wc.lpszClassName = kOverlayClass;
            RegisterClassExW(&wc);
        }

        constexpr DWORD kExStyle =
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT;
        hwnd_ = CreateWindowExW(
            kExStyle,
            kOverlayClass,
            L"MaskRadialOverlay",
            WS_POPUP,
            0, 0, pixelSize_, pixelSize_,
            nullptr, nullptr, hInst, this);
        if (hwnd_ == nullptr) {
            return false;
        }
    }
    return true;
}

bool RadialOverlay::EnsureSurfaceForDpi(float dpi) noexcept {
    dpi_ = std::clamp(dpi, 48.0f, 480.0f);
    pixelSize_ = (std::max)(64, static_cast<int>(std::lround(kWheelSizeDip * (dpi_ / 96.0f))));
    if (!backend_ || !backend_->EnsureDibSurface(pixelSize_, pixelSize_)) {
        return false;
    }
    if (backend_->dcTarget) {
        backend_->dcTarget->SetDpi(dpi_, dpi_);
    }
    return true;
}

void RadialOverlay::StartAnimTimer() noexcept {
    if (hwnd_ != nullptr && IsWindow(hwnd_) && !timerActive_) {
        lastTickSec_ = QueryClockSeconds();
        if (SetTimer(hwnd_, kRadialTimerId, kRadialTimerMs, nullptr) != 0U) {
            timerActive_ = true;
        }
    }
}

void RadialOverlay::StopAnimTimer() noexcept {
    if (hwnd_ != nullptr && IsWindow(hwnd_) && timerActive_) {
        KillTimer(hwnd_, kRadialTimerId);
    }
    timerActive_ = false;
}

bool RadialOverlay::NeedsAnimTick() const noexcept {
    if (!visible_) {
        return false;
    }
    if (!IsSpringAtRest(openSpring_.value, openSpring_.target, openSpring_.velocity) ||
        !IsSmoothAtRest(deadzoneGlow_.value, deadzoneGlow_.target)) {
        return true;
    }
    for (size_t i = 0U; i < slices_.size(); ++i) {
        if (!IsSmoothAtRest(sliceGlow_[i].value, sliceGlow_[i].target)) {
            return true;
        }
    }
    return false;
}

int RadialOverlay::ComputeHitSlice(int screenX, int screenY, float& outAngleRad, float& outDistDip) const noexcept {
    const float scale = (dpi_ / 96.0f);
    const float dxDip = static_cast<float>(screenX - centerScreenX_) / scale;
    const float dyDip = static_cast<float>(screenY - centerScreenY_) / scale;
    outDistDip = std::hypot(dxDip, dyDip);

    if (slices_.empty() || outDistDip < kInnerDeadzoneDip) {
        outAngleRad = 0.0f;
        return -1;
    }

    float angle = std::atan2(dxDip, -dyDip);
    if (angle < 0.0f) {
        angle += kTwoPi;
    }
    outAngleRad = angle;

    const size_t n = slices_.size();
    if (n == 1U) {
        return slices_[0].enabled ? 0 : -1;
    }

    const float sector = kTwoPi / static_cast<float>(n);
    float shifted = angle + sector * 0.5f;
    if (shifted >= kTwoPi) {
        shifted -= kTwoPi;
    }
    const int idx = static_cast<int>(std::floor(shifted / sector)) % static_cast<int>(n);
    if (idx < 0 || static_cast<size_t>(idx) >= n || !slices_[static_cast<size_t>(idx)].enabled) {
        return -1;
    }
    return idx;
}

bool RadialOverlay::ShowAt(int screenX, int screenY, const std::vector<RadialSliceView>& slices) noexcept {
    if (slices.empty()) {
        int dummy = -1;
        (void)HideAndCommit(dummy);
        return false;
    }

    if (!EnsureWindowAndBackend()) {
        return false;
    }
    const float targetDpi = QueryMonitorDpiAtPoint(screenX, screenY);
    if (!EnsureSurfaceForDpi(targetDpi)) {
        return false;
    }

    slices_.clear();
    const size_t count = (std::min)(slices.size(), kMaxSlices);
    slices_.reserve(count);
    for (size_t i = 0U; i < count; ++i) {
        slices_.push_back(slices[i]);
    }

    centerScreenX_   = screenX;
    centerScreenY_   = screenY;
    hoveredSlice_    = -1;
    pointerAngleRad_ = 0.0f;
    pointerDistDip_  = 0.0f;
    visible_         = true;

    for (auto& g : sliceGlow_) {
        g.value = 0.0f;
        g.target = 0.0f;
    }
    deadzoneGlow_.value  = 1.0f;
    deadzoneGlow_.target = 1.0f;

    if (reducedMotion_) {
        openSpring_.value    = 1.0f;
        openSpring_.target   = 1.0f;
        openSpring_.velocity = 0.0f;
    } else {
        openSpring_.value    = 0.18f;
        openSpring_.target   = 1.0f;
        openSpring_.velocity = 0.0f;
    }

    const bool rendered = RenderNow();
    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    }
    if (NeedsAnimTick()) {
        StartAnimTimer();
    } else {
        StopAnimTimer();
    }
    return rendered;
}

int RadialOverlay::UpdatePointer(int screenX, int screenY) noexcept {
    if (!visible_) {
        return -1;
    }

    float newAngle = 0.0f;
    float newDist  = 0.0f;
    const int hit = ComputeHitSlice(screenX, screenY, newAngle, newDist);

    const bool sliceChanged = (hit != hoveredSlice_);
    hoveredSlice_    = hit;
    pointerAngleRad_ = newAngle;
    pointerDistDip_  = newDist;

    if (reducedMotion_) {
        deadzoneGlow_.value  = (hit < 0) ? 1.0f : 0.0f;
        deadzoneGlow_.target = deadzoneGlow_.value;
        for (size_t i = 0U; i < slices_.size(); ++i) {
            const float val = (static_cast<int>(i) == hit) ? 1.0f : 0.0f;
            sliceGlow_[i].value  = val;
            sliceGlow_[i].target = val;
        }
    } else {
        deadzoneGlow_.target = (hit < 0) ? 1.0f : 0.0f;
        for (size_t i = 0U; i < slices_.size(); ++i) {
            sliceGlow_[i].target = (static_cast<int>(i) == hit) ? 1.0f : 0.0f;
        }
    }

    if (sliceChanged || !NeedsAnimTick()) {
        (void)RenderNow();
    }
    if (NeedsAnimTick()) {
        StartAnimTimer();
    } else {
        StopAnimTimer();
    }
    return hoveredSlice_;
}

bool RadialOverlay::HideAndCommit(int& outSliceIdx) noexcept {
    outSliceIdx = visible_ ? hoveredSlice_ : -1;

    StopAnimTimer();
    visible_ = false;
    hoveredSlice_ = -1;
    openSpring_ = { 0.0f, 0.0f, 0.0f };
    deadzoneGlow_ = { 0.0f, 0.0f };
    for (auto& g : sliceGlow_) {
        g = { 0.0f, 0.0f };
    }
    slices_.clear();

    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        ShowWindow(hwnd_, SW_HIDE);
    }
    return outSliceIdx >= 0;
}

bool RadialOverlay::Tick(float dtSec) noexcept {
    if (!visible_) {
        StopAnimTimer();
        return false;
    }

    const float dt = std::clamp(dtSec, 0.0f, kAnimMaxDtSec);
    const float stiff = reducedMotion_ ? 3780.0f : 420.0f;
    const float damp  = reducedMotion_ ? 123.0f  : 29.0f;
    const float speed = reducedMotion_ ? 48.0f   : 16.0f;

    bool changed = false;
    changed |= StepSpring(openSpring_.value, openSpring_.target, openSpring_.velocity, dt, stiff, damp);
    changed |= StepSmooth(deadzoneGlow_.value, deadzoneGlow_.target, dt, speed);
    for (size_t i = 0U; i < slices_.size(); ++i) {
        changed |= StepSmooth(sliceGlow_[i].value, sliceGlow_[i].target, dt, speed);
    }

    if (changed) {
        (void)RenderNow();
    }
    if (!NeedsAnimTick()) {
        StopAnimTimer();
        return false;
    }
    return true;
}

bool RadialOverlay::RenderNow() noexcept {
    if (!visible_ || !backend_ || !backend_->dcTarget || !backend_->solidBrush ||
        backend_->memDc == nullptr || backend_->dibPixels == nullptr) {
        return false;
    }

    const RECT rcBind{ 0, 0, pixelSize_, pixelSize_ };
    if (FAILED(backend_->dcTarget->BindDC(backend_->memDc, &rcBind))) {
        return false;
    }

    backend_->dcTarget->BeginDraw();
    backend_->dcTarget->SetTransform(D2D1::Matrix3x2F::Identity());
    backend_->dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    const float cx = kWheelSizeDip * 0.5f;
    const float cy = kWheelSizeDip * 0.5f;
    const float openVal = std::max(0.0f, openSpring_.value);
    const float alphaT  = std::clamp(openVal, 0.0f, 1.0f);
    const float scaleT  = 0.72f + 0.28f * std::clamp(openVal, 0.0f, 1.12f);

    const float rDead  = kInnerDeadzoneDip * scaleT;
    const float rInner = kSliceInnerRadiusDip * scaleT;
    const float rOuter = kSliceOuterRadiusDip * scaleT;

    // 1. Soft translucent cosmic outer aura (per-pixel alpha fades cleanly to 0 at edge).
    {
        const D2D1_GRADIENT_STOP auraStops[3] = {
            { 0.0f, D2D1::ColorF(kCosmicVoidRgb, 0.65f * alphaT) },
            { 0.76f, D2D1::ColorF(kCosmicCyanRgb, 0.14f * alphaT) },
            { 1.0f, D2D1::ColorF(kCosmicVoidRgb, 0.0f) }
        };
        LocalComPtr<ID2D1GradientStopCollection> stopCol;
        LocalComPtr<ID2D1RadialGradientBrush> auraBrush;
        const float auraR = (kSliceOuterRadiusDip + 24.0f) * scaleT;
        if (SUCCEEDED(backend_->dcTarget->CreateGradientStopCollection(
                auraStops, 3U, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, stopCol.Put())) && stopCol &&
            SUCCEEDED(backend_->dcTarget->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(D2D1::Point2F(cx, cy), D2D1::Point2F(0.0f, 0.0f), auraR, auraR),
                stopCol.Get(), auraBrush.Put())) && auraBrush) {
            backend_->dcTarget->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), auraR, auraR), auraBrush.Get());
        }
    }

    // 2. Render radial glass slice petals.
    const size_t n = slices_.size();
    const float sectorRad = (n > 0U) ? (kTwoPi / static_cast<float>(n)) : kTwoPi;
    const float gapRad    = (n > 1U) ? (std::min)(0.032f, sectorRad * 0.08f) : 0.0f;

    for (size_t i = 0U; i < n; ++i) {
        const auto& slice = slices_[i];
        const float glow  = std::clamp(sliceGlow_[i].value, 0.0f, 1.0f);
        const float centerTheta = static_cast<float>(i) * sectorRad;
        const float startTheta  = centerTheta - sectorRad * 0.5f + gapRad;
        const float endTheta    = centerTheta + sectorRad * 0.5f - gapRad;

        const float sliceRIn  = rInner;
        const float sliceROut = rOuter + glow * 6.0f * scaleT;
        const UINT32 sliceCol = slice.enabled ? slice.colorRgb : 0x475569U;

        LocalComPtr<ID2D1PathGeometry> geo;
        if (BuildSectorGeometry(backend_->d2dFactory.Get(), cx, cy, sliceRIn, sliceROut, startTheta, endTheta, geo) &&
            geo) {
            const UINT32 baseFill = LerpRgb(kCosmicGlassRgb, sliceCol, 0.10f + 0.30f * glow);
            const float fillAlpha = (slice.enabled ? (0.78f + 0.16f * glow) : 0.45f) * alphaT;
            backend_->solidBrush->SetColor(D2D1::ColorF(baseFill, fillAlpha));
            backend_->dcTarget->FillGeometry(geo.Get(), backend_->solidBrush.Get());

            if (glow > 0.01f && slice.enabled) {
                const D2D1_GRADIENT_STOP glowStops[2] = {
                    { 0.0f, D2D1::ColorF(sliceCol, 0.42f * glow * alphaT) },
                    { 1.0f, D2D1::ColorF(LerpRgb(sliceCol, kCosmicVioletRgb, 0.55f), 0.24f * glow * alphaT) }
                };
                LocalComPtr<ID2D1GradientStopCollection> stopCol;
                LocalComPtr<ID2D1LinearGradientBrush> gradBrush;
                const D2D1_POINT_2F pStart = PolarPoint(cx, cy, sliceRIn, centerTheta);
                const D2D1_POINT_2F pEnd   = PolarPoint(cx, cy, sliceROut, centerTheta);
                if (SUCCEEDED(backend_->dcTarget->CreateGradientStopCollection(
                        glowStops, 2U, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, stopCol.Put())) && stopCol &&
                    SUCCEEDED(backend_->dcTarget->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(pStart, pEnd), stopCol.Get(), gradBrush.Put())) &&
                    gradBrush) {
                    backend_->dcTarget->FillGeometry(geo.Get(), gradBrush.Get());
                }
            }

            const UINT32 borderCol = LerpRgb(0x1E3A5FU, LerpRgb(sliceCol, 0xECFEFFU, 0.35f), glow);
            const float borderW = 1.0f + 0.9f * glow;
            backend_->solidBrush->SetColor(D2D1::ColorF(borderCol, (0.55f + 0.40f * glow) * alphaT));
            backend_->dcTarget->DrawGeometry(geo.Get(), backend_->solidBrush.Get(), borderW);
        }

        // Centered icon & label typography inside slice.
        const float midR = (sliceRIn + sliceROut) * 0.5f;
        const D2D1_POINT_2F midPt = PolarPoint(cx, cy, midR, centerTheta);
        const float boxHalfW = (std::max)(28.0f, (n <= 4U ? 48.0f : (n <= 8U ? 38.0f : 30.0f)) * scaleT);
        const float textAlpha = (slice.enabled ? (0.86f + 0.14f * glow) : 0.42f) * alphaT;

        if (!slice.iconHint.empty()) {
            const D2D1_RECT_F iconRect = D2D1::RectF(
                midPt.x - boxHalfW, midPt.y - 19.0f,
                midPt.x + boxHalfW, midPt.y + 1.0f);
            const UINT32 iconCol = LerpRgb(sliceCol, 0xECFEFFU, 0.25f + 0.45f * glow);
            backend_->solidBrush->SetColor(D2D1::ColorF(iconCol, textAlpha));
            backend_->dcTarget->DrawText(
                slice.iconHint.c_str(),
                static_cast<UINT32>(slice.iconHint.size()),
                backend_->iconFormat.Get(),
                iconRect,
                backend_->solidBrush.Get(),
                D2D1_DRAW_TEXT_OPTIONS_CLIP);

            const D2D1_RECT_F labelRect = D2D1::RectF(
                midPt.x - boxHalfW, midPt.y + 1.0f,
                midPt.x + boxHalfW, midPt.y + 19.0f);
            backend_->solidBrush->SetColor(D2D1::ColorF(0xE8F4FFU, textAlpha));
            backend_->dcTarget->DrawText(
                slice.label.c_str(),
                static_cast<UINT32>(slice.label.size()),
                backend_->labelFormat.Get(),
                labelRect,
                backend_->solidBrush.Get(),
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
        } else {
            backend_->solidBrush->SetColor(D2D1::ColorF(sliceCol, textAlpha));
            backend_->dcTarget->FillEllipse(
                D2D1::Ellipse(D2D1::Point2F(midPt.x, midPt.y - 11.0f), 3.2f, 3.2f),
                backend_->solidBrush.Get());

            const D2D1_RECT_F labelRect = D2D1::RectF(
                midPt.x - boxHalfW, midPt.y - 4.0f,
                midPt.x + boxHalfW, midPt.y + 16.0f);
            backend_->solidBrush->SetColor(D2D1::ColorF(0xE8F4FFU, textAlpha));
            backend_->dcTarget->DrawText(
                slice.label.c_str(),
                static_cast<UINT32>(slice.label.size()),
                backend_->labelFormat.Get(),
                labelRect,
                backend_->solidBrush.Get(),
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }

    // 3. Center Deadzone Cancel Hub.
    {
        const float dzGlow = std::clamp(deadzoneGlow_.value, 0.0f, 1.0f);
        const UINT32 hubBg = LerpRgb(kCosmicVoidRgb, kCosmicGlassRgb, 0.55f);
        backend_->solidBrush->SetColor(D2D1::ColorF(hubBg, 0.90f * alphaT));
        backend_->dcTarget->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rDead, rDead), backend_->solidBrush.Get());

        UINT32 hubBorder = LerpRgb(kCosmicCyanRgb, kCosmicVioletRgb, 0.50f);
        if (hoveredSlice_ >= 0 && static_cast<size_t>(hoveredSlice_) < slices_.size()) {
            hubBorder = slices_[static_cast<size_t>(hoveredSlice_)].colorRgb;
        } else {
            hubBorder = LerpRgb(0x4E698DU, kCosmicCyanRgb, 0.35f + 0.45f * dzGlow);
        }
        backend_->solidBrush->SetColor(D2D1::ColorF(hubBorder, 0.85f * alphaT));
        backend_->dcTarget->DrawEllipse(
            D2D1::Ellipse(D2D1::Point2F(cx, cy), rDead, rDead),
            backend_->solidBrush.Get(),
            1.4f);

        if (hoveredSlice_ >= 0 && static_cast<size_t>(hoveredSlice_) < slices_.size()) {
            const D2D1_POINT_2F pip = PolarPoint(cx, cy, rDead + 3.0f, pointerAngleRad_);
            backend_->solidBrush->SetColor(D2D1::ColorF(hubBorder, 0.95f * alphaT));
            backend_->dcTarget->FillEllipse(D2D1::Ellipse(pip, 3.2f, 3.2f), backend_->solidBrush.Get());

            const auto& active = slices_[static_cast<size_t>(hoveredSlice_)];
            const std::wstring& centerText = !active.iconHint.empty() ? active.iconHint : active.label;
            const D2D1_RECT_F cRect = D2D1::RectF(cx - rDead + 4.0f, cy - 12.0f, cx + rDead - 4.0f, cy + 12.0f);
            backend_->solidBrush->SetColor(D2D1::ColorF(0xECFEFFU, alphaT));
            backend_->dcTarget->DrawText(
                centerText.c_str(),
                static_cast<UINT32>(centerText.size()),
                backend_->centerFormat.Get(),
                cRect,
                backend_->solidBrush.Get(),
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
        } else {
            const wchar_t* cancelTxt = L"CANCEL";
            const D2D1_RECT_F cRect = D2D1::RectF(cx - rDead + 3.0f, cy - 10.0f, cx + rDead - 3.0f, cy + 10.0f);
            backend_->solidBrush->SetColor(D2D1::ColorF(0x94A3B8U, (0.70f + 0.25f * dzGlow) * alphaT));
            backend_->dcTarget->DrawText(
                cancelTxt,
                6U,
                backend_->centerFormat.Get(),
                cRect,
                backend_->solidBrush.Get(),
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }

    const HRESULT hr = backend_->dcTarget->EndDraw();
    if (FAILED(hr)) {
        return false;
    }

    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        HDC screenDc = GetDC(nullptr);
        POINT ptDst{ centerScreenX_ - pixelSize_ / 2, centerScreenY_ - pixelSize_ / 2 };
        SIZE  szWnd{ pixelSize_, pixelSize_ };
        POINT ptSrc{ 0, 0 };
        BLENDFUNCTION blend{};
        blend.BlendOp             = AC_SRC_OVER;
        blend.BlendFlags          = 0;
        blend.SourceConstantAlpha = 255;
        blend.AlphaFormat         = AC_SRC_ALPHA;
        const BOOL ulwOk = UpdateLayeredWindow(
            hwnd_, screenDc, &ptDst, &szWnd, backend_->memDc, &ptSrc, 0, &blend, ULW_ALPHA);
        if (screenDc != nullptr) {
            ReleaseDC(nullptr, screenDc);
        }
        if (ulwOk == FALSE) {
            return false;
        }
    }

    return true;
}

const uint32_t* RadialOverlay::FramePixelsBgra() const noexcept {
    return backend_ ? backend_->dibPixels : nullptr;
}

void RadialOverlay::Shutdown() noexcept {
    StopAnimTimer();
    visible_ = false;
    hoveredSlice_ = -1;
    slices_.clear();
    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        DestroyWindow(hwnd_);
    }
    hwnd_ = nullptr;
    backend_.reset();
}

bool RadialOverlay::RunRadialOverlaySelfTest() noexcept {
    RadialOverlay overlay;
    overlay.SetReducedMotion(false);

    std::vector<RadialSliceView> slices = {
        { L"North", L"N", kCosmicCyanRgb,   true },
        { L"East",  L"E", kCosmicVioletRgb, true },
        { L"South", L"S", 0x34D399U,        true },
        { L"West",  L"W", 0xF59E0BU,        true }
    };

    // Place offscreen (-2000, -2000) so it never flashes across active desktop monitors.
    constexpr int kCx = -2000;
    constexpr int kCy = -2000;
    if (!overlay.ShowAt(kCx, kCy, slices)) {
        return false;
    }
    if (!overlay.IsVisible() || overlay.SliceCount() != 4) {
        return false;
    }

    // Advance spring animation smoothly to rest.
    for (int f = 0; f < 40; ++f) {
        (void)overlay.Tick(1.0f / 60.0f);
    }

    // Verify per-pixel alpha DIB: corners (0,0) must be 0x00 alpha (zero rectangular artifact),
    // and inner wheel pixels must be non-zero.
    const uint32_t* px = overlay.FramePixelsBgra();
    const int sz = overlay.FramePixelSize();
    if (px == nullptr || sz <= 0) {
        return false;
    }
    if (((px[0] >> 24U) & 0xFFU) != 0U) {
        return false;
    }
    const uint32_t centerPx = px[static_cast<size_t>(sz / 2) * static_cast<size_t>(sz) + static_cast<size_t>(sz / 2)];
    if (((centerPx >> 24U) & 0xFFU) == 0U) {
        return false;
    }

    const int outerOffsetPx = static_cast<int>(std::lround(80.0f * overlay.Scale()));

    // Deadzone center cancel check
    if (overlay.UpdatePointer(kCx + 4, kCy - 3) != -1) {
        return false;
    }
    // Slice 0: Top (12 o'clock)
    if (overlay.UpdatePointer(kCx, kCy - outerOffsetPx) != 0) {
        return false;
    }
    // Slice 1: Right (3 o'clock)
    if (overlay.UpdatePointer(kCx + outerOffsetPx, kCy) != 1) {
        return false;
    }
    // Slice 2: Bottom (6 o'clock)
    if (overlay.UpdatePointer(kCx, kCy + outerOffsetPx) != 2) {
        return false;
    }
    // Slice 3: Left (9 o'clock)
    if (overlay.UpdatePointer(kCx - outerOffsetPx, kCy) != 3) {
        return false;
    }

    // Commit Slice 3
    int committed = -99;
    if (!overlay.HideAndCommit(committed) || committed != 3 || overlay.IsVisible()) {
        return false;
    }

    // Re-open and cancel in center deadzone -> HideAndCommit returns false & outSliceIdx == -1
    if (!overlay.ShowAt(kCx, kCy, slices)) {
        return false;
    }
    if (overlay.UpdatePointer(kCx + 2, kCy + 2) != -1) {
        return false;
    }
    if (overlay.HideAndCommit(committed) || committed != -1 || overlay.IsVisible()) {
        return false;
    }

    overlay.Shutdown();
    return overlay.Hwnd() == nullptr && !overlay.IsVisible();
}

} // namespace mask::ui
