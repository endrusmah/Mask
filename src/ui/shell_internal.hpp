#pragma once

// Private helpers shared across shell_layout.cpp, shell_topbar.cpp, shell_palette.cpp,
// shell_inspector.cpp, shell_statusbar.cpp and shell_overlays.cpp.

#include "ui/shell_view.hpp"
#include "ui/ui_gpu_renderer.hpp"
#include "ui/widgets.hpp"
#include "graph/node_catalog.hpp"

#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <string>
#include <string_view>

namespace mask::ui::shell {

// ---- Layout constants (logical DIPs, 4 px rhythm) -------------------------------------
inline constexpr float kPadX             = 12.0f;
inline constexpr float kPaletteSearchH   = 28.0f;
inline constexpr float kPaletteSectionH  = 28.0f;
inline constexpr float kPaletteRowH      = 28.0f;
inline constexpr float kBtnH             = 32.0f;
inline constexpr float kToolBtn          = 28.0f;
inline constexpr float kCaptionBtnW      = 46.0f;
inline constexpr float kMenuRowH         = 30.0f;
inline constexpr float kMenuPadY         = 4.0f;

// ---- Geometry helpers ----------------------------------------------------------------
[[nodiscard]] inline float RectW(const D2D1_RECT_F& r) noexcept { return r.right - r.left; }
[[nodiscard]] inline float RectH(const D2D1_RECT_F& r) noexcept { return r.bottom - r.top; }

[[nodiscard]] inline D2D1_RECT_F Inset(const D2D1_RECT_F& r, float dx, float dy) noexcept {
    return D2D1::RectF(r.left + dx, r.top + dy, r.right - dx, r.bottom - dy);
}

[[nodiscard]] inline D2D1_RECT_F Intersect(const D2D1_RECT_F& a, const D2D1_RECT_F& b) noexcept {
    return D2D1::RectF(
        std::max(a.left, b.left),
        std::max(a.top, b.top),
        std::min(a.right, b.right),
        std::min(a.bottom, b.bottom));
}

[[nodiscard]] inline bool IsNonEmpty(const D2D1_RECT_F& r) noexcept {
    return r.right > r.left && r.bottom > r.top;
}

// ---- Pixel-snapped 1px strokes -------------------------------------------------------
inline void HLine(GpuCanvas& canvas, float x0, float x1, float y, uint32_t rgb, float alpha = 1.0f) noexcept {
    const float sy = canvas.SnapCoord(y);
    canvas.Line(x0, sy, x1, sy, rgb, 1.0f, alpha);
}

inline void VLine(GpuCanvas& canvas, float x, float y0, float y1, uint32_t rgb, float alpha = 1.0f) noexcept {
    const float sx = canvas.SnapCoord(x);
    canvas.Line(sx, y0, sx, y1, rgb, 1.0f, alpha);
}

inline void StrokeBorder(GpuCanvas& canvas, const D2D1_RECT_F& r, float radius, uint32_t rgb,
                         float width = 1.0f, float alpha = 1.0f) noexcept {
    const D2D1_RECT_F sr = canvas.SnapRectForStroke(r);
    canvas.StrokeRoundRect(sr, radius, rgb, width, alpha);
}

/// Thin scroll position marker on the right edge; nothing when the content fits.
inline void ScrollThumb(GpuCanvas& canvas, const MonoPalette& pal, const D2D1_RECT_F& view, float contentH,
                        float scroll, float alpha = 1.0f) noexcept {
    const float viewH = RectH(view);
    if (contentH <= viewH + 1.0f || viewH < 24.0f) {
        return;
    }
    const float thumbH = std::max(28.0f, viewH * viewH / contentH);
    const float y = view.top + (viewH - thumbH) * std::clamp(scroll / (contentH - viewH), 0.0f, 1.0f);
    canvas.FillRoundRect(D2D1::RectF(view.right - 5.0f, y + 2.0f, view.right - 2.0f, y + thumbH - 2.0f), 1.5f, pal.borderHover, alpha);
}

// ---- Divider drag hits (cmd.kind == None, cmd.a == 1 left / 2 right) -----------------
inline void PushDividerHit(HitList& hits, const D2D1_RECT_F& r, int side) noexcept {
    if (!IsNonEmpty(r)) {
        return;
    }
    Hit h{};
    h.rect = r;
    h.cmd = Cmd{CmdKind::None, side, -1, 0.0};
    h.kind = HitKind::DragSource;
    h.cursor = HitCursor::SizeWE;
    hits.Push(h);
}

// ---- Top bar geometry (shared with the popovers that hang from it) -------------------
struct TopBarLayout {
    D2D1_RECT_F brand{};
    D2D1_RECT_F fileBtn{};
    D2D1_RECT_F tabs[3]{};
    D2D1_RECT_F status{};
    D2D1_RECT_F pauseBtn{};   // Empty while stopped
    D2D1_RECT_F runBtn{};
    D2D1_RECT_F stopBtn{};    // Emergency stop
    D2D1_RECT_F gearBtn{};
    D2D1_RECT_F minBtn{};
    D2D1_RECT_F maxBtn{};
    D2D1_RECT_F closeBtn{};
    bool        showWordmark{true};
    bool        showTabNames{true};
    bool        showStatusText{true};
};
[[nodiscard]] TopBarLayout ComputeTopBar(const GpuCanvas& canvas, const UiFrame& frame, const D2D1_RECT_F& bar) noexcept;

/// What the status chip says: hardware problems first, then the run state.
struct StatusText {
    const wchar_t* chip;
    const wchar_t* title;
    const wchar_t* help;
    bool           problem;
};
[[nodiscard]] StatusText DescribeStatus(const UiFrame& frame) noexcept;
/// "Registered 1,000 of 1,000 inputs"; empty when nothing was sent yet.
[[nodiscard]] std::wstring DeliverySentence(const UiFrame& frame);

// ---- Formatting & string helpers -----------------------------------------------------
[[nodiscard]] inline std::wstring FormatCommaU64(uint64_t value) {
    std::wstring digits = std::to_wstring(value);
    if (digits.size() <= 3U) {
        return digits;
    }
    std::wstring out;
    out.reserve(digits.size() + digits.size() / 3U);
    const size_t n = digits.size();
    for (size_t i = 0; i < n; ++i) {
        if (i > 0U && ((n - i) % 3U) == 0U) {
            out.push_back(L',');
        }
        out.push_back(digits[i]);
    }
    return out;
}

[[nodiscard]] inline bool ContainsCaseInsensitive(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0; i <= limit; ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (std::towlower(haystack[i + j]) != std::towlower(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] inline std::wstring WidenAscii(const char* s) {
    std::wstring out;
    if (s == nullptr) {
        return out;
    }
    for (const char* p = s; *p != '\0'; ++p) {
        out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*p)));
    }
    return out;
}

[[nodiscard]] inline size_t CategoryIndex(mask::graph::NodeCategory cat) noexcept {
    const size_t idx = static_cast<size_t>(cat);
    return idx < 4U ? idx : 0U;
}

} // namespace mask::ui::shell
