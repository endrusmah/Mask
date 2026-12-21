#pragma once

// Lightweight Direct2D 1.1 / DirectWrite Cosmic Glass Radial Menu Overlay
// (`WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED` + DIBSection `UpdateLayeredWindow`)
// for true per-pixel alpha transparency over games & desktop with 0% idle CPU when hidden.

#include "engine/rule_model.hpp"
#include "ui/ui_anim.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mask::ui {

struct RadialSliceView {
    std::wstring label;
    std::wstring iconHint;
    UINT32       colorRgb{kCosmicCyanRgb};
    bool         enabled{true};
};

[[nodiscard]] inline RadialSliceView MakeRadialSliceView(const mask::rules::RadialSlice& slice) {
    RadialSliceView view{};
    view.label    = mask::rules::Utf8ToWide(slice.label);
    view.iconHint = mask::rules::Utf8ToWide(slice.iconHint);
    view.colorRgb = slice.colorRgb;
    view.enabled  = true;
    return view;
}

/**
 * @brief Floating cosmic glass radial wheel overlay backed by Direct2D (`ID2D1DCRenderTarget`)
 *        and `UpdateLayeredWindow` for crisp per-pixel alpha transparency with zero rectangular
 *        window border and 0% CPU usage whenever hidden or settled.
 */
class RadialOverlay {
public:
    static constexpr size_t kMaxSlices           = 16U;
    static constexpr float  kWheelSizeDip        = 320.0f;
    static constexpr float  kInnerDeadzoneDip    = 30.0f;
    static constexpr float  kSliceInnerRadiusDip = 38.0f;
    static constexpr float  kSliceOuterRadiusDip = 128.0f;

    RadialOverlay() noexcept;
    ~RadialOverlay() noexcept;

    RadialOverlay(const RadialOverlay&) = delete;
    RadialOverlay& operator=(const RadialOverlay&) = delete;

    /// Opens the radial wheel centered at `(screenX, screenY)` with the given slices.
    bool ShowAt(int screenX, int screenY, const std::vector<RadialSliceView>& slices) noexcept;

    /// Updates pointer coordinates in screen space, computing center deadzone cancel (`-1`)
    /// or hovered slice index (`0..N-1`), and returns the hovered slice index.
    int UpdatePointer(int screenX, int screenY) noexcept;

    /// Hides the overlay, stops all timers/rendering (`0%` CPU), and outputs the committed
    /// slice index (`-1` if cancelled in center deadzone or inactive). Returns `true` if a valid
    /// slice (`>= 0`) was committed.
    bool HideAndCommit(int& outSliceIdx) noexcept;

    /// Advances spring/glow animations by `dtSec` and redraws if moving (called automatically by
    /// the overlay's timer while open & animating, or manually in tests).
    bool Tick(float dtSec) noexcept;

    /// Forces an immediate Direct2D re-render into the layered DIB surface while open.
    bool RenderNow() noexcept;

    /// Destroys the Win32 layered window and all D2D/DirectWrite/DIB resources.
    void Shutdown() noexcept;

    void SetReducedMotion(bool reduced) noexcept { reducedMotion_ = reduced; }
    [[nodiscard]] bool ReducedMotion() const noexcept { return reducedMotion_; }

    [[nodiscard]] bool IsVisible() const noexcept { return visible_; }
    [[nodiscard]] int  HoveredSlice() const noexcept { return hoveredSlice_; }
    [[nodiscard]] int  SliceCount() const noexcept { return static_cast<int>(slices_.size()); }
    [[nodiscard]] HWND Hwnd() const noexcept { return hwnd_; }
    [[nodiscard]] int  CenterScreenX() const noexcept { return centerScreenX_; }
    [[nodiscard]] int  CenterScreenY() const noexcept { return centerScreenY_; }
    [[nodiscard]] float Dpi() const noexcept { return dpi_; }
    [[nodiscard]] float Scale() const noexcept { return dpi_ / 96.0f; }

    /// Diagnostic accessors for verifying rendered premultiplied BGRA32 surface pixels.
    [[nodiscard]] const uint32_t* FramePixelsBgra() const noexcept;
    [[nodiscard]] int             FramePixelSize() const noexcept { return pixelSize_; }

    /// Verifies offscreen layered window init, D2D per-pixel alpha rendering, deadzone cancel,
    /// slice hit-testing across angles, HideAndCommit, and clean teardown.
    [[nodiscard]] static bool RunRadialOverlaySelfTest() noexcept;

private:
    struct Backend;

    struct RadialSpring {
        float value{0.0f};
        float target{0.0f};
        float velocity{0.0f};
    };

    struct RadialSmooth {
        float value{0.0f};
        float target{0.0f};
    };

    static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;

    bool EnsureWindowAndBackend() noexcept;
    bool EnsureSurfaceForDpi(float dpi) noexcept;
    void StartAnimTimer() noexcept;
    void StopAnimTimer() noexcept;
    [[nodiscard]] bool NeedsAnimTick() const noexcept;
    [[nodiscard]] int  ComputeHitSlice(int screenX, int screenY, float& outAngleRad, float& outDistDip) const noexcept;

    std::unique_ptr<Backend>            backend_{};
    HWND                                hwnd_{nullptr};
    bool                                visible_{false};
    bool                                timerActive_{false};
    bool                                reducedMotion_{false};
    float                               dpi_{96.0f};
    int                                 pixelSize_{320};
    int                                 centerScreenX_{0};
    int                                 centerScreenY_{0};
    int                                 hoveredSlice_{-1};
    float                               pointerAngleRad_{0.0f};
    float                               pointerDistDip_{0.0f};
    double                              lastTickSec_{0.0};
    std::vector<RadialSliceView>        slices_{};
    RadialSpring                        openSpring_{0.0f, 0.0f, 0.0f};
    RadialSmooth                        deadzoneGlow_{1.0f, 1.0f};
    std::array<RadialSmooth, kMaxSlices> sliceGlow_{};
};

} // namespace mask::ui
