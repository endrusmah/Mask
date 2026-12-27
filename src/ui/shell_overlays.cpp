// Everything drawn above the workspace: File menu, context menus, status popover, shortcut list,
// Settings dialog, dropdown, toast, palette drag ghost, keyboard focus ring and tooltips.

#include "inspector_internal.hpp"
#include "shell_internal.hpp"

namespace mask::ui {

namespace {

using F = GpuCanvas::UiFont;

void DrawSheet(ViewCtx& ctx, const D2D1_RECT_F& box, float radius = 6.0f) noexcept {
    ctx.canvas.FillRoundRect(box, radius, ctx.pal.surfaceElevated);
    shell::StrokeBorder(ctx.canvas, box, radius, ctx.pal.borderHover);
    ctx.hits.PushPassive(box);
}

void PushBackdrop(ViewCtx& ctx) noexcept {
    ctx.hits.PushClick(D2D1::RectF(0.0f, 0.0f, ctx.frame.windowW, ctx.frame.windowH), Cmd{CmdKind::ModalBackdrop}, HitCursor::Arrow);
}

struct MenuItem {
    const wchar_t* label;      // nullptr = separator
    Icon           icon{Icon::None};
    Cmd            cmd{};
    const wchar_t* keys{nullptr};
};

void DrawMenu(ViewCtx& ctx, float x, float y, const MenuItem* items, size_t count) noexcept {
    const MonoPalette& pal = ctx.pal;
    float labelW = 0.0f;
    float keysW = 0.0f;
    float h = shell::kMenuPadY * 2.0f;
    for (size_t i = 0; i < count; ++i) {
        if (items[i].label == nullptr) {
            h += 9.0f;
            continue;
        }
        h += shell::kMenuRowH;
        labelW = std::max(labelW, ctx.canvas.MeasureTextEx(items[i].label, F::Body));
        keysW = std::max(keysW, items[i].keys != nullptr ? ctx.canvas.MeasureTextEx(items[i].keys, F::Small) + 28.0f : 0.0f);
    }
    const float w = std::max(200.0f, labelW + keysW + 56.0f);
    x = std::clamp(x, 8.0f, std::max(8.0f, ctx.frame.windowW - w - 8.0f));
    y = std::clamp(y, 8.0f, std::max(8.0f, ctx.frame.windowH - h - 8.0f));
    PushBackdrop(ctx);
    DrawSheet(ctx, D2D1::RectF(x, y, x + w, y + h));
    y += shell::kMenuPadY;
    for (size_t i = 0; i < count; ++i) {
        const MenuItem& it = items[i];
        if (it.label == nullptr) {
            shell::HLine(ctx.canvas, x + 1.0f, x + w - 1.0f, y + 4.0f, pal.borderSubtle);
            y += 9.0f;
            continue;
        }
        const D2D1_RECT_F row = D2D1::RectF(x + 4.0f, y, x + w - 4.0f, y + shell::kMenuRowH);
        if (ctx.frame.IsHovered(it.cmd)) {
            ctx.canvas.FillRoundRect(row, metrics::kRadiusControl, pal.selectFill);
        }
        const float cy = (row.top + row.bottom) * 0.5f;
        DrawIcon(ctx.canvas, it.icon, D2D1::RectF(row.left + 8.0f, cy - 7.0f, row.left + 22.0f, cy + 7.0f), pal.inkSecondary);
        ctx.canvas.TextEx(it.label, F::Body, D2D1::RectF(row.left + 32.0f, row.top, row.right - 8.0f, row.bottom), pal.inkPrimary);
        if (it.keys != nullptr) {
            ctx.canvas.TextEx(it.keys, F::Small, D2D1::RectF(row.left, row.top, row.right - 10.0f, row.bottom), pal.inkMuted,
                              DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
        ctx.hits.PushClick(row, it.cmd);
        y += shell::kMenuRowH;
    }
}

void DrawNodeMenu(ViewCtx& ctx, const ShellState& state) noexcept {
    const auto& sel = ctx.frame.selectedNodes;
    const mask::graph::GraphNode* n = (ctx.frame.doc != nullptr && sel.size() == 1U) ? ctx.frame.doc->FindNode(sel.front()) : nullptr;
    const auto id = n != nullptr ? static_cast<int32_t>(n->id) : -1;
    MenuItem items[8]{};
    size_t c = 0;
    items[c++] = {L"Duplicate", Icon::Duplicate, Cmd{CmdKind::EditDuplicate}, L"Ctrl+D"};
    items[c++] = {L"Copy", Icon::File, Cmd{CmdKind::EditCopy}, L"Ctrl+C"};
    if (n != nullptr) {
        items[c++] = {nullptr};
        items[c++] = {n->disabled ? L"Turn on" : L"Turn off", n->disabled ? Icon::Play : Icon::Pause, Cmd{CmdKind::NodeToggleDisabled, id}};
        items[c++] = {n->collapsed ? L"Expand" : L"Collapse", n->collapsed ? Icon::ChevronDown : Icon::ChevronUp,
                      Cmd{CmdKind::NodeToggleCollapsed, id}};
    }
    items[c++] = {nullptr};
    items[c++] = {L"Delete", Icon::Trash, Cmd{CmdKind::EditDelete}, L"Del"};
    DrawMenu(ctx, state.menuX, state.menuY, items, c);
}

void DrawLinkMenu(ViewCtx& ctx, const ShellState& state) noexcept {
    const mask::graph::GraphLink* l = ctx.frame.doc != nullptr ? ctx.frame.doc->FindLink(ctx.frame.selectedLink) : nullptr;
    const auto id = static_cast<int32_t>(ctx.frame.selectedLink);
    const MenuItem items[] = {
        {l != nullptr && l->muted ? L"Turn connection on" : L"Turn connection off", l != nullptr && l->muted ? Icon::Play : Icon::Pause,
         Cmd{CmdKind::LinkToggleMute, id}},
        {nullptr},
        {L"Delete connection", Icon::Trash, Cmd{CmdKind::LinkDelete, id}, L"Del"},
    };
    DrawMenu(ctx, state.menuX, state.menuY, items, std::size(items));
}

/// Status popover: what is going on, what to do about it, and the delivery counts.
void DrawStatusPopover(ViewCtx& ctx, const ShellLayout& layout) noexcept {
    const MonoPalette& pal = ctx.pal;
    const UiFrame& fr = ctx.frame;
    const shell::StatusText st = shell::DescribeStatus(fr);
    constexpr float kW = 340.0f;
    constexpr float kPad = 16.0f;
    const std::vector<std::wstring> help = insp::WrapText(ctx.canvas, st.help, F::Body, kW - kPad * 2.0f);
    const bool counts = fr.clicks.sent + fr.keys.sent > 0U;
    const float h = kPad + 22.0f + 4.0f + static_cast<float>(help.size()) * 18.0f + (st.problem ? 48.0f : 0.0f) +
                    (counts ? 120.0f : 0.0f) + kPad;
    const shell::TopBarLayout bar = shell::ComputeTopBar(ctx.canvas, fr, layout.topBar);
    const float x = std::clamp(bar.status.right - kW, 8.0f, std::max(8.0f, fr.windowW - kW - 8.0f));
    const float y0 = layout.topBar.bottom + 4.0f;
    PushBackdrop(ctx);
    DrawSheet(ctx, D2D1::RectF(x, y0, x + kW, y0 + h));
    const float l = x + kPad;
    const float r = x + kW - kPad;
    float y = y0 + kPad;
    ctx.canvas.TextEx(st.title, F::Brand, D2D1::RectF(l, y, r, y + 22.0f), pal.inkPrimary);
    y += 26.0f;
    for (const std::wstring& line : help) {
        ctx.canvas.TextEx(line.c_str(), F::Body, D2D1::RectF(l, y, r, y + 18.0f), pal.inkSecondary);
        y += 18.0f;
    }
    if (st.problem) {
        y += 14.0f;
        const D2D1_RECT_F admin = D2D1::RectF(l, y, l + 202.0f, y + 32.0f);
        if (!fr.elevated) {
            Button(ctx, admin, L"Restart as administrator", Cmd{CmdKind::SettingsRestartAsAdmin}, ButtonStyle::Primary);
        }
        Button(ctx, D2D1::RectF(fr.elevated ? l : admin.right + 8.0f, y, r, y + 32.0f), L"Try again",
               Cmd{CmdKind::SettingsRefreshHardware}, ButtonStyle::Outline);
        y += 34.0f;
    }
    if (counts) {
        y += 14.0f;
        shell::HLine(ctx.canvas, x + 1.0f, x + kW - 1.0f, y, pal.borderSubtle);
        y += 10.0f;
        const float col = (r - l) / 4.0f;
        const auto cell = [&](int i, const std::wstring& t, F f, uint32_t ink) {
            ctx.canvas.TextEx(t.c_str(), f, D2D1::RectF(l + col * static_cast<float>(i), y, l + col * static_cast<float>(i + 1), y + 20.0f), ink,
                              i == 0 ? DWRITE_TEXT_ALIGNMENT_LEADING : DWRITE_TEXT_ALIGNMENT_TRAILING);
        };
        cell(0, L"Inputs", F::Header, pal.inkPrimary);
        cell(1, L"Sent", F::Small, pal.inkMuted);
        cell(2, L"Registered", F::Small, pal.inkMuted);
        cell(3, L"Lost", F::Small, pal.inkMuted);
        y += 22.0f;
        const auto lane = [&](const wchar_t* name, const DeliveryLane& d) {
            const uint64_t lost = d.lost + d.refused;
            cell(0, name, F::Body, pal.inkPrimary);
            cell(1, shell::FormatCommaU64(d.sent), F::Mono, pal.inkPrimary);
            cell(2, d.canCheck ? shell::FormatCommaU64(d.confirmed) : std::wstring(L"\u2013"), F::Mono, pal.inkPrimary);
            cell(3, shell::FormatCommaU64(lost), lost > 0U ? F::MonoBold : F::Mono, lost > 0U ? pal.inkPrimary : pal.inkMuted);
            y += 22.0f;
        };
        lane(L"Clicks", fr.clicks);
        lane(L"Keys", fr.keys);
        ctx.canvas.TextEx((fr.clicks.canCheck || fr.keys.canCheck) ? L"A press and a release count as two inputs."
                                                                   : L"Arrival can't be checked on this PC right now.",
                          F::Small, D2D1::RectF(l, y + 4.0f, r, y + 22.0f), pal.inkMuted);
    }
}

void DrawShortcuts(ViewCtx& ctx) noexcept {
    struct Row { const wchar_t* what; const wchar_t* keys; };
    const std::wstring pause = ctx.frame.pauseLabel;
    const Row left[] = {
        {L"Add a node", L"Shift + A"}, {L"Duplicate", L"Ctrl + D"}, {L"Copy", L"Ctrl + C"}, {L"Paste", L"Ctrl + V"},
        {L"Delete", L"Del"}, {L"Select all", L"Ctrl + A"}, {L"Select several", L"Shift + click"}, {L"Undo", L"Ctrl + Z"},
        {L"Redo", L"Ctrl + Y"}, {L"Save now", L"Ctrl + S"}};
    const Row right[] = {
        {L"Pan", L"Space + drag"}, {L"Zoom", L"Mouse wheel"}, {L"Show the whole flow", L"F"}, {L"Tidy up the layout", L"L"},
        {L"Snap to grid", L"G"}, {L"Node list / settings", L"[  /  ]"}, {L"Hide side panels", L"F11"},
        {L"Move between controls", L"Tab"}, {L"Pause or resume", pause.c_str()}, {L"Emergency stop", L"Both Ctrl + Esc"}};
    const float w = std::min(680.0f, ctx.frame.windowW - 24.0f);
    const float h = std::min(376.0f, ctx.frame.windowH - 24.0f);
    const float x = std::floor((ctx.frame.windowW - w) * 0.5f);
    const float y = std::floor((ctx.frame.windowH - h) * 0.5f);
    ctx.canvas.FillRoundRect(D2D1::RectF(0.0f, 0.0f, ctx.frame.windowW, ctx.frame.windowH), 0.0f, 0x000000U, 0.5f);
    PushBackdrop(ctx);
    DrawSheet(ctx, D2D1::RectF(x, y, x + w, y + h), 8.0f);
    ctx.canvas.TextEx(L"Keyboard shortcuts", F::Title, D2D1::RectF(x + 24.0f, y + 16.0f, x + w - 60.0f, y + 44.0f), ctx.pal.inkPrimary);
    IconButton(ctx, D2D1::RectF(x + w - 44.0f, y + 14.0f, x + w - 12.0f, y + 46.0f), Icon::Close, Cmd{CmdKind::OpenShortcuts}, false, L"Close (Esc)");
    const float colW = (w - 24.0f * 2.0f - 32.0f) * 0.5f;
    const auto column = [&](const Row* rows, size_t n, float cx) {
        float ry = y + 60.0f;
        for (size_t i = 0; i < n; ++i) {
            const D2D1_RECT_F r = D2D1::RectF(cx, ry, cx + colW, ry + 29.0f);
            ctx.canvas.TextEx(rows[i].what, F::Body, r, ctx.pal.inkSecondary);
            const float kw = ctx.canvas.MeasureTextEx(rows[i].keys, F::MonoSmall) + 14.0f;
            const D2D1_RECT_F cap = D2D1::RectF(r.right - kw, r.top + 4.0f, r.right, r.bottom - 4.0f);
            ctx.canvas.FillRoundRect(cap, metrics::kRadiusControl, ctx.pal.recessBg);
            shell::StrokeBorder(ctx.canvas, cap, metrics::kRadiusControl, ctx.pal.borderSubtle);
            ctx.canvas.TextEx(rows[i].keys, F::MonoSmall, cap, ctx.pal.inkPrimary, DWRITE_TEXT_ALIGNMENT_CENTER);
            ry += 30.0f;
        }
    };
    column(left, std::size(left), x + 24.0f);
    column(right, std::size(right), x + 24.0f + colW + 32.0f);
}

void DrawToast(ViewCtx& ctx, const ShellLayout& layout) noexcept {
    const float alpha = std::clamp(ctx.frame.toastAlpha, 0.0f, 1.0f);
    const D2D1_RECT_F& body = layout.canvasBody;
    const float textW = std::min(ctx.canvas.MeasureTextEx(ctx.frame.toast.c_str(), F::Body), std::max(120.0f, shell::RectW(body) - 72.0f));
    const float w = textW + 34.0f;
    const float cx = std::floor((body.left + body.right) * 0.5f);
    const D2D1_RECT_F box = D2D1::RectF(cx - w * 0.5f, body.bottom - 56.0f, cx + w * 0.5f, body.bottom - 20.0f);
    ctx.canvas.FillRoundRect(box, 6.0f, ctx.pal.accentFill, alpha);
    ctx.canvas.TextEx(ctx.frame.toast.c_str(), F::Body, shell::Inset(box, 8.0f, 0.0f), ctx.pal.accentInk,
                      DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
}

void DrawDragGhost(ViewCtx& ctx, int kind) noexcept {
    const auto& d = mask::graph::Describe(static_cast<mask::graph::NodeKind>(kind));
    const float x = ctx.frame.cursorX + 12.0f;
    const float y = ctx.frame.cursorY + 12.0f;
    const float w = ctx.canvas.MeasureTextEx(d.paletteName, F::BodyStrong) + 48.0f;
    const D2D1_RECT_F box = D2D1::RectF(x, y, x + w, y + 32.0f);
    ctx.canvas.FillRoundRect(box, metrics::kRadiusNode, ctx.pal.nodeBody, 0.95f);
    shell::StrokeBorder(ctx.canvas, box, metrics::kRadiusNode, ctx.pal.borderActive);
    DrawNodeGlyph(ctx.canvas, d.kind, D2D1::RectF(x + 10.0f, y + 8.0f, x + 26.0f, y + 24.0f), ctx.pal.inkPrimary);
    ctx.canvas.TextEx(d.paletteName, F::BodyStrong, D2D1::RectF(x + 34.0f, y, box.right, box.bottom), ctx.pal.inkPrimary);
}

void DrawFocusRing(ViewCtx& ctx, const Cmd& focus) noexcept {
    for (auto it = ctx.hits.All().rbegin(); it != ctx.hits.All().rend(); ++it) {
        if (it->kind != HitKind::Passive && it->cmd.SameTarget(focus) && it->cmd.value == focus.value) {
            const D2D1_RECT_F r = shell::Inset(it->rect, -2.0f, -2.0f);
            ctx.canvas.StrokeRoundRect(ctx.canvas.SnapRectForStroke(r), metrics::kRadiusControl + 2.0f, ctx.pal.borderActive, 2.0f);
            return;
        }
    }
}

void DrawTooltip(ViewCtx& ctx, ShellState& state) noexcept {
    const UiFrame& fr = ctx.frame;
    const Hit* h = (fr.cursorInside && !fr.mouseDown && !fr.dropdown.open) ? ctx.hits.Test(fr.cursorX, fr.cursorY) : nullptr;
    if (h == nullptr || h->tip == nullptr || h->tip[0] == L'\0') {
        state.tipTarget = {};
        return;
    }
    if (!state.tipTarget.SameTarget(h->cmd)) {
        state.tipTarget = h->cmd;
        state.tipSince = fr.timeSec;
    }
    constexpr float kDelay = 0.45f;
    if (fr.timeSec - state.tipSince < kDelay) {
        ctx.motion.RequestFrames(0.1f);
        return;
    }
    const std::vector<std::wstring> lines = insp::WrapText(ctx.canvas, h->tip, F::Small, 280.0f);
    float w = 0.0f;
    for (const std::wstring& l : lines) {
        w = std::max(w, ctx.canvas.MeasureTextEx(l.c_str(), F::Small));
    }
    w += 18.0f;
    const float height = static_cast<float>(lines.size()) * 16.0f + 10.0f;
    float x = (h->rect.left + h->rect.right - w) * 0.5f;
    float y = h->rect.bottom + 6.0f;
    if (h->kind == HitKind::DragSource) { // Palette rows: beside the list, not over the next row
        x = h->rect.right + 14.0f;
        y = (h->rect.top + h->rect.bottom - height) * 0.5f;
    } else if (y + height > fr.windowH - 4.0f) {
        y = h->rect.top - 6.0f - height;
    }
    x = std::clamp(x, 6.0f, std::max(6.0f, fr.windowW - w - 6.0f));
    const D2D1_RECT_F box = D2D1::RectF(x, y, x + w, y + height);
    ctx.canvas.FillRoundRect(box, metrics::kRadiusControl, ctx.pal.surfaceElevated);
    shell::StrokeBorder(ctx.canvas, box, metrics::kRadiusControl, ctx.pal.borderHover);
    float ly = y + 5.0f;
    for (const std::wstring& l : lines) {
        ctx.canvas.TextEx(l.c_str(), F::Small, D2D1::RectF(x + 9.0f, ly, x + w, ly + 16.0f), ctx.pal.inkPrimary);
        ly += 16.0f;
    }
}

} // namespace

void RenderShellOverlays(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept {
    switch (state.popover) {
    case Popover::FileMenu: {
        const D2D1_RECT_F& btn = shell::ComputeTopBar(ctx.canvas, ctx.frame, layout.topBar).fileBtn;
        static const MenuItem kItems[] = {
            {L"Import a flow\u2026", Icon::Folder, Cmd{CmdKind::ImportJson}},
            {L"Export this profile\u2026", Icon::File, Cmd{CmdKind::ExportJson}},
            {L"Open data folder", Icon::Folder, Cmd{CmdKind::SettingsOpenDataFolder}},
            {nullptr},
            {L"Keyboard shortcuts", Icon::Grid, Cmd{CmdKind::OpenShortcuts}, L"F1"},
            {L"Settings", Icon::Gear, Cmd{CmdKind::OpenSettings}},
        };
        DrawMenu(ctx, btn.left, layout.topBar.bottom + 4.0f, kItems, std::size(kItems));
        break;
    }
    case Popover::Status:    DrawStatusPopover(ctx, layout); break;
    case Popover::NodeMenu:  DrawNodeMenu(ctx, state); break;
    case Popover::LinkMenu:  DrawLinkMenu(ctx, state); break;
    case Popover::Shortcuts: DrawShortcuts(ctx); break;
    case Popover::None:      break;
    }
    if (ctx.frame.settingsOpen) {
        state.settingsMaxScroll = RenderSettingsModal(ctx);
    }
    DropdownPopover(ctx);
    if (ctx.frame.toastAlpha > 0.01f && !ctx.frame.toast.empty()) {
        DrawToast(ctx, layout);
    }
    if (state.dragKind >= 0) {
        DrawDragGhost(ctx, state.dragKind);
    }
    if (!state.focus.IsNone()) {
        DrawFocusRing(ctx, state.focus);
    }
    DrawTooltip(ctx, state);
}

} // namespace mask::ui
