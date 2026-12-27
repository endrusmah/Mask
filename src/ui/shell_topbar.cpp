// Top bar (44px monochrome Swiss Instrument header), animated shell layout computation,
// and RenderShellChrome entry point.

#include "shell_internal.hpp"

#include <cstdio>

namespace mask::ui {

namespace {

constexpr uint64_t kKeyLeftW    = MotionKey("shell", 1, 0);
constexpr uint64_t kKeyRightW   = MotionKey("shell", 2, 0);
constexpr uint64_t kKeyBankPill = MotionKey("shell", 3, 0);

void DrawChromeIconButton(ViewCtx& ctx, const D2D1_RECT_F& r, Icon icon, const Cmd& cmd, bool active) noexcept {
    const bool hover = ctx.frame.IsHovered(cmd);
    const bool press = ctx.frame.IsPressed(cmd);
    const MonoPalette& pal = ctx.pal;

    if (active) {
        ctx.canvas.FillRoundRect(r, metrics::kRadiusControl, pal.accentFill);
        shell::StrokeBorder(ctx.canvas, r, metrics::kRadiusControl, pal.inkPrimary);
    } else if (press) {
        ctx.canvas.FillRoundRect(r, metrics::kRadiusControl, pal.accentFill, 0.9f);
    } else if (hover) {
        ctx.canvas.FillRoundRect(r, metrics::kRadiusControl, pal.surfaceElevated);
        shell::StrokeBorder(ctx.canvas, r, metrics::kRadiusControl, pal.borderHover);
    } else {
        shell::StrokeBorder(ctx.canvas, r, metrics::kRadiusControl, pal.borderSubtle);
    }

    const float pad = 5.0f;
    const uint32_t fg = (active || press) ? pal.accentInk : (hover ? pal.inkPrimary : pal.inkSecondary);
    DrawIcon(ctx.canvas, icon, shell::Inset(r, pad, pad), fg);
    ctx.hits.PushClick(r, cmd);
}

void DrawFileMenuButton(ViewCtx& ctx, const D2D1_RECT_F& r, bool open, bool compact) noexcept {
    const Cmd cmd{CmdKind::OpenFileMenu};
    const bool hover = ctx.frame.IsHovered(cmd);
    const bool press = ctx.frame.IsPressed(cmd);
    const MonoPalette& pal = ctx.pal;

    if (open || press) {
        ctx.canvas.FillRoundRect(r, metrics::kRadiusControl, pal.accentFill);
        shell::StrokeBorder(ctx.canvas, r, metrics::kRadiusControl, pal.inkPrimary);
    } else if (hover) {
        ctx.canvas.FillRoundRect(r, metrics::kRadiusControl, pal.surfaceElevated);
        shell::StrokeBorder(ctx.canvas, r, metrics::kRadiusControl, pal.borderHover);
    } else {
        shell::StrokeBorder(ctx.canvas, r, metrics::kRadiusControl, pal.borderSubtle);
    }

    const uint32_t fg = (open || press) ? pal.accentInk : (hover ? pal.inkPrimary : pal.inkSecondary);
    if (compact) {
        DrawIcon(ctx.canvas, Icon::File, shell::Inset(r, 5.0f, 5.0f), fg);
    } else {
        const float cy = (r.top + r.bottom) * 0.5f;
        DrawIcon(ctx.canvas, Icon::File, D2D1::RectF(r.left + 6.0f, cy - 6.0f, r.left + 18.0f, cy + 6.0f), fg);
        ctx.canvas.TextEx(L"FILE", GpuCanvas::UiFont::MonoBold,
                          D2D1::RectF(r.left + 20.0f, r.top, r.right - 4.0f, r.bottom),
                          fg, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    ctx.hits.PushClick(r, cmd);
}

void DrawCaptionButton(ViewCtx& ctx, const D2D1_RECT_F& r, Icon icon, const Cmd& cmd) noexcept {
    const bool hover = ctx.frame.IsHovered(cmd);
    const bool press = ctx.frame.IsPressed(cmd);
    const MonoPalette& pal = ctx.pal;

    if (press) {
        ctx.canvas.FillRoundRect(r, 0.0f, pal.accentFill);
    } else if (hover) {
        ctx.canvas.FillRoundRect(r, 0.0f, cmd.kind == CmdKind::WindowClose ? pal.accentFill : pal.surfaceElevated);
    }

    const bool invertIcon = press || (hover && cmd.kind == CmdKind::WindowClose);
    const uint32_t fg = invertIcon ? pal.accentInk : (hover ? pal.inkPrimary : pal.inkSecondary);
    const float cx = (r.left + r.right) * 0.5f;
    const float cy = (r.top + r.bottom) * 0.5f;
    DrawIcon(ctx.canvas, icon, D2D1::RectF(cx - 5.5f, cy - 5.5f, cx + 5.5f, cy + 5.5f), fg);
    ctx.hits.PushClick(r, cmd, HitCursor::Arrow);
}

void DrawBankSelector(ViewCtx& ctx, const D2D1_RECT_F& outer) noexcept {
    const MonoPalette& pal = ctx.pal;
    static constexpr const wchar_t* kLabels[3]{L"BANK 01", L"02", L"03"};
    static constexpr float kFrac[4]{0.0f, 0.48f, 0.74f, 1.0f};
    const float w = shell::RectW(outer);

    ctx.canvas.FillRoundRect(outer, metrics::kRadiusControl, pal.surfaceElevated);

    const int activeBank = std::clamp(ctx.frame.bankIndex, 0, 2);
    const float animIdx = ctx.motion.Animate(kKeyBankPill, static_cast<float>(activeBank), kSpringPill);
    const int lo = std::clamp(static_cast<int>(std::floor(animIdx)), 0, 2);
    const int hi = std::clamp(lo + 1, 0, 2);
    const float t = animIdx - static_cast<float>(lo);

    const float pillL = outer.left + w * Lerp(kFrac[lo], kFrac[hi], t);
    const float pillR = outer.left + w * Lerp(kFrac[lo + 1], kFrac[hi + 1], t);
    ctx.canvas.FillRoundRect(D2D1::RectF(pillL, outer.top, pillR, outer.bottom), metrics::kRadiusControl, pal.accentFill);

    for (int i = 0; i < 3; ++i) {
        const float sL = outer.left + w * kFrac[i];
        const float sR = outer.left + w * kFrac[i + 1];
        const D2D1_RECT_F seg = D2D1::RectF(sL, outer.top, sR, outer.bottom);
        const Cmd cmd{CmdKind::SelectBank, i, -1, static_cast<double>(i)};
        const bool isActive = (i == activeBank);
        const bool hover = !isActive && ctx.frame.IsHovered(cmd);

        if (hover) {
            ctx.canvas.FillRoundRect(seg, 0.0f, pal.borderSubtle, 0.55f);
        }
        if (i > 0) {
            shell::VLine(ctx.canvas, sL, outer.top + 1.0f, outer.bottom - 1.0f, pal.borderSubtle);
        }

        const uint32_t fg = isActive ? pal.accentInk : (hover ? pal.inkPrimary : pal.inkSecondary);
        ctx.canvas.TextEx(kLabels[i], GpuCanvas::UiFont::MonoBold, seg, fg,
                          DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        ctx.hits.PushClick(seg, cmd);
    }

    shell::StrokeBorder(ctx.canvas, outer, metrics::kRadiusControl, pal.borderHover);
}

void DrawPanicButton(ViewCtx& ctx, const D2D1_RECT_F& r, const std::wstring& label) noexcept {
    const Cmd cmd{CmdKind::Panic};
    const bool hover = ctx.frame.IsHovered(cmd);
    const bool press = ctx.frame.IsPressed(cmd);
    const MonoPalette& pal = ctx.pal;

    // 45-degree monochrome hazard hatching with crisp inner plate for guaranteed legibility.
    FillHazard(ctx.canvas, r, pal.hazardA, pal.hazardB, 6.0f, metrics::kRadiusControl);
    shell::StrokeBorder(ctx.canvas, r, metrics::kRadiusControl, pal.inkPrimary);

    const float plateInsetX = 6.0f;
    const float plateInsetY = 4.0f;
    const D2D1_RECT_F plate = shell::Inset(r, plateInsetX, plateInsetY);
    const uint32_t plateBg = (hover || press) ? pal.accentFill : pal.panelBg;
    const uint32_t plateFg = (hover || press) ? pal.accentInk : pal.inkPrimary;
    ctx.canvas.FillRoundRect(plate, 1.0f, plateBg);
    ctx.canvas.TextEx(label.c_str(), GpuCanvas::UiFont::MonoBold, plate, plateFg,
                      DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    ctx.hits.PushClick(r, cmd);
}

void DrawStatusReadouts(ViewCtx& ctx, const D2D1_RECT_F& zone) noexcept {
    if (shell::RectW(zone) < 88.0f) {
        return;
    }
    const MonoPalette& pal = ctx.pal;
    ctx.canvas.PushClip(zone);

    const float cy = (zone.top + zone.bottom) * 0.5f;
    const D2D1_RECT_F line1 = D2D1::RectF(zone.left + 12.0f, cy - 15.0f, zone.right - 8.0f, cy);
    const D2D1_RECT_F line2 = D2D1::RectF(zone.left + 12.0f, cy + 1.0f, zone.right - 8.0f, cy + 16.0f);

    float textX = line1.left;
    const wchar_t* statusText = L"STATUS: READY";
    uint32_t statusColor = pal.inkSecondary;

    switch (ctx.frame.runState) {
    case RunState::Running: {
        statusText = L"STATUS: RUNNING";
        statusColor = pal.inkPrimary;
        const float sqY = (line1.top + line1.bottom) * 0.5f;
        ctx.canvas.FillRoundRect(D2D1::RectF(textX, sqY - 3.0f, textX + 6.0f, sqY + 3.0f), 0.0f, pal.inkPrimary);
        textX += 11.0f;
        break;
    }
    case RunState::Paused: {
        statusText = L"STATUS: PAUSED";
        statusColor = pal.inkPrimary;
        const float sqY = (line1.top + line1.bottom) * 0.5f;
        shell::StrokeBorder(ctx.canvas, D2D1::RectF(textX, sqY - 3.0f, textX + 6.0f, sqY + 3.0f), 0.0f, pal.inkPrimary);
        textX += 11.0f;
        break;
    }
    case RunState::Ready:
    default:
        break;
    }

    ctx.canvas.TextEx(statusText, GpuCanvas::UiFont::MonoBold,
                      D2D1::RectF(textX, line1.top, line1.right, line1.bottom),
                      statusColor, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    const wchar_t* hwText = L"HARDWARE: STARTING";
    uint32_t hwColor = pal.inkSecondary;
    switch (ctx.frame.hardware) {
    case HardwareState::Connected:
        hwText = L"HARDWARE: CONNECTED";
        hwColor = pal.inkSecondary;
        break;
    case HardwareState::Disconnected:
        hwText = L"HARDWARE: DISCONNECTED";
        hwColor = pal.inkPrimary;
        break;
    case HardwareState::AdminRequired:
        hwText = L"HARDWARE: ADMIN REQUIRED";
        hwColor = pal.inkPrimary;
        break;
    case HardwareState::Starting:
    default:
        hwText = L"HARDWARE: STARTING";
        hwColor = pal.inkSecondary;
        break;
    }

    ctx.canvas.TextEx(hwText, GpuCanvas::UiFont::MonoSmall, line2, hwColor,
                      DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    ctx.canvas.PopClip();
}

} // namespace

ShellLayout ComputeShellLayout(const UiFrame& frame, ShellState& state, MotionSystem& motion) noexcept {
    state.ClampExpandedWidths();

    const float winW = std::max(320.0f, frame.windowW);
    const float winH = std::max(metrics::kTopBarH + metrics::kCanvasHeaderH + 40.0f, frame.windowH);

    const float leftTarget = state.leftCollapsed ? metrics::kRailW : state.leftExpandedW;
    const float rightTarget = state.rightCollapsed ? metrics::kRailW : state.rightExpandedW;

    if (state.dividerDragging == 1 && !state.leftCollapsed) {
        motion.Snap(kKeyLeftW, state.leftExpandedW);
        state.leftCurrentW = state.leftExpandedW;
    } else {
        state.leftCurrentW = motion.Animate(kKeyLeftW, leftTarget, kSpringPanel);
    }

    if (state.dividerDragging == 2 && !state.rightCollapsed) {
        motion.Snap(kKeyRightW, state.rightExpandedW);
        state.rightCurrentW = state.rightExpandedW;
    } else {
        state.rightCurrentW = motion.Animate(kKeyRightW, rightTarget, kSpringPanel);
    }

    float leftW = std::clamp(state.leftCurrentW, metrics::kRailW, metrics::kLeftMaxW);
    float rightW = std::clamp(state.rightCurrentW, metrics::kRailW, metrics::kRightMaxW);

    // Ensure the center canvas always keeps at least a narrow strip on very small windows.
    constexpr float kMinCenterW = 120.0f;
    if (leftW + rightW + kMinCenterW > winW) {
        const float avail = std::max(metrics::kRailW * 2.0f, winW - kMinCenterW);
        const float sum = std::max(1.0f, leftW + rightW);
        leftW = std::max(metrics::kRailW, avail * (leftW / sum));
        rightW = std::max(metrics::kRailW, avail - leftW);
    }

    const float bodyTop = metrics::kTopBarH;
    const float canvasTop = bodyTop + metrics::kCanvasHeaderH;
    const float halfDiv = metrics::kDividerHitW * 0.5f;

    ShellLayout layout{};
    layout.topBar = D2D1::RectF(0.0f, 0.0f, winW, metrics::kTopBarH);
    layout.leftPanel = D2D1::RectF(0.0f, bodyTop, leftW, winH);
    layout.leftDivider = D2D1::RectF(std::max(0.0f, leftW - halfDiv), bodyTop,
                                     std::min(winW, leftW + halfDiv), winH);
    layout.rightPanel = D2D1::RectF(winW - rightW, bodyTop, winW, winH);
    layout.rightDivider = D2D1::RectF(std::max(0.0f, winW - rightW - halfDiv), bodyTop,
                                      std::min(winW, winW - rightW + halfDiv), winH);
    layout.canvasHeader = D2D1::RectF(leftW, bodyTop, winW - rightW, canvasTop);
    layout.canvasBody = D2D1::RectF(leftW, canvasTop, winW - rightW, winH);

    // Derive content/rail cross-fade directly from animated width so text never collides.
    const float leftSpan = std::max(1.0f, state.leftExpandedW - metrics::kRailW);
    const float leftT = std::clamp((leftW - metrics::kRailW) / leftSpan, 0.0f, 1.0f);
    layout.leftContentAlpha = std::clamp((leftT - 0.18f) / 0.82f, 0.0f, 1.0f);
    layout.leftRailAlpha = std::clamp((0.28f - leftT) / 0.28f, 0.0f, 1.0f);

    const float rightSpan = std::max(1.0f, state.rightExpandedW - metrics::kRailW);
    const float rightT = std::clamp((rightW - metrics::kRailW) / rightSpan, 0.0f, 1.0f);
    layout.rightContentAlpha = std::clamp((rightT - 0.18f) / 0.82f, 0.0f, 1.0f);
    layout.rightRailAlpha = std::clamp((0.28f - rightT) / 0.28f, 0.0f, 1.0f);

    return layout;
}

void RenderTopBar(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept {
    const D2D1_RECT_F& bar = layout.topBar;
    const MonoPalette& pal = ctx.pal;
    GpuCanvas& canvas = ctx.canvas;

    canvas.FillRoundRect(bar, 0.0f, pal.panelBg);
    shell::HLine(canvas, bar.left, bar.right, bar.bottom - 1.0f, pal.borderSubtle);
    ctx.hits.PushPassive(bar);

    const float cy = (bar.top + bar.bottom) * 0.5f;
    const shell::TopBarAnchors anchors = shell::ComputeTopBarAnchors(canvas, bar);

    // ---- Left: Brand wordmark + Settings gear + File menu ----------------------------
    float x = bar.left + 12.0f;
    DrawIcon(canvas, Icon::MaskGlyph, D2D1::RectF(x, cy - 9.0f, x + 18.0f, cy + 9.0f), pal.inkPrimary);
    x += 26.0f;

    const float brandW = std::max(44.0f, canvas.MeasureTextEx(L"MASK", GpuCanvas::UiFont::Brand, 0.04f));
    canvas.TextEx(L"MASK", GpuCanvas::UiFont::Brand,
                  D2D1::RectF(x, bar.top, x + brandW + 4.0f, bar.bottom),
                  pal.inkPrimary, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, 1.0f, 0.04f);
    x += brandW;

    if (anchors.showSubtitle) {
        x += 8.0f;
        const float subW = std::max(108.0f, canvas.MeasureTextEx(L"// INPUT AUTOMATION", GpuCanvas::UiFont::MonoSmall));
        canvas.TextEx(L"// INPUT AUTOMATION", GpuCanvas::UiFont::MonoSmall,
                      D2D1::RectF(x, bar.top, x + subW + 4.0f, bar.bottom),
                      pal.inkMuted, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }

    DrawChromeIconButton(ctx, anchors.settingsBtn, Icon::Gear, Cmd{CmdKind::OpenSettings}, ctx.frame.settingsOpen);
    DrawFileMenuButton(ctx, anchors.fileBtn, state.fileMenuOpen, anchors.compactFileBtn);

    const float div1X = anchors.leftZoneEndX;
    shell::VLine(canvas, div1X, bar.top, bar.bottom - 1.0f, pal.borderSubtle);

    // ---- Center-Left: BANK 01 | 02 | 03 ----------------------------------------------
    const float bankL = div1X + shell::kPadX;
    const float bankW = 140.0f;
    const D2D1_RECT_F bankRect = D2D1::RectF(bankL, cy - shell::kTopBtnH * 0.5f,
                                             bankL + bankW, cy + shell::kTopBtnH * 0.5f);
    DrawBankSelector(ctx, bankRect);

    const float div2X = bankRect.right + shell::kPadX;
    shell::VLine(canvas, div2X, bar.top, bar.bottom - 1.0f, pal.borderSubtle);

    // ---- Right: RUN + PAUSE + PANIC + Window caption buttons -------------------------
    float rx = bar.right;

    const D2D1_RECT_F closeRect = D2D1::RectF(rx - shell::kCaptionBtnW, bar.top, rx, bar.bottom - 1.0f);
    rx = closeRect.left;
    const D2D1_RECT_F maxRect = D2D1::RectF(rx - shell::kCaptionBtnW, bar.top, rx, bar.bottom - 1.0f);
    rx = maxRect.left;
    const D2D1_RECT_F minRect = D2D1::RectF(rx - shell::kCaptionBtnW, bar.top, rx, bar.bottom - 1.0f);
    rx = minRect.left;

    DrawCaptionButton(ctx, minRect, Icon::Minimize, Cmd{CmdKind::WindowMinimize});
    DrawCaptionButton(ctx, maxRect, ctx.frame.maximized ? Icon::Restore : Icon::Maximize, Cmd{CmdKind::WindowMaximize});
    DrawCaptionButton(ctx, closeRect, Icon::Close, Cmd{CmdKind::WindowClose});

    shell::VLine(canvas, rx, bar.top, bar.bottom - 1.0f, pal.borderSubtle);
    rx -= shell::kPadX;

    const std::wstring panicText = L"PANIC: " + (ctx.frame.panicLabel.empty() ? std::wstring(L"L+R CTRL+ESC") : ctx.frame.panicLabel);
    const float panicW = std::clamp(canvas.MeasureTextEx(panicText.c_str(), GpuCanvas::UiFont::MonoBold) + 28.0f, 160.0f, 224.0f);
    const float actTop = cy - shell::kTopActionH * 0.5f;
    const float actBot = cy + shell::kTopActionH * 0.5f;

    const D2D1_RECT_F panicRect = D2D1::RectF(rx - panicW, actTop, rx, actBot);
    DrawPanicButton(ctx, panicRect, panicText);
    rx = panicRect.left - 8.0f;

    const std::wstring pauseLabel = L"PAUSE (" + (ctx.frame.pauseLabel.empty() ? std::wstring(L"F8") : ctx.frame.pauseLabel) + L")";
    const float pauseW = std::clamp(canvas.MeasureTextEx(pauseLabel.c_str(), GpuCanvas::UiFont::MonoBold) + 20.0f, 92.0f, 132.0f);
    const D2D1_RECT_F pauseRect = D2D1::RectF(rx - pauseW, actTop, rx, actBot);
    const bool isPaused = (ctx.frame.runState == RunState::Paused);
    Button(ctx, pauseRect, pauseLabel.c_str(), Cmd{CmdKind::PauseToggle},
           isPaused ? ButtonStyle::Primary : ButtonStyle::Outline, isPaused);
    rx = pauseRect.left - 6.0f;

    const float runW = 68.0f;
    const D2D1_RECT_F runRect = D2D1::RectF(rx - runW, actTop, rx, actBot);
    const bool isRunningOrPaused = (ctx.frame.runState != RunState::Ready);
    Button(ctx, runRect, L"RUN", Cmd{CmdKind::RunToggle},
           isRunningOrPaused ? ButtonStyle::Primary : ButtonStyle::Outline, isRunningOrPaused);
    rx = runRect.left - shell::kPadX;

    const float div3X = rx;
    if (div3X > div2X + 16.0f) {
        shell::VLine(canvas, div3X, bar.top, bar.bottom - 1.0f, pal.borderSubtle);
        // ---- Center: Stacked monochrome status & hardware readouts -------------------
        DrawStatusReadouts(ctx, D2D1::RectF(div2X, bar.top, div3X, bar.bottom - 1.0f));
    }
}

void RenderShellChrome(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept {
    RenderTopBar(ctx, state, layout);
    RenderPalette(ctx, state, layout);
    RenderCanvasHeader(ctx, state, layout);
    RenderInspectorPane(ctx, state, layout);
}

} // namespace mask::ui
