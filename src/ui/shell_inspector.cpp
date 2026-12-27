// Canvas toolbar above the graph, and the right collapsible inspector pane.

#include "shell_internal.hpp"
#include "graph/graph_compiler.hpp"
#include "graph/graph_document.hpp"
#include "ui/inspector_view.hpp"

namespace mask::ui {

namespace {

[[nodiscard]] std::wstring Counted(size_t n, const wchar_t* one, const wchar_t* many) {
    return std::to_wstring(n) + L" " + (n == 1U ? one : many);
}

void DrawInspectorExpanded(ViewCtx& ctx, ShellState& state, const D2D1_RECT_F& panel, float alpha) noexcept {
    const MonoPalette& pal = ctx.pal;
    GpuCanvas& canvas = ctx.canvas;
    const bool allowHits = !state.rightRail && alpha > 0.35f;
    const D2D1_RECT_F header = D2D1::RectF(panel.left + 1.0f, panel.top, panel.right, panel.top + metrics::kPanelHeaderH);
    const float cy = (header.top + header.bottom) * 0.5f;
    if (allowHits) {
        IconButton(ctx, D2D1::RectF(header.right - 36.0f, cy - 14.0f, header.right - 8.0f, cy + 14.0f), Icon::ChevronRight,
                   Cmd{CmdKind::ToggleInspector}, false, L"Hide this panel (])");
    }
    const std::wstring title = InspectorTitle(ctx.frame);
    canvas.TextEx(title.c_str(), GpuCanvas::UiFont::BodyStrong,
                  D2D1::RectF(header.left + shell::kPadX, header.top, header.right - 40.0f, header.bottom), pal.inkPrimary,
                  DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    shell::HLine(canvas, header.left, header.right, header.bottom - 1.0f, pal.borderSubtle, alpha);

    const D2D1_RECT_F body = D2D1::RectF(header.left, header.bottom, panel.right, panel.bottom);
    if (allowHits && shell::RectW(body) >= 140.0f && shell::RectH(body) > 0.0f) {
        canvas.PushClip(body);
        state.inspectorContentH = RenderInspectorBody(ctx, body);
        shell::ScrollThumb(canvas, pal, body, state.inspectorContentH, ctx.frame.inspectorScroll, alpha);
        canvas.PopClip();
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
    ctx.hits.PushPassive(hdr);
    canvas.PushClip(hdr);

    const float cy = std::floor((hdr.top + hdr.bottom) * 0.5f);
    const float top = cy - shell::kToolBtn * 0.5f;
    const float bot = cy + shell::kToolBtn * 0.5f;
    float r = hdr.right - 8.0f;
    const auto tool = [&](Icon icon, CmdKind kind, const wchar_t* tip, bool enabled = true, bool active = false) {
        const D2D1_RECT_F b = D2D1::RectF(r - shell::kToolBtn, top, r, bot);
        if (enabled) {
            IconButton(ctx, b, icon, Cmd{kind}, active, tip);
        } else {
            DrawIcon(canvas, icon, shell::Inset(b, 7.0f, 7.0f), pal.inkDisabled);
        }
        r = b.left - 4.0f;
    };
    const auto gap = [&] {
        shell::VLine(canvas, r - 4.0f, cy - 8.0f, cy + 8.0f, pal.borderSubtle);
        r -= 12.0f;
    };
    const bool hasNodes = ctx.frame.doc != nullptr && !ctx.frame.doc->Data().nodes.empty();
    tool(Icon::Zen, CmdKind::ZenMode, L"Hide or show both side panels (F11)", true, state.leftCollapsed && state.rightCollapsed);
    gap();
    tool(Icon::Fit, CmdKind::FitView, L"Show the whole flow (F)", hasNodes);
    tool(Icon::Layout, CmdKind::AutoLayout, L"Tidy up the layout (L)", hasNodes);
    gap();
    tool(Icon::Redo, CmdKind::Redo, L"Redo (Ctrl + Y)", state.canRedo);
    tool(Icon::Undo, CmdKind::Undo, L"Undo (Ctrl + Z)", state.canUndo);

    const D2D1_RECT_F add = D2D1::RectF(hdr.left + 8.0f, top, hdr.left + 8.0f + 100.0f, bot);
    Button(ctx, add, L"Add node", Cmd{CmdKind::QuickAddOpen}, ButtonStyle::Outline, false, Icon::Plus,
           L"Add a node (Shift + A, or right-click the canvas)");

    // What is on the canvas, and whether anything needs attention.
    if (hasNodes) {
        const auto& data = ctx.frame.doc->Data();
        size_t problems = 0U;
        if (ctx.frame.compile != nullptr) {
            for (const auto& d : ctx.frame.compile->diagnostics) {
                problems += d.severity != mask::graph::DiagSeverity::Info ? 1U : 0U;
            }
        }
        std::wstring text = Counted(data.nodes.size(), L"node", L"nodes") + L", " +
                            Counted(data.links.size(), L"connection", L"connections");
        float x = add.right + 12.0f;
        const bool fits = r - x > canvas.MeasureTextEx(text.c_str(), GpuCanvas::UiFont::Small) + 24.0f;
        if (problems > 0U && fits) {
            text = Counted(problems, L"thing to check", L"things to check");
            DrawIcon(canvas, Icon::Warning, D2D1::RectF(x, cy - 7.0f, x + 14.0f, cy + 7.0f), pal.inkPrimary);
            x += 20.0f;
        }
        if (fits) {
            canvas.TextEx(text.c_str(), GpuCanvas::UiFont::Small, D2D1::RectF(x, hdr.top, r, hdr.bottom),
                          problems > 0U ? pal.inkPrimary : pal.inkMuted);
        }
    }
    shell::HLine(canvas, hdr.left, hdr.right, hdr.bottom - 1.0f, pal.borderSubtle);
    canvas.PopClip();
}

void RenderInspectorPane(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept {
    const D2D1_RECT_F& panel = layout.rightPanel;
    GpuCanvas& canvas = ctx.canvas;
    canvas.FillRoundRect(panel, 0.0f, ctx.pal.panelBg);
    ctx.hits.PushPassive(panel);
    canvas.PushClip(panel);
    if (layout.rightContentAlpha > 0.01f) {
        DrawInspectorExpanded(ctx, state, panel, layout.rightContentAlpha);
    }
    if (state.rightRail && layout.rightRailAlpha > 0.35f) {
        const float cx = std::floor((panel.left + panel.right + 1.0f) * 0.5f);
        IconButton(ctx, D2D1::RectF(cx - 14.0f, panel.top + 6.0f, cx + 14.0f, panel.top + 34.0f), Icon::ChevronLeft,
                   Cmd{CmdKind::ToggleInspector}, false, L"Show settings for the selection (])");
        shell::HLine(canvas, panel.left, panel.right, panel.top + metrics::kPanelHeaderH - 1.0f, ctx.pal.borderSubtle, layout.rightRailAlpha);
    }
    canvas.PopClip();
    shell::VLine(canvas, panel.left, panel.top, panel.bottom, ctx.pal.borderSubtle);
    if (!state.rightRail) {
        shell::PushDividerHit(ctx.hits, layout.rightDivider, 2);
    }
}

} // namespace mask::ui
