// Bottom status bar: what Mask is doing, whether inputs arrived, the emergency stop reminder,
// grid snap and zoom.

#include "shell_internal.hpp"

namespace mask::ui {

namespace shell {

std::wstring DeliverySentence(const UiFrame& f) {
    const uint64_t sent = f.clicks.sent + f.keys.sent;
    if (sent == 0U) {
        return {};
    }
    const uint64_t refused = f.clicks.refused + f.keys.refused;
    if (!f.clicks.canCheck && !f.keys.canCheck) {
        return L"Sent " + FormatCommaU64(sent) + L" inputs \u00B7 arrival can't be checked";
    }
    std::wstring s = L"Registered " + FormatCommaU64(f.clicks.confirmed + f.keys.confirmed) + L" of " +
                     FormatCommaU64(f.clicks.checkable + f.keys.checkable) + L" inputs";
    if (const uint64_t lost = f.clicks.lost + f.keys.lost; lost > 0U) {
        s += L" \u00B7 " + FormatCommaU64(lost) + L" lost";
    }
    if (refused > 0U) {
        s += L" \u00B7 " + FormatCommaU64(refused) + L" not sent";
    }
    return s;
}

} // namespace shell

void RenderStatusBar(ViewCtx& ctx, ShellState& state, const ShellLayout& layout) noexcept {
    const D2D1_RECT_F& bar = layout.statusBar;
    const MonoPalette& pal = ctx.pal;
    GpuCanvas& canvas = ctx.canvas;
    using F = GpuCanvas::UiFont;

    canvas.FillRoundRect(bar, 0.0f, pal.panelBg);
    shell::HLine(canvas, bar.left, bar.right, bar.top, pal.borderSubtle);
    ctx.hits.PushPassive(bar);

    // Right: zoom and grid snap.
    const float cy = (bar.top + bar.bottom) * 0.5f;
    const auto square = [&](float right) { return D2D1::RectF(right - 24.0f, cy - 11.0f, right, cy + 11.0f); };
    float r = bar.right - 8.0f;
    IconButton(ctx, square(r), Icon::Plus, Cmd{CmdKind::ZoomIn}, false, L"Zoom in (Ctrl + mouse wheel)");
    r -= 24.0f;
    const std::wstring zoom = std::to_wstring(state.zoomPct) + L"%";
    const D2D1_RECT_F zoomR = D2D1::RectF(r - 48.0f, cy - 11.0f, r, cy + 11.0f);
    const Cmd zoomCmd{CmdKind::ZoomReset};
    if (ctx.frame.IsHovered(zoomCmd)) {
        canvas.FillRoundRect(zoomR, metrics::kRadiusControl, pal.surfaceElevated);
    }
    canvas.TextEx(zoom.c_str(), F::MonoSmall, zoomR, pal.inkSecondary, DWRITE_TEXT_ALIGNMENT_CENTER);
    ctx.hits.PushClick(zoomR, zoomCmd, HitCursor::Hand, L"Back to 100%");
    r = zoomR.left;
    IconButton(ctx, square(r), Icon::Minus, Cmd{CmdKind::ZoomOut}, false, L"Zoom out (Ctrl + mouse wheel)");
    r -= 32.0f;
    IconButton(ctx, square(r), Icon::Grid, Cmd{CmdKind::ToggleGridSnap}, state.gridSnap,
               state.gridSnap ? L"Snap to grid is on (G)" : L"Snap to grid is off (G)");
    r -= 32.0f;

    // Left: one plain sentence, then the delivery result.
    const shell::StatusText st = shell::DescribeStatus(ctx.frame);
    std::wstring left = st.problem ? st.title : st.help;
    float x = bar.left + shell::kPadX;
    const float leftW = std::min(canvas.MeasureTextEx(left.c_str(), F::Small) + 4.0f, std::max(0.0f, r - x));
    canvas.TextEx(left.c_str(), F::Small, D2D1::RectF(x, bar.top, x + leftW, bar.bottom), pal.inkSecondary);
    x += leftW + 20.0f;

    if (const std::wstring d = shell::DeliverySentence(ctx.frame); !d.empty()) {
        const bool trouble = ctx.frame.clicks.lost + ctx.frame.keys.lost + ctx.frame.clicks.refused + ctx.frame.keys.refused > 0U;
        const float w = canvas.MeasureTextEx(d.c_str(), F::Small) + (trouble ? 30.0f : 12.0f);
        if (x + w < r) {
            const D2D1_RECT_F dr = D2D1::RectF(x, cy - 11.0f, x + w, cy + 11.0f);
            const Cmd cmd{CmdKind::StatusDetails, 1};
            if (ctx.frame.IsHovered(cmd)) {
                canvas.FillRoundRect(dr, metrics::kRadiusControl, pal.surfaceElevated);
            }
            float tx = dr.left + 6.0f;
            if (trouble) {
                DrawIcon(canvas, Icon::Warning, D2D1::RectF(tx, cy - 6.0f, tx + 12.0f, cy + 6.0f), pal.inkPrimary);
                tx += 18.0f;
            }
            canvas.TextEx(d.c_str(), F::Small, D2D1::RectF(tx, dr.top, dr.right, dr.bottom), trouble ? pal.inkPrimary : pal.inkSecondary);
            ctx.hits.PushClick(dr, cmd, HitCursor::Hand, L"Clicks and key presses that Windows received.\nA press and a release count as two inputs.");
            x += w + 20.0f;
        }
    }

    const std::wstring stop = L"Emergency stop: " + ctx.frame.panicLabel;
    const float stopW = canvas.MeasureTextEx(stop.c_str(), F::Small) + 4.0f;
    if (r - stopW > x) {
        canvas.TextEx(stop.c_str(), F::Small, D2D1::RectF(r - stopW, bar.top, r, bar.bottom), pal.inkMuted,
                      DWRITE_TEXT_ALIGNMENT_TRAILING);
    }
}

} // namespace mask::ui
