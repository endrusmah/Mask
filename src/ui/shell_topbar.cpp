// Top bar: brand, File menu, profile tabs, status chip, Run / Pause, emergency stop, settings and
// window buttons. ComputeTopBar drops labels step by step on narrow windows.

#include "shell_internal.hpp"

#include <array>

namespace mask::ui {

namespace {

constexpr uint64_t kKeyTabPill = MotionKey("shell", 3, 0);
constexpr float    kStatusDot  = 8.0f;

[[nodiscard]] const wchar_t* RunLabel(RunState s) noexcept { return s == RunState::Ready ? L"Run" : L"Stop"; }

[[nodiscard]] std::wstring PauseLabel(const UiFrame& f) {
    return (f.runState == RunState::Paused ? L"Resume  " : L"Pause  ") + f.pauseLabel;
}

[[nodiscard]] std::wstring TabNumber(int i) { return std::to_wstring(i + 1); }

void DrawCaptionButton(ViewCtx& ctx, const D2D1_RECT_F& r, Icon icon, const Cmd& cmd) noexcept {
    const bool hover = ctx.frame.IsHovered(cmd);
    const bool close = cmd.kind == CmdKind::WindowClose;
    if (hover) {
        ctx.canvas.FillRoundRect(r, 0.0f, close ? ctx.pal.accentFill : ctx.pal.surfaceElevated);
    }
    const float cx = (r.left + r.right) * 0.5f;
    const float cy = (r.top + r.bottom) * 0.5f;
    DrawIcon(ctx.canvas, icon, D2D1::RectF(cx - 5.5f, cy - 5.5f, cx + 5.5f, cy + 5.5f),
             hover ? (close ? ctx.pal.accentInk : ctx.pal.inkPrimary) : ctx.pal.inkSecondary);
    ctx.hits.PushClick(r, cmd, HitCursor::Arrow);
}

void DrawTabs(ViewCtx& ctx, const shell::TopBarLayout& l) noexcept {
    const MonoPalette& pal = ctx.pal;
    const int active = std::clamp(ctx.frame.bankIndex, 0, 2);
    const float pos = std::clamp(ctx.motion.Animate(kKeyTabPill, static_cast<float>(active), kSpringPill), 0.0f, 2.0f);
    const int lo = std::min(static_cast<int>(pos), 1);
    const float t = pos - static_cast<float>(lo);
    const D2D1_RECT_F pill = D2D1::RectF(Lerp(l.tabs[lo].left, l.tabs[lo + 1].left, t), l.tabs[0].top,
                                         Lerp(l.tabs[lo].right, l.tabs[lo + 1].right, t), l.tabs[0].bottom);
    ctx.canvas.FillRoundRect(pill, metrics::kRadiusControl, pal.selectFill);
    for (int i = 0; i < 3; ++i) {
        const D2D1_RECT_F& r = l.tabs[i];
        const Cmd cmd{CmdKind::SelectBank, i, -1, static_cast<double>(i)};
        const bool hover = ctx.frame.IsHovered(cmd);
        if (hover && i != active) {
            ctx.canvas.FillRoundRect(r, metrics::kRadiusControl, pal.surfaceElevated);
        }
        const std::wstring name = l.showTabNames ? ctx.frame.bankNames[static_cast<size_t>(i)] : TabNumber(i);
        ctx.canvas.TextEx(name.c_str(), i == active ? GpuCanvas::UiFont::BodyStrong : GpuCanvas::UiFont::Body,
                          shell::Inset(r, 8.0f, 0.0f), i == active ? pal.selectInk : (hover ? pal.inkPrimary : pal.inkSecondary),
                          DWRITE_TEXT_ALIGNMENT_CENTER);
        ctx.hits.PushClick(r, cmd, HitCursor::Hand, L"Switch profile");
    }
}

void DrawStatusChip(ViewCtx& ctx, const shell::TopBarLayout& l, bool open) noexcept {
    const MonoPalette& pal = ctx.pal;
    const D2D1_RECT_F& r = l.status;
    if (!shell::IsNonEmpty(r)) {
        return;
    }
    const shell::StatusText st = shell::DescribeStatus(ctx.frame);
    const Cmd cmd{CmdKind::StatusDetails};
    const bool hover = ctx.frame.IsHovered(cmd) || open;
    ctx.canvas.FillRoundRect(r, shell::RectH(r) * 0.5f, hover ? pal.selectFill : pal.surfaceElevated);
    if (st.problem || hover) {
        shell::StrokeBorder(ctx.canvas, r, shell::RectH(r) * 0.5f, st.problem ? pal.inkPrimary : pal.borderHover);
    }
    const float cy = (r.top + r.bottom) * 0.5f;
    const float cx = r.left + 16.0f;
    if (st.problem) {
        DrawIcon(ctx.canvas, Icon::Warning, D2D1::RectF(cx - 7.0f, cy - 7.0f, cx + 7.0f, cy + 7.0f), pal.inkPrimary);
    } else if (ctx.frame.runState == RunState::Running) {
        ctx.canvas.FillCircle(cx, cy, kStatusDot * 0.5f, pal.inkPrimary);
    } else if (ctx.frame.runState == RunState::Paused) {
        DrawIcon(ctx.canvas, Icon::Pause, D2D1::RectF(cx - 6.0f, cy - 6.0f, cx + 6.0f, cy + 6.0f), pal.inkPrimary);
    } else {
        ctx.canvas.StrokeCircle(cx, cy, kStatusDot * 0.5f, pal.inkSecondary, 1.5f);
    }
    if (l.showStatusText) {
        ctx.canvas.TextEx(st.chip, GpuCanvas::UiFont::Body, D2D1::RectF(r.left + 28.0f, r.top, r.right - 8.0f, r.bottom),
                          (st.problem || ctx.frame.runState != RunState::Ready) ? pal.inkPrimary : pal.inkSecondary);
    }
    ctx.hits.PushClick(r, cmd, HitCursor::Hand, L"Show status details");
}

} // namespace

namespace shell {

StatusText DescribeStatus(const UiFrame& f) noexcept {
    if (f.hardware == HardwareState::AdminRequired) {
        return {L"Needs administrator", L"Virtual mouse and keyboard are off",
                L"Its virtual mouse and keyboard need administrator rights. Restart Mask as administrator to turn them on. "
                L"Until then, only keys set to send with Windows work.", true};
    }
    if (f.hardware == HardwareState::Disconnected) {
        return {L"Not connected", L"Virtual devices are not connected",
                L"Clicks and keys can't be sent right now. Reconnect, and if that doesn't help, restart Mask as administrator.", true};
    }
    switch (f.runState) {
    case RunState::Running:
        return {L"Running", L"Running", f.activeInstances > 0U ? L"A flow is active right now."
                                                                : L"Mask is listening for your triggers.", false};
    case RunState::Paused:
        return {L"Paused", L"Paused", L"Triggers are ignored until you resume.", false};
    case RunState::Ready:
    default:
        if (f.hardware == HardwareState::Starting) {
            return {L"Starting\u2026", L"Starting", L"Setting up the virtual mouse and keyboard.", false};
        }
        return {L"Stopped", L"Stopped", L"Press Run to start listening for your triggers.", false};
    }
}

TopBarLayout ComputeTopBar(const GpuCanvas& canvas, const UiFrame& frame, const D2D1_RECT_F& bar) noexcept {
    using F = GpuCanvas::UiFont;
    const float cy = std::floor((bar.top + bar.bottom) * 0.5f);
    const float top = cy - kBtnH * 0.5f;
    const float bot = cy + kBtnH * 0.5f;
    const auto width = [&](const wchar_t* t, F f) { return std::ceil(canvas.MeasureTextEx(t, f)); };

    float tabW[3]{};
    for (int i = 0; i < 3; ++i) {
        tabW[i] = std::clamp(width(frame.bankNames[static_cast<size_t>(i)].c_str(), F::BodyStrong) + 24.0f, 56.0f, 148.0f);
    }
    const float statusW = width(DescribeStatus(frame).chip, F::Body) + 44.0f;
    const float pauseW = frame.runState == RunState::Ready ? 0.0f : width(PauseLabel(frame).c_str(), F::BodyStrong) + 44.0f;
    const float fileW = width(L"File", F::Body) + 40.0f;

    TopBarLayout l{};
    for (int step = 0; step < 4; ++step) {
        l.showStatusText = step < 2;
        l.showTabNames = step < 1;
        l.showWordmark = step < 3;

        float x = bar.left + kPadX;
        l.brand = D2D1::RectF(x, bar.top, x + (l.showWordmark ? 76.0f : 24.0f), bar.bottom);
        x = l.brand.right + 8.0f;
        l.fileBtn = D2D1::RectF(x, top, x + fileW, bot);
        x = l.fileBtn.right + 12.0f;
        for (int i = 0; i < 3; ++i) {
            const float w = l.showTabNames ? tabW[i] : 32.0f;
            l.tabs[i] = D2D1::RectF(x, top, x + w, bot);
            x += w + 2.0f;
        }

        float r = bar.right;
        l.closeBtn = D2D1::RectF(r - kCaptionBtnW, bar.top, r, bar.bottom - 1.0f);
        l.maxBtn = D2D1::RectF(l.closeBtn.left - kCaptionBtnW, bar.top, l.closeBtn.left, bar.bottom - 1.0f);
        l.minBtn = D2D1::RectF(l.maxBtn.left - kCaptionBtnW, bar.top, l.maxBtn.left, bar.bottom - 1.0f);
        r = l.minBtn.left - 8.0f;
        l.gearBtn = D2D1::RectF(r - kBtnH, top, r, bot);
        r = l.gearBtn.left - 4.0f;
        l.stopBtn = D2D1::RectF(r - kBtnH, top, r, bot);
        r = l.stopBtn.left - 12.0f;
        l.runBtn = D2D1::RectF(r - 88.0f, top, r, bot);
        r = l.runBtn.left - 8.0f;
        l.pauseBtn = pauseW > 0.0f ? D2D1::RectF(r - pauseW, top, r, bot) : D2D1::RectF(r, top, r, bot);
        r = pauseW > 0.0f ? l.pauseBtn.left - 8.0f : r;
        const float sw = l.showStatusText ? statusW : 32.0f;
        l.status = D2D1::RectF(r - sw, top, r, bot);
        if (l.status.left >= x + 16.0f) {
            return l;
        }
    }
    l.status = {};
    return l;
}

} // namespace shell

void RenderTopBar(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept {
    const D2D1_RECT_F& bar = layout.topBar;
    const MonoPalette& pal = ctx.pal;
    GpuCanvas& canvas = ctx.canvas;
    const UiFrame& f = ctx.frame;
    const bool running = f.runState == RunState::Running;

    canvas.FillRoundRect(bar, 0.0f, pal.panelBg);
    ctx.hits.PushPassive(bar);
    const shell::TopBarLayout l = shell::ComputeTopBar(canvas, f, bar);

    const float cy = (bar.top + bar.bottom) * 0.5f;
    DrawIcon(canvas, Icon::MaskGlyph, D2D1::RectF(l.brand.left, cy - 10.0f, l.brand.left + 20.0f, cy + 10.0f), pal.inkPrimary);
    if (l.showWordmark) {
        canvas.TextEx(L"Mask", GpuCanvas::UiFont::Brand,
                      D2D1::RectF(l.brand.left + 28.0f, bar.top, l.brand.right, bar.bottom - 1.0f), pal.inkPrimary);
    }

    Button(ctx, l.fileBtn, L"File", Cmd{CmdKind::OpenFileMenu}, ButtonStyle::Ghost, false, Icon::File);
    DrawTabs(ctx, l);
    DrawStatusChip(ctx, l, state.popover == Popover::Status);

    if (shell::IsNonEmpty(l.pauseBtn)) {
        Button(ctx, l.pauseBtn, PauseLabel(f).c_str(), Cmd{CmdKind::PauseToggle}, ButtonStyle::Outline, false,
               f.runState == RunState::Paused ? Icon::Play : Icon::Pause, L"Pause or resume every flow");
    }
    // The one solid button: it starts flows, and turns into an outlined Stop while they run.
    const bool stopped = f.runState == RunState::Ready;
    Button(ctx, l.runBtn, RunLabel(f.runState), Cmd{CmdKind::RunToggle}, stopped ? ButtonStyle::Primary : ButtonStyle::Outline,
           false, stopped ? Icon::Play : Icon::Stop, stopped ? L"Start listening for triggers" : L"Stop listening for triggers");
    IconButton(ctx, l.stopBtn, Icon::EmergencyStop, Cmd{CmdKind::Panic}, false,
               L"Emergency stop: ends every flow and releases all keys.\nWorks anywhere: Left Ctrl + Right Ctrl + Esc");
    IconButton(ctx, l.gearBtn, Icon::Gear, Cmd{CmdKind::OpenSettings}, f.settingsOpen, L"Settings");

    DrawCaptionButton(ctx, l.minBtn, Icon::Minimize, Cmd{CmdKind::WindowMinimize});
    DrawCaptionButton(ctx, l.maxBtn, f.maximized ? Icon::Restore : Icon::Maximize, Cmd{CmdKind::WindowMaximize});
    DrawCaptionButton(ctx, l.closeBtn, Icon::Close, Cmd{CmdKind::WindowClose});

    shell::HLine(canvas, bar.left, bar.right, bar.bottom - 1.0f, pal.borderSubtle);
    if (running) {
        canvas.FillRoundRect(D2D1::RectF(bar.left, bar.bottom - 2.0f, bar.right, bar.bottom), 0.0f, pal.accentFill);
    }
}

} // namespace mask::ui
