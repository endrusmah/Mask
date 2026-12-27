// Crisp pixel-snapped 1px vector icons for all 35 Icon enum values.
// Owner: UI-foundation specialist.

#include "widgets_internal.hpp"

#include <algorithm>
#include <cmath>

namespace mask::ui {

void DrawIcon(GpuCanvas& canvas, Icon icon, const D2D1_RECT_F& r, uint32_t rgb, float alpha) noexcept {
    if (icon == Icon::None || r.right <= r.left || r.bottom <= r.top) {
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
        break;

    case Icon::Gear: {
        canvas.StrokeCircle(cx, cy, s * 0.42f, rgb, sw, alpha);
        canvas.StrokeCircle(cx, cy, s * 0.72f, rgb, sw, alpha);
        constexpr float kPi = 3.14159265f;
        for (int i = 0; i < 8; ++i) {
            const float ang = static_cast<float>(i) * (kPi * 0.25f);
            const float dx = std::cos(ang);
            const float dy = std::sin(ang);
            ln(cx + dx * s * 0.70f, cy + dy * s * 0.70f,
               cx + dx * s * 1.02f, cy + dy * s * 1.02f);
        }
        break;
    }

    case Icon::File: {
        const float fl = cx - s * 0.68f;
        const float fr = cx + s * 0.68f;
        const float fold = s * 0.42f;
        lnS(fl, T, fr - fold, T);
        ln(fr - fold, T, fr, T + fold);
        lnS(fr, T + fold, fr, B);
        lnS(fr, B, fl, B);
        lnS(fl, B, fl, T);
        lnS(fr - fold, T, fr - fold, T + fold);
        lnS(fr - fold, T + fold, fr, T + fold);
        break;
    }

    case Icon::ChevronLeft:
        ln(cx + s * 0.28f, cy - s * 0.56f, cx - s * 0.30f, cy);
        ln(cx - s * 0.30f, cy, cx + s * 0.28f, cy + s * 0.56f);
        break;

    case Icon::ChevronRight:
        ln(cx - s * 0.28f, cy - s * 0.56f, cx + s * 0.30f, cy);
        ln(cx + s * 0.30f, cy, cx - s * 0.28f, cy + s * 0.56f);
        break;

    case Icon::ChevronDown:
        ln(cx - s * 0.56f, cy - s * 0.26f, cx, cy + s * 0.30f);
        ln(cx, cy + s * 0.30f, cx + s * 0.56f, cy - s * 0.26f);
        break;

    case Icon::ChevronUp:
        ln(cx - s * 0.56f, cy + s * 0.26f, cx, cy - s * 0.30f);
        ln(cx, cy - s * 0.30f, cx + s * 0.56f, cy + s * 0.26f);
        break;

    case Icon::Sidebar: {
        rectS(L, T + s * 0.12f, R, B - s * 0.12f, 1.0f);
        lnS(L + s * 0.62f, T + s * 0.12f, L + s * 0.62f, B - s * 0.12f);
        break;
    }

    case Icon::Minimize:
        lnS(L + s * 0.15f, cy, R - s * 0.15f, cy);
        break;

    case Icon::Maximize:
        rectS(L + s * 0.16f, T + s * 0.16f, R - s * 0.16f, B - s * 0.16f, 0.0f);
        break;

    case Icon::Restore: {
        rectS(L + s * 0.10f, T + s * 0.34f, R - s * 0.34f, B - s * 0.10f, 0.0f);
        lnS(L + s * 0.34f, T + s * 0.34f, L + s * 0.34f, T + s * 0.10f);
        lnS(L + s * 0.34f, T + s * 0.10f, R - s * 0.10f, T + s * 0.10f);
        lnS(R - s * 0.10f, T + s * 0.10f, R - s * 0.10f, B - s * 0.34f);
        lnS(R - s * 0.10f, B - s * 0.34f, R - s * 0.34f, B - s * 0.34f);
        break;
    }

    case Icon::Close:
        ln(cx - s * 0.62f, cy - s * 0.62f, cx + s * 0.62f, cy + s * 0.62f);
        ln(cx + s * 0.62f, cy - s * 0.62f, cx - s * 0.62f, cy + s * 0.62f);
        break;

    case Icon::Search: {
        const float cr = s * 0.56f;
        const float ccx = cx - s * 0.18f;
        const float ccy = cy - s * 0.18f;
        canvas.StrokeCircle(ccx, ccy, cr, rgb, sw, alpha);
        ln(ccx + cr * 0.72f, ccy + cr * 0.72f, R, B);
        break;
    }

    case Icon::Plus:
        lnS(cx - s * 0.72f, cy, cx + s * 0.72f, cy);
        lnS(cx, cy - s * 0.72f, cx, cy + s * 0.72f);
        break;

    case Icon::Trash: {
        lnS(L + s * 0.14f, T + s * 0.28f, R - s * 0.14f, T + s * 0.28f);
        lnS(cx - s * 0.28f, T + s * 0.08f, cx + s * 0.28f, T + s * 0.08f);
        lnS(cx - s * 0.28f, T + s * 0.08f, cx - s * 0.28f, T + s * 0.28f);
        lnS(cx + s * 0.28f, T + s * 0.08f, cx + s * 0.28f, T + s * 0.28f);
        rectS(L + s * 0.28f, T + s * 0.28f, R - s * 0.28f, B, 0.0f);
        lnS(cx - s * 0.20f, T + s * 0.58f, cx - s * 0.20f, B - s * 0.24f);
        lnS(cx + s * 0.20f, T + s * 0.58f, cx + s * 0.20f, B - s * 0.24f);
        break;
    }

    case Icon::Duplicate: {
        // Front square + exposed top/right edges of back square (transparent on both themes).
        rectS(L + s * 0.06f, T + s * 0.34f, R - s * 0.34f, B - s * 0.06f, 1.0f);
        lnS(L + s * 0.34f, T + s * 0.34f, L + s * 0.34f, T + s * 0.06f);
        lnS(L + s * 0.34f, T + s * 0.06f, R - s * 0.06f, T + s * 0.06f);
        lnS(R - s * 0.06f, T + s * 0.06f, R - s * 0.06f, B - s * 0.34f);
        lnS(R - s * 0.06f, B - s * 0.34f, R - s * 0.34f, B - s * 0.34f);
        break;
    }

    case Icon::Undo: {
        const float topY = cy - s * 0.32f;
        const float botY = cy + s * 0.42f;
        lnS(L + s * 0.16f, topY, R - s * 0.28f, topY);
        ln(L + s * 0.16f, topY, L + s * 0.56f, topY - s * 0.38f);
        ln(L + s * 0.16f, topY, L + s * 0.56f, topY + s * 0.38f);
        lnS(R - s * 0.28f, topY, R - s * 0.28f, botY);
        lnS(R - s * 0.28f, botY, cx - s * 0.18f, botY);
        break;
    }

    case Icon::Redo: {
        const float topY = cy - s * 0.32f;
        const float botY = cy + s * 0.42f;
        lnS(L + s * 0.28f, topY, R - s * 0.16f, topY);
        ln(R - s * 0.16f, topY, R - s * 0.56f, topY - s * 0.38f);
        ln(R - s * 0.16f, topY, R - s * 0.56f, topY + s * 0.38f);
        lnS(L + s * 0.28f, topY, L + s * 0.28f, botY);
        lnS(L + s * 0.28f, botY, cx + s * 0.18f, botY);
        break;
    }

    case Icon::Fit: {
        const float k = s * 0.46f;
        lnS(L, T, L + k, T); lnS(L, T, L, T + k);
        lnS(R, T, R - k, T); lnS(R, T, R, T + k);
        lnS(L, B, L + k, B); lnS(L, B, L, B - k);
        lnS(R, B, R - k, B); lnS(R, B, R, B - k);
        canvas.FillRoundRect(D2D1::RectF(cx - 1.5f, cy - 1.5f, cx + 1.5f, cy + 1.5f), 0.0f, rgb, alpha);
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

    case Icon::Zen: {
        const float k = s * 0.50f;
        ln(cx, T, cx, T + k);
        ln(cx, B, cx, B - k);
        ln(L, cy, L + k, cy);
        ln(R, cy, R - k, cy);
        lnS(cx - s * 0.28f, cy - s * 0.28f, cx + s * 0.28f, cy - s * 0.28f);
        lnS(cx + s * 0.28f, cy - s * 0.28f, cx + s * 0.28f, cy + s * 0.28f);
        lnS(cx + s * 0.28f, cy + s * 0.28f, cx - s * 0.28f, cy + s * 0.28f);
        lnS(cx - s * 0.28f, cy + s * 0.28f, cx - s * 0.28f, cy - s * 0.28f);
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

    case Icon::Eyedropper: {
        ln(L + s * 0.10f, B - s * 0.10f, R - s * 0.28f, T + s * 0.28f);
        ln(L + s * 0.10f, B - s * 0.10f, L + s * 0.42f, B - s * 0.10f);
        ln(L + s * 0.10f, B - s * 0.10f, L + s * 0.10f, B - s * 0.42f);
        ln(R - s * 0.56f, T + s * 0.06f, R - s * 0.06f, T + s * 0.56f);
        canvas.FillCircle(R - s * 0.22f, T + s * 0.22f, s * 0.24f, rgb, alpha);
        break;
    }

    case Icon::Crosshair:
        canvas.StrokeCircle(cx, cy, s * 0.62f, rgb, sw, alpha);
        lnS(L, cy, cx - s * 0.26f, cy);
        lnS(cx + s * 0.26f, cy, R, cy);
        lnS(cx, T, cx, cy - s * 0.26f);
        lnS(cx, cy + s * 0.26f, cx, B);
        break;

    case Icon::Play: {
        const float pts[8] = {
            cx - s * 0.42f, cy - s * 0.62f,
            cx + s * 0.62f, cy,
            cx - s * 0.42f, cy + s * 0.62f,
            cx - s * 0.42f, cy - s * 0.62f
        };
        canvas.StrokeOrthoPath(pts, 4, 0.0f, rgb, sw, alpha);
        break;
    }

    case Icon::Pause: {
        const float xL = sn(cx - s * 0.34f);
        const float xR = sn(cx + s * 0.34f);
        canvas.Line(xL, T + s * 0.22f, xL, B - s * 0.22f, rgb, 1.8f, alpha);
        canvas.Line(xR, T + s * 0.22f, xR, B - s * 0.22f, rgb, 1.8f, alpha);
        break;
    }

    case Icon::Stop:
        canvas.FillRoundRect(D2D1::RectF(cx - s * 0.52f, cy - s * 0.52f, cx + s * 0.52f, cy + s * 0.52f), 0.5f, rgb, alpha);
        break;

    case Icon::Warning: {
        const float pts[8] = {
            cx, T + s * 0.08f,
            R - s * 0.06f, B - s * 0.08f,
            L + s * 0.06f, B - s * 0.08f,
            cx, T + s * 0.08f
        };
        canvas.StrokeOrthoPath(pts, 4, 0.0f, rgb, sw, alpha);
        lnS(cx, cy - s * 0.14f, cx, cy + s * 0.34f);
        canvas.FillRoundRect(D2D1::RectF(cx - 0.8f, cy + s * 0.52f, cx + 0.8f, cy + s * 0.68f), 0.0f, rgb, alpha);
        break;
    }

    case Icon::Lock: {
        rectS(L + s * 0.18f, cy - s * 0.08f, R - s * 0.18f, B, 1.0f);
        const float sr = s * 0.38f;
        const float shTop = cy - s * 0.58f;
        lnS(cx - sr, cy - s * 0.08f, cx - sr, shTop);
        lnS(cx - sr, shTop, cx + sr, shTop);
        lnS(cx + sr, shTop, cx + sr, cy - s * 0.08f);
        break;
    }

    case Icon::Folder: {
        const float tabR = cx - s * 0.08f;
        lnS(L, T + s * 0.18f, tabR, T + s * 0.18f);
        ln(tabR, T + s * 0.18f, tabR + s * 0.22f, T + s * 0.42f);
        lnS(tabR + s * 0.22f, T + s * 0.42f, R, T + s * 0.42f);
        lnS(R, T + s * 0.42f, R, B - s * 0.10f);
        lnS(R, B - s * 0.10f, L, B - s * 0.10f);
        lnS(L, B - s * 0.10f, L, T + s * 0.18f);
        break;
    }

    case Icon::CategoryTrigger: {
        // Crisp hollow geometric lightning bolt
        const float pts[14] = {
            cx + s * 0.16f, T,
            cx - s * 0.44f, cy + s * 0.06f,
            cx + s * 0.02f, cy + s * 0.06f,
            cx - s * 0.16f, B,
            cx + s * 0.44f, cy - s * 0.06f,
            cx - s * 0.02f, cy - s * 0.06f,
            cx + s * 0.16f, T
        };
        canvas.StrokeOrthoPath(pts, 7, 0.0f, rgb, sw, alpha);
        break;
    }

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

    case Icon::CategoryAction: {
        // Right-pointing stepped arrow
        lnS(L, cy, R - s * 0.12f, cy);
        ln(cx + s * 0.12f, cy - s * 0.48f, R - s * 0.06f, cy);
        ln(R - s * 0.06f, cy, cx + s * 0.12f, cy + s * 0.48f);
        break;
    }

    case Icon::CategorySystem: {
        // Terminal frame with >_
        rectS(L, T + s * 0.12f, R, B - s * 0.12f, 1.0f);
        ln(L + s * 0.30f, cy - s * 0.24f, L + s * 0.68f, cy);
        ln(L + s * 0.68f, cy, L + s * 0.30f, cy + s * 0.24f);
        lnS(cx + s * 0.04f, cy + s * 0.24f, R - s * 0.30f, cy + s * 0.24f);
        break;
    }

    case Icon::MaskGlyph: {
        // Swiss instrument angular mask emblem: symmetrical hexagonal visor
        const float pts[14] = {
            L, T + s * 0.30f,
            cx, T + s * 0.08f,
            R, T + s * 0.30f,
            R - s * 0.14f, B - s * 0.22f,
            cx, B,
            L + s * 0.14f, B - s * 0.22f,
            L, T + s * 0.30f
        };
        canvas.StrokeOrthoPath(pts, 7, 0.0f, rgb, sw, alpha);
        lnS(cx - s * 0.46f, cy - s * 0.06f, cx - s * 0.14f, cy - s * 0.06f);
        lnS(cx + s * 0.14f, cy - s * 0.06f, cx + s * 0.46f, cy - s * 0.06f);
        break;
    }
    }
}

} // namespace mask::ui
