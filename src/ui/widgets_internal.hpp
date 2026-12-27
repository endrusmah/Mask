#pragma once

// Private shared helpers for monochrome widgets (widgets*.cpp).
// Owner: UI-foundation specialist.

#include "ui/ui_gpu_renderer.hpp"
#include "ui/widgets.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace mask::ui::widgets_detail {

[[nodiscard]] inline uint64_t CmdMotionKey(const char* tag, const Cmd& cmd) noexcept {
    const uint64_t a = (static_cast<uint64_t>(static_cast<uint16_t>(cmd.kind)) << 32U) |
                       static_cast<uint32_t>(cmd.a);
    const uint64_t b = static_cast<uint32_t>(cmd.b);
    return MotionKey(tag, a, b);
}

[[nodiscard]] inline float SnapHalf(const GpuCanvas& canvas, float dip) noexcept {
    return canvas.SnapCoord(dip);
}

[[nodiscard]] inline D2D1_RECT_F PadRect(const D2D1_RECT_F& r, float dx, float dy) noexcept {
    return D2D1::RectF(r.left + dx, r.top + dy, r.right - dx, r.bottom - dy);
}

[[nodiscard]] inline bool IsValidRect(const D2D1_RECT_F& r) noexcept {
    return r.right > r.left && r.bottom > r.top;
}

[[nodiscard]] inline bool IsSafetyKey(uint16_t vk) noexcept {
    // Pause (F8), Pause/Break, and Escape (Panic chord anchor) carry a hazard indicator.
    return vk == VK_F8 || vk == VK_PAUSE || vk == VK_ESCAPE;
}

[[nodiscard]] inline std::wstring ToUpperAscii(const wchar_t* text) {
    std::wstring out;
    if (text == nullptr) {
        return out;
    }
    for (const wchar_t* p = text; *p != L'\0'; ++p) {
        wchar_t ch = *p;
        if (ch >= L'a' && ch <= L'z') {
            ch = static_cast<wchar_t>(ch - (L'a' - L'A'));
        }
        out.push_back(ch);
    }
    return out;
}

inline void DrawCrispRectStroke(GpuCanvas& canvas, const D2D1_RECT_F& r, float radius,
                                UINT32 rgb, float alpha = 1.0f) noexcept {
    const D2D1_RECT_F sr = canvas.SnapRectForStroke(r);
    if (sr.right <= sr.left || sr.bottom <= sr.top) {
        return;
    }
    // StrokeRoundRect insets by width*0.5; expanding by 0.5 centers the 1px stroke on sr.
    const D2D1_RECT_F outer = D2D1::RectF(sr.left - 0.5f, sr.top - 0.5f, sr.right + 0.5f, sr.bottom + 0.5f);
    canvas.StrokeRoundRect(outer, radius, rgb, 1.0f, alpha);
}

[[nodiscard]] inline double ValueToNorm(double value, double min, double max, bool logScale) noexcept {
    if (!(max > min)) {
        return 0.0;
    }
    const double clamped = std::clamp(value, min, max);
    if (logScale && min > 0.0) {
        const double lMin = std::log(min);
        const double lMax = std::log(max);
        if (lMax > lMin) {
            return std::clamp((std::log(clamped) - lMin) / (lMax - lMin), 0.0, 1.0);
        }
    }
    return std::clamp((clamped - min) / (max - min), 0.0, 1.0);
}

} // namespace mask::ui::widgets_detail
