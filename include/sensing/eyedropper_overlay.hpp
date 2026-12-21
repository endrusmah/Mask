#pragma once

// Global Capture-Excluded 15x15 Eyedropper HUD Overlay (`mask::ui::GlobalEyedropperOverlay`).
//
// Features:
// - Floating `WS_POPUP` layered window (`WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT |
//   WS_EX_NOACTIVATE | WS_EX_LAYERED`) protected with `WDA_EXCLUDEFROMCAPTURE` so screen capture
//   never sees the loupe itself and fullscreen/borderless apps never lose focus.
// - Per-Monitor V2 1:1 physical coordinate sampling (`GetCursorPos` + `BitBlt` 15x15) rendered into
//   a premultiplied 32-bit ARGB DIB (`196 x 232` px) pushed via `UpdateLayeredWindow`.
// - Global `WH_MOUSE_LL` + `WH_KEYBOARD_LL` input swallowing for both Down and matching Up events
//   (with a 500 ms failsafe cleanup timer) so zero clicks/keys leak into underlying games/apps.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "sensing/pixel_trigger_engine.hpp"

#include <windows.h>

#include <array>
#include <atomic>
#include <cstdint>

namespace mask::ui {

inline constexpr UINT WM_APP_EYEDROPPER_PICK    = WM_APP + 60;
inline constexpr UINT WM_APP_EYEDROPPER_CANCEL  = WM_APP + 61;
inline constexpr UINT WM_APP_EYEDROPPER_PREVIEW = WM_APP + 62;

/**
 * @brief Global capture-excluded 15x15 magnifying loupe and low-level input swallow controller
 *        for picking exact screen coordinates and RGB/template samples across monitors and games.
 */
class GlobalEyedropperOverlay {
public:
    static constexpr int      kCardWidthPx     = 196;
    static constexpr int      kCardHeightPx    = 232;
    static constexpr int      kLoupeZoom       = 10;
    static constexpr int      kLoupeGridPx     = mask::triggers::ColorTriggerPreviewSnapshot::kLoupeSize * kLoupeZoom; // 150
    static constexpr UINT     kFailsafeTimerMs = 500U;

    GlobalEyedropperOverlay() noexcept = default;
    ~GlobalEyedropperOverlay() noexcept;

    GlobalEyedropperOverlay(const GlobalEyedropperOverlay&) = delete;
    GlobalEyedropperOverlay& operator=(const GlobalEyedropperOverlay&) = delete;
    GlobalEyedropperOverlay(GlobalEyedropperOverlay&&) = delete;
    GlobalEyedropperOverlay& operator=(GlobalEyedropperOverlay&&) = delete;

    /// Installs global low-level mouse/keyboard hooks, creates the capture-excluded loupe window,
    /// samples at the current physical cursor position, and starts interactive picking.
    bool Start(HWND ownerHwnd) noexcept;

    /// Destroys the loupe window, removes all hooks and failsafe timers cleanly.
    /// Safe to call multiple times or from `WM_DESTROY`.
    void Stop() noexcept;

    /// Returns true while actively picking (false once picked, cancelled, or stopped).
    [[nodiscard]] bool IsActive() const noexcept;

    /// Returns the most recent 15x15 preview snapshot captured by the eyedropper.
    [[nodiscard]] mask::triggers::ColorTriggerPreviewSnapshot GetLastPreviewSnapshot() const noexcept;

    /// Outputs the last committed pick `(x, y, r, g, b)` if a pick was completed in the latest session.
    [[nodiscard]] bool GetLastPickResult(
        int32_t& outX,
        int32_t& outY,
        uint8_t& outR,
        uint8_t& outG,
        uint8_t& outB
    ) const noexcept;

    /// Re-samples the 15x15 region at the current cursor position and redraws the loupe
    /// (safe to invoke from a UI timer tick so animated screens update live underneath).
    void RefreshAtCursor() noexcept;

private:
    static LRESULT CALLBACK LoupeWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;
    static LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) noexcept;
    static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) noexcept;

    bool EnsureResources() noexcept;
    void DestroyResources() noexcept;
    void EnsureCardBackgroundTemplate() noexcept;

    void UnhookInputs() noexcept;
    void BeginDrainingUp(bool swallowLUp, bool swallowRUp, uint32_t swallowKeyUpVk) noexcept;
    void FinishDrainingAndUnhook() noexcept;

    void SampleLoupeAt(
        int32_t cx,
        int32_t cy,
        mask::triggers::ColorTriggerPreviewSnapshot& outSnap
    ) noexcept;
    void SampleAndRenderAt(int32_t cx, int32_t cy) noexcept;
    void CommitPickAt(int32_t cx, int32_t cy) noexcept;
    void RenderSurfaceAndPresent(
        int32_t cursorX,
        int32_t cursorY,
        const mask::triggers::ColorTriggerPreviewSnapshot& snap
    ) noexcept;
    void DrawTextMaskToSurface(
        const wchar_t* text,
        RECT surfaceRect,
        HFONT font,
        UINT format,
        uint8_t r,
        uint8_t g,
        uint8_t b,
        uint8_t a
    ) noexcept;
    void PostToOwner(UINT msg) const noexcept;

    static std::atomic<GlobalEyedropperOverlay*> activeInstance_;

    mutable SRWLOCK dataLock_ = SRWLOCK_INIT;
    HWND            ownerHwnd_{nullptr};
    HWND            loupeHwnd_{nullptr};
    HHOOK           mouseHook_{nullptr};
    HHOOK           kbHook_{nullptr};

    bool            active_{false};
    bool            drainingUp_{false};
    bool            swallowLUp_{false};
    bool            swallowRUp_{false};
    uint32_t        swallowKeyUpVk_{0U};

    bool            hasLastPick_{false};
    int32_t         lastPickX_{0};
    int32_t         lastPickY_{0};
    uint8_t         lastPickR_{0};
    uint8_t         lastPickG_{0};
    uint8_t         lastPickB_{0};
    ULONGLONG       lastMoveRenderTickMs_{0ULL};

    mask::triggers::ColorTriggerPreviewSnapshot previewSnap_{};

    // Reusable GDI surfaces (zero per-frame heap/GDI allocations)
    HDC             surfaceDc_{nullptr};
    HBITMAP         surfaceBmp_{nullptr};
    HGDIOBJ         surfaceOldBmp_{nullptr};
    uint32_t*       surfacePixels_{nullptr};

    HDC             captureDc_{nullptr};
    HBITMAP         captureBmp_{nullptr};
    HGDIOBJ         captureOldBmp_{nullptr};
    uint32_t*       capturePixels_{nullptr};

    HDC             textDc_{nullptr};
    HBITMAP         textBmp_{nullptr};
    HGDIOBJ         textOldBmp_{nullptr};
    uint32_t*       textPixels_{nullptr};

    HFONT           fontHex_{nullptr};
    HFONT           fontMeta_{nullptr};
    HFONT           fontHint_{nullptr};

    bool            cardBgReady_{false};
    std::array<uint32_t, static_cast<size_t>(kCardWidthPx) * static_cast<size_t>(kCardHeightPx)> cardBgPixels_{};
};

} // namespace mask::ui
