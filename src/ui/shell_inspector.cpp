// Center canvas header strip (28px) and right collapsible Inspector pane
// (310px expanded <-> 32px collapsed rail) with pinned run-state footer.

#include "shell_internal.hpp"
#include "ui/inspector_view.hpp"

#include <cstdio>

namespace mask::ui {

namespace {

void DrawToolbarButton(ViewCtx& ctx, float& rightX, float cy, const wchar_t* label, Icon icon,
                       const Cmd& cmd, bool enabled, bool active) noexcept {
    const MonoPalette& pal = ctx.pal;
    GpuCanvas& canvas = ctx.canvas;

    const float textW = canvas.MeasureTextEx(label, GpuCanvas::UiFont::MonoSmall);
    const float btnW = textW + (icon != Icon::None ? 24.0f : 14.0f);
    const D2D1_RECT_F r = D2D1::RectF(rightX - btnW, cy - shell::kCanvasBtnH * 0.5f,
                                      rightX, cy + shell::kCanvasBtnH * 0.5f);
    const bool hover = enabled && ctx.frame.IsHovered(cmd);
    const bool press = enabled && ctx.frame.IsPressed(cmd);

    if (active || press) {
        canvas.FillRoundRect(r, metrics::kRadiusControl, pal.accentFill);
        shell::StrokeBorder(canvas, r, metrics::kRadiusControl, pal.inkPrimary);
    } else if (hover) {
        canvas.FillRoundRect(r, metrics::kRadiusControl, pal.surfaceElevated);
        shell::StrokeBorder(canvas, r, metrics::kRadiusControl, pal.borderHover);
    } else {
        shell::StrokeBorder(canvas, r, metrics::kRadiusControl, enabled ? pal.borderSubtle : pal.gridMajor);
    }

    const uint32_t fg = (active || press)
        ? pal.accentInk
        : (!enabled ? pal.inkMuted : (hover ? pal.inkPrimary : pal.inkSecondary));

    float tx = r.left + 6.0f;
    if (icon != Icon::None) {
        DrawIcon(canvas, icon, D2D1::RectF(tx, cy - 5.0f, tx + 10.0f, cy + 5.0f), fg);
        tx += 13.0f;
    }
    canvas.TextEx(label, GpuCanvas::UiFont::MonoSmall,
                  D2D1::RectF(tx, r.top, r.right - 5.0f, r.bottom),
                  fg, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    if (enabled) {
        ctx.hits.PushClick(r, cmd);
    }
    rightX = r.left - 4.0f;
}

void DrawInspectorFooter(ViewCtx& ctx, const D2D1_RECT_F& footer, float alpha) noexcept {
    const MonoPalette& pal = ctx.pal;
    GpuCanvas& canvas = ctx.canvas;

    canvas.FillRoundRect(footer, 0.0f, pal.panelBg, alpha);
    shell::HLine(canvas, footer.left + 1.0f, footer.right, footer.top, pal.borderSubtle, alpha);

    const float padX = 12.0f;
    const float lineH = 16.0f;
    const float startY = footer.top + (shell::RectH(footer) - lineH * 3.0f) * 0.5f;

    const wchar_t* runStatus = L"READY";
    uint32_t runColor = pal.inkSecondary;
    if (ctx.frame.runState == RunState::Running) {
        runStatus = ctx.frame.activeInstances > 0U ? L"EXECUTING" : L"WAITING FOR TRIGGER";
        runColor = pal.inkPrimary;
    } else if (ctx.frame.runState == RunState::Paused) {
        runStatus = L"PAUSED";
        runColor = pal.inkPrimary;
    }

    const std::wstring line1 = std::wstring(L"RUN STATE: ") + runStatus;
    const std::wstring line2 = L"TRIGGERS ACTIVATED: " + shell::FormatCommaU64(ctx.frame.triggersActivated);
    wchar_t line3[48];
    std::swprintf(line3, sizeof(line3) / sizeof(line3[0]), L"ACTIVE PROFILE: BANK %02d",
                  std::clamp(ctx.frame.bankIndex, 0, 2) + 1);

    canvas.TextEx(line1.c_str(), GpuCanvas::UiFont::MonoSmall,
                  D2D1::RectF(footer.left + padX, startY, footer.right - padX, startY + lineH),
                  runColor, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    canvas.TextEx(line2.c_str(), GpuCanvas::UiFont::MonoSmall,
                  D2D1::RectF(footer.left + padX, startY + lineH, footer.right - padX, startY + lineH * 2.0f),
                  pal.inkSecondary, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    canvas.TextEx(line3, GpuCanvas::UiFont::MonoSmall,
                  D2D1::RectF(footer.left + padX, startY + lineH * 2.0f, footer.right - padX, startY + lineH * 3.0f),
                  pal.inkMuted, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
}

void DrawInspectorExpanded(ViewCtx& ctx, ShellState& state, const D2D1_RECT_F& panel, float alpha) noexcept {
    const MonoPalette& pal = ctx.pal;
    GpuCanvas& canvas = ctx.canvas;
    const bool allowHits = (!state.rightCollapsed && alpha > 0.35f);

    // Header (32px)
    const D2D1_RECT_F header = D2D1::RectF(panel.left + 1.0f, panel.top, panel.right, panel.top + metrics::kPanelHeaderH);
    const Cmd collapseCmd{CmdKind::ToggleInspector};
    const D2D1_RECT_F collapseRect = D2D1::RectF(header.left + 6.0f, header.top + 5.0f, header.left + 28.0f, header.bottom - 5.0f);
    const bool collapseHover = allowHits && ctx.frame.IsHovered(collapseCmd);
    if (collapseHover) {
        canvas.FillRoundRect(collapseRect, metrics::kRadiusControl, pal.surfaceElevated, alpha);
    }
    DrawIcon(canvas, Icon::ChevronRight, shell::Inset(collapseRect, 4.0f, 4.0f),
             collapseHover ? pal.inkPrimary : pal.inkSecondary, alpha);
    if (allowHits) {
        ctx.hits.PushClick(collapseRect, collapseCmd);
    }

    const std::wstring title = InspectorTitle(ctx.frame);
    canvas.TextEx(title.c_str(), GpuCanvas::UiFont::Header,
                  D2D1::RectF(collapseRect.right + 6.0f, header.top, header.right - 10.0f, header.bottom),
                  pal.inkSecondary, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                  alpha, metrics::kHeaderLetterSpacingEm);
    shell::HLine(canvas, panel.left + 1.0f, panel.right, header.bottom - 1.0f, pal.borderSubtle, alpha);

    // Pinned 3-line footer (64px)
    const D2D1_RECT_F footer = D2D1::RectF(panel.left, panel.bottom - metrics::kInspectorFooterH, panel.right, panel.bottom);
    DrawInspectorFooter(ctx, footer, alpha);

    // Clipped scrollable body
    const D2D1_RECT_F bodyRect = D2D1::RectF(panel.left + 1.0f, header.bottom, panel.right, footer.top);
    if (allowHits && shell::RectW(bodyRect) >= 140.0f && shell::RectH(bodyRect) > 0.0f) {
        canvas.PushClip(bodyRect);
        state.inspectorContentH = RenderInspectorBody(ctx, bodyRect);

        const float bodyH = shell::RectH(bodyRect);
        if (state.inspectorContentH > bodyH + 1.0f && bodyH > 20.0f) {
            const float maxScroll = state.inspectorContentH - bodyH;
            const float clampedScroll = std::clamp(ctx.frame.inspectorScroll, 0.0f, maxScroll);
            const float thumbH = std::max(24.0f, bodyH * (bodyH / state.inspectorContentH));
            const float thumbY = bodyRect.top + (bodyH - thumbH) * (clampedScroll / maxScroll);
            canvas.FillRoundRect(D2D1::RectF(bodyRect.right - 3.0f, thumbY, bodyRect.right - 1.0f, thumbY + thumbH),
                                 1.0f, pal.borderHover, alpha * 0.85f);
        }
        canvas.PopClip();
    }
}

void DrawInspectorRail(ViewCtx& ctx, const ShellState& state, const D2D1_RECT_F& panel, float alpha) noexcept {
    const MonoPalette& pal = ctx.pal;
    GpuCanvas& canvas = ctx.canvas;
    const bool allowHits = (state.rightCollapsed && alpha > 0.35f);
    const float cx = (panel.left + 1.0f + panel.right) * 0.5f;

    const Cmd expandCmd{CmdKind::ToggleInspector};
    const D2D1_RECT_F expRect = D2D1::RectF(cx - 12.0f, panel.top + 4.0f, cx + 12.0f, panel.top + 28.0f);
    const bool expHover = allowHits && ctx.frame.IsHovered(expandCmd);
    if (expHover) {
        canvas.FillRoundRect(expRect, metrics::kRadiusControl, pal.surfaceElevated, alpha);
    }
    DrawIcon(canvas, Icon::ChevronLeft, shell::Inset(expRect, 5.0f, 5.0f),
             expHover ? pal.inkPrimary : pal.inkSecondary, alpha);
    if (allowHits) {
        ctx.hits.PushClick(expRect, expandCmd);
    }
    shell::HLine(canvas, panel.left + 5.0f, panel.right - 4.0f, panel.top + metrics::kPanelHeaderH - 1.0f, pal.borderSubtle, alpha);

    const float labelTop = panel.top + metrics::kPanelHeaderH + 18.0f;
    const float labelBot = panel.bottom - 18.0f;
    if (labelBot - labelTop > 64.0f) {
        const float midY = (labelTop + labelBot) * 0.5f;
        const float span = std::max(110.0f, labelBot - labelTop);
        canvas.SetTransform(D2D1::Matrix3x2F::Rotation(-90.0f, D2D1::Point2F(cx, midY)));
        canvas.TextEx(L"INSPECTOR", GpuCanvas::UiFont::Header,
                      D2D1::RectF(cx - span * 0.5f, midY - 12.0f, cx + span * 0.5f, midY + 12.0f),
                      pal.inkSecondary, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                      alpha, metrics::kHeaderLetterSpacingEm);
        canvas.ResetTransform();
    }
}

} // namespace

void RenderCanvasHeader(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept {
    const D2D1_RECT_F& hdr = layout.canvasHeader;
    if (!shell::IsNonEmpty(hdr)) {
        return;
    }
    const MonoPalette& pal = ctx.pal;
    GpuCanvas& canvas = ctx.canvas;

    canvas.FillRoundRect(hdr, 0.0f, pal.panelBg);
    shell::HLine(canvas, hdr.left, hdr.right, hdr.bottom - 1.0f, pal.borderSubtle);
    ctx.hits.PushPassive(hdr);

    canvas.PushClip(hdr);

    const float cy = (hdr.top + hdr.bottom - 1.0f) * 0.5f;
    float rightX = hdr.right - 8.0f;
    const bool zenActive = (state.leftCollapsed && state.rightCollapsed);

    DrawToolbarButton(ctx, rightX, cy, L"ZEN MODE", Icon::Zen, Cmd{CmdKind::ZenMode}, true, zenActive);
    DrawToolbarButton(ctx, rightX, cy, L"REDO", Icon::Redo, Cmd{CmdKind::Redo}, state.canRedo, false);
    DrawToolbarButton(ctx, rightX, cy, L"UNDO", Icon::Undo, Cmd{CmdKind::Undo}, state.canUndo, false);
    DrawToolbarButton(ctx, rightX, cy, L"AUTO-LAYOUT", Icon::Layout, Cmd{CmdKind::AutoLayout}, true, false);
    DrawToolbarButton(ctx, rightX, cy, L"FIT VIEW (F)", Icon::Fit, Cmd{CmdKind::FitView}, true, false);

    const float titleRight = rightX - 10.0f;
    if (titleRight - (hdr.left + 10.0f) > 120.0f) {
        canvas.TextEx(L"GRAPH CANVAS // WORKSPACE", GpuCanvas::UiFont::Header,
                      D2D1::RectF(hdr.left + 10.0f, hdr.top, titleRight, hdr.bottom - 1.0f),
                      pal.inkSecondary, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                      1.0f, metrics::kHeaderLetterSpacingEm);
    }

    canvas.PopClip();
}

void RenderInspectorPane(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept {
    const D2D1_RECT_F& panel = layout.rightPanel;
    const MonoPalette& pal = ctx.pal;
    GpuCanvas& canvas = ctx.canvas;

    canvas.FillRoundRect(panel, 0.0f, pal.panelBg);
    ctx.hits.PushPassive(panel);

    canvas.PushClip(panel);
    if (layout.rightContentAlpha > 0.01f) {
        DrawInspectorExpanded(ctx, state, panel, layout.rightContentAlpha);
    }
    if (layout.rightRailAlpha > 0.01f) {
        DrawInspectorRail(ctx, state, panel, layout.rightRailAlpha);
    }
    canvas.PopClip();

    shell::VLine(canvas, panel.left, panel.top, panel.bottom, pal.borderSubtle);

    if (!state.rightCollapsed) {
        shell::PushDividerHit(ctx.hits, layout.rightDivider, 2);
    }
}

} // namespace mask::ui
