// Icons: the Windows symbol font for common actions and node kinds, and pixel-snapped 1px vector
// drawings for the few the font has no good match for.

#include "widgets_internal.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace mask::ui {

namespace {

/// Draws one symbol-font character with an em size equal to the smaller side of r.
void DrawSymbol(GpuCanvas& canvas, wchar_t code, const D2D1_RECT_F& r, uint32_t rgb, float alpha) noexcept {
    const float em = std::min(std::min(r.right - r.left, r.bottom - r.top), 48.0f);
    if (em < 3.0f) {
        return;
    }
    const float cx = (r.left + r.right) * 0.5f;
    const float cy = (r.top + r.bottom) * 0.5f;
    const float half = em * 0.75f; // Room for symbols that overhang the em box
    const wchar_t text[2]{code, L'\0'};
    const float prev = canvas.TextScale();
    canvas.SetTextScale(em / 16.0f);
    canvas.TextEx(text, GpuCanvas::UiFont::Glyph, D2D1::RectF(cx - half, cy - half, cx + half, cy + half), rgb,
                  DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    canvas.SetTextScale(prev);
}

[[nodiscard]] wchar_t SymbolFor(Icon icon) noexcept {
    switch (icon) {
    case Icon::Gear:            return 0xE713;
    case Icon::File:            return 0xE8A5;
    case Icon::ChevronLeft:     return 0xE76B;
    case Icon::ChevronRight:    return 0xE76C;
    case Icon::ChevronDown:     return 0xE70D;
    case Icon::ChevronUp:       return 0xE70E;
    case Icon::Minimize:        return 0xE921;
    case Icon::Maximize:        return 0xE922;
    case Icon::Restore:         return 0xE923;
    case Icon::Close:           return 0xE8BB;
    case Icon::Search:          return 0xE721;
    case Icon::Plus:            return 0xE710;
    case Icon::Minus:           return 0xE738;
    case Icon::Trash:           return 0xE74D;
    case Icon::Duplicate:       return 0xE8C8;
    case Icon::Undo:            return 0xE7A7;
    case Icon::Redo:            return 0xE7A6;
    case Icon::Fit:             return 0xE9A6;
    case Icon::Zen:             return 0xE740;
    case Icon::Eyedropper:      return 0xEF3C;
    case Icon::Crosshair:       return 0xE81D;
    case Icon::Play:            return 0xF5B0;
    case Icon::Pause:           return 0xF8AE;
    case Icon::Warning:         return 0xE7BA;
    case Icon::Lock:            return 0xE72E;
    case Icon::Folder:          return 0xE8B7;
    case Icon::CategoryTrigger: return 0xE945;
    case Icon::CategoryAction:  return 0xE8B0;
    case Icon::CategorySystem:  return 0xE81E;
    default:                    return 0;
    }
}

[[nodiscard]] wchar_t SymbolFor(mask::graph::NodeKind kind) noexcept {
    using K = mask::graph::NodeKind;
    switch (kind) {
    case K::MouseTrigger:   return 0xE962;
    case K::KeyTrigger:     return 0xE765;
    case K::ColorMatch:     return 0xE790;
    case K::TimerInterval:  return 0xE916;
    case K::InputIntercept: return 0xE71C;
    case K::AudioLevel:     return 0xE767;
    case K::IfElse:         return 0xE8D7;
    case K::WhileHeld:      return 0xE7C9;
    case K::LoopCount:      return 0xE8EE;
    case K::StateGate:      return 0xE8AB;
    case K::RandomChance:   return 0xE8B1;
    case K::Cooldown:       return 0xE81C;
    case K::MouseClick:     return 0xE8B0;
    case K::Keystroke:      return 0xE92E;
    case K::MouseMove:      return 0xE7C2;
    case K::MouseScroll:    return 0xEC8F;
    case K::Delay:          return 0xE823;
    case K::WaitForColor:   return 0xEF3C;
    case K::WarpToMonitor:  return 0xE7F4;
    case K::LaunchApp:      return 0xE8A7;
    case K::RunCommand:     return 0xE756;
    case K::SwitchLayer:    return 0xE81E;
    case K::ToggleFlow:     return 0xE7E8;
    case K::StopHalt:       return 0xE71A;
    default: return 0xE7E8;
    }
}

} // namespace

void DrawNodeGlyph(GpuCanvas& canvas, mask::graph::NodeKind kind, const D2D1_RECT_F& r, uint32_t rgb, float alpha) noexcept {
    DrawSymbol(canvas, SymbolFor(kind), r, rgb, alpha);
}

void DrawIcon(GpuCanvas& canvas, Icon icon, const D2D1_RECT_F& r, uint32_t rgb, float alpha) noexcept {
    if (icon == Icon::None || r.right <= r.left || r.bottom <= r.top) {
        return;
    }
    if (const wchar_t code = SymbolFor(icon); code != 0) {
        DrawSymbol(canvas, code, r, rgb, alpha);
        return;
    }
    const float w = r.right - r.left;
    const float h = r.bottom - r.top;
    const float side = std::min(w, h);
    if (side < 4.0f) {
        return;
    }
    const float cx = (r.left + r.right) * 0.5f;
    const float cy = (r.top + r.bottom) * 0.5f;
    const float s = std::min(side * 0.42f, 8.0f);
    const float sw = 1.0f;

    auto sn = [&](float v) noexcept { return canvas.SnapCoord(v); };
    auto ln = [&](float x0, float y0, float x1, float y1) noexcept {
        canvas.Line(x0, y0, x1, y1, rgb, sw, alpha);
    };
    auto lnS = [&](float x0, float y0, float x1, float y1) noexcept {
        canvas.Line(sn(x0), sn(y0), sn(x1), sn(y1), rgb, sw, alpha);
    };
    auto rectS = [&](float l, float t, float rr, float b, float rad = 0.0f) noexcept {
        widgets_detail::DrawCrispRectStroke(canvas, D2D1::RectF(l, t, rr, b), rad, rgb, alpha);
    };

    const float L = cx - s;
    const float R = cx + s;
    const float T = cy - s;
    const float B = cy + s;

    switch (icon) {
    case Icon::None:
    default:
        break;

    case Icon::EmergencyStop: {
        // Octagon (stop sign) around a solid square
        const float k = s * 0.42f;
        const float o = s * 1.05f;
        const float pts[18] = {cx - k, cy - o, cx + k, cy - o, cx + o, cy - k, cx + o, cy + k, cx + k, cy + o,
                               cx - k, cy + o, cx - o, cy + k, cx - o, cy - k, cx - k, cy - o};
        canvas.StrokeOrthoPath(pts, 9, 0.0f, rgb, 1.25f, alpha);
        canvas.FillRoundRect(D2D1::RectF(cx - s * 0.36f, cy - s * 0.36f, cx + s * 0.36f, cy + s * 0.36f), 0.5f, rgb, alpha);
        break;
    }

    case Icon::Sidebar: {
        rectS(L, T + s * 0.12f, R, B - s * 0.12f, 1.0f);
        lnS(L + s * 0.62f, T + s * 0.12f, L + s * 0.62f, B - s * 0.12f);
        break;
    }

    case Icon::Layout: {
        rectS(L, T + s * 0.12f, L + s * 0.62f, T + s * 0.72f, 0.5f);
        rectS(R - s * 0.62f, T + s * 0.12f, R, T + s * 0.72f, 0.5f);
        rectS(R - s * 0.62f, B - s * 0.72f, R, B - s * 0.12f, 0.5f);
        lnS(L + s * 0.62f, T + s * 0.42f, R - s * 0.62f, T + s * 0.42f);
        lnS(cx, T + s * 0.42f, cx, B - s * 0.42f);
        lnS(cx, B - s * 0.42f, R - s * 0.62f, B - s * 0.42f);
        break;
    }

    case Icon::Grid: {
        const float step = s * 0.66f;
        for (int gy = -1; gy <= 1; ++gy) {
            for (int gx = -1; gx <= 1; ++gx) {
                const float px = cx + static_cast<float>(gx) * step;
                const float py = cy + static_cast<float>(gy) * step;
                canvas.FillRoundRect(D2D1::RectF(px - 1.0f, py - 1.0f, px + 1.0f, py + 1.0f), 0.0f, rgb, alpha);
            }
        }
        break;
    }

    case Icon::Stop:
        canvas.FillRoundRect(D2D1::RectF(cx - s * 0.52f, cy - s * 0.52f, cx + s * 0.52f, cy + s * 0.52f), 0.5f, rgb, alpha);
        break;

    case Icon::CategoryLogic: {
        // Diamond branch node
        const float pts[10] = {
            cx, T,
            R, cy,
            cx, B,
            L, cy,
            cx, T
        };
        canvas.StrokeOrthoPath(pts, 5, 0.0f, rgb, sw, alpha);
        break;
    }

    case Icon::MaskGlyph: {
        // The Mask logo on a 64-unit grid: horns, face, two eye holes. Same shape as assets/mask.ico.
        static constexpr float kLogo[] = {
            0.0f, 32.0f, 27.0f,
            2.0f, 30.0f, 22.0f, 26.0f, 21.0f, 20.0f, 18.0f,
            2.0f, 14.0f, 15.0f, 13.0f, 9.0f, 16.0f, 2.0f,
            2.0f, 5.0f, 8.0f, 4.0f, 20.0f, 13.0f, 25.0f,
            2.0f, 20.0f, 29.0f, 28.0f, 28.0f, 32.0f, 36.0f,
            2.0f, 36.0f, 28.0f, 44.0f, 29.0f, 51.0f, 25.0f,
            2.0f, 60.0f, 20.0f, 59.0f, 8.0f, 48.0f, 2.0f,
            2.0f, 51.0f, 9.0f, 50.0f, 15.0f, 44.0f, 18.0f,
            2.0f, 38.0f, 21.0f, 34.0f, 22.0f, 32.0f, 27.0f,
            0.0f, 32.0f, 41.0f,
            2.0f, 28.0f, 34.0f, 21.0f, 34.0f, 13.0f, 30.5f,
            1.0f, 13.0f, 41.0f,
            2.0f, 13.0f, 53.0f, 23.0f, 62.0f, 32.0f, 62.0f,
            2.0f, 41.0f, 62.0f, 51.0f, 53.0f, 51.0f, 41.0f,
            1.0f, 51.0f, 30.5f,
            2.0f, 43.0f, 34.0f, 36.0f, 34.0f, 32.0f, 41.0f,
            0.0f, 17.0f, 41.0f,
            2.0f, 20.0f, 38.3f, 26.0f, 39.2f, 28.5f, 43.5f,
            2.0f, 24.0f, 46.0f, 18.5f, 45.0f, 17.0f, 41.0f,
            0.0f, 47.0f, 41.0f,
            2.0f, 44.0f, 38.3f, 38.0f, 39.2f, 35.5f, 43.5f,
            2.0f, 40.0f, 46.0f, 45.5f, 45.0f, 47.0f, 41.0f
        };
        const float unit = side / 64.0f;
        canvas.FillFigures(kLogo, static_cast<int>(std::size(kLogo)), cx - side * 0.5f, cy - side * 0.5f, unit, rgb, alpha);
        break;
    }
    }
}

} // namespace mask::ui
