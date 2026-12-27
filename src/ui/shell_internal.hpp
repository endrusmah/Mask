#pragma once

// Private helpers shared across shell_topbar.cpp, shell_palette.cpp,
// shell_inspector.cpp, and shell_overlays.cpp.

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

// ---- Layout constants (logical DIPs) -------------------------------------------------
inline constexpr float kPadX             = 10.0f;
inline constexpr float kPaletteSearchH   = 26.0f;
inline constexpr float kPaletteSearchPad = 8.0f;
inline constexpr float kPaletteSectionH  = 24.0f;
inline constexpr float kPaletteTileH     = 38.0f;
inline constexpr float kPaletteTileGap   = 2.0f;
inline constexpr float kPaletteFooterH   = 38.0f; // Two crisp rows so full labels never clip at 200px
inline constexpr float kRailBtnSize      = 24.0f;
inline constexpr float kTopBtnH          = 26.0f;
inline constexpr float kTopActionH       = 28.0f;
inline constexpr float kCaptionBtnW      = 38.0f;
inline constexpr float kCanvasBtnH       = 20.0f;
inline constexpr float kFileMenuW        = 176.0f;
inline constexpr float kFileMenuRowH     = 30.0f;
inline constexpr float kFileMenuPadY     = 4.0f;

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

// ---- Top bar shared anchor (keeps File popover aligned under the File button) --------
struct TopBarAnchors {
    D2D1_RECT_F settingsBtn{};
    D2D1_RECT_F fileBtn{};
    float       leftZoneEndX{0.0f};
    bool        showSubtitle{true};
    bool        compactFileBtn{false};
};

[[nodiscard]] inline TopBarAnchors ComputeTopBarAnchors(const GpuCanvas& canvas, const D2D1_RECT_F& topBar) noexcept {
    TopBarAnchors a{};
    const float barW = RectW(topBar);
    a.showSubtitle = barW >= 1160.0f;
    a.compactFileBtn = barW < 920.0f;

    const float cy = (topBar.top + topBar.bottom) * 0.5f;
    const float btnTop = cy - kTopBtnH * 0.5f;
    const float btnBot = cy + kTopBtnH * 0.5f;

    float x = topBar.left + 12.0f;
    x += 18.0f + 8.0f; // MaskGlyph + gap

    const float brandW = std::max(44.0f, canvas.MeasureTextEx(L"MASK", GpuCanvas::UiFont::Brand, 0.04f));
    x += brandW;

    if (a.showSubtitle) {
        x += 8.0f;
        const float subW = canvas.MeasureTextEx(L"// INPUT AUTOMATION", GpuCanvas::UiFont::MonoSmall);
        x += std::max(108.0f, subW);
    }

    x += 10.0f;
    a.settingsBtn = D2D1::RectF(x, btnTop, x + kTopBtnH, btnBot);
    x = a.settingsBtn.right + 4.0f;

    const float fileW = a.compactFileBtn ? kTopBtnH : 54.0f;
    a.fileBtn = D2D1::RectF(x, btnTop, x + fileW, btnBot);
    x = a.fileBtn.right + 10.0f;
    a.leftZoneEndX = x;
    return a;
}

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

[[nodiscard]] inline Icon CategoryIcon(mask::graph::NodeCategory cat) noexcept {
    switch (cat) {
    case mask::graph::NodeCategory::Trigger: return Icon::CategoryTrigger;
    case mask::graph::NodeCategory::Logic:   return Icon::CategoryLogic;
    case mask::graph::NodeCategory::Action:  return Icon::CategoryAction;
    case mask::graph::NodeCategory::System:  return Icon::CategorySystem;
    default:                                 return Icon::CategoryTrigger;
    }
}

[[nodiscard]] inline size_t CategoryIndex(mask::graph::NodeCategory cat) noexcept {
    const size_t idx = static_cast<size_t>(cat);
    return idx < 4U ? idx : 0U;
}

} // namespace mask::ui::shell
