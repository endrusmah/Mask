// Left collapsible Node Palette (240px expanded <-> 32px icon rail).
// Populated dynamically from mask::graph::AllNodeDescs() with live filtering,
// collapsible sections, drag/double-click spawn tiles, and pinned telemetry strip.

#include "shell_internal.hpp"
#include "graph/graph_document.hpp"

#include <cstdio>
#include <vector>

namespace mask::ui {

namespace {

constexpr mask::graph::NodeCategory kCategories[4]{
    mask::graph::NodeCategory::Trigger,
    mask::graph::NodeCategory::Logic,
    mask::graph::NodeCategory::Action,
    mask::graph::NodeCategory::System,
};

bool MatchesFilter(const mask::graph::NodeDesc& desc, const std::wstring& filter) {
    if (filter.empty()) {
        return true;
    }
    if (desc.paletteName != nullptr && shell::ContainsCaseInsensitive(desc.paletteName, filter)) {
        return true;
    }
    if (desc.blurb != nullptr && shell::ContainsCaseInsensitive(desc.blurb, filter)) {
        return true;
    }
    if (shell::ContainsCaseInsensitive(mask::graph::CategoryLabel(desc.category), filter)) {
        return true;
    }
    const std::wstring typeKeyW = shell::WidenAscii(desc.typeKey);
    return shell::ContainsCaseInsensitive(typeKeyW, filter);
}

void DrawPaletteTelemetry(ViewCtx& ctx, const ShellState& state, const D2D1_RECT_F& footer,
                          float alpha, bool allowHits) noexcept {
    const MonoPalette& pal = ctx.pal;
    GpuCanvas& canvas = ctx.canvas;

    canvas.FillRoundRect(footer, 0.0f, pal.panelBg, alpha);
    shell::HLine(canvas, footer.left, footer.right, footer.top, pal.borderSubtle, alpha);

    const float row1Top = footer.top + 2.0f;
    const float row1Bot = footer.top + 19.0f;
    const float row2Top = footer.top + 19.0f;
    const float row2Bot = footer.bottom - 2.0f;

    wchar_t zoomBuf[32];
    std::swprintf(zoomBuf, sizeof(zoomBuf) / sizeof(zoomBuf[0]), L"ZOOM: %d%%", state.zoomPct);
    canvas.TextEx(zoomBuf, GpuCanvas::UiFont::MonoSmall,
                  D2D1::RectF(footer.left + 8.0f, row1Top, footer.left + 86.0f, row1Bot),
                  pal.inkSecondary, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

    const Cmd snapCmd{CmdKind::ToggleGridSnap};
    const bool snapHover = allowHits && ctx.frame.IsHovered(snapCmd);
    const wchar_t* snapText = state.gridSnap ? L"GRID: SNAP ON" : L"GRID: SNAP OFF";
    const float snapW = std::max(84.0f, canvas.MeasureTextEx(snapText, GpuCanvas::UiFont::MonoSmall) + 8.0f);
    const D2D1_RECT_F snapRect = D2D1::RectF(
        std::max(footer.left + 84.0f, footer.right - 8.0f - snapW),
        row1Top,
        footer.right - 6.0f,
        row1Bot);
    if (snapHover) {
        canvas.FillRoundRect(snapRect, metrics::kRadiusControl, pal.surfaceElevated, alpha);
    }
    canvas.TextEx(snapText, GpuCanvas::UiFont::MonoSmall, snapRect,
                  state.gridSnap ? pal.inkPrimary : pal.inkMuted,
                  DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    if (allowHits && shell::IsNonEmpty(snapRect)) {
        ctx.hits.PushClick(snapRect, snapCmd);
    }

    size_t nodeCount = 0U;
    size_t linkCount = 0U;
    if (ctx.frame.doc != nullptr) {
        nodeCount = ctx.frame.doc->Data().nodes.size();
        linkCount = ctx.frame.doc->Data().links.size();
    }
    wchar_t countBuf[64];
    std::swprintf(countBuf, sizeof(countBuf) / sizeof(countBuf[0]), L"NODES: %zu / LINKS: %zu", nodeCount, linkCount);
    canvas.TextEx(countBuf, GpuCanvas::UiFont::MonoSmall,
                  D2D1::RectF(footer.left + 8.0f, row2Top, footer.right - 8.0f, row2Bot),
                  pal.inkMuted, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
}

void DrawPaletteExpanded(ViewCtx& ctx, ShellState& state, const D2D1_RECT_F& panel, float alpha) noexcept {
    const MonoPalette& pal = ctx.pal;
    GpuCanvas& canvas = ctx.canvas;
    const bool allowHits = (!state.leftCollapsed && alpha > 0.35f);

    // Header (32px)
    const D2D1_RECT_F header = D2D1::RectF(panel.left, panel.top, panel.right - 1.0f, panel.top + metrics::kPanelHeaderH);
    canvas.TextEx(L"NODE PALETTE", GpuCanvas::UiFont::Header,
                  D2D1::RectF(header.left + 10.0f, header.top, header.right - 34.0f, header.bottom),
                  pal.inkSecondary, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                  alpha, metrics::kHeaderLetterSpacingEm);

    const Cmd collapseCmd{CmdKind::TogglePalette};
    const D2D1_RECT_F collapseRect = D2D1::RectF(header.right - 27.0f, header.top + 5.0f, header.right - 5.0f, header.bottom - 5.0f);
    const bool collapseHover = allowHits && ctx.frame.IsHovered(collapseCmd);
    if (collapseHover) {
        canvas.FillRoundRect(collapseRect, metrics::kRadiusControl, pal.surfaceElevated, alpha);
    }
    DrawIcon(canvas, Icon::ChevronLeft, shell::Inset(collapseRect, 4.0f, 4.0f),
             collapseHover ? pal.inkPrimary : pal.inkSecondary, alpha);
    if (allowHits) {
        ctx.hits.PushClick(collapseRect, collapseCmd);
    }
    shell::HLine(canvas, panel.left, panel.right - 1.0f, header.bottom - 1.0f, pal.borderSubtle, alpha);

    // Search bar
    const D2D1_RECT_F searchRect = D2D1::RectF(
        panel.left + shell::kPaletteSearchPad,
        header.bottom + shell::kPaletteSearchPad,
        panel.right - 1.0f - shell::kPaletteSearchPad,
        header.bottom + shell::kPaletteSearchPad + shell::kPaletteSearchH);
    if (allowHits && shell::RectW(searchRect) > 40.0f) {
        TextField(ctx, searchRect, state.paletteFilter, L"Filter nodes...", Cmd{CmdKind::PaletteFilterEdit});
        if (state.paletteFilter.empty() && !ctx.frame.IsEditing(Cmd{CmdKind::PaletteFilterEdit})) {
            const float icy = (searchRect.top + searchRect.bottom) * 0.5f;
            DrawIcon(canvas, Icon::Search,
                     D2D1::RectF(searchRect.right - 18.0f, icy - 6.0f, searchRect.right - 6.0f, icy + 6.0f),
                     pal.inkMuted, alpha);
        }
    } else if (shell::RectW(searchRect) > 40.0f) {
        canvas.FillRoundRect(searchRect, metrics::kRadiusControl, pal.surfaceElevated, alpha);
        shell::StrokeBorder(canvas, searchRect, metrics::kRadiusControl, pal.borderSubtle, 1.0f, alpha);
        canvas.TextEx(state.paletteFilter.empty() ? L"Filter nodes..." : state.paletteFilter.c_str(),
                      GpuCanvas::UiFont::Mono,
                      D2D1::RectF(searchRect.left + 6.0f, searchRect.top, searchRect.right - 6.0f, searchRect.bottom),
                      state.paletteFilter.empty() ? pal.inkMuted : pal.inkPrimary,
                      DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    }

    // Pinned bottom telemetry strip
    const D2D1_RECT_F footer = D2D1::RectF(panel.left, panel.bottom - shell::kPaletteFooterH, panel.right - 1.0f, panel.bottom);

    // Scrollable catalog list
    const D2D1_RECT_F listRect = D2D1::RectF(panel.left, searchRect.bottom + 6.0f, panel.right - 1.0f, footer.top);
    const float listH = std::max(0.0f, shell::RectH(listRect));
    const auto allDescs = mask::graph::AllNodeDescs();
    const bool filtering = !state.paletteFilter.empty();

    std::vector<const mask::graph::NodeDesc*> grouped[4];
    for (const auto& desc : allDescs) {
        if (MatchesFilter(desc, state.paletteFilter)) {
            grouped[shell::CategoryIndex(desc.category)].push_back(&desc);
        }
    }

    // First pass: total height so scroll clamping is exact even before drawing.
    float totalH = 4.0f;
    size_t totalMatches = 0U;
    for (size_t c = 0; c < 4U; ++c) {
        const auto& items = grouped[c];
        totalMatches += items.size();
        if (filtering && items.empty()) {
            continue;
        }
        totalH += shell::kPaletteSectionH;
        const bool isOpen = filtering || state.sectionOpen[c];
        if (isOpen && !items.empty()) {
            totalH += static_cast<float>(items.size()) * (shell::kPaletteTileH + shell::kPaletteTileGap) + 4.0f;
        }
    }
    const float maxScroll = std::max(0.0f, totalH - listH);
    state.paletteScroll = std::clamp(state.paletteScroll, 0.0f, maxScroll);

    canvas.PushClip(listRect);
    if (filtering && totalMatches == 0U) {
        canvas.TextEx(L"No matching nodes", GpuCanvas::UiFont::Body, listRect,
                      pal.inkMuted, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    } else {
        float y = listRect.top - state.paletteScroll + 2.0f;
        for (size_t c = 0; c < 4U; ++c) {
            const auto& items = grouped[c];
            if (filtering && items.empty()) {
                continue;
            }
            const mask::graph::NodeCategory cat = kCategories[c];
            const bool isOpen = filtering || state.sectionOpen[c];

            const D2D1_RECT_F secRect = D2D1::RectF(listRect.left, y, listRect.right, y + shell::kPaletteSectionH);
            if (secRect.bottom > listRect.top && secRect.top < listRect.bottom) {
                const Cmd secCmd{CmdKind::PaletteSectionToggle, static_cast<int32_t>(cat), -1, 0.0};
                const bool secHover = allowHits && !filtering && ctx.frame.IsHovered(secCmd);
                if (secHover) {
                    canvas.FillRoundRect(secRect, 0.0f, pal.surfaceElevated, alpha);
                }
                const float scy = (secRect.top + secRect.bottom) * 0.5f;
                DrawIcon(canvas, isOpen ? Icon::ChevronDown : Icon::ChevronRight,
                         D2D1::RectF(secRect.left + 8.0f, scy - 5.0f, secRect.left + 18.0f, scy + 5.0f),
                         pal.inkSecondary, alpha);
                DrawIcon(canvas, shell::CategoryIcon(cat),
                         D2D1::RectF(secRect.left + 21.0f, scy - 5.5f, secRect.left + 32.0f, scy + 5.5f),
                         pal.inkSecondary, alpha);
                canvas.TextEx(mask::graph::CategoryLabel(cat), GpuCanvas::UiFont::Header,
                              D2D1::RectF(secRect.left + 37.0f, secRect.top, secRect.right - 30.0f, secRect.bottom),
                              pal.inkSecondary, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                              alpha, metrics::kHeaderLetterSpacingEm);

                wchar_t cntBuf[16];
                std::swprintf(cntBuf, sizeof(cntBuf) / sizeof(cntBuf[0]), L"%zu", items.size());
                canvas.TextEx(cntBuf, GpuCanvas::UiFont::MonoSmall,
                              D2D1::RectF(secRect.right - 32.0f, secRect.top, secRect.right - 10.0f, secRect.bottom),
                              pal.inkMuted, DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
                shell::HLine(canvas, secRect.left + 8.0f, secRect.right - 8.0f, secRect.bottom - 1.0f, pal.borderSubtle, alpha * 0.7f);

                if (allowHits && !filtering) {
                    const D2D1_RECT_F hitRect = shell::Intersect(secRect, listRect);
                    if (shell::IsNonEmpty(hitRect)) {
                        ctx.hits.PushClick(hitRect, secCmd);
                    }
                }
            }
            y += shell::kPaletteSectionH;

            if (isOpen && !items.empty()) {
                y += 2.0f;
                for (const mask::graph::NodeDesc* desc : items) {
                    const D2D1_RECT_F tile = D2D1::RectF(
                        listRect.left + 8.0f,
                        y,
                        listRect.right - 8.0f,
                        y + shell::kPaletteTileH);
                    if (tile.bottom > listRect.top && tile.top < listRect.bottom) {
                        const Cmd tileCmd{CmdKind::PaletteDragBegin, static_cast<int32_t>(desc->kind), -1, 0.0};
                        const bool hover = allowHits && ctx.frame.IsHovered(tileCmd);
                        const bool press = allowHits && ctx.frame.IsPressed(tileCmd);

                        canvas.FillRoundRect(tile, metrics::kRadiusControl,
                                             press ? pal.accentFill : (hover ? pal.surfaceElevated : pal.nodeBody), alpha);
                        shell::StrokeBorder(canvas, tile, metrics::kRadiusControl,
                                            hover ? pal.borderHover : pal.borderSubtle, 1.0f, alpha);
                        if (hover && !press) {
                            canvas.FillRoundRect(D2D1::RectF(tile.left, tile.top + 3.0f, tile.left + 2.0f, tile.bottom - 3.0f),
                                                 0.0f, pal.inkPrimary, alpha);
                        }

                        const uint32_t titleFg = press ? pal.accentInk : pal.inkPrimary;
                        const uint32_t blurbFg = press ? pal.accentInk : pal.inkMuted;
                        canvas.TextEx(desc->paletteName != nullptr ? desc->paletteName : L"", GpuCanvas::UiFont::BodyStrong,
                                      D2D1::RectF(tile.left + 9.0f, tile.top + 3.0f, tile.right - 20.0f, tile.top + 20.0f),
                                      titleFg, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
                        if (desc->blurb != nullptr && desc->blurb[0] != L'\0') {
                            canvas.TextEx(desc->blurb, GpuCanvas::UiFont::MonoSmall,
                                          D2D1::RectF(tile.left + 9.0f, tile.top + 19.0f, tile.right - 8.0f, tile.bottom - 3.0f),
                                          blurbFg, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
                        }
                        if (hover) {
                            DrawIcon(canvas, Icon::Plus,
                                     D2D1::RectF(tile.right - 17.0f, tile.top + 7.0f, tile.right - 7.0f, tile.top + 17.0f),
                                     press ? pal.accentInk : pal.inkSecondary, alpha);
                        }

                        if (allowHits) {
                            const D2D1_RECT_F hitRect = shell::Intersect(tile, listRect);
                            if (shell::IsNonEmpty(hitRect)) {
                                Hit h{};
                                h.rect = hitRect;
                                h.cmd = tileCmd;
                                h.kind = HitKind::DragSource;
                                h.cursor = HitCursor::SizeAll;
                                ctx.hits.Push(h);
                            }
                        }
                    }
                    y += shell::kPaletteTileH + shell::kPaletteTileGap;
                }
                y += 2.0f;
            }
        }
    }

    // Minimal monochrome scrollbar thumb
    if (maxScroll > 1.0f && listH > 20.0f) {
        const float thumbH = std::max(24.0f, listH * (listH / totalH));
        const float thumbY = listRect.top + (listH - thumbH) * (state.paletteScroll / maxScroll);
        canvas.FillRoundRect(D2D1::RectF(listRect.right - 3.0f, thumbY, listRect.right - 1.0f, thumbY + thumbH),
                             1.0f, pal.borderHover, alpha * 0.85f);
    }
    canvas.PopClip();

    DrawPaletteTelemetry(ctx, state, footer, alpha, allowHits);
}

void DrawPaletteRail(ViewCtx& ctx, const ShellState& state, const D2D1_RECT_F& panel, float alpha) noexcept {
    const MonoPalette& pal = ctx.pal;
    GpuCanvas& canvas = ctx.canvas;
    const bool allowHits = (state.leftCollapsed && alpha > 0.35f);
    const float cx = (panel.left + panel.right - 1.0f) * 0.5f;

    // Expand chevron at top
    const Cmd expandCmd{CmdKind::TogglePalette};
    const D2D1_RECT_F expRect = D2D1::RectF(cx - 12.0f, panel.top + 4.0f, cx + 12.0f, panel.top + 28.0f);
    const bool expHover = allowHits && ctx.frame.IsHovered(expandCmd);
    if (expHover) {
        canvas.FillRoundRect(expRect, metrics::kRadiusControl, pal.surfaceElevated, alpha);
    }
    DrawIcon(canvas, Icon::ChevronRight, shell::Inset(expRect, 5.0f, 5.0f),
             expHover ? pal.inkPrimary : pal.inkSecondary, alpha);
    if (allowHits) {
        ctx.hits.PushClick(expRect, expandCmd);
    }
    shell::HLine(canvas, panel.left + 4.0f, panel.right - 5.0f, panel.top + metrics::kPanelHeaderH - 1.0f, pal.borderSubtle, alpha);

    // 4 compact monochrome category shortcut icons
    float iy = panel.top + metrics::kPanelHeaderH + 8.0f;
    for (size_t c = 0; c < 4U; ++c) {
        const mask::graph::NodeCategory cat = kCategories[c];
        const Cmd catCmd{CmdKind::PaletteRailCategory, static_cast<int32_t>(cat), -1, 0.0};
        const D2D1_RECT_F iconBtn = D2D1::RectF(cx - 12.0f, iy, cx + 12.0f, iy + 24.0f);
        const bool hover = allowHits && ctx.frame.IsHovered(catCmd);
        if (hover) {
            canvas.FillRoundRect(iconBtn, metrics::kRadiusControl, pal.surfaceElevated, alpha);
            shell::StrokeBorder(canvas, iconBtn, metrics::kRadiusControl, pal.borderHover, 1.0f, alpha);
        }
        DrawIcon(canvas, shell::CategoryIcon(cat), shell::Inset(iconBtn, 5.0f, 5.0f),
                 hover ? pal.inkPrimary : pal.inkSecondary, alpha);
        if (allowHits) {
            ctx.hits.PushClick(iconBtn, catCmd);
        }
        iy += 28.0f;
    }

    shell::HLine(canvas, panel.left + 6.0f, panel.right - 7.0f, iy + 4.0f, pal.borderSubtle, alpha);

    // Rotated -90deg vertical label "NODES"
    const float labelTop = iy + 18.0f;
    const float labelBot = panel.bottom - 16.0f;
    if (labelBot - labelTop > 48.0f) {
        const float midY = (labelTop + labelBot) * 0.5f;
        const float span = std::max(80.0f, labelBot - labelTop);
        canvas.SetTransform(D2D1::Matrix3x2F::Rotation(-90.0f, D2D1::Point2F(cx, midY)));
        canvas.TextEx(L"NODES", GpuCanvas::UiFont::Header,
                      D2D1::RectF(cx - span * 0.5f, midY - 12.0f, cx + span * 0.5f, midY + 12.0f),
                      pal.inkSecondary, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                      alpha, metrics::kHeaderLetterSpacingEm);
        canvas.ResetTransform();
    }
}

} // namespace

void RenderPalette(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept {
    const D2D1_RECT_F& panel = layout.leftPanel;
    const MonoPalette& pal = ctx.pal;
    GpuCanvas& canvas = ctx.canvas;

    canvas.FillRoundRect(panel, 0.0f, pal.panelBg);
    ctx.hits.PushPassive(panel);

    canvas.PushClip(panel);
    if (layout.leftContentAlpha > 0.01f) {
        DrawPaletteExpanded(ctx, state, panel, layout.leftContentAlpha);
    }
    if (layout.leftRailAlpha > 0.01f) {
        DrawPaletteRail(ctx, state, panel, layout.leftRailAlpha);
    }
    canvas.PopClip();

    shell::VLine(canvas, panel.right - 1.0f, panel.top, panel.bottom, pal.borderSubtle);

    if (!state.leftCollapsed) {
        shell::PushDividerHit(ctx.hits, layout.leftDivider, 1);
    }
}

} // namespace mask::ui
