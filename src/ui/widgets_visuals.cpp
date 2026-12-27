// Monochrome visualizations and Single Color Island widgets.
// Owner: UI-foundation specialist.
//
// Owns ColorSwatch, ColorLoupe (the only true-RGB island in the app), PulseWave, and TimingBar.

#include "widgets_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace mask::ui {

void ColorSwatch(ViewCtx& ctx, const D2D1_RECT_F& r, uint32_t rgb) noexcept {
    if (!widgets_detail::IsValidRect(r)) {
        return;
    }
    ctx.canvas.FillRoundRect(r, 0.0f, rgb & 0x00FFFFFFU, 1.0f);
    widgets_detail::DrawCrispRectStroke(ctx.canvas, r, 0.0f, ctx.pal.inkPrimary, 1.0f);
}

void ColorLoupe(ViewCtx& ctx, const D2D1_RECT_F& r, const LoupeSample& sample, uint32_t targetRgb,
                int sampleRadius) noexcept {
    if (!widgets_detail::IsValidRect(r)) {
        return;
    }
    const float w = r.right - r.left;
    const float h = r.bottom - r.top;
    const bool fullLayout = (w >= 164.0f && h >= 72.0f);

    const float loupeSide = fullLayout ? std::min(h, 96.0f) : std::min(w, h);
    const D2D1_RECT_F gridR = fullLayout
        ? D2D1::RectF(r.left, r.top, r.left + loupeSide, r.top + loupeSide)
        : r;

    // 15x15 true-RGB Single Color Island
    ctx.canvas.FillRoundRect(gridR, 0.0f, ctx.pal.recessBg, 1.0f);
    const D2D1_RECT_F inner = widgets_detail::PadRect(gridR, 1.0f, 1.0f);

    if (sample.valid && widgets_detail::IsValidRect(inner)) {
        ctx.canvas.DrawPixelGridBitmap(inner, sample.pixels.data(), 15, 15, 0.0f, 1.0f);

        const float cellW = (inner.right - inner.left) / 15.0f;
        const float cellH = (inner.bottom - inner.top) / 15.0f;

        if (cellW >= 3.5f) {
            for (int g = 1; g < 15; ++g) {
                const float gx = inner.left + static_cast<float>(g) * cellW;
                const float gy = inner.top + static_cast<float>(g) * cellH;
                ctx.canvas.Line(gx, inner.top, gx, inner.bottom, 0x000000U, 1.0f, 0.20f);
                ctx.canvas.Line(inner.left, gy, inner.right, gy, 0x000000U, 1.0f, 0.20f);
            }
        }

        const int half = 7;
        const int sr = std::clamp(sampleRadius, 0, half);
        if (sr > 0 && cellW >= 2.5f) {
            const D2D1_RECT_F roiR = D2D1::RectF(
                inner.left + static_cast<float>(half - sr) * cellW,
                inner.top + static_cast<float>(half - sr) * cellH,
                inner.left + static_cast<float>(half + sr + 1) * cellW,
                inner.top + static_cast<float>(half + sr + 1) * cellH);
            widgets_detail::DrawCrispRectStroke(ctx.canvas, roiR, 0.0f, ctx.pal.inkPrimary, 0.85f);
        }

        // Crisp center crosshair + cell frame
        const D2D1_RECT_F cCell = D2D1::RectF(
            inner.left + static_cast<float>(half) * cellW,
            inner.top + static_cast<float>(half) * cellH,
            inner.left + static_cast<float>(half + 1) * cellW,
            inner.top + static_cast<float>(half + 1) * cellH);
        const float ccx = (cCell.left + cCell.right) * 0.5f;
        const float ccy = (cCell.top + cCell.bottom) * 0.5f;
        const float chLen = std::max(3.0f, std::min(cellW, cellH) * 0.9f);
        ctx.canvas.Line(ccx - chLen, ccy, cCell.left - 1.0f, ccy, 0xFFFFFFU, 1.0f, 0.90f);
        ctx.canvas.Line(cCell.right + 1.0f, ccy, ccx + chLen, ccy, 0xFFFFFFU, 1.0f, 0.90f);
        ctx.canvas.Line(ccx, ccy - chLen, ccx, cCell.top - 1.0f, 0xFFFFFFU, 1.0f, 0.90f);
        ctx.canvas.Line(ccx, cCell.bottom + 1.0f, ccx, ccy + chLen, 0xFFFFFFU, 1.0f, 0.90f);
        widgets_detail::DrawCrispRectStroke(ctx.canvas, cCell, 0.0f, 0xFFFFFFU, 1.0f);
    } else if (fullLayout) {
        ctx.canvas.TextEx(L"NO SAMPLE", GpuCanvas::UiFont::MonoSmall, inner, ctx.pal.inkMuted,
                          DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }

    widgets_detail::DrawCrispRectStroke(ctx.canvas, gridR, 0.0f, ctx.pal.inkPrimary, 1.0f);

    if (!fullLayout) {
        return;
    }

    const float colL = gridR.right + 10.0f;
    const float colR = r.right;
    if (colR <= colL + 20.0f) {
        return;
    }

    auto drawColorEntry = [&](float y, const wchar_t* title, uint32_t rgb, bool valid) noexcept {
        ctx.canvas.TextEx(title, GpuCanvas::UiFont::Header,
                          D2D1::RectF(colL, y, colR, y + 12.0f), ctx.pal.inkSecondary,
                          DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                          1.0f, metrics::kHeaderLetterSpacingEm);
        const D2D1_RECT_F swR = D2D1::RectF(colL, y + 14.0f, colL + 16.0f, y + 30.0f);
        if (valid) {
            ColorSwatch(ctx, swR, rgb);
            wchar_t hex[16];
            std::swprintf(hex, 16, L"#%06X", rgb & 0x00FFFFFFU);
            ctx.canvas.TextEx(hex, GpuCanvas::UiFont::Mono,
                              D2D1::RectF(swR.right + 6.0f, y + 14.0f, colR, y + 30.0f),
                              ctx.pal.inkPrimary);
        } else {
            ctx.canvas.FillRoundRect(swR, 0.0f, ctx.pal.recessBg, 1.0f);
            widgets_detail::DrawCrispRectStroke(ctx.canvas, swR, 0.0f, ctx.pal.borderSubtle, 1.0f);
            ctx.canvas.TextEx(L"--", GpuCanvas::UiFont::Mono,
                              D2D1::RectF(swR.right + 6.0f, y + 14.0f, colR, y + 30.0f),
                              ctx.pal.inkMuted);
        }
    };

    drawColorEntry(r.top, L"SEEING NOW", sample.centerRgb, sample.valid);
    drawColorEntry(r.top + 36.0f, L"TARGET COLOR", targetRgb, true);

    const float badgeY = r.top + 72.0f;
    if (badgeY + 18.0f <= r.bottom + 2.0f) {
        const D2D1_RECT_F badgeR = D2D1::RectF(colL, badgeY, std::min(colR, colL + 84.0f), badgeY + 18.0f);
        if (sample.valid && sample.matched) {
            ctx.canvas.FillRoundRect(badgeR, metrics::kRadiusControl, ctx.pal.accentFill, 1.0f);
            ctx.canvas.TextEx(L"MATCH", GpuCanvas::UiFont::MonoBold, badgeR, ctx.pal.accentInk,
                              DWRITE_TEXT_ALIGNMENT_CENTER);
        } else {
            ctx.canvas.FillRoundRect(badgeR, metrics::kRadiusControl, ctx.pal.surfaceElevated, 1.0f);
            widgets_detail::DrawCrispRectStroke(ctx.canvas, badgeR, metrics::kRadiusControl,
                                                sample.valid ? ctx.pal.borderHover : ctx.pal.borderSubtle, 1.0f);
            ctx.canvas.TextEx(sample.valid ? L"NO MATCH" : L"IDLE", GpuCanvas::UiFont::MonoSmall, badgeR,
                              sample.valid ? ctx.pal.inkSecondary : ctx.pal.inkMuted,
                              DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    }
}

void PulseWave(GpuCanvas& canvas, const MonoPalette& pal, const D2D1_RECT_F& r,
               double holdMs, double releaseMs, float alpha) noexcept {
    if (!widgets_detail::IsValidRect(r) || alpha <= 0.002f) {
        return;
    }
    canvas.FillRoundRect(r, metrics::kRadiusControl, pal.recessBg, alpha);
    widgets_detail::DrawCrispRectStroke(canvas, r, metrics::kRadiusControl, pal.borderSubtle, alpha);

    const float padX = 6.0f;
    const float padY = 5.0f;
    const float pL = r.left + padX;
    const float pR = r.right - padX;
    const float pT = r.top + padY;
    const float pB = r.bottom - padY;
    if (pR <= pL + 4.0f || pB <= pT + 3.0f) {
        return;
    }

    const float snapB = canvas.SnapCoord(pB);
    const float snapT = canvas.SnapCoord(pT);
    canvas.Line(pL, snapB, pR, snapB, pal.borderSubtle, 1.0f, alpha * 0.7f);

    const double h = std::max(0.0, holdMs);
    const double rel = std::max(0.0, releaseMs);
    const double period = h + rel;
    const float duty = (period > 0.0001)
        ? std::clamp(static_cast<float>(h / period), 0.06f, 0.94f)
        : 0.50f;

    constexpr int kCycles = 3;
    const float cycW = (pR - pL) / static_cast<float>(kCycles);

    // Subtle solid crest fill showing active hold duration relative to release gap.
    for (int i = 0; i < kCycles; ++i) {
        const float x0 = pL + static_cast<float>(i) * cycW;
        const float x1 = x0 + cycW * duty;
        canvas.FillRoundRect(D2D1::RectF(x0, snapT, x1, snapB), 0.0f, pal.inkMuted, alpha * 0.28f);
    }

    // Crisp orthogonal square wave path (up to 3 cycles * 4 corners + 2 endpoints = 14 pts).
    float pts[32]{};
    int n = 0;
    auto pushPt = [&](float x, float y) noexcept {
        if (n < 16) {
            pts[n * 2] = x;
            pts[n * 2 + 1] = y;
            ++n;
        }
    };

    pushPt(canvas.SnapCoord(pL), snapB);
    for (int i = 0; i < kCycles; ++i) {
        const float x0 = canvas.SnapCoord(pL + static_cast<float>(i) * cycW);
        const float x1 = canvas.SnapCoord(pL + static_cast<float>(i) * cycW + cycW * duty);
        const float x2 = canvas.SnapCoord(pL + static_cast<float>(i + 1) * cycW);
        pushPt(x0, snapT);
        pushPt(x1, snapT);
        pushPt(x1, snapB);
        pushPt(x2, snapB);
    }
    canvas.StrokeOrthoPath(pts, n, 0.0f, pal.inkPrimary, 1.25f, alpha);
}

void TimingBar(GpuCanvas& canvas, const MonoPalette& pal, const D2D1_RECT_F& r,
               double ms, float alpha) noexcept {
    if (!widgets_detail::IsValidRect(r) || alpha <= 0.002f) {
        return;
    }
    canvas.FillRoundRect(r, metrics::kRadiusControl, pal.recessBg, alpha);
    widgets_detail::DrawCrispRectStroke(canvas, r, metrics::kRadiusControl, pal.borderSubtle, alpha);

    const float padX = 6.0f;
    const float pL = r.left + padX;
    const float pR = r.right - padX;
    const float pW = pR - pL;
    if (pW <= 6.0f) {
        return;
    }
    const float cy = (r.top + r.bottom) * 0.5f;
    const float barH = std::min(6.0f, std::max(3.0f, (r.bottom - r.top) * 0.28f));

    // Logarithmic scale: 0.1 ms (-1) .. 10,000 ms (4)
    constexpr double kLogMin = -1.0;
    constexpr double kLogMax = 4.0;
    const double clampedMs = std::clamp(ms, 0.1, 10000.0);
    const float norm = static_cast<float>((std::log10(clampedMs) - kLogMin) / (kLogMax - kLogMin));

    // Decade tick marks (1 ms, 10 ms, 100 ms, 1 s)
    for (int d = 0; d <= 3; ++d) {
        const float tx = canvas.SnapCoord(pL + pW * static_cast<float>((static_cast<double>(d) - kLogMin) / (kLogMax - kLogMin)));
        canvas.Line(tx, r.top + 3.0f, tx, r.bottom - 3.0f, pal.borderSubtle, 1.0f, alpha * 0.85f);
    }

    const D2D1_RECT_F track = D2D1::RectF(pL, cy - barH * 0.5f, pR, cy + barH * 0.5f);
    canvas.FillRoundRect(track, 0.0f, pal.borderSubtle, alpha * 0.45f);

    const float fillW = std::max(2.0f, pW * std::clamp(norm, 0.0f, 1.0f));
    const D2D1_RECT_F fillR = D2D1::RectF(pL, cy - barH * 0.5f, pL + fillW, cy + barH * 0.5f);
    canvas.FillRoundRect(fillR, 0.0f, pal.inkPrimary, alpha);

    const float capX = canvas.SnapCoord(fillR.right);
    canvas.Line(capX, cy - barH * 0.9f, capX, cy + barH * 0.9f, pal.inkPrimary, 1.0f, alpha);
}

} // namespace mask::ui
