// Left node palette: search, four collapsible groups of compact icon + name rows (the description
// is the tooltip), and a category rail while collapsed. Click adds a node, dragging places it.

#include "shell_internal.hpp"
#include "graph/graph_document.hpp"

#include <vector>

namespace mask::ui {

namespace {

using mask::graph::NodeCategory;
constexpr NodeCategory kCategories[4]{NodeCategory::Trigger, NodeCategory::Logic, NodeCategory::Action, NodeCategory::System};

[[nodiscard]] const wchar_t* CategoryTip(NodeCategory c) noexcept {
    switch (c) {
    case NodeCategory::Trigger: return L"Triggers: what starts a flow";
    case NodeCategory::Logic:   return L"Logic: decide, repeat, wait";
    case NodeCategory::Action:  return L"Actions: click, type, move";
    case NodeCategory::System:  return L"System: layers and flow control";
    }
    return nullptr;
}

/// 0 = no match, 1 = found in the description, 2 = in the name, 3 = the name starts with it.
[[nodiscard]] int MatchScore(const mask::graph::NodeDesc& d, const std::wstring& filter) {
    if (filter.empty()) {
        return 1;
    }
    const std::wstring_view name = d.paletteName != nullptr ? d.paletteName : L"";
    if (shell::ContainsCaseInsensitive(name.substr(0, filter.size()), filter)) {
        return 3;
    }
    if (shell::ContainsCaseInsensitive(name, filter)) {
        return 2;
    }
    const bool other = (d.blurb != nullptr && shell::ContainsCaseInsensitive(d.blurb, filter)) ||
                       shell::ContainsCaseInsensitive(mask::graph::CategoryLabel(d.category), filter) ||
                       shell::ContainsCaseInsensitive(shell::WidenAscii(d.typeKey), filter);
    return other ? 1 : 0;
}

void DrawRow(ViewCtx& ctx, const mask::graph::NodeDesc& d, const D2D1_RECT_F& row, const D2D1_RECT_F& clip,
             float alpha, bool allowHits) noexcept {
    const MonoPalette& pal = ctx.pal;
    const Cmd cmd{CmdKind::PaletteDragBegin, static_cast<int32_t>(d.kind), -1, 0.0};
    const bool hover = allowHits && ctx.frame.IsHovered(cmd);
    if (hover) {
        ctx.canvas.FillRoundRect(row, metrics::kRadiusControl, ctx.frame.IsPressed(cmd) ? pal.selectFill : pal.surfaceElevated, alpha);
    }
    const float cy = (row.top + row.bottom) * 0.5f;
    DrawNodeGlyph(ctx.canvas, d.kind, D2D1::RectF(row.left + 8.0f, cy - 8.0f, row.left + 24.0f, cy + 8.0f),
                  hover ? pal.inkPrimary : pal.inkSecondary, alpha);
    ctx.canvas.TextEx(d.paletteName, GpuCanvas::UiFont::Body, D2D1::RectF(row.left + 34.0f, row.top, row.right - 24.0f, row.bottom),
                      pal.inkPrimary, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    if (hover) {
        DrawIcon(ctx.canvas, Icon::Plus, D2D1::RectF(row.right - 20.0f, cy - 6.0f, row.right - 8.0f, cy + 6.0f), pal.inkSecondary, alpha);
    }
    const D2D1_RECT_F hr = shell::Intersect(row, clip);
    if (allowHits && shell::IsNonEmpty(hr)) {
        Hit h{};
        h.rect = hr;
        h.cmd = cmd;
        h.kind = HitKind::DragSource;
        h.tip = d.blurb;
        ctx.hits.Push(h);
    }
}

void DrawExpanded(ViewCtx& ctx, ShellState& state, const D2D1_RECT_F& panel, float alpha) noexcept {
    const MonoPalette& pal = ctx.pal;
    GpuCanvas& canvas = ctx.canvas;
    const bool allowHits = !state.leftRail && alpha > 0.35f;
    const float right = panel.right - 1.0f;

    // Search doubles as the panel header.
    const float headCy = panel.top + metrics::kPanelHeaderH * 0.5f;
    const D2D1_RECT_F collapse = D2D1::RectF(right - 36.0f, headCy - 14.0f, right - 8.0f, headCy + 14.0f);
    const D2D1_RECT_F search = D2D1::RectF(panel.left + 8.0f, headCy - 14.0f, collapse.left - 4.0f, headCy + 14.0f);
    const Cmd filterCmd{CmdKind::PaletteFilterEdit};
    if (allowHits && shell::RectW(search) > 60.0f) {
        SearchField(ctx, search, state.paletteFilter, L"Search nodes", filterCmd);
        IconButton(ctx, collapse, Icon::ChevronLeft, Cmd{CmdKind::TogglePalette}, false, L"Hide the node list ([)");
    }
    shell::HLine(canvas, panel.left, right, panel.top + metrics::kPanelHeaderH - 1.0f, pal.borderSubtle, alpha);

    const D2D1_RECT_F list = D2D1::RectF(panel.left, panel.top + metrics::kPanelHeaderH, right, panel.bottom);
    const float listH = std::max(1.0f, shell::RectH(list));
    const bool filtering = !state.paletteFilter.empty();
    const auto rowRect = [&](float y) { return D2D1::RectF(list.left + 8.0f, y, list.right - 8.0f, y + shell::kPaletteRowH); };
    const auto inView = [&](const D2D1_RECT_F& r) { return r.bottom > list.top && r.top < list.bottom; };

    canvas.PushClip(list);
    float totalH = 8.0f;
    if (filtering) {
        // One flat list, best matches first.
        std::vector<std::pair<int, const mask::graph::NodeDesc*>> hits;
        for (const auto& d : mask::graph::AllNodeDescs()) {
            if (const int s = MatchScore(d, state.paletteFilter); s > 0) {
                hits.emplace_back(s, &d);
            }
        }
        std::stable_sort(hits.begin(), hits.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        totalH += static_cast<float>(hits.size()) * shell::kPaletteRowH + 8.0f;
        state.paletteScroll = std::clamp(state.paletteScroll, 0.0f, std::max(0.0f, totalH - listH));
        float y = list.top + 8.0f - state.paletteScroll;
        for (const auto& [score, d] : hits) {
            if (const D2D1_RECT_F r = rowRect(y); inView(r)) {
                DrawRow(ctx, *d, r, list, alpha, allowHits);
            }
            y += shell::kPaletteRowH;
        }
        if (hits.empty()) {
            canvas.TextEx(L"Nothing found", GpuCanvas::UiFont::Body, D2D1::RectF(list.left, list.top + 24.0f, list.right, list.top + 44.0f),
                          pal.inkSecondary, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
            canvas.TextEx(L"Try \u201Cclick\u201D, \u201Ckey\u201D or \u201Cwait\u201D", GpuCanvas::UiFont::Small,
                          D2D1::RectF(list.left, list.top + 44.0f, list.right, list.top + 62.0f), pal.inkMuted,
                          DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        }
    } else {
        float counts[4]{};
        for (const auto& d : mask::graph::AllNodeDescs()) {
            counts[shell::CategoryIndex(d.category)] += 1.0f;
        }
        float jumpTo = -1.0f;
        for (int c = 0; c < 4; ++c) {
            if (state.paletteJump == c) {
                jumpTo = totalH - 8.0f;
            }
            totalH += shell::kPaletteSectionH + (state.sectionOpen[c] ? counts[c] * shell::kPaletteRowH + 8.0f : 0.0f);
        }
        if (jumpTo >= 0.0f) {
            state.paletteScroll = jumpTo;
            state.paletteJump = -1;
        }
        state.paletteScroll = std::clamp(state.paletteScroll, 0.0f, std::max(0.0f, totalH - listH));
        float y = list.top + 4.0f - state.paletteScroll;
        for (int c = 0; c < 4; ++c) {
            const D2D1_RECT_F sec = D2D1::RectF(list.left + 8.0f, y, list.right - 8.0f, y + shell::kPaletteSectionH);
            if (inView(sec)) {
                const Cmd cmd{CmdKind::PaletteSectionToggle, c, -1, 0.0};
                const uint32_t ink = allowHits && ctx.frame.IsHovered(cmd) ? pal.inkPrimary : pal.inkSecondary;
                const float cy = (sec.top + sec.bottom) * 0.5f;
                canvas.TextEx(mask::graph::CategoryLabel(kCategories[c]), GpuCanvas::UiFont::Header,
                              D2D1::RectF(sec.left + 8.0f, sec.top, sec.right - 24.0f, sec.bottom), ink,
                              DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
                DrawIcon(canvas, state.sectionOpen[c] ? Icon::ChevronDown : Icon::ChevronRight,
                         D2D1::RectF(sec.right - 19.0f, cy - 5.0f, sec.right - 9.0f, cy + 5.0f), ink, alpha);
                const D2D1_RECT_F hr = shell::Intersect(sec, list);
                if (allowHits && shell::IsNonEmpty(hr)) {
                    ctx.hits.PushClick(hr, cmd, HitCursor::Hand, CategoryTip(kCategories[c]));
                }
            }
            y += shell::kPaletteSectionH;
            if (!state.sectionOpen[c]) {
                continue;
            }
            for (const auto& d : mask::graph::AllNodeDescs()) {
                if (shell::CategoryIndex(d.category) != static_cast<size_t>(c)) {
                    continue;
                }
                if (const D2D1_RECT_F r = rowRect(y); inView(r)) {
                    DrawRow(ctx, d, r, list, alpha, allowHits);
                }
                y += shell::kPaletteRowH;
            }
            y += 8.0f;
        }
    }
    shell::ScrollThumb(canvas, pal, list, totalH, state.paletteScroll, alpha);
    canvas.PopClip();
}

void DrawRail(ViewCtx& ctx, const ShellState& state, const D2D1_RECT_F& panel, float alpha) noexcept {
    if (!state.leftRail || alpha <= 0.35f) {
        return;
    }
    const float cx = std::floor((panel.left + panel.right - 1.0f) * 0.5f);
    const auto at = [&](float y) { return D2D1::RectF(cx - 14.0f, y, cx + 14.0f, y + 28.0f); };
    IconButton(ctx, at(panel.top + 6.0f), Icon::ChevronRight, Cmd{CmdKind::TogglePalette}, false, L"Show the node list ([)");
    shell::HLine(ctx.canvas, panel.left, panel.right - 1.0f, panel.top + metrics::kPanelHeaderH - 1.0f, ctx.pal.borderSubtle, alpha);
    static constexpr Icon kIcons[4]{Icon::CategoryTrigger, Icon::CategoryLogic, Icon::CategoryAction, Icon::CategorySystem};
    for (int c = 0; c < 4; ++c) {
        IconButton(ctx, at(panel.top + metrics::kPanelHeaderH + 8.0f + static_cast<float>(c) * 32.0f), kIcons[c],
                   Cmd{CmdKind::PaletteRailCategory, c, -1, 0.0}, false, CategoryTip(kCategories[c]));
    }
}

} // namespace

void RenderPalette(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept {
    const D2D1_RECT_F& panel = layout.leftPanel;
    ctx.canvas.FillRoundRect(panel, 0.0f, ctx.pal.panelBg);
    ctx.hits.PushPassive(panel);
    ctx.canvas.PushClip(panel);
    if (layout.leftContentAlpha > 0.01f) {
        DrawExpanded(ctx, state, panel, layout.leftContentAlpha);
    }
    if (layout.leftRailAlpha > 0.01f) {
        DrawRail(ctx, state, panel, layout.leftRailAlpha);
    }
    ctx.canvas.PopClip();
    shell::VLine(ctx.canvas, panel.right - 1.0f, panel.top, panel.bottom, ctx.pal.borderSubtle);
    if (!state.leftRail) {
        shell::PushDividerHit(ctx.hits, layout.leftDivider, 1);
    }
}

} // namespace mask::ui
