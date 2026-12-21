#include "sensing/eyedropper_overlay.hpp"

#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011U
#endif

namespace mask::ui {

namespace {

inline constexpr const wchar_t* kLoupeClassName = L"MaskGlobalEyedropperLoupe";
inline constexpr UINT_PTR       kFailsafeTimerId = 4201U;
inline constexpr UINT           kMsgDeferredRefresh = WM_APP + 1U;

inline constexpr int kCardLeftMargin   = 5;
inline constexpr int kCardTopMargin    = 5;
inline constexpr int kCardRightEdge    = 191;
inline constexpr int kCardBottomEdge   = 227;
inline constexpr int kGridX            = 23;
inline constexpr int kGridY            = 16;
inline constexpr int kTextBandY        = 168;
inline constexpr int kTextBandHeight   = GlobalEyedropperOverlay::kCardHeightPx - kTextBandY; // 64
inline constexpr int kCursorOffsetPx   = 22;

[[nodiscard]] constexpr uint32_t PackPremulBgra(uint8_t r, uint8_t g, uint8_t b, uint8_t a) noexcept {
    const uint32_t ua = static_cast<uint32_t>(a);
    const uint32_t pr = (static_cast<uint32_t>(r) * ua + 127U) / 255U;
    const uint32_t pg = (static_cast<uint32_t>(g) * ua + 127U) / 255U;
    const uint32_t pb = (static_cast<uint32_t>(b) * ua + 127U) / 255U;
    return (ua << 24U) | (pr << 16U) | (pg << 8U) | pb;
}

[[nodiscard]] constexpr uint32_t BlendPremulOver(uint32_t dst, uint32_t src) noexcept {
    const uint32_t sa  = (src >> 24U) & 0xFFU;
    const uint32_t inv = 255U - sa;
    const uint32_t da  = (dst >> 24U) & 0xFFU;
    const uint32_t dr  = (dst >> 16U) & 0xFFU;
    const uint32_t dg  = (dst >> 8U) & 0xFFU;
    const uint32_t db  = dst & 0xFFU;

    const uint32_t sr = (src >> 16U) & 0xFFU;
    const uint32_t sg = (src >> 8U) & 0xFFU;
    const uint32_t sb = src & 0xFFU;

    const uint32_t outA = (std::min)(255U, sa + (da * inv + 127U) / 255U);
    const uint32_t outR = (std::min)(255U, sr + (dr * inv + 127U) / 255U);
    const uint32_t outG = (std::min)(255U, sg + (dg * inv + 127U) / 255U);
    const uint32_t outB = (std::min)(255U, sb + (db * inv + 127U) / 255U);
    return (outA << 24U) | (outR << 16U) | (outG << 8U) | outB;
}

void FillRectPremul(
    uint32_t* pixels,
    int stridePx,
    int heightPx,
    int x0,
    int y0,
    int x1,
    int y1,
    uint32_t premulBgra
) noexcept {
    const int cx0 = (std::max)(0, x0);
    const int cy0 = (std::max)(0, y0);
    const int cx1 = (std::min)(stridePx, x1);
    const int cy1 = (std::min)(heightPx, y1);
    for (int py = cy0; py < cy1; ++py) {
        uint32_t* row = pixels + py * stridePx;
        for (int px = cx0; px < cx1; ++px) {
            row[px] = premulBgra;
        }
    }
}

void BlendRectPremul(
    uint32_t* pixels,
    int stridePx,
    int heightPx,
    int x0,
    int y0,
    int x1,
    int y1,
    uint32_t premulBgra
) noexcept {
    const int cx0 = (std::max)(0, x0);
    const int cy0 = (std::max)(0, y0);
    const int cx1 = (std::min)(stridePx, x1);
    const int cy1 = (std::min)(heightPx, y1);
    for (int py = cy0; py < cy1; ++py) {
        uint32_t* row = pixels + py * stridePx;
        for (int px = cx0; px < cx1; ++px) {
            row[px] = BlendPremulOver(row[px], premulBgra);
        }
    }
}

void DrawRectOutlinePremul(
    uint32_t* pixels,
    int stridePx,
    int heightPx,
    int x0,
    int y0,
    int x1,
    int y1,
    uint32_t premulBgra
) noexcept {
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    BlendRectPremul(pixels, stridePx, heightPx, x0, y0, x1, y0 + 1, premulBgra);
    if (y1 - 1 > y0) {
        BlendRectPremul(pixels, stridePx, heightPx, x0, y1 - 1, x1, y1, premulBgra);
    }
    if (y1 - y0 > 2) {
        BlendRectPremul(pixels, stridePx, heightPx, x0, y0 + 1, x0 + 1, y1 - 1, premulBgra);
        if (x1 - 1 > x0) {
            BlendRectPremul(pixels, stridePx, heightPx, x1 - 1, y0 + 1, x1, y1 - 1, premulBgra);
        }
    }
}

[[nodiscard]] float RoundedRectSdf(float px, float py, float left, float top, float right, float bottom, float radius) noexcept {
    const float cx = (left + right) * 0.5f;
    const float cy = (top + bottom) * 0.5f;
    const float hx = (right - left) * 0.5f - radius;
    const float hy = (bottom - top) * 0.5f - radius;
    const float qx = std::fabs(px - cx) - hx;
    const float qy = std::fabs(py - cy) - hy;
    const float outDist = std::hypot((std::max)(qx, 0.0f), (std::max)(qy, 0.0f));
    const float inDist  = (std::min)((std::max)(qx, qy), 0.0f);
    return outDist + inDist - radius;
}

[[nodiscard]] bool CreateDibSurface(
    HDC refDc,
    int width,
    int height,
    HDC& outDc,
    HBITMAP& outBmp,
    HGDIOBJ& outOldBmp,
    uint32_t*& outPixels
) noexcept {
    outDc = CreateCompatibleDC(refDc);
    if (outDc == nullptr) {
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = width;
    bmi.bmiHeader.biHeight      = -height; // Top-down DIB
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    outBmp = CreateDIBSection(outDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0U);
    if (outBmp == nullptr || bits == nullptr) {
        if (outBmp != nullptr) {
            DeleteObject(outBmp);
            outBmp = nullptr;
        }
        DeleteDC(outDc);
        outDc = nullptr;
        return false;
    }

    outOldBmp = SelectObject(outDc, outBmp);
    outPixels = static_cast<uint32_t*>(bits);
    std::memset(outPixels, 0, static_cast<size_t>(width) * static_cast<size_t>(height) * sizeof(uint32_t));
    return true;
}

void DestroyDibSurface(HDC& dc, HBITMAP& bmp, HGDIOBJ& oldBmp, uint32_t*& pixels) noexcept {
    if (dc != nullptr && oldBmp != nullptr) {
        SelectObject(dc, oldBmp);
        oldBmp = nullptr;
    }
    if (bmp != nullptr) {
        DeleteObject(bmp);
        bmp = nullptr;
    }
    if (dc != nullptr) {
        DeleteDC(dc);
        dc = nullptr;
    }
    pixels = nullptr;
}

[[nodiscard]] RECT QueryMonitorBoundsForPoint(int32_t x, int32_t y) noexcept {
    HMONITOR mon = MonitorFromPoint(POINT{ x, y }, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon != nullptr && GetMonitorInfoW(mon, &mi) != FALSE) {
        return mi.rcMonitor;
    }
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw > 0 && vh > 0) {
        return RECT{ vx, vy, vx + vw, vy + vh };
    }
    return RECT{ 0, 0, 1920, 1080 };
}

[[nodiscard]] POINT ComputeClampedLoupeOrigin(int32_t cursorX, int32_t cursorY) noexcept {
    const RECT bounds = QueryMonitorBoundsForPoint(cursorX, cursorY);
    int32_t posX = cursorX + kCursorOffsetPx;
    int32_t posY = cursorY + kCursorOffsetPx;

    if (posX + GlobalEyedropperOverlay::kCardWidthPx > bounds.right) {
        posX = cursorX - kCursorOffsetPx - GlobalEyedropperOverlay::kCardWidthPx;
    }
    if (posY + GlobalEyedropperOverlay::kCardHeightPx > bounds.bottom) {
        posY = cursorY - kCursorOffsetPx - GlobalEyedropperOverlay::kCardHeightPx;
    }

    const int32_t maxLeft = (std::max)(bounds.left, bounds.right - GlobalEyedropperOverlay::kCardWidthPx);
    const int32_t maxTop  = (std::max)(bounds.top, bounds.bottom - GlobalEyedropperOverlay::kCardHeightPx);
    posX = std::clamp(posX, static_cast<int32_t>(bounds.left), maxLeft);
    posY = std::clamp(posY, static_cast<int32_t>(bounds.top), maxTop);
    return POINT{ posX, posY };
}

} // namespace

std::atomic<GlobalEyedropperOverlay*> GlobalEyedropperOverlay::activeInstance_{nullptr};

GlobalEyedropperOverlay::~GlobalEyedropperOverlay() noexcept {
    Stop();
}

bool GlobalEyedropperOverlay::Start(HWND ownerHwnd) noexcept {
    if (GlobalEyedropperOverlay* prev = activeInstance_.load(std::memory_order_acquire);
        prev != nullptr && prev != this) {
        prev->Stop();
    }
    Stop();

    if (!EnsureResources()) {
        DestroyResources();
        return false;
    }

    AcquireSRWLockExclusive(&dataLock_);
    ownerHwnd_            = ownerHwnd;
    hasLastPick_          = false;
    lastPickX_            = 0;
    lastPickY_            = 0;
    lastPickR_            = 0;
    lastPickG_            = 0;
    lastPickB_            = 0;
    lastMoveRenderTickMs_ = 0ULL;
    previewSnap_          = {};
    active_               = true;
    drainingUp_           = false;
    swallowLUp_           = false;
    swallowRUp_           = false;
    swallowKeyUpVk_       = 0U;
    ReleaseSRWLockExclusive(&dataLock_);

    activeInstance_.store(this, std::memory_order_release);

    const HINSTANCE hInst = GetModuleHandleW(nullptr);
    mouseHook_ = SetWindowsHookExW(WH_MOUSE_LL, &GlobalEyedropperOverlay::LowLevelMouseProc, hInst, 0U);
    kbHook_    = SetWindowsHookExW(WH_KEYBOARD_LL, &GlobalEyedropperOverlay::LowLevelKeyboardProc, hInst, 0U);
    if (mouseHook_ == nullptr || kbHook_ == nullptr) {
        Stop();
        return false;
    }

    POINT pt{};
    if (GetCursorPos(&pt) == FALSE) {
        pt = POINT{ 0, 0 };
    }
    SampleAndRenderAt(pt.x, pt.y);
    ShowWindow(loupeHwnd_, SW_SHOWNOACTIVATE);
    return true;
}

void GlobalEyedropperOverlay::Stop() noexcept {
    UnhookInputs();

    if (loupeHwnd_ != nullptr && IsWindow(loupeHwnd_) != FALSE) {
        (void)KillTimer(loupeHwnd_, kFailsafeTimerId);
        (void)ShowWindow(loupeHwnd_, SW_HIDE);
        (void)DestroyWindow(loupeHwnd_);
    }
    loupeHwnd_ = nullptr;

    DestroyResources();

    AcquireSRWLockExclusive(&dataLock_);
    ownerHwnd_            = nullptr;
    active_               = false;
    drainingUp_           = false;
    swallowLUp_           = false;
    swallowRUp_           = false;
    swallowKeyUpVk_       = 0U;
    lastMoveRenderTickMs_ = 0ULL;
    ReleaseSRWLockExclusive(&dataLock_);
}

bool GlobalEyedropperOverlay::IsActive() const noexcept {
    AcquireSRWLockShared(&dataLock_);
    const bool isAct = active_;
    ReleaseSRWLockShared(&dataLock_);
    return isAct;
}

mask::triggers::ColorTriggerPreviewSnapshot GlobalEyedropperOverlay::GetLastPreviewSnapshot() const noexcept {
    AcquireSRWLockShared(&dataLock_);
    const mask::triggers::ColorTriggerPreviewSnapshot copy = previewSnap_;
    ReleaseSRWLockShared(&dataLock_);
    return copy;
}

bool GlobalEyedropperOverlay::GetLastPickResult(
    int32_t& outX,
    int32_t& outY,
    uint8_t& outR,
    uint8_t& outG,
    uint8_t& outB
) const noexcept {
    AcquireSRWLockShared(&dataLock_);
    const bool ok = hasLastPick_;
    if (ok) {
        outX = lastPickX_;
        outY = lastPickY_;
        outR = lastPickR_;
        outG = lastPickG_;
        outB = lastPickB_;
    }
    ReleaseSRWLockShared(&dataLock_);
    return ok;
}

void GlobalEyedropperOverlay::RefreshAtCursor() noexcept {
    if (!IsActive()) {
        return;
    }
    POINT pt{};
    if (GetCursorPos(&pt) != FALSE) {
        SampleAndRenderAt(pt.x, pt.y);
    }
}

bool GlobalEyedropperOverlay::EnsureResources() noexcept {
    const HINSTANCE hInst = GetModuleHandleW(nullptr);
    if (loupeHwnd_ == nullptr || IsWindow(loupeHwnd_) == FALSE) {
        WNDCLASSEXW wc{};
        if (GetClassInfoExW(hInst, kLoupeClassName, &wc) == FALSE) {
            wc.cbSize        = sizeof(WNDCLASSEXW);
            wc.lpfnWndProc   = &GlobalEyedropperOverlay::LoupeWndProc;
            wc.hInstance     = hInst;
            wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
            wc.lpszClassName = kLoupeClassName;
            RegisterClassExW(&wc);
        }

        constexpr DWORD kExStyle =
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_LAYERED;
        loupeHwnd_ = CreateWindowExW(
            kExStyle,
            kLoupeClassName,
            L"",
            WS_POPUP,
            -32000,
            -32000,
            kCardWidthPx,
            kCardHeightPx,
            nullptr,
            nullptr,
            hInst,
            this);
        if (loupeHwnd_ == nullptr) {
            return false;
        }
        (void)SetWindowDisplayAffinity(loupeHwnd_, WDA_EXCLUDEFROMCAPTURE);
    }

    HDC refDc = GetDC(nullptr);
    const bool needSurfaces = (surfaceDc_ == nullptr || captureDc_ == nullptr || textDc_ == nullptr);
    bool surfacesOk = true;
    if (needSurfaces) {
        DestroyResources();
        surfacesOk =
            CreateDibSurface(refDc, kCardWidthPx, kCardHeightPx, surfaceDc_, surfaceBmp_, surfaceOldBmp_, surfacePixels_) &&
            CreateDibSurface(
                refDc,
                mask::triggers::ColorTriggerPreviewSnapshot::kLoupeSize,
                mask::triggers::ColorTriggerPreviewSnapshot::kLoupeSize,
                captureDc_,
                captureBmp_,
                captureOldBmp_,
                capturePixels_) &&
            CreateDibSurface(refDc, kCardWidthPx, kTextBandHeight, textDc_, textBmp_, textOldBmp_, textPixels_);
    }
    if (refDc != nullptr) {
        ReleaseDC(nullptr, refDc);
    }
    if (!surfacesOk) {
        return false;
    }

    if (fontHex_ == nullptr) {
        fontHex_ = CreateFontW(
            -12, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            ANTIALIASED_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
    }
    if (fontMeta_ == nullptr) {
        fontMeta_ = CreateFontW(
            -11, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            ANTIALIASED_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
    }
    if (fontHint_ == nullptr) {
        fontHint_ = CreateFontW(
            -8, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            ANTIALIASED_QUALITY, VARIABLE_PITCH | FF_SWISS, L"Segoe UI");
    }

    EnsureCardBackgroundTemplate();
    return (fontHex_ != nullptr && fontMeta_ != nullptr && fontHint_ != nullptr);
}

void GlobalEyedropperOverlay::DestroyResources() noexcept {
    DestroyDibSurface(surfaceDc_, surfaceBmp_, surfaceOldBmp_, surfacePixels_);
    DestroyDibSurface(captureDc_, captureBmp_, captureOldBmp_, capturePixels_);
    DestroyDibSurface(textDc_, textBmp_, textOldBmp_, textPixels_);

    if (fontHex_ != nullptr) {
        DeleteObject(fontHex_);
        fontHex_ = nullptr;
    }
    if (fontMeta_ != nullptr) {
        DeleteObject(fontMeta_);
        fontMeta_ = nullptr;
    }
    if (fontHint_ != nullptr) {
        DeleteObject(fontHint_);
        fontHint_ = nullptr;
    }
}

void GlobalEyedropperOverlay::EnsureCardBackgroundTemplate() noexcept {
    if (cardBgReady_) {
        return;
    }

    constexpr float kRadius = 11.0f;
    for (int py = 0; py < kCardHeightPx; ++py) {
        const float fy = static_cast<float>(py) + 0.5f;
        for (int px = 0; px < kCardWidthPx; ++px) {
            const float fx = static_cast<float>(px) + 0.5f;

            const float sd = RoundedRectSdf(
                fx,
                fy,
                static_cast<float>(kCardLeftMargin),
                static_cast<float>(kCardTopMargin),
                static_cast<float>(kCardRightEdge),
                static_cast<float>(kCardBottomEdge),
                kRadius);

            const float sdShadow = RoundedRectSdf(
                fx,
                fy - 1.5f,
                static_cast<float>(kCardLeftMargin),
                static_cast<float>(kCardTopMargin),
                static_cast<float>(kCardRightEdge),
                static_cast<float>(kCardBottomEdge),
                kRadius);

            uint32_t pixel = 0U;
            if (sdShadow > -0.5f) {
                const float dist = (std::max)(0.0f, sdShadow);
                const float shA  = std::clamp(std::exp(-dist * 0.65f) * 0.45f, 0.0f, 0.45f);
                const uint8_t a8 = static_cast<uint8_t>(shA * 255.0f + 0.5f);
                pixel = PackPremulBgra(2U, 4U, 10U, a8);
            }

            const float fillCov = std::clamp(0.5f - sd, 0.0f, 1.0f);
            if (fillCov > 0.0f) {
                const uint8_t cardA = static_cast<uint8_t>(fillCov * 235.0f + 0.5f);
                const uint32_t cardPx = PackPremulBgra(0x0EU, 0x11U, 0x1AU, cardA);
                pixel = BlendPremulOver(pixel, cardPx);
            }

            // Crisp electric cyan outline (#38BDF8) along card perimeter
            const float borderCov = std::clamp(1.0f - std::fabs(sd + 0.45f) / 0.85f, 0.0f, 1.0f);
            if (borderCov > 0.0f) {
                const uint8_t bA = static_cast<uint8_t>(borderCov * 230.0f + 0.5f);
                const uint32_t borderPx = PackPremulBgra(0x38U, 0xBDU, 0xF8U, bA);
                pixel = BlendPremulOver(pixel, borderPx);
            }

            cardBgPixels_[static_cast<size_t>(py) * static_cast<size_t>(kCardWidthPx) + static_cast<size_t>(px)] = pixel;
        }
    }

    // Subtle 1px divider above the bottom hint bar
    BlendRectPremul(
        cardBgPixels_.data(),
        kCardWidthPx,
        kCardHeightPx,
        14,
        205,
        kCardWidthPx - 14,
        206,
        PackPremulBgra(0x38U, 0xBDU, 0xF8U, 45U));

    // Recessed 1px frame around the 150x150 loupe grid
    DrawRectOutlinePremul(
        cardBgPixels_.data(),
        kCardWidthPx,
        kCardHeightPx,
        kGridX - 1,
        kGridY - 1,
        kGridX + kLoupeGridPx + 1,
        kGridY + kLoupeGridPx + 1,
        PackPremulBgra(0x38U, 0xBDU, 0xF8U, 110U));

    cardBgReady_ = true;
}

void GlobalEyedropperOverlay::UnhookInputs() noexcept {
    if (mouseHook_ != nullptr) {
        (void)UnhookWindowsHookEx(mouseHook_);
        mouseHook_ = nullptr;
    }
    if (kbHook_ != nullptr) {
        (void)UnhookWindowsHookEx(kbHook_);
        kbHook_ = nullptr;
    }
    GlobalEyedropperOverlay* expected = this;
    (void)activeInstance_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
}

void GlobalEyedropperOverlay::BeginDrainingUp(
    bool swallowLUp,
    bool swallowRUp,
    uint32_t swallowKeyUpVk
) noexcept {
    AcquireSRWLockExclusive(&dataLock_);
    active_         = false;
    drainingUp_     = true;
    swallowLUp_     = swallowLUp;
    swallowRUp_     = swallowRUp;
    swallowKeyUpVk_ = swallowKeyUpVk;
    ReleaseSRWLockExclusive(&dataLock_);

    if (loupeHwnd_ != nullptr && IsWindow(loupeHwnd_) != FALSE) {
        (void)ShowWindow(loupeHwnd_, SW_HIDE);
        (void)SetTimer(loupeHwnd_, kFailsafeTimerId, kFailsafeTimerMs, nullptr);
    }
}

void GlobalEyedropperOverlay::FinishDrainingAndUnhook() noexcept {
    if (loupeHwnd_ != nullptr && IsWindow(loupeHwnd_) != FALSE) {
        (void)KillTimer(loupeHwnd_, kFailsafeTimerId);
    }

    AcquireSRWLockExclusive(&dataLock_);
    active_         = false;
    drainingUp_     = false;
    swallowLUp_     = false;
    swallowRUp_     = false;
    swallowKeyUpVk_ = 0U;
    ReleaseSRWLockExclusive(&dataLock_);

    UnhookInputs();
}

void GlobalEyedropperOverlay::SampleLoupeAt(
    int32_t cx,
    int32_t cy,
    mask::triggers::ColorTriggerPreviewSnapshot& outSnap
) noexcept {
    outSnap = {};
    outSnap.isArmed = true;
    outSnap.sampleX = cx;
    outSnap.sampleY = cy;

    constexpr int kLoupe = mask::triggers::ColorTriggerPreviewSnapshot::kLoupeSize;
    constexpr int kHalf  = kLoupe / 2;

    if (captureDc_ != nullptr && capturePixels_ != nullptr) {
        // Clear to obsidian void first so out-of-bounds multi-mon regions remain deterministic.
        std::fill_n(capturePixels_, static_cast<size_t>(kLoupe) * static_cast<size_t>(kLoupe), 0x00040712U);

        HDC screenDc = GetDC(nullptr);
        if (screenDc != nullptr) {
            (void)BitBlt(captureDc_, 0, 0, kLoupe, kLoupe, screenDc, cx - kHalf, cy - kHalf, SRCCOPY);
            ReleaseDC(nullptr, screenDc);
        }

        for (int y = 0; y < kLoupe; ++y) {
            for (int x = 0; x < kLoupe; ++x) {
                const uint32_t bgra = capturePixels_[y * kLoupe + x];
                outSnap.loupePixels[y * kLoupe + x]    = bgra & 0x00FFFFFFU;
                outSnap.loupeMatchMask[y * kLoupe + x] = 1U;
            }
        }
        const uint32_t centerRgb = outSnap.loupePixels[kHalf * kLoupe + kHalf];
        outSnap.sampledR = static_cast<uint8_t>((centerRgb >> 16U) & 0xFFU);
        outSnap.sampledG = static_cast<uint8_t>((centerRgb >> 8U) & 0xFFU);
        outSnap.sampledB = static_cast<uint8_t>(centerRgb & 0xFFU);
    }
}

void GlobalEyedropperOverlay::SampleAndRenderAt(int32_t cx, int32_t cy) noexcept {
    mask::triggers::ColorTriggerPreviewSnapshot snap{};
    SampleLoupeAt(cx, cy, snap);

    AcquireSRWLockExclusive(&dataLock_);
    previewSnap_ = snap;
    ReleaseSRWLockExclusive(&dataLock_);

    RenderSurfaceAndPresent(cx, cy, snap);
}

void GlobalEyedropperOverlay::CommitPickAt(int32_t cx, int32_t cy) noexcept {
    mask::triggers::ColorTriggerPreviewSnapshot snap{};
    SampleLoupeAt(cx, cy, snap);

    AcquireSRWLockExclusive(&dataLock_);
    previewSnap_ = snap;
    hasLastPick_ = true;
    lastPickX_   = cx;
    lastPickY_   = cy;
    lastPickR_   = snap.sampledR;
    lastPickG_   = snap.sampledG;
    lastPickB_   = snap.sampledB;
    ReleaseSRWLockExclusive(&dataLock_);
}

void GlobalEyedropperOverlay::DrawTextMaskToSurface(
    const wchar_t* text,
    RECT surfaceRect,
    HFONT font,
    UINT format,
    uint8_t r,
    uint8_t g,
    uint8_t b,
    uint8_t a
) noexcept {
    if (text == nullptr || textDc_ == nullptr || textPixels_ == nullptr ||
        surfacePixels_ == nullptr || font == nullptr) {
        return;
    }

    const int x0 = (std::max)(0, static_cast<int>(surfaceRect.left));
    const int y0 = (std::max)(kTextBandY, static_cast<int>(surfaceRect.top));
    const int x1 = (std::min)(kCardWidthPx, static_cast<int>(surfaceRect.right));
    const int y1 = (std::min)(kCardHeightPx, static_cast<int>(surfaceRect.bottom));
    if (x1 <= x0 || y1 <= y0) {
        return;
    }

    const int ly0 = y0 - kTextBandY;
    const int ly1 = y1 - kTextBandY;
    for (int ly = ly0; ly < ly1; ++ly) {
        uint32_t* row = textPixels_ + ly * kCardWidthPx;
        for (int lx = x0; lx < x1; ++lx) {
            row[lx] = 0U;
        }
    }

    HGDIOBJ oldFont = SelectObject(textDc_, font);
    SetBkMode(textDc_, TRANSPARENT);
    SetTextColor(textDc_, RGB(255, 255, 255));

    RECT localRc{ x0, ly0, x1, ly1 };
    (void)DrawTextW(textDc_, text, -1, &localRc, format | DT_NOPREFIX);
    SelectObject(textDc_, oldFont);
    (void)GdiFlush();

    for (int ly = ly0; ly < ly1; ++ly) {
        const uint32_t* maskRow = textPixels_ + ly * kCardWidthPx;
        uint32_t*       dstRow  = surfacePixels_ + (ly + kTextBandY) * kCardWidthPx;
        for (int lx = x0; lx < x1; ++lx) {
            const uint32_t maskPx = maskRow[lx];
            const uint8_t  cov    = static_cast<uint8_t>((maskPx >> 8U) & 0xFFU);
            if (cov == 0U) {
                continue;
            }
            const uint8_t effA = static_cast<uint8_t>((static_cast<uint32_t>(cov) * a + 127U) / 255U);
            if (effA == 0U) {
                continue;
            }
            dstRow[lx] = BlendPremulOver(dstRow[lx], PackPremulBgra(r, g, b, effA));
        }
    }
}

void GlobalEyedropperOverlay::RenderSurfaceAndPresent(
    int32_t cursorX,
    int32_t cursorY,
    const mask::triggers::ColorTriggerPreviewSnapshot& snap
) noexcept {
    if (surfaceDc_ == nullptr || surfacePixels_ == nullptr ||
        loupeHwnd_ == nullptr || IsWindow(loupeHwnd_) == FALSE) {
        return;
    }

    EnsureCardBackgroundTemplate();
    std::memcpy(
        surfacePixels_,
        cardBgPixels_.data(),
        static_cast<size_t>(kCardWidthPx) * static_cast<size_t>(kCardHeightPx) * sizeof(uint32_t));

    // 1. 15x15 pixel grid magnified 10x (150x150 px) with subtle adaptive grid lines.
    constexpr int kLoupe = mask::triggers::ColorTriggerPreviewSnapshot::kLoupeSize;
    constexpr int kHalf  = kLoupe / 2;

    for (int gy = 0; gy < kLoupe; ++gy) {
        for (int gx = 0; gx < kLoupe; ++gx) {
            const uint32_t rgb = snap.loupePixels[gy * kLoupe + gx];
            const uint8_t  pr  = static_cast<uint8_t>((rgb >> 16U) & 0xFFU);
            const uint8_t  pg  = static_cast<uint8_t>((rgb >> 8U) & 0xFFU);
            const uint8_t  pb  = static_cast<uint8_t>(rgb & 0xFFU);

            const uint32_t opaqueCell = 0xFF000000U | (static_cast<uint32_t>(pr) << 16U) |
                                        (static_cast<uint32_t>(pg) << 8U) | static_cast<uint32_t>(pb);
            const uint32_t gridLineColor =
                0xFF000000U |
                (static_cast<uint32_t>((pr * 200U) / 255U + 14U) << 16U) |
                (static_cast<uint32_t>((pg * 200U) / 255U + 14U) << 8U) |
                static_cast<uint32_t>((pb * 200U) / 255U + 14U);

            const int bx = kGridX + gx * kLoupeZoom;
            const int by = kGridY + gy * kLoupeZoom;

            for (int dy = 0; dy < kLoupeZoom; ++dy) {
                uint32_t* row = surfacePixels_ + (by + dy) * kCardWidthPx + bx;
                const bool isHLine = (gy > 0 && dy == 0);
                for (int dx = 0; dx < kLoupeZoom; ++dx) {
                    const bool isVLine = (gx > 0 && dx == 0);
                    row[dx] = (isHLine || isVLine) ? gridLineColor : opaqueCell;
                }
            }
        }
    }

    // 2. High-contrast center reticle around pixel (7, 7) with cyan crosshair accents.
    const int rx0 = kGridX + kHalf * kLoupeZoom;
    const int ry0 = kGridY + kHalf * kLoupeZoom;
    const int rx1 = rx0 + kLoupeZoom;
    const int ry1 = ry0 + kLoupeZoom;
    DrawRectOutlinePremul(
        surfacePixels_, kCardWidthPx, kCardHeightPx,
        rx0 - 1, ry0 - 1, rx1 + 1, ry1 + 1,
        PackPremulBgra(0x04U, 0x07U, 0x12U, 240U));
    DrawRectOutlinePremul(
        surfacePixels_, kCardWidthPx, kCardHeightPx,
        rx0, ry0, rx1, ry1,
        PackPremulBgra(0x38U, 0xBDU, 0xF8U, 255U));
    DrawRectOutlinePremul(
        surfacePixels_, kCardWidthPx, kCardHeightPx,
        rx0 + 1, ry0 + 1, rx1 - 1, ry1 - 1,
        PackPremulBgra(0xFFU, 0xFFU, 0xFFU, 220U));

    // Tiny cyan cardinal ticks outside the center cell for rapid eye lock
    const uint32_t tickCol = PackPremulBgra(0x38U, 0xBDU, 0xF8U, 235U);
    FillRectPremul(surfacePixels_, kCardWidthPx, kCardHeightPx, rx0 + 4, ry0 - 4, rx0 + 6, ry0 - 1, tickCol);
    FillRectPremul(surfacePixels_, kCardWidthPx, kCardHeightPx, rx0 + 4, ry1 + 1, rx0 + 6, ry1 + 4, tickCol);
    FillRectPremul(surfacePixels_, kCardWidthPx, kCardHeightPx, rx0 - 4, ry0 + 4, rx0 - 1, ry0 + 6, tickCol);
    FillRectPremul(surfacePixels_, kCardWidthPx, kCardHeightPx, rx1 + 1, ry0 + 4, rx1 + 4, ry0 + 6, tickCol);

    // 3. Large live color swatch box (28x28 px)
    DrawRectOutlinePremul(
        surfacePixels_, kCardWidthPx, kCardHeightPx,
        16, 173, 44, 201,
        PackPremulBgra(0x38U, 0xBDU, 0xF8U, 210U));
    DrawRectOutlinePremul(
        surfacePixels_, kCardWidthPx, kCardHeightPx,
        17, 174, 43, 200,
        PackPremulBgra(0x04U, 0x07U, 0x12U, 240U));
    FillRectPremul(
        surfacePixels_, kCardWidthPx, kCardHeightPx,
        18, 175, 42, 199,
        PackPremulBgra(snap.sampledR, snap.sampledG, snap.sampledB, 255U));

    // 4. Crisp HUD readout text (#RRGGBB, (X, Y), RGB(R, G, B), compact hint line)
    wchar_t hexBuf[16]{};
    (void)std::swprintf(
        hexBuf, sizeof(hexBuf) / sizeof(hexBuf[0]),
        L"#%02X%02X%02X",
        static_cast<unsigned>(snap.sampledR),
        static_cast<unsigned>(snap.sampledG),
        static_cast<unsigned>(snap.sampledB));

    wchar_t coordBuf[32]{};
    (void)std::swprintf(
        coordBuf, sizeof(coordBuf) / sizeof(coordBuf[0]),
        L"(%d, %d)",
        static_cast<int>(snap.sampleX),
        static_cast<int>(snap.sampleY));

    wchar_t rgbBuf[32]{};
    (void)std::swprintf(
        rgbBuf, sizeof(rgbBuf) / sizeof(rgbBuf[0]),
        L"RGB(%u, %u, %u)",
        static_cast<unsigned>(snap.sampledR),
        static_cast<unsigned>(snap.sampledG),
        static_cast<unsigned>(snap.sampledB));

    DrawTextMaskToSurface(
        hexBuf, RECT{ 51, 172, 112, 188 }, fontHex_,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE,
        0xF8U, 0xFAU, 0xFCU, 255U);

    DrawTextMaskToSurface(
        coordBuf, RECT{ 106, 172, 182, 188 }, fontMeta_,
        DT_RIGHT | DT_VCENTER | DT_SINGLELINE,
        0x7DU, 0xD3U, 0xFCU, 255U);

    DrawTextMaskToSurface(
        rgbBuf, RECT{ 51, 187, 182, 203 }, fontMeta_,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE,
        0xCBU, 0xD5U, 0xE1U, 245U);

    DrawTextMaskToSurface(
        L"LMB/Space: Pick | Arrows: 1px | RMB/Esc: Cancel",
        RECT{ 7, 207, kCardWidthPx - 7, 222 }, fontHint_,
        DT_CENTER | DT_VCENTER | DT_SINGLELINE,
        0x94U, 0xA3U, 0xB8U, 235U);

    // 5. Push premultiplied ARGB surface to screen clamped inside the active monitor.
    POINT dstPt = ComputeClampedLoupeOrigin(cursorX, cursorY);
    SIZE  wndSz{ kCardWidthPx, kCardHeightPx };
    POINT srcPt{ 0, 0 };
    BLENDFUNCTION blend{};
    blend.BlendOp             = AC_SRC_OVER;
    blend.BlendFlags          = 0;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat         = AC_SRC_ALPHA;

    HDC screenDc = GetDC(nullptr);
    (void)UpdateLayeredWindow(
        loupeHwnd_, screenDc, &dstPt, &wndSz, surfaceDc_, &srcPt, 0, &blend, ULW_ALPHA);
    if (screenDc != nullptr) {
        ReleaseDC(nullptr, screenDc);
    }
}

void GlobalEyedropperOverlay::PostToOwner(UINT msg) const noexcept {
    AcquireSRWLockShared(&dataLock_);
    const HWND owner = ownerHwnd_;
    ReleaseSRWLockShared(&dataLock_);

    if (owner != nullptr && IsWindow(owner) != FALSE) {
        (void)PostMessageW(owner, msg, 0U, 0);
    }
}

LRESULT CALLBACK GlobalEyedropperOverlay::LoupeWndProc(
    HWND hwnd,
    UINT msg,
    WPARAM wParam,
    LPARAM lParam
) noexcept {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        if (cs != nullptr) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        return TRUE;
    }

    auto* self = reinterpret_cast<GlobalEyedropperOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self != nullptr) {
        if (msg == WM_TIMER && wParam == kFailsafeTimerId) {
            self->FinishDrainingAndUnhook();
            return 0;
        }
        if (msg == kMsgDeferredRefresh) {
            self->RefreshAtCursor();
            self->PostToOwner(WM_APP_EYEDROPPER_PREVIEW);
            return 0;
        }
        if (msg == WM_MOUSEACTIVATE) {
            return MA_NOACTIVATE;
        }
        if (msg == WM_NCDESTROY) {
            self->loupeHwnd_ = nullptr;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK GlobalEyedropperOverlay::LowLevelMouseProc(
    int nCode,
    WPARAM wParam,
    LPARAM lParam
) noexcept {
    GlobalEyedropperOverlay* self = activeInstance_.load(std::memory_order_acquire);
    if (nCode < 0 || self == nullptr || lParam == 0) {
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);

    AcquireSRWLockShared(&self->dataLock_);
    const bool isActive   = self->active_;
    const bool isDraining = self->drainingUp_;
    const bool wantLUp    = self->swallowLUp_;
    const bool wantRUp    = self->swallowRUp_;
    ReleaseSRWLockShared(&self->dataLock_);

    if (isDraining) {
        if (wParam == WM_LBUTTONUP && wantLUp) {
            self->FinishDrainingAndUnhook();
            return 1;
        }
        if (wParam == WM_RBUTTONUP && wantRUp) {
            self->FinishDrainingAndUnhook();
            return 1;
        }
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    if (!isActive) {
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    if (wParam == WM_MOUSEMOVE) {
        const ULONGLONG nowMs = GetTickCount64();
        if (nowMs - self->lastMoveRenderTickMs_ >= 8ULL) {
            self->lastMoveRenderTickMs_ = nowMs;
            self->SampleAndRenderAt(ms->pt.x, ms->pt.y);
            self->PostToOwner(WM_APP_EYEDROPPER_PREVIEW);
        } else if (self->loupeHwnd_ != nullptr) {
            (void)PostMessageW(self->loupeHwnd_, kMsgDeferredRefresh, 0U, 0);
        }
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    if (wParam == WM_LBUTTONDOWN) {
        self->CommitPickAt(ms->pt.x, ms->pt.y);
        self->BeginDrainingUp(true, false, 0U);
        self->PostToOwner(WM_APP_EYEDROPPER_PICK);
        return 1;
    }

    if (wParam == WM_RBUTTONDOWN) {
        self->BeginDrainingUp(false, true, 0U);
        self->PostToOwner(WM_APP_EYEDROPPER_CANCEL);
        return 1;
    }

    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

LRESULT CALLBACK GlobalEyedropperOverlay::LowLevelKeyboardProc(
    int nCode,
    WPARAM wParam,
    LPARAM lParam
) noexcept {
    GlobalEyedropperOverlay* self = activeInstance_.load(std::memory_order_acquire);
    if (nCode < 0 || self == nullptr || lParam == 0) {
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
    const bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
    const bool isUp   = (wParam == WM_KEYUP   || wParam == WM_SYSKEYUP);

    AcquireSRWLockShared(&self->dataLock_);
    const bool     isActive   = self->active_;
    const bool     isDraining = self->drainingUp_;
    const uint32_t wantUpVk   = self->swallowKeyUpVk_;
    ReleaseSRWLockShared(&self->dataLock_);

    if (isDraining) {
        if (wantUpVk != 0U && kb->vkCode == wantUpVk) {
            if (isUp) {
                self->FinishDrainingAndUnhook();
                return 1;
            }
            if (isDown) {
                // Swallow key-repeat down events for the already-committed pick/cancel key.
                return 1;
            }
        }
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    if (!isActive) {
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    const DWORD vk = kb->vkCode;
    if (isDown) {
        if (vk == VK_SPACE || vk == VK_RETURN) {
            POINT pt{};
            (void)GetCursorPos(&pt);
            self->CommitPickAt(pt.x, pt.y);
            self->BeginDrainingUp(false, false, static_cast<uint32_t>(vk));
            self->PostToOwner(WM_APP_EYEDROPPER_PICK);
            return 1;
        }
        if (vk == VK_ESCAPE) {
            self->BeginDrainingUp(false, false, VK_ESCAPE);
            self->PostToOwner(WM_APP_EYEDROPPER_CANCEL);
            return 1;
        }
        if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN) {
            int32_t dx = 0;
            int32_t dy = 0;
            if (vk == VK_LEFT)  dx = -1;
            if (vk == VK_RIGHT) dx =  1;
            if (vk == VK_UP)    dy = -1;
            if (vk == VK_DOWN)  dy =  1;

            POINT pt{};
            if (GetCursorPos(&pt) != FALSE) {
                (void)SetCursorPos(pt.x + dx, pt.y + dy);
                POINT newPt{ pt.x + dx, pt.y + dy };
                (void)GetCursorPos(&newPt);
                self->SampleAndRenderAt(newPt.x, newPt.y);
                self->PostToOwner(WM_APP_EYEDROPPER_PREVIEW);
            }
            return 1;
        }
    } else if (isUp) {
        if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN) {
            return 1;
        }
    }

    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

} // namespace mask::ui
