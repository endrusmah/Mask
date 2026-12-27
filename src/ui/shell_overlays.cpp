// Shell overlays: File menu popover, monochrome bottom-center toast banner,
// Settings modal, and top-most dropdown popover.

#include "shell_internal.hpp"
#include "ui/inspector_view.hpp"

namespace mask::ui {

namespace {

void DrawFileMenuPopover(ViewCtx& ctx, const ShellLayout& layout) noexcept {
    const MonoPalette& pal = ctx.pal;
    GpuCanvas& canvas = ctx.canvas;

    // Full-window backdrop hit closes the menu when clicking anywhere outside.
    ctx.hits.PushClick(D2D1::RectF(0.0f, 0.0f, ctx.frame.windowW, ctx.frame.windowH),
                       Cmd{CmdKind::ModalBackdrop}, HitCursor::Arrow);

    const shell::TopBarAnchors anchors = shell::ComputeTopBarAnchors(canvas, layout.topBar);
    const float menuH = shell::kFileMenuPadY * 2.0f + shell::kFileMenuRowH * 2.0f;
    float menuL = anchors.fileBtn.left;
    if (menuL + shell::kFileMenuW > ctx.frame.windowW - 8.0f) {
        menuL = std::max(8.0f, ctx.frame.windowW - 8.0f - shell::kFileMenuW);
    }
    const D2D1_RECT_F box = D2D1::RectF(
        menuL,
        layout.topBar.bottom + 2.0f,
        menuL + shell::kFileMenuW,
        layout.topBar.bottom + 2.0f + menuH);

    canvas.FillRoundRect(box, metrics::kRadiusControl, pal.surfaceElevated);
    shell::StrokeBorder(canvas, box, metrics::kRadiusControl, pal.borderHover);
    ctx.hits.PushPassive(box);

    struct MenuItem {
        const wchar_t* label;
        Icon           icon;
        CmdKind        cmd;
    };
    static constexpr MenuItem kItems[2]{
        {L"Import JSON...", Icon::Folder, CmdKind::ImportJson},
        {L"Export JSON...", Icon::File,   CmdKind::ExportJson},
    };

    for (size_t i = 0; i < 2U; ++i) {
        const float top = box.top + shell::kFileMenuPadY + static_cast<float>(i) * shell::kFileMenuRowH;
        const D2D1_RECT_F row = D2D1::RectF(box.left + 2.0f, top, box.right - 2.0f, top + shell::kFileMenuRowH);
        const Cmd cmd{kItems[i].cmd};
        const bool hover = ctx.frame.IsHovered(cmd);
        const bool press = ctx.frame.IsPressed(cmd);

        if (hover || press) {
            canvas.FillRoundRect(row, metrics::kRadiusControl, pal.accentFill);
        }
        const uint32_t fg = (hover || press) ? pal.accentInk : pal.inkPrimary;
        const float cy = (row.top + row.bottom) * 0.5f;
        DrawIcon(canvas, kItems[i].icon, D2D1::RectF(row.left + 9.0f, cy - 6.0f, row.left + 21.0f, cy + 6.0f), fg);
        canvas.TextEx(kItems[i].label, GpuCanvas::UiFont::Mono,
                      D2D1::RectF(row.left + 28.0f, row.top, row.right - 8.0f, row.bottom),
                      fg, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        ctx.hits.PushClick(row, cmd);
    }
}

void DrawToastBanner(ViewCtx& ctx, const ShellLayout& layout) noexcept {
    const UiFrame& frame = ctx.frame;
    const float alpha = std::clamp(frame.toastAlpha, 0.0f, 1.0f);
    const D2D1_RECT_F& body = layout.canvasBody;
    const float maxW = std::max(80.0f, shell::RectW(body) - 32.0f);

    const float measured = ctx.canvas.MeasureTextEx(frame.toast.c_str(), GpuCanvas::UiFont::MonoBold);
    const float boxW = std::clamp(measured + 28.0f, 120.0f, maxW);
    const float boxH = 30.0f;
    const float cx = (body.left + body.right) * 0.5f;
    const float bot = body.bottom - 18.0f;
    const D2D1_RECT_F box = D2D1::RectF(cx - boxW * 0.5f, bot - boxH, cx + boxW * 0.5f, bot);

    ctx.canvas.FillRoundRect(box, metrics::kRadiusControl, ctx.pal.panelBg, alpha);
    shell::StrokeBorder(ctx.canvas, box, metrics::kRadiusControl, ctx.pal.inkPrimary, 1.0f, alpha);
    ctx.canvas.FillRoundRect(D2D1::RectF(box.left + 1.0f, box.top + 1.0f, box.left + 4.0f, box.bottom - 1.0f),
                             0.0f, ctx.pal.accentFill, alpha);
    ctx.canvas.TextEx(frame.toast.c_str(), GpuCanvas::UiFont::MonoBold,
                      D2D1::RectF(box.left + 12.0f, box.top, box.right - 10.0f, box.bottom),
                      ctx.pal.inkPrimary, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
}

} // namespace

void RenderShellOverlays(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept {
    if (state.fileMenuOpen) {
        DrawFileMenuPopover(ctx, layout);
    }

    if (ctx.frame.toastAlpha > 0.01f && !ctx.frame.toast.empty()) {
        DrawToastBanner(ctx, layout);
    }

    if (ctx.frame.settingsOpen) {
        RenderSettingsModal(ctx);
    }

    // Dropdowns always render last so they sit above modals and popovers.
    DropdownPopover(ctx);
}

} // namespace mask::ui
