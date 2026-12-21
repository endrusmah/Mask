#include "ui/app_view_popovers.hpp"
#include "sensing/pixel_trigger_engine.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

namespace mask::app {

namespace {

[[nodiscard]] constexpr D2D1_RECT_F Rc(float l, float t, float r, float b) noexcept {
    return D2D1_RECT_F{ l, t, r, b };
}

[[nodiscard]] constexpr D2D1_RECT_F RcW(float x, float y, float w, float h) noexcept {
    return D2D1_RECT_F{ x, y, x + w, y + h };
}

[[nodiscard]] inline float Snap(float v) noexcept {
    return std::floor(v) + 0.5f;
}

[[nodiscard]] inline std::wstring TruncateFit(
    const mask::ui::GpuCanvas& canvas,
    const std::wstring& text,
    IDWriteTextFormat* fmt,
    float maxWidth
) noexcept {
    if (text.empty() || maxWidth <= 6.0f) {
        return {};
    }
    if (canvas.MeasureWidth(text.c_str(), fmt) <= maxWidth) {
        return text;
    }
    std::wstring s = text;
    while (!s.empty()) {
        s.pop_back();
        const std::wstring cand = s + L"\u2026";
        if (canvas.MeasureWidth(cand.c_str(), fmt) <= maxWidth) {
            return cand;
        }
    }
    return L"\u2026";
}

[[nodiscard]] constexpr UINT32 PackRgb(float r, float g, float b) noexcept {
    const uint32_t ri = static_cast<uint32_t>(std::clamp(static_cast<int>(r + 0.5f), 0, 255));
    const uint32_t gi = static_cast<uint32_t>(std::clamp(static_cast<int>(g + 0.5f), 0, 255));
    const uint32_t bi = static_cast<uint32_t>(std::clamp(static_cast<int>(b + 0.5f), 0, 255));
    return (ri << 16) | (gi << 8) | bi;
}

[[nodiscard]] const mask::rules::RuleChain* GetPopoverRule(const UiFrameState& state) noexcept {
    const auto* prof = state.ActiveProfilePtr();
    if (prof == nullptr || state.popoverRuleIdx < 0 ||
        static_cast<size_t>(state.popoverRuleIdx) >= prof->rules.size()) {
        return nullptr;
    }
    return &prof->rules[static_cast<size_t>(state.popoverRuleIdx)];
}

void DrawPopoverShell(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& r,
    const wchar_t* title,
    UiGlyph titleGlyph,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float alpha,
    UiAction closeAct = UiAction{ ActionKind::PopoverBackdrop, 0, 0 }
) noexcept {
    canvas.FillRadialGlow((r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f,
                          (r.right - r.left) * 0.60f, (r.bottom - r.top) * 0.60f,
                          pal.signal, 0.14f * alpha, UiTheme::Violet, 0.0f);
    canvas.FillRectRgba(r, 12.0f, UiTheme::GlassModal, alpha);
    canvas.StrokeGradientRoundRect(r, 12.0f, pal.signal, UiTheme::Violet, 1.45f, alpha, 0.22f * alpha);
    PushHit(canvas, hits, r, UiAction{ ActionKind::ModalSurface, 0, 0 }, false, false, HitRole::Action);

    DrawUiGlyph(canvas, titleGlyph, RcW(r.left + 12.0f, r.top + 11.0f, 15.0f, 15.0f),
                pal.signalHi, alpha, 1.35f);
    canvas.Text(title, canvas.fBodyStrong,
                Rc(r.left + 32.0f, r.top + 6.0f, r.right - 38.0f, r.top + 32.0f),
                UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

    const D2D1_RECT_F closeR = anim.ApplySqueeze(Rc(r.right - 30.0f, r.top + 7.0f, r.right - 8.0f, r.top + 29.0f),
                                                 EncodeUiActionKey(closeAct));
    if (state.IsHovered(closeAct)) {
        canvas.FillRoundRect(closeR, 5.0f, UiTheme::Raised, 0.85f * alpha);
    }
    DrawUiGlyph(canvas, UiGlyph::Close, RcW(closeR.left + 6.0f, closeR.top + 6.0f, 10.0f, 10.0f),
                UiTheme::Muted, alpha, 1.3f);
    PushHit(canvas, hits, closeR, closeAct, true, false, HitRole::Action);

    canvas.Line(r.left + 10.0f, Snap(r.top + 35.0f), r.right - 10.0f, Snap(r.top + 35.0f),
                0xFFFFFFU, 1.0f, 0.07f * alpha);
}

/// Draws standard vs cyan "Custom Node Timing" badge + "Reset Node" button.
void DrawOverrideBanner(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& r,
    bool isCustomOverride,
    UiAction resetAct,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float alpha
) noexcept {
    canvas.FillRoundRect(r, 7.0f, isCustomOverride ? pal.signal : UiTheme::Inset,
                         (isCustomOverride ? 0.14f : 0.78f) * alpha);
    canvas.StrokeRoundRect(r, 7.0f, isCustomOverride ? pal.signal : UiTheme::SlateLine,
                           1.0f, (isCustomOverride ? 0.80f : 0.60f) * alpha);

    canvas.FillCircle(r.left + 11.0f, (r.top + r.bottom) * 0.5f, 3.2f,
                      isCustomOverride ? pal.signalHi : UiTheme::Muted, alpha);
    canvas.Text(isCustomOverride ? L"Custom Node Timing" : L"Standard Node Timing",
                canvas.fMini, Rc(r.left + 20.0f, r.top, r.right - 108.0f, r.bottom),
                isCustomOverride ? pal.signalHi : UiTheme::Muted,
                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

    DrawGlassButton(canvas, Rc(r.right - 104.0f, r.top + 3.0f, r.right - 4.0f, r.bottom - 3.0f),
                    L"Reset Node", resetAct,
                    isCustomOverride ? UiBtnStyle::ChipOn : UiBtnStyle::Ghost,
                    state, anim, hits, canvas.fMini, alpha);
}

void DrawStepperRow(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& r,
    const wchar_t* label,
    const wchar_t* valStr,
    UiAction decAct,
    UiAction incAct,
    UiAction focusAct,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    float alpha,
    int32_t editFieldId = 0,
    int32_t editRuleIdx = -1,
    int32_t editNodeIdx = -1
) noexcept {
    const auto pal = mask::ui::GetAccentPalette(state.AccentPreset());
    canvas.FillRoundRect(r, 6.0f, UiTheme::Inset, 0.80f * alpha);
    canvas.StrokeRoundRect(r, 6.0f, UiTheme::SlateLine, 1.0f, 0.68f * alpha);
    const float labelW = std::min(74.0f, (r.right - r.left) * 0.40f);
    canvas.Text(label, canvas.fMini, Rc(r.left + 8.0f, r.top, r.left + labelW, r.bottom),
                UiTheme::Muted, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

    const float cy = (r.top + r.bottom) * 0.5f;
    const D2D1_RECT_F incR = Rc(r.right - 24.0f, cy - 10.0f, r.right - 4.0f, cy + 10.0f);
    const D2D1_RECT_F decR = Rc(incR.left - 22.0f, cy - 10.0f, incR.left - 2.0f, cy + 10.0f);
    const D2D1_RECT_F valR = Rc(r.left + labelW + 2.0f, r.top + 2.0f, decR.left - 4.0f, r.bottom - 2.0f);

    const bool editing = (editFieldId != 0 &&
                          state.inlineNumberFieldId == editFieldId &&
                          state.inlineNumberRuleIdx == editRuleIdx &&
                          state.inlineNumberNodeIdx == editNodeIdx);
    const bool valHovered = !focusAct.IsNone() && state.IsHovered(focusAct);

    if (editing) {
        canvas.FillRoundRect(valR, 4.0f, UiTheme::VoidBg, 0.96f * alpha);
        canvas.StrokeRoundRect(valR, 4.0f, pal.signalHi, 1.35f, alpha);
        const D2D1_RECT_F textR = Rc(valR.left + 4.0f, valR.top, valR.right - 4.0f, valR.bottom);
        const std::wstring& buf = state.inlineNumberBuffer;
        if (state.inlineNumberSelectAll && !buf.empty()) {
            const float textW = std::min(textR.right - textR.left, canvas.MeasureWidth(buf.c_str(), canvas.fSmall));
            const D2D1_RECT_F selR = Rc(std::max(textR.left, textR.right - textW - 2.0f),
                                        valR.top + 3.0f, textR.right, valR.bottom - 3.0f);
            canvas.FillRoundRect(selR, 3.0f, pal.signal, 0.28f * alpha);
        }
        canvas.PushClip(textR, false);
        canvas.Text(buf.c_str(), canvas.fSmall, textR, UiTheme::White,
                    DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        const size_t clampedCaret = std::min(state.inlineNumberCaret, buf.size());
        const std::wstring afterCaret = buf.substr(clampedCaret);
        const float afterW = afterCaret.empty() ? 0.0f : canvas.MeasureWidth(afterCaret.c_str(), canvas.fSmall);
        const float caretX = Snap(std::clamp(textR.right - afterW - 1.0f, textR.left + 1.0f, textR.right - 1.0f));
        canvas.Line(caretX, valR.top + 4.0f, caretX, valR.bottom - 4.0f, pal.signalHi, 1.5f, alpha);
        canvas.PopClip();
    } else {
        if (!focusAct.IsNone()) {
            canvas.FillRoundRect(valR, 4.0f, valHovered ? UiTheme::Raised : UiTheme::VoidBg,
                                 (valHovered ? 0.92f : 0.55f) * alpha);
            canvas.StrokeRoundRect(valR, 4.0f, valHovered ? pal.signal : UiTheme::SlateLine,
                                   valHovered ? 1.15f : 0.85f,
                                   (valHovered ? 0.95f : 0.50f) * alpha);
        }
        const D2D1_RECT_F textR = Rc(valR.left + 4.0f, valR.top, valR.right - 4.0f, valR.bottom);
        canvas.Text(valStr, canvas.fSmall, textR,
                    valHovered ? UiTheme::White : UiTheme::Ice,
                    DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    }

    if (!focusAct.IsNone()) {
        PushHit(canvas, hits, valR, focusAct, true, false, HitRole::Action);
    }
    DrawGlassButton(canvas, decR, L"-", decAct, UiBtnStyle::Chip, state, anim, hits, canvas.fSmall, alpha);
    DrawGlassButton(canvas, incR, L"+", incAct, UiBtnStyle::Chip, state, anim, hits, canvas.fSmall, alpha);
}

void DrawLocalJitterRow(
    mask::ui::GpuCanvas& canvas,
    float L,
    float R,
    float y,
    int32_t ruleIdx,
    int32_t nodeIdx,
    const std::optional<mask::rules::JitterConfig>& jitterOverride,
    int32_t jitterFieldId,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    float alpha
) noexcept {
    const auto effMode = jitterOverride.has_value() ? jitterOverride->mode : mask::rules::JitterMode::Exact;
    const uint8_t effPct = (jitterOverride.has_value() && effMode != mask::rules::JitterMode::Exact)
        ? jitterOverride->percent
        : 0U;

    const float totalW = R - L;
    const float lblW   = 60.0f;
    const float stepW  = 150.0f;
    const float chipsW = std::max(120.0f, totalW - lblW - stepW - 10.0f);
    const float cw     = (chipsW - 8.0f) / 3.0f;

    canvas.Text(L"Local Jitter", canvas.fMini, RcW(L, y, lblW, 26.0f), UiTheme::Muted,
                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

    const float cx0 = L + lblW + 4.0f;
    struct ModeOpt { mask::rules::JitterMode mode; const wchar_t* label; int32_t op; };
    static constexpr ModeOpt kOpts[3] = {
        { mask::rules::JitterMode::Exact,    L"Exact",    2 },
        { mask::rules::JitterMode::Uniform,  L"Uniform",  5 },
        { mask::rules::JitterMode::Gaussian, L"Gaussian", 6 },
    };
    for (int i = 0; i < 3; ++i) {
        const bool sel = (effMode == kOpts[i].mode);
        DrawGlassButton(canvas, RcW(cx0 + static_cast<float>(i) * (cw + 4.0f), y + 1.0f, cw, 24.0f),
                        kOpts[i].label,
                        UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(kOpts[i].op, nodeIdx) },
                        sel ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                        state, anim, hits, canvas.fMini, alpha);
    }

    wchar_t jb[20]{};
    std::swprintf(jb, std::size(jb), L"\u00B1%u%%", static_cast<unsigned>(effPct));
    DrawStepperRow(canvas, Rc(R - stepW, y, R, y + 26.0f), L"Jitter %", jb,
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(3, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(4, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(7, nodeIdx) },
                   state, anim, hits, alpha, jitterFieldId, ruleIdx, nodeIdx);
}

void DrawInlineTextBox(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& r,
    const wchar_t* placeholder,
    const std::wstring& value,
    bool focused,
    UiAction focusAct,
    const UiFrameState& state,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float alpha
) noexcept {
    const bool hov = state.IsHovered(focusAct);
    canvas.FillRoundRect(r, 6.0f, UiTheme::Inset, 0.88f * alpha);
    canvas.StrokeRoundRect(r, 6.0f, focused ? pal.signal : (hov ? UiTheme::SubtleHi : UiTheme::SlateLine),
                           focused ? 1.4f : 1.0f, alpha);
    const D2D1_RECT_F tr = Rc(r.left + 8.0f, r.top, r.right - 8.0f, r.bottom);
    if (value.empty() && !focused) {
        canvas.Text(placeholder, canvas.fSmall, tr, UiTheme::Faint,
                    DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    } else {
        const std::wstring shown = TruncateFit(canvas, value, canvas.fSmall, tr.right - tr.left - 2.0f);
        canvas.Text(shown.c_str(), canvas.fSmall, tr, UiTheme::Ice,
                    DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        if (focused) {
            const float cx = Snap(std::min(tr.right - 2.0f, tr.left + canvas.MeasureWidth(shown.c_str(), canvas.fSmall) + 1.0f));
            canvas.Line(cx, r.top + 5.0f, cx, r.bottom - 5.0f, pal.signalHi, 1.4f, alpha);
        }
    }
    PushHit(canvas, hits, r, focusAct, true, false, HitRole::Action);
}

// =====================================================================================
//  1. Profile Picker & New Profile & Running Window Picker
// =====================================================================================

void RenderProfilePickerPopover(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float winW,
    float winH,
    float alpha
) noexcept {
    const auto* ws = state.workspace;
    const size_t profCount = ws ? ws->profiles.size() : 0U;
    const size_t visibleCount = std::min<size_t>(profCount, 7U);
    const float popW = 420.0f;
    const float popH = std::min(460.0f, 146.0f + static_cast<float>(visibleCount) * 44.0f);
    const D2D1_RECT_F r = ComputeAnchoredPopoverRect(state.popoverAnchorRect, popW, popH, winW, winH);

    DrawPopoverShell(canvas, r, L"Profiles & Auto-Switch", UiGlyph::ShieldBadge, state, anim, hits, pal, alpha);

    float y = r.top + 44.0f;
    const float L = r.left + 12.0f;
    const float R = r.right - 12.0f;

    // Pinned Global Base Row
    {
        const D2D1_RECT_F gRow = Rc(L, y, R, y + 38.0f);
        const UiAction gAct{ ActionKind::SelectProfile, -1, 0 };
        const bool isActive = (ws == nullptr || ws->profiles.empty() || state.ActiveProfilePtr() == &ws->globalBase);
        const bool hov = state.IsHovered(gAct);
        canvas.FillRoundRect(gRow, 7.0f, isActive ? pal.signal : UiTheme::Inset, (isActive ? 0.16f : (hov ? 0.88f : 0.76f)) * alpha);
        canvas.StrokeRoundRect(gRow, 7.0f, isActive ? pal.signal : UiTheme::SlateLine, 1.0f, 0.80f * alpha);

        DrawUiGlyph(canvas, UiGlyph::Pin, RcW(gRow.left + 10.0f, gRow.top + 12.0f, 14.0f, 14.0f),
                    pal.signalHi, alpha, 1.35f);
        canvas.Text(L"Global Base", canvas.fBodyStrong,
                    Rc(gRow.left + 28.0f, gRow.top, gRow.left + 140.0f, gRow.bottom),
                    UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

        const size_t gRules = ws ? ws->globalBase.rules.size() : 0U;
        wchar_t gInfo[40]{};
        std::swprintf(gInfo, std::size(gInfo), L"%zu rules \u00B7 Pinned", gRules);
        canvas.Text(gInfo, canvas.fMini, Rc(gRow.left + 140.0f, gRow.top, gRow.right - 12.0f, gRow.bottom),
                    UiTheme::Muted, DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        PushHit(canvas, hits, gRow, gAct, true, false, HitRole::Action);
        y += 46.0f;
    }

    // Named Profiles
    if (ws != nullptr) {
        for (size_t i = 0U; i < visibleCount; ++i) {
            const auto& p = ws->profiles[i];
            const int32_t pi = static_cast<int32_t>(i);
            const D2D1_RECT_F row = Rc(L, y, R, y + 38.0f);
            const UiAction selAct{ ActionKind::SelectProfile, pi, 0 };
            const bool active = (ws->activeProfileIdx == i && state.ActiveProfilePtr() != &ws->globalBase);
            const bool hov = state.IsHovered(selAct);

            canvas.FillRoundRect(row, 7.0f, active ? pal.signal : UiTheme::Inset,
                                 (active ? 0.16f : (hov ? 0.88f : 0.72f)) * alpha);
            canvas.StrokeRoundRect(row, 7.0f, active ? pal.signal : UiTheme::SlateLine, 1.0f, 0.72f * alpha);

            const std::wstring wName = mask::rules::Utf8ToWide(p.name);
            canvas.Text(TruncateFit(canvas, wName, canvas.fSmall, 114.0f).c_str(), canvas.fSmall,
                        Rc(row.left + 10.0f, row.top + 3.0f, row.left + 126.0f, row.top + 21.0f),
                        UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

            wchar_t sub[64]{};
            if (!p.autoSwitch.matchExe.empty()) {
                std::swprintf(sub, std::size(sub), L"%ls \u00B7 %zu rules",
                              mask::rules::Utf8ToWide(p.autoSwitch.matchExe).c_str(), p.rules.size());
            } else {
                std::swprintf(sub, std::size(sub), L"%zu rules", p.rules.size());
            }
            canvas.Text(TruncateFit(canvas, sub, canvas.fMini, 146.0f).c_str(), canvas.fMini,
                        Rc(row.left + 10.0f, row.top + 20.0f, row.left + 160.0f, row.bottom - 2.0f),
                        UiTheme::Muted, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

            // Right-side row actions: Auto-Switch, Dup, Export, Del
            float rx = row.right - 6.0f;
            DrawGlassButton(canvas, Rc(rx - 30.0f, row.top + 7.0f, rx, row.bottom - 7.0f), L"Del",
                            UiAction{ ActionKind::DeleteProfile, pi, 0 }, UiBtnStyle::Danger, state, anim, hits, canvas.fMini, alpha);
            rx -= 34.0f;
            DrawGlassButton(canvas, Rc(rx - 44.0f, row.top + 7.0f, rx, row.bottom - 7.0f), L"JSON",
                            UiAction{ ActionKind::ExportProfileJson, pi, 0 }, UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
            rx -= 48.0f;
            DrawGlassButton(canvas, Rc(rx - 36.0f, row.top + 7.0f, rx, row.bottom - 7.0f), L"Dup",
                            UiAction{ ActionKind::DuplicateProfile, pi, 0 }, UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
            rx -= 40.0f;
            DrawGlassButton(canvas, Rc(rx - 48.0f, row.top + 7.0f, rx, row.bottom - 7.0f),
                            p.autoSwitch.enabled ? L"Auto" : L"Manual",
                            UiAction{ ActionKind::ToggleProfileAutoSwitch, pi, 0 },
                            p.autoSwitch.enabled ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);

            PushHit(canvas, hits, Rc(row.left, row.top, rx - 52.0f, row.bottom), selAct, true, false, HitRole::Action);
            y += 44.0f;
        }
    }

    // Footer Buttons
    const float fy = r.bottom - 42.0f;
    DrawGlassButton(canvas, RcW(L, fy, 150.0f, 30.0f), L"+ New Profile",
                    UiAction{ ActionKind::CreateProfile, -1, 0 },
                    UiBtnStyle::Primary, state, anim, hits, canvas.fSmall, alpha);
    DrawGlassButton(canvas, Rc(R - 140.0f, fy, R, fy + 30.0f), L"Import Profile JSON",
                    UiAction{ ActionKind::ImportProfileJson, -1, 0 },
                    UiBtnStyle::Secondary, state, anim, hits, canvas.fSmall, alpha);
}

void RenderNewProfilePopover(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float winW,
    float winH,
    float alpha
) noexcept {
    const float popW = 400.0f;
    const float popH = 296.0f;
    const D2D1_RECT_F r = ComputeAnchoredPopoverRect(state.popoverAnchorRect, popW, popH, winW, winH);
    DrawPopoverShell(canvas, r, L"Create New Profile", UiGlyph::Plus, state, anim, hits, pal, alpha);

    const float L = r.left + 14.0f;
    const float R = r.right - 14.0f;
    float y = r.top + 46.0f;

    canvas.Text(L"Profile Name", canvas.fMini, RcW(L, y, R - L, 16.0f), UiTheme::Muted);
    DrawInlineTextBox(canvas, RcW(L, y + 17.0f, R - L, 28.0f), L"e.g. Valorant Competitive",
                      state.inlineNumberFieldId == 2001 ? state.inlineNumberBuffer : L"",
                      state.inlineNumberFieldId == 2001,
                      UiAction{ ActionKind::RenameProfile, -1, 0 }, state, hits, pal, alpha);
    y += 52.0f;

    canvas.Text(L"Target Executable (.exe)", canvas.fMini, RcW(L, y, R - L, 16.0f), UiTheme::Muted);
    DrawInlineTextBox(canvas, RcW(L, y + 17.0f, R - L - 142.0f, 28.0f), L"e.g. VALORANT-Win64.exe",
                      state.inlineNumberFieldId == 2002 ? state.inlineNumberBuffer : L"",
                      state.inlineNumberFieldId == 2002,
                      UiAction{ ActionKind::EditProfileMatchExe, -1, 0 }, state, hits, pal, alpha);
    DrawGlassButton(canvas, Rc(R - 136.0f, y + 17.0f, R, y + 45.0f), L"Pick Running Window",
                    UiAction{ ActionKind::EditProfileMatchExe, -1, 1 },
                    UiBtnStyle::ChipOn, state, anim, hits, canvas.fMini, alpha);
    y += 52.0f;

    canvas.Text(L"Window Title Contains (optional)", canvas.fMini, RcW(L, y, R - L, 16.0f), UiTheme::Muted);
    DrawInlineTextBox(canvas, RcW(L, y + 17.0f, R - L, 28.0f), L"Any window title",
                      state.inlineNumberFieldId == 2003 ? state.inlineNumberBuffer : L"",
                      state.inlineNumberFieldId == 2003,
                      UiAction{ ActionKind::EditProfileMatchTitle, -1, 0 }, state, hits, pal, alpha);
    y += 54.0f;

    const float hw = (R - L - 8.0f) * 0.5f;
    DrawGlassButton(canvas, RcW(L, y, hw, 28.0f), L"Auto-Switch Enabled",
                    UiAction{ ActionKind::ToggleProfileAutoSwitch, -1, 0 },
                    UiBtnStyle::ChipOn, state, anim, hits, canvas.fMini, alpha);
    DrawGlassButton(canvas, RcW(L + hw + 8.0f, y, hw, 28.0f), L"Inherits Global Base",
                    UiAction{ ActionKind::ToggleProfileInheritsGlobal, -1, 0 },
                    UiBtnStyle::ChipOn, state, anim, hits, canvas.fMini, alpha);

    const float fy = r.bottom - 42.0f;
    DrawGlassButton(canvas, Rc(R - 130.0f, fy, R, fy + 30.0f), L"Create Profile",
                    UiAction{ ActionKind::CreateProfile, 0, 0 },
                    UiBtnStyle::Primary, state, anim, hits, canvas.fBodyStrong, alpha);
    DrawGlassButton(canvas, RcW(L, fy, 84.0f, 30.0f), L"Cancel",
                    UiAction{ ActionKind::PopoverBackdrop, 0, 0 },
                    UiBtnStyle::Ghost, state, anim, hits, canvas.fSmall, alpha);
}

void RenderRunningWindowPickerPopover(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float winW,
    float winH,
    float alpha
) noexcept {
    const size_t cnt = std::min<size_t>(state.runningAppCount, 9U);
    const float popW = 410.0f;
    const float popH = std::max(140.0f, 64.0f + static_cast<float>(std::max<size_t>(1U, cnt)) * 34.0f);
    const D2D1_RECT_F r = ComputeAnchoredPopoverRect(state.popoverAnchorRect, popW, popH, winW, winH);
    DrawPopoverShell(canvas, r, L"Pick Running Window", UiGlyph::Monitor, state, anim, hits, pal, alpha);

    float y = r.top + 44.0f;
    if (state.runningApps == nullptr || state.runningAppCount == 0U) {
        canvas.Text(L"No external visible desktop windows detected.", canvas.fSmall,
                    Rc(r.left + 14.0f, y, r.right - 14.0f, r.bottom - 14.0f),
                    UiTheme::Faint, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        return;
    }

    for (size_t i = 0U; i < cnt; ++i) {
        const auto& app = state.runningApps[i];
        const D2D1_RECT_F row = Rc(r.left + 10.0f, y, r.right - 10.0f, y + 30.0f);
        const UiAction act{ ActionKind::EditProfileMatchExe, static_cast<int32_t>(i), 2 };
        const bool hov = state.IsHovered(act);
        canvas.FillRoundRect(row, 6.0f, hov ? UiTheme::Raised : UiTheme::Inset, 0.85f * alpha);
        canvas.StrokeRoundRect(row, 6.0f, hov ? pal.signal : UiTheme::SlateLine, 1.0f, 0.72f * alpha);

        canvas.Text(TruncateFit(canvas, app.exeName, canvas.fSmall, 130.0f).c_str(), canvas.fSmall,
                    Rc(row.left + 8.0f, row.top, row.left + 142.0f, row.bottom),
                    pal.signalHi, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        canvas.Text(TruncateFit(canvas, app.windowTitle, canvas.fMini, row.right - row.left - 154.0f).c_str(),
                    canvas.fMini, Rc(row.left + 146.0f, row.top, row.right - 8.0f, row.bottom),
                    UiTheme::Muted, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        PushHit(canvas, hits, row, act, true, false, HitRole::Action);
        y += 34.0f;
    }
}

// =====================================================================================
//  2. Quick-Start Template Picker, Sort/Filter & Layer Filter
// =====================================================================================

void RenderTemplatePickerPopover(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float winW,
    float winH,
    float alpha
) noexcept {
    const float popW = 368.0f;
    const float popH = 368.0f;
    const D2D1_RECT_F r = ComputeAnchoredPopoverRect(state.popoverAnchorRect, popW, popH, winW, winH);
    DrawPopoverShell(canvas, r, L"Quick-Start Rule Templates", UiGlyph::Plus, state, anim, hits, pal, alpha,
                     UiAction{ ActionKind::CloseNewRulePicker, 0, 0 });

    struct TplDef {
        const wchar_t* title;
        const wchar_t* desc;
        UINT32         rgb;
        UiGlyph        glyph;
    };
    static constexpr TplDef kTemplates[5] = {
        { L"Blank Chain",         L"Empty trigger + action pipeline ready to customize", UiTheme::Ice,     UiGlyph::Plus       },
        { L"Simple Remap",        L"Rebind a key/button cleanly with optional suppression", UiTheme::Cyan,   UiGlyph::Keyboard   },
        { L"Rapid-Fire Repeat",   L"High-speed CPS / Duty or Down/Up pulse generator",   UiTheme::Violet,  UiGlyph::Repeat     },
        { L"Screen Trigger Bot",  L"Screen ROI / Color match condition \u2192 action",   UiTheme::Emerald, UiGlyph::Camera     },
        { L"Multi-Step Sequence", L"Timed combo workflow with waits, loops & branches",  UiTheme::Amber,   UiGlyph::Branch     },
    };

    float y = r.top + 44.0f;
    for (int i = 0; i < 5; ++i) {
        const D2D1_RECT_F card = Rc(r.left + 12.0f, y, r.right - 12.0f, y + 48.0f);
        const UiAction act{ ActionKind::CreateRuleFromTemplate, i, 0 };
        const bool hov = state.IsHovered(act);
        canvas.FillGlassPanel(card, 8.0f, UiTheme::GlassRgb, (hov ? 0.88f : 0.72f) * alpha, 0.24f * alpha, hov);
        canvas.StrokeRoundRect(card, 8.0f, hov ? kTemplates[i].rgb : UiTheme::SlateLine, 1.0f,
                               (hov ? 0.90f : 0.60f) * alpha);

        const D2D1_RECT_F icR = RcW(card.left + 10.0f, card.top + 11.0f, 26.0f, 26.0f);
        canvas.FillRoundRect(icR, 6.0f, kTemplates[i].rgb, 0.16f * alpha);
        DrawUiGlyph(canvas, kTemplates[i].glyph, RcW(icR.left + 5.0f, icR.top + 5.0f, 16.0f, 16.0f),
                    kTemplates[i].rgb, alpha, 1.4f);

        canvas.Text(kTemplates[i].title, canvas.fBodyStrong,
                    Rc(icR.right + 10.0f, card.top + 5.0f, card.right - 10.0f, card.top + 24.0f),
                    UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        canvas.Text(kTemplates[i].desc, canvas.fMini,
                    Rc(icR.right + 10.0f, card.top + 24.0f, card.right - 10.0f, card.bottom - 4.0f),
                    UiTheme::Muted, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

        PushHit(canvas, hits, card, act, true, false, HitRole::Action);
        y += 54.0f;
    }

    canvas.Line(r.left + 14.0f, Snap(r.top + 318.0f), r.right - 14.0f, Snap(r.top + 318.0f),
                0xFFFFFFU, 1.0f, 0.08f * alpha);
    DrawGlassButton(canvas, Rc(r.left + 12.0f, r.top + 328.0f, r.right - 12.0f, r.top + 356.0f),
                    L"Paste Rule from JSON Clipboard",
                    UiAction{ ActionKind::PasteRuleFromJson, 0, 0 },
                    UiBtnStyle::Secondary, state, anim, hits, canvas.fSmall, alpha);
}

void RenderSortFilterPopover(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float winW,
    float winH,
    float alpha
) noexcept {
    const size_t devRows = std::min<size_t>(state.physicalDeviceCount, 4U);
    const float popW = 264.0f;
    const float popH = 216.0f + static_cast<float>(devRows) * 28.0f;
    const D2D1_RECT_F r = ComputeAnchoredPopoverRect(state.popoverAnchorRect, popW, popH, winW, winH);
    DrawPopoverShell(canvas, r, L"Sort & Filter Chains", UiGlyph::SortBars, state, anim, hits, pal, alpha);

    const float L = r.left + 12.0f;
    const float R = r.right - 12.0f;
    float y = r.top + 44.0f;

    canvas.Text(L"SORT ORDER", canvas.fMini, RcW(L, y, R - L, 16.0f), UiTheme::Faint);
    y += 18.0f;
    static constexpr const wchar_t* kSortLbls[4] = { L"Priority", L"Active First", L"Name (A\u2013Z)", L"Category" };
    const float sw = (R - L - 6.0f) * 0.5f;
    for (int i = 0; i < 4; ++i) {
        const bool sel = (static_cast<int>(state.sortOrder) == i);
        DrawGlassButton(canvas, RcW(L + static_cast<float>(i % 2) * (sw + 6.0f), y + static_cast<float>(i / 2) * 28.0f, sw, 24.0f),
                        kSortLbls[i], UiAction{ ActionKind::FilterCategory, -2, i },
                        sel ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
    }
    y += 64.0f;

    DrawGlassButton(canvas, RcW(L, y, R - L, 26.0f),
                    state.filterEnabledOnly ? L"Showing Enabled Chains Only" : L"Show Enabled Chains Only",
                    UiAction{ ActionKind::FilterEnabledOnly, 0, 0 },
                    state.filterEnabledOnly ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                    state, anim, hits, canvas.fSmall, alpha);
    y += 34.0f;

    canvas.Text(L"DEVICE FILTER", canvas.fMini, RcW(L, y, R - L, 16.0f), UiTheme::Faint);
    y += 18.0f;
    const bool anyDev = state.filterDeviceId.empty() || state.filterDeviceId == "any";
    DrawGlassButton(canvas, RcW(L, y, R - L, 24.0f), L"All Devices",
                    UiAction{ ActionKind::FilterDevice, -1, 0 },
                    anyDev ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
    y += 28.0f;

    for (size_t i = 0U; i < devRows; ++i) {
        const auto& d = state.physicalDevices[i];
        const bool sel = (state.filterDeviceId == std::string_view(d.deviceIdHex));
        const wchar_t* lbl = (d.nickname[0] != L'\0') ? d.nickname : d.displayName;
        DrawGlassButton(canvas, RcW(L, y, R - L, 24.0f),
                        TruncateFit(canvas, lbl[0] ? lbl : L"HID Device", canvas.fMini, R - L - 16.0f).c_str(),
                        UiAction{ ActionKind::FilterDevice, static_cast<int32_t>(i), 0 },
                        sel ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
        y += 28.0f;
    }
}

void RenderLayerFilterPopover(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float winW,
    float winH,
    float alpha
) noexcept {
    const auto* prof = state.ActiveProfilePtr();
    const float popW = 240.0f;
    const float popH = 340.0f;
    const D2D1_RECT_F r = ComputeAnchoredPopoverRect(state.popoverAnchorRect, popW, popH, winW, winH);
    DrawPopoverShell(canvas, r, L"Filter by Layer", UiGlyph::Layers, state, anim, hits, pal, alpha);

    const float L = r.left + 12.0f;
    const float R = r.right - 12.0f;
    float y = r.top + 44.0f;

    DrawGlassButton(canvas, RcW(L, y, R - L, 26.0f), L"All Layers",
                    UiAction{ ActionKind::FilterLayer, -1, 0 },
                    (state.layerFilterIdx < 0) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                    state, anim, hits, canvas.fSmall, alpha);
    y += 32.0f;

    const float cw = (R - L - 6.0f) * 0.5f;
    for (int i = 0; i < 16; ++i) {
        const float cx = L + static_cast<float>(i % 2) * (cw + 6.0f);
        const float cy = y + static_cast<float>(i / 2) * 30.0f;
        const std::wstring lbl = FormatLayerLabel(prof, static_cast<uint8_t>(i));
        DrawGlassButton(canvas, RcW(cx, cy, cw, 25.0f),
                        TruncateFit(canvas, lbl, canvas.fMini, cw - 10.0f).c_str(),
                        UiAction{ ActionKind::FilterLayer, i, 0 },
                        (state.layerFilterIdx == i) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                        state, anim, hits, canvas.fMini, alpha);
    }
}

// =====================================================================================
//  3. Anchored Node Inspector Popovers
// =====================================================================================

void RenderNodeTriggerPopover(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float winW,
    float winH,
    float alpha
) noexcept {
    const auto* rule = GetPopoverRule(state);
    if (rule == nullptr) return;

    const int32_t ruleIdx = state.popoverRuleIdx;
    const auto& trig = rule->trigger;
    const float popW = 428.0f;
    const float popH = 408.0f;
    const D2D1_RECT_F r = ComputeAnchoredPopoverRect(state.popoverAnchorRect, popW, popH, winW, winH);
    DrawPopoverShell(canvas, r, L"Trigger Inspector", UiGlyph::Keyboard, state, anim, hits, pal, alpha);

    const float L = r.left + 12.0f;
    const float R = r.right - 12.0f;
    float y = r.top + 44.0f;

    // Bind Pill + Clear + Special Quick-Pick Row
    const bool listening = (state.bindingListenRuleIdx == ruleIdx && state.bindingListenNodeIdx == -1);
    const std::wstring bindTxt = listening
        ? L"Press any key / button\u2026"
        : FormatVkDisplayName(trig.vkCode, trig.codeStr);
    DrawGlassButton(canvas, RcW(L, y, R - L - 68.0f, 30.0f), bindTxt.c_str(),
                    UiAction{ ActionKind::TriggerListen, ruleIdx, -1 },
                    listening ? UiBtnStyle::Primary : UiBtnStyle::Secondary, state, anim, hits, canvas.fBodyStrong, alpha);
    DrawGlassButton(canvas, Rc(R - 62.0f, y, R, y + 30.0f), L"Clear",
                    UiAction{ ActionKind::TriggerClear, ruleIdx, -1 },
                    UiBtnStyle::Ghost, state, anim, hits, canvas.fSmall, alpha);
    y += 35.0f;

    // Special output/trigger picker pills (▾ quick pickers: LMB, RMB, M4, M5, WhlUp, WhlDn, Always)
    struct QuickTrig { const wchar_t* lbl; uint16_t vk; int32_t op; };
    static constexpr QuickTrig kQuick[7] = {
        { L"LMB",   VK_LBUTTON,               100 },
        { L"RMB",   VK_RBUTTON,               101 },
        { L"MMB",   VK_MBUTTON,               102 },
        { L"M4",    VK_XBUTTON1,              103 },
        { L"M5",    VK_XBUTTON2,              104 },
        { L"Whl\u2191", mask::core::kVkWheelUp,   105 },
        { L"Whl\u2193", mask::core::kVkWheelDown, 106 },
    };
    const float qw = (R - L - 6.0f * 4.0f) / 7.0f;
    for (int i = 0; i < 7; ++i) {
        DrawGlassButton(canvas, RcW(L + static_cast<float>(i) * (qw + 4.0f), y, qw, 22.0f),
                        kQuick[i].lbl, UiAction{ ActionKind::TriggerFieldEdit, ruleIdx, kQuick[i].op },
                        (trig.vkCode == kQuick[i].vk) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                        state, anim, hits, canvas.fMini, alpha);
    }
    y += 28.0f;

    // Trigger Type row
    static constexpr const wchar_t* kTypes[7] = { L"Key", L"Mouse", L"Wheel", L"Pad Btn", L"Pad Axis", L"Warp", L"Always" };
    const float tw = (R - L - 6.0f * 4.0f) / 7.0f;
    for (int i = 0; i < 7; ++i) {
        DrawGlassButton(canvas, RcW(L + static_cast<float>(i) * (tw + 4.0f), y, tw, 22.0f),
                        kTypes[i], UiAction{ ActionKind::TriggerSetType, ruleIdx, i },
                        (static_cast<int>(trig.type) == i) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                        state, anim, hits, canvas.fMini, alpha);
    }
    y += 30.0f;

    // All 10 Trigger Modes (2 rows x 5)
    canvas.Text(L"TRIGGER MODE", canvas.fMini, RcW(L, y, R - L, 15.0f), UiTheme::Faint);
    y += 16.0f;
    static constexpr const wchar_t* kModes[10] = {
        L"Hold", L"Toggle", L"Tap", L"2x Tap", L"3x Tap",
        L"Tap-Hold", L"Tap+Hold", L"Chord", L"SOCD", L"Always"
    };
    const float mw = (R - L - 4.0f * 4.0f) / 5.0f;
    for (int i = 0; i < 10; ++i) {
        DrawGlassButton(canvas, RcW(L + static_cast<float>(i % 5) * (mw + 4.0f), y + static_cast<float>(i / 5) * 26.0f, mw, 22.0f),
                        kModes[i], UiAction{ ActionKind::TriggerSetMode, ruleIdx, i },
                        (static_cast<int>(trig.mode) == i) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                        state, anim, hits, canvas.fMini, alpha);
    }
    y += 58.0f;

    // Timing Fields (2x2 grid)
    const float fw = (R - L - 8.0f) * 0.5f;
    wchar_t ttBuf[20]{}, cwBuf[20]{}, dbBuf[20]{}, htBuf[20]{};
    std::swprintf(ttBuf, std::size(ttBuf), L"%ums", static_cast<unsigned>(trig.tappingTermMs));
    std::swprintf(cwBuf, std::size(cwBuf), L"%ums", static_cast<unsigned>(trig.chordWindowMs));
    std::swprintf(dbBuf, std::size(dbBuf), L"%ums", static_cast<unsigned>(trig.debounceMs));
    std::swprintf(htBuf, std::size(htBuf), L"%ums", static_cast<unsigned>(trig.holdThresholdMs));

    DrawStepperRow(canvas, RcW(L, y, fw, 26.0f), L"Tap Term", ttBuf,
                   UiAction{ ActionKind::TriggerFieldEdit, ruleIdx, 0 },
                   UiAction{ ActionKind::TriggerFieldEdit, ruleIdx, 1 },
                   UiAction{ ActionKind::TriggerFieldEdit, ruleIdx, 2 },
                   state, anim, hits, alpha, 1, ruleIdx, -1);
    DrawStepperRow(canvas, RcW(L + fw + 8.0f, y, fw, 26.0f), L"Chord Win", cwBuf,
                   UiAction{ ActionKind::TriggerFieldEdit, ruleIdx, 3 },
                   UiAction{ ActionKind::TriggerFieldEdit, ruleIdx, 4 },
                   UiAction{ ActionKind::TriggerFieldEdit, ruleIdx, 5 },
                   state, anim, hits, alpha, 2, ruleIdx, -1);
    y += 30.0f;
    DrawStepperRow(canvas, RcW(L, y, fw, 26.0f), L"Debounce", dbBuf,
                   UiAction{ ActionKind::TriggerFieldEdit, ruleIdx, 6 },
                   UiAction{ ActionKind::TriggerFieldEdit, ruleIdx, 7 },
                   UiAction{ ActionKind::TriggerFieldEdit, ruleIdx, 8 },
                   state, anim, hits, alpha, 3, ruleIdx, -1);
    DrawStepperRow(canvas, RcW(L + fw + 8.0f, y, fw, 26.0f), L"Hold Thresh", htBuf,
                   UiAction{ ActionKind::TriggerFieldEdit, ruleIdx, 9 },
                   UiAction{ ActionKind::TriggerFieldEdit, ruleIdx, 10 },
                   UiAction{ ActionKind::TriggerFieldEdit, ruleIdx, 11 },
                   state, anim, hits, alpha, 4, ruleIdx, -1);
    y += 32.0f;

    // Permissive Hold & Hold on Other Key
    DrawGlassButton(canvas, RcW(L, y, fw, 24.0f), L"Permissive Hold",
                    UiAction{ ActionKind::TriggerTogglePermissiveHold, ruleIdx, 0 },
                    trig.permissiveHold ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
    DrawGlassButton(canvas, RcW(L + fw + 8.0f, y, fw, 24.0f), L"Hold on Other Key",
                    UiAction{ ActionKind::TriggerToggleHoldOnOther, ruleIdx, 0 },
                    trig.holdOnOtherKey ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
    y += 30.0f;

    // SOCD Mode + Secondary / Opposing Keys
    static constexpr const wchar_t* kSocd[4] = { L"Last Input", L"First Input", L"Neutral", L"Abs Primary" };
    const float sw = (R - L - 12.0f) / 4.0f;
    for (int i = 0; i < 4; ++i) {
        DrawGlassButton(canvas, RcW(L + static_cast<float>(i) * (sw + 4.0f), y, sw, 22.0f),
                        kSocd[i], UiAction{ ActionKind::TriggerSetSocdMode, ruleIdx, i },
                        (static_cast<int>(trig.socdMode) == i) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                        state, anim, hits, canvas.fMini, alpha);
    }
    y += 28.0f;

    // Secondary Chord / Opposing Codes row
    float sx = L;
    DrawGlassButton(canvas, RcW(sx, y, 104.0f, 24.0f), L"+ Chord/Opposing",
                    UiAction{ ActionKind::TriggerAddSecondaryCode, ruleIdx, 0 },
                    UiBtnStyle::Secondary, state, anim, hits, canvas.fMini, alpha);
    sx += 110.0f;
    for (size_t i = 0U; i < trig.secondaryCodes.size() && sx + 56.0f <= R; ++i) {
        const std::wstring lbl = FormatVkDisplayName(trig.secondaryCodes[i].vkCode, trig.secondaryCodes[i].codeStr) + L" \u00D7";
        const float cw = std::min(76.0f, std::ceil(canvas.MeasureWidth(lbl.c_str(), canvas.fMini)) + 16.0f);
        DrawGlassButton(canvas, RcW(sx, y, cw, 24.0f), lbl.c_str(),
                        UiAction{ ActionKind::TriggerRemoveSecondaryCode, ruleIdx, static_cast<int32_t>(i) },
                        UiBtnStyle::ChipOn, state, anim, hits, canvas.fMini, alpha);
        sx += cw + 4.0f;
    }
}

void RenderNodeConditionPopover(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float winW,
    float winH,
    float alpha
) noexcept {
    const auto* rule = GetPopoverRule(state);
    if (rule == nullptr || state.popoverNodeIdx < 0 ||
        static_cast<size_t>(state.popoverNodeIdx) >= rule->conditions.nodes.size()) {
        return;
    }
    const int32_t ruleIdx = state.popoverRuleIdx;
    const int32_t condIdx = state.popoverNodeIdx;
    const auto& cond = rule->conditions.nodes[static_cast<size_t>(condIdx)];

    const float popW = (cond.kind == mask::rules::ConditionKind::ScreenRoi) ? 472.0f : 456.0f;
    const float popH = (cond.kind == mask::rules::ConditionKind::ScreenRoi) ? 516.0f : 326.0f;
    const D2D1_RECT_F r = ComputeAnchoredPopoverRect(state.popoverAnchorRect, popW, popH, winW, winH);
    DrawPopoverShell(canvas, r, L"Condition Inspector", UiGlyph::Camera, state, anim, hits, pal, alpha);

    const float L = r.left + 12.0f;
    const float R = r.right - 12.0f;
    float y = r.top + 44.0f;

    // Kind Selector + NOT + AND/OR + Fail Policy + Delete
    static constexpr const wchar_t* kKinds[3] = { L"Screen ROI", L"Audio Peak", L"State / Var" };
    for (int i = 0; i < 3; ++i) {
        DrawGlassButton(canvas, RcW(L + static_cast<float>(i) * 86.0f, y, 82.0f, 24.0f), kKinds[i],
                        UiAction{ ActionKind::ConditionSetKind, ruleIdx, PackCondOp(i, condIdx) },
                        (static_cast<int>(cond.kind) == i) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                        state, anim, hits, canvas.fMini, alpha);
    }
    DrawGlassButton(canvas, Rc(R - 170.0f, y, R - 126.0f, y + 24.0f), L"NOT",
                    UiAction{ ActionKind::ConditionToggleInvert, ruleIdx, condIdx },
                    cond.invert ? UiBtnStyle::AmberPill : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
    DrawGlassButton(canvas, Rc(R - 122.0f, y, R - 50.0f, y + 24.0f),
                    cond.onFail == mask::rules::ConditionFailPolicy::SkipNextNode ? L"Skip Next" : L"Block",
                    UiAction{ ActionKind::ConditionCycleFailPolicy, ruleIdx, condIdx },
                    UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
    DrawGlassButton(canvas, Rc(R - 46.0f, y, R, y + 24.0f), L"Del",
                    UiAction{ ActionKind::ConditionDelete, ruleIdx, condIdx },
                    UiBtnStyle::Danger, state, anim, hits, canvas.fMini, alpha);
    y += 30.0f;

    if (cond.kind == mask::rules::ConditionKind::ScreenRoi) {
        const auto& roi = cond.screenRoi;

        // Top Card: 15x15 Live Loupe + Eyedropper + Capture Template + Screen Center + Channel Boxes + Live Telemetry
        const D2D1_RECT_F lpCard = Rc(L, y, R, y + 128.0f);
        canvas.FillGlassPanel(lpCard, 8.0f, UiTheme::GlassRgb, 0.78f * alpha, 0.24f * alpha, false);
        const D2D1_RECT_F loupeR = RcW(lpCard.left + 8.0f, lpCard.top + 16.0f, 96.0f, 96.0f);
        uint8_t tr = 0U, tg = 0U, tb = 0U;
        mask::triggers::PixelTriggerEngine::TargetColorToRgb(
            roi.colorSpace, roi.targetColor, tr, tg, tb);
        const UINT32 tgtRgb = PackRgb(
            static_cast<float>(tr), static_cast<float>(tg), static_cast<float>(tb));
        const bool live = (state.roiPreviewRuleIdx == ruleIdx && state.roiPreviewCondIdx == condIdx) ||
                          state.eyedropperActive;
        canvas.DrawColorSwatchAndLoupe(loupeR, tgtRgb,
                                       live ? state.roiPreview.loupePixels : nullptr,
                                       live ? state.roiPreview.loupeMatchMask : nullptr,
                                       15, static_cast<int>(roi.radiusPx), pal.signal,
                                       state.IsConditionMatched(static_cast<size_t>(ruleIdx), static_cast<size_t>(condIdx)),
                                       true);

        const float bx = loupeR.right + 10.0f;
        const float bw = lpCard.right - 10.0f - bx;
        const float hbw = (bw - 6.0f) * 0.5f;
        DrawGlassButton(canvas, RcW(bx, lpCard.top + 8.0f, hbw, 26.0f),
                        state.eyedropperActive ? L"Click Screen\u2026" : L"Eyedropper",
                        UiAction{ ActionKind::ConditionPickPixel, ruleIdx, condIdx },
                        state.eyedropperActive ? UiBtnStyle::Primary : UiBtnStyle::ChipOn,
                        state, anim, hits, canvas.fMini, alpha);
        DrawGlassButton(canvas, RcW(bx + hbw + 6.0f, lpCard.top + 8.0f, hbw, 26.0f), L"Capture Template",
                        UiAction{ ActionKind::ConditionCaptureTemplate, ruleIdx, condIdx },
                        UiBtnStyle::Secondary, state, anim, hits, canvas.fMini, alpha);

        // Screen Center + 3 clickable/typeable Target Color Channel boxes (fieldId 77..79)
        const float scW = 98.0f;
        DrawGlassButton(canvas, RcW(bx, lpCard.top + 38.0f, scW, 24.0f), L"Screen Center",
                        UiAction{ ActionKind::ConditionLockCenter, ruleIdx, condIdx },
                        (roi.anchor == mask::rules::RoiAnchor::ScreenCenter) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                        state, anim, hits, canvas.fMini, alpha);
        const float chX0 = bx + scW + 6.0f;
        const float chW  = (lpCard.right - 10.0f - chX0 - 8.0f) / 3.0f;
        static constexpr const wchar_t* kRgbCh[3] = { L"R", L"G", L"B" };
        static constexpr const wchar_t* kHsvCh[3] = { L"H", L"S", L"V" };
        static constexpr const wchar_t* kLabCh[3] = { L"L", L"a", L"b" };
        const wchar_t* const* chLabels = (roi.colorSpace == mask::rules::ColorSpaceMode::Hsv)
            ? kHsvCh
            : ((roi.colorSpace == mask::rules::ColorSpaceMode::CieLab) ? kLabCh : kRgbCh);

        for (int ch = 0; ch < 3; ++ch) {
            const D2D1_RECT_F chR = RcW(chX0 + static_cast<float>(ch) * (chW + 4.0f), lpCard.top + 38.0f, chW, 24.0f);
            const UiAction chAct{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(77 + ch, condIdx) };
            const bool editingCh = (state.inlineNumberFieldId == (77 + ch) &&
                                    state.inlineNumberRuleIdx == ruleIdx &&
                                    state.inlineNumberNodeIdx == condIdx);
            const bool hovCh = state.IsHovered(chAct);

            canvas.FillRoundRect(chR, 5.0f, editingCh ? UiTheme::VoidBg : (hovCh ? UiTheme::Raised : UiTheme::Inset),
                                 (editingCh ? 0.96f : 0.85f) * alpha);
            canvas.StrokeRoundRect(chR, 5.0f, editingCh ? pal.signalHi : (hovCh ? pal.signal : UiTheme::SlateLine),
                                   editingCh ? 1.35f : 1.0f, alpha);
            canvas.Text(chLabels[ch], canvas.fMini, RcW(chR.left + 5.0f, chR.top, 12.0f, 24.0f),
                        UiTheme::Muted, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

            const D2D1_RECT_F chValR = Rc(chR.left + 17.0f, chR.top + 2.0f, chR.right - 4.0f, chR.bottom - 2.0f);
            if (editingCh) {
                const std::wstring& buf = state.inlineNumberBuffer;
                if (state.inlineNumberSelectAll && !buf.empty()) {
                    const float textW = std::min(chValR.right - chValR.left, canvas.MeasureWidth(buf.c_str(), canvas.fMini));
                    const D2D1_RECT_F selR = Rc(std::max(chValR.left, chValR.right - textW - 2.0f),
                                                chValR.top + 2.0f, chValR.right, chValR.bottom - 2.0f);
                    canvas.FillRoundRect(selR, 3.0f, pal.signal, 0.28f * alpha);
                }
                canvas.PushClip(chValR, false);
                canvas.Text(buf.c_str(), canvas.fMini, chValR, UiTheme::White,
                            DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
                const size_t clampedCaret = std::min(state.inlineNumberCaret, buf.size());
                const std::wstring afterCaret = buf.substr(clampedCaret);
                const float afterW = afterCaret.empty() ? 0.0f : canvas.MeasureWidth(afterCaret.c_str(), canvas.fMini);
                const float caretX = Snap(std::clamp(chValR.right - afterW - 1.0f, chValR.left + 1.0f, chValR.right - 1.0f));
                canvas.Line(caretX, chValR.top + 3.0f, caretX, chValR.bottom - 3.0f, pal.signalHi, 1.4f, alpha);
                canvas.PopClip();
            } else {
                wchar_t chBuf[20]{};
                if (roi.colorSpace == mask::rules::ColorSpaceMode::Hsv) {
                    std::swprintf(chBuf, std::size(chBuf), (ch == 0) ? L"%.0f\u00B0" : L"%.0f%%", roi.targetColor[ch]);
                } else {
                    std::swprintf(chBuf, std::size(chBuf), L"%.0f", roi.targetColor[ch]);
                }
                canvas.Text(chBuf, canvas.fMini, chValR, hovCh ? UiTheme::White : UiTheme::Ice,
                            DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
            }
            PushHit(canvas, hits, chR, chAct, true, false, HitRole::Action);
        }

        // Tolerance / Leeway Bar (typeable fieldId 71)
        const float maxTol = (roi.colorSpace == mask::rules::ColorSpaceMode::Rgb)
            ? 255.0f
            : ((roi.colorSpace == mask::rules::ColorSpaceMode::Hsv) ? 180.0f : 150.0f);
        const float tolVal = std::clamp(roi.tolerance[0], 0.0f, maxTol);
        wchar_t tolLbl[32]{};
        if (std::fabs(tolVal - std::round(tolVal)) < 0.05f) {
            std::swprintf(tolLbl, std::size(tolLbl), L"\u00B1%.0f", tolVal);
        } else {
            std::swprintf(tolLbl, std::size(tolLbl), L"\u00B1%.1f", tolVal);
        }
        DrawStepperRow(canvas, RcW(bx, lpCard.top + 66.0f, bw, 26.0f), L"Tolerance", tolLbl,
                       UiAction{ ActionKind::ConditionSliderTol, ruleIdx, PackCondOp(static_cast<int32_t>(std::max(1.0f, tolVal - 5.0f)), condIdx) },
                       UiAction{ ActionKind::ConditionSliderTol, ruleIdx, PackCondOp(static_cast<int32_t>(std::min(maxTol, tolVal + 5.0f)), condIdx) },
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(71, condIdx) },
                       state, anim, hits, alpha, 71, ruleIdx, condIdx);

        // Live Capture Pipeline Telemetry + ATOMIC 1x1 + Sampled RGB/Delta + MATCH Badge
        const D2D1_RECT_F telR = RcW(bx, lpCard.top + 96.0f, bw, 24.0f);
        float tx = telR.left;
        if (roi.radiusPx == 0U) {
            const D2D1_RECT_F atomBadge = RcW(tx, telR.top + 2.0f, 70.0f, 20.0f);
            canvas.FillRoundRect(atomBadge, 4.0f, pal.signal, 0.20f * alpha);
            canvas.StrokeRoundRect(atomBadge, 4.0f, pal.signalHi, 1.0f, 0.90f * alpha);
            canvas.Text(L"ATOMIC 1x1", canvas.fMini, atomBadge, pal.signalHi,
                        DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
            tx += 76.0f;
        }
        const float matchPillW = 50.0f;
        const bool showMatch = live && state.roiPreview.isMatched;
        const float telRight = showMatch ? (telR.right - matchPillW - 4.0f) : telR.right;
        if (live) {
            const uint32_t pipeUs = (state.roiPreview.avgPipelineUs > 0U)
                ? state.roiPreview.avgPipelineUs
                : state.roiPreview.lastPipelineUs;
            const wchar_t* capKind = state.roiPreview.usingDxgi ? L"DXGI" : L"GDI";
            wchar_t pipeStr[32]{};
            if (pipeUs < 1000U) {
                std::swprintf(pipeStr, std::size(pipeStr), L"%ls %u us", capKind, static_cast<unsigned>(pipeUs));
            } else {
                const double pipeMs = static_cast<double>(pipeUs) / 1000.0;
                if (state.roiPreview.usingDxgi) {
                    std::swprintf(pipeStr, std::size(pipeStr), L"%ls %.2f ms", capKind, pipeMs);
                } else {
                    std::swprintf(pipeStr, std::size(pipeStr), L"%ls %.1f ms", capKind, pipeMs);
                }
            }
            wchar_t telBuf[80]{};
            std::swprintf(telBuf, std::size(telBuf), L"%ls \u00B7 %u,%u,%u \u0394%u",
                          pipeStr,
                          static_cast<unsigned>(state.roiPreview.sampledR),
                          static_cast<unsigned>(state.roiPreview.sampledG),
                          static_cast<unsigned>(state.roiPreview.sampledB),
                          static_cast<unsigned>(state.roiPreview.colorDelta));
            canvas.Text(TruncateFit(canvas, telBuf, canvas.fAxis, std::max(20.0f, telRight - tx)).c_str(),
                        canvas.fAxis, Rc(tx, telR.top, telRight, telR.bottom),
                        state.roiPreview.usingDxgi ? UiTheme::CyanHi : UiTheme::Muted,
                        DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
            if (showMatch) {
                const D2D1_RECT_F mBadge = Rc(telR.right - matchPillW, telR.top + 2.0f, telR.right, telR.bottom - 2.0f);
                canvas.FillRoundRect(mBadge, 5.0f, UiTheme::Emerald, 0.24f * alpha);
                canvas.StrokeRoundRect(mBadge, 5.0f, UiTheme::Emerald, 1.0f, 0.90f * alpha);
                canvas.Text(L"MATCH", canvas.fMini, mBadge, UiTheme::Emerald,
                            DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
            }
        } else {
            canvas.Text(L"Live preview standby", canvas.fAxis, Rc(tx, telR.top, telRight, telR.bottom),
                        UiTheme::Faint, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        }

        y = lpCard.bottom + 8.0f;

        // 5 Quick Color Preset Chips (Red, Purple, Yellow, Cyan, Green -> ops 60..64)
        {
            struct ColorPresetDef { const wchar_t* label; UINT32 rgb; };
            static constexpr ColorPresetDef kPresets[5] = {
                { L"Red",    0xFF2828U },
                { L"Purple", 0xBE2DFFU },
                { L"Yellow", 0xFFEB2DU },
                { L"Cyan",   0x28E6FFU },
                { L"Green",  0x2DEB5AU },
            };
            const float pw5 = (R - L - 16.0f) / 5.0f;
            for (int i = 0; i < 5; ++i) {
                const D2D1_RECT_F pr = RcW(L + static_cast<float>(i) * (pw5 + 4.0f), y, pw5, 24.0f);
                const UiAction pAct{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(60 + i, condIdx) };
                const int prR = static_cast<int>((kPresets[i].rgb >> 16U) & 0xFFU);
                const int prG = static_cast<int>((kPresets[i].rgb >> 8U) & 0xFFU);
                const int prB = static_cast<int>(kPresets[i].rgb & 0xFFU);
                const bool sel = (std::abs(static_cast<int>(tr) - prR) <= 5 &&
                                  std::abs(static_cast<int>(tg) - prG) <= 5 &&
                                  std::abs(static_cast<int>(tb) - prB) <= 5);
                const bool hov = state.IsHovered(pAct);
                const D2D1_RECT_F drawPr = anim.ApplySqueeze(pr, EncodeUiActionKey(pAct));
                canvas.FillRoundRect(drawPr, 6.0f, sel ? kPresets[i].rgb : (hov ? UiTheme::Raised : UiTheme::Inset),
                                     (sel ? 0.22f : 0.85f) * alpha);
                canvas.StrokeRoundRect(drawPr, 6.0f, sel ? kPresets[i].rgb : (hov ? pal.signal : UiTheme::SlateLine),
                                       1.0f, (sel ? 0.95f : 0.72f) * alpha);
                canvas.FillCircle(drawPr.left + 12.0f, (drawPr.top + drawPr.bottom) * 0.5f, 4.5f, kPresets[i].rgb, alpha);
                canvas.Text(kPresets[i].label, canvas.fMini,
                            Rc(drawPr.left + 21.0f, drawPr.top, drawPr.right - 4.0f, drawPr.bottom),
                            UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
                PushHit(canvas, hits, pr, pAct, true, false, HitRole::Action);
            }
            y += 30.0f;
        }

        // Color Space (HSV / CIELAB / RGB) + Match Mode (ColorMatch / ColorChange / TemplateSad)
        static constexpr const wchar_t* kCs[3] = { L"HSV", L"CIELAB", L"RGB" };
        static constexpr const wchar_t* kMm[3] = { L"Color Match", L"Color Change", L"Template SAD" };
        const float cw3 = (R - L - 8.0f) / 3.0f;
        for (int i = 0; i < 3; ++i) {
            DrawGlassButton(canvas, RcW(L + static_cast<float>(i) * (cw3 + 4.0f), y, cw3, 24.0f), kCs[i],
                            UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(i, condIdx) },
                            (static_cast<int>(roi.colorSpace) == i) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                            state, anim, hits, canvas.fMini, alpha);
        }
        y += 28.0f;
        for (int i = 0; i < 3; ++i) {
            DrawGlassButton(canvas, RcW(L + static_cast<float>(i) * (cw3 + 4.0f), y, cw3, 24.0f), kMm[i],
                            UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(3 + i, condIdx) },
                            (static_cast<int>(roi.matchMode) == i) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                            state, anim, hits, canvas.fMini, alpha);
        }
        y += 28.0f;

        // Match Rule + Anchor
        const float cw2 = (R - L - 4.0f) * 0.5f;
        DrawGlassButton(canvas, RcW(L, y, cw2, 24.0f), L"Any Pixel",
                        UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(6, condIdx) },
                        (roi.matchRule == mask::core::ColorTriggerMatchRule::AnyPixel) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                        state, anim, hits, canvas.fMini, alpha);
        DrawGlassButton(canvas, RcW(L + cw2 + 4.0f, y, cw2, 24.0f), L"Zone Average",
                        UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(7, condIdx) },
                        (roi.matchRule == mask::core::ColorTriggerMatchRule::ZoneAverage) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                        state, anim, hits, canvas.fMini, alpha);
        y += 28.0f;

        static constexpr const wchar_t* kAnchors[3] = { L"Fixed", L"Screen Center", L"Cursor Relative" };
        for (int i = 0; i < 3; ++i) {
            DrawGlassButton(canvas, RcW(L + static_cast<float>(i) * (cw3 + 4.0f), y, cw3, 24.0f), kAnchors[i],
                            UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(8 + i, condIdx) },
                            (static_cast<int>(roi.anchor) == i) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                            state, anim, hits, canvas.fMini, alpha);
        }
        y += 28.0f;

        // Monitor 0..7 + Zone Radius
        const int monCount = std::clamp<int>(static_cast<int>(state.monitorCount), 1, 8);
        const float monW = (R - L - static_cast<float>(monCount - 1) * 4.0f) / static_cast<float>(monCount);
        for (int m = 0; m < monCount; ++m) {
            wchar_t ml[12]{};
            std::swprintf(ml, std::size(ml), L"Mon %d", m + 1);
            DrawGlassButton(canvas, RcW(L + static_cast<float>(m) * (monW + 4.0f), y, monW, 24.0f), ml,
                            UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(11 + m, condIdx) },
                            (roi.monitorIndex == static_cast<uint8_t>(m)) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                            state, anim, hits, canvas.fMini, alpha);
        }
        y += 28.0f;

        static constexpr uint8_t kRads[5] = { 0U, 1U, 2U, 4U, 7U };
        static constexpr const wchar_t* kRadLbls[5] = { L"1x1 Atom", L"3x3", L"5x5", L"9x9", L"15x15" };
        const float rw5 = (R - L - 16.0f) / 5.0f;
        for (int i = 0; i < 5; ++i) {
            DrawGlassButton(canvas, RcW(L + static_cast<float>(i) * (rw5 + 4.0f), y, rw5, 24.0f), kRadLbls[i],
                            UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(19 + i, condIdx) },
                            (roi.radiusPx == kRads[i]) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                            state, anim, hits, canvas.fMini, alpha);
        }
        y += 30.0f;

        // Persistence frames + Offsets (all typeable: 72, 73, 74)
        wchar_t pf[16]{}, ox[16]{}, oy[16]{};
        std::swprintf(pf, std::size(pf), L"%u fr", static_cast<unsigned>(roi.persistenceFrames));
        std::swprintf(ox, std::size(ox), L"%d", roi.offsetX);
        std::swprintf(oy, std::size(oy), L"%d", roi.offsetY);
        const float w3 = (R - L - 8.0f) / 3.0f;
        DrawStepperRow(canvas, RcW(L, y, w3, 28.0f), L"Persist", pf,
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(24, condIdx) },
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(25, condIdx) },
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(72, condIdx) },
                       state, anim, hits, alpha, 72, ruleIdx, condIdx);
        DrawStepperRow(canvas, RcW(L + w3 + 4.0f, y, w3, 28.0f), L"Off X", ox,
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(28, condIdx) },
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(29, condIdx) },
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(73, condIdx) },
                       state, anim, hits, alpha, 73, ruleIdx, condIdx);
        DrawStepperRow(canvas, RcW(L + (w3 + 4.0f) * 2.0f, y, w3, 28.0f), L"Off Y", oy,
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(30, condIdx) },
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(31, condIdx) },
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(74, condIdx) },
                       state, anim, hits, alpha, 74, ruleIdx, condIdx);
        y += 34.0f;

        // Reaction Delay ms + Reaction Jitter ms (typeable: 75, 76)
        wchar_t rdBuf[24]{}, rjBuf[24]{};
        FormatCompactMs(roi.reactionDelayMs, rdBuf, std::size(rdBuf));
        FormatCompactMs(roi.reactionJitterMs, rjBuf, std::size(rjBuf));
        const float hw = (R - L - 8.0f) * 0.5f;
        DrawStepperRow(canvas, RcW(L, y, hw, 28.0f), L"Delay ms", rdBuf,
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(26, condIdx) },
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(27, condIdx) },
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(75, condIdx) },
                       state, anim, hits, alpha, 75, ruleIdx, condIdx);
        DrawStepperRow(canvas, RcW(L + hw + 8.0f, y, hw, 28.0f), L"Jitter ms", rjBuf,
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(53, condIdx) },
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(54, condIdx) },
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(76, condIdx) },
                       state, anim, hits, alpha, 76, ruleIdx, condIdx);
    } else if (cond.kind == mask::rules::ConditionKind::AudioPeak) {
        const auto& ap = cond.audioPeak;
        static constexpr const wchar_t* kBands[4] = { L"Full Band", L"Low (Bass)", L"Mid", L"High" };
        const float bw = (R - L - 12.0f) / 4.0f;
        for (int i = 0; i < 4; ++i) {
            DrawGlassButton(canvas, RcW(L + static_cast<float>(i) * (bw + 4.0f), y, bw, 26.0f), kBands[i],
                            UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(32 + i, condIdx) },
                            (static_cast<int>(ap.band) == i) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                            state, anim, hits, canvas.fMini, alpha);
        }
        y += 34.0f;

        // Live dB Meter
        const size_t bi = std::min<size_t>(static_cast<size_t>(ap.band), 3U);
        const float liveDb = static_cast<float>(state.audioDbX100[bi]) / 100.0f;
        const D2D1_RECT_F mBox = Rc(L, y, R, y + 48.0f);
        canvas.FillRoundRect(mBox, 8.0f, UiTheme::Inset, 0.85f * alpha);
        canvas.StrokeRoundRect(mBox, 8.0f, UiTheme::SlateLine, 1.0f, 0.70f * alpha);
        wchar_t dbInfo[64]{};
        std::swprintf(dbInfo, std::size(dbInfo), L"Live Level: %.1f dBFS  |  Threshold: %.1f dB", liveDb, ap.thresholdDb);
        canvas.Text(dbInfo, canvas.fSmall, Rc(mBox.left + 10.0f, mBox.top + 4.0f, mBox.right - 10.0f, mBox.top + 22.0f),
                    UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

        const D2D1_RECT_F barBg = Rc(mBox.left + 10.0f, mBox.top + 26.0f, mBox.right - 10.0f, mBox.bottom - 10.0f);
        canvas.FillRoundRect(barBg, 4.0f, UiTheme::VoidBg, alpha);
        const float normLive = std::clamp((liveDb + 60.0f) / 60.0f, 0.0f, 1.0f);
        const float normTh   = std::clamp((ap.thresholdDb + 60.0f) / 60.0f, 0.0f, 1.0f);
        canvas.FillRoundRect(RcW(barBg.left, barBg.top, (barBg.right - barBg.left) * normLive, barBg.bottom - barBg.top),
                             4.0f, (liveDb >= ap.thresholdDb) ? UiTheme::Emerald : pal.signal, alpha);
        const float tx = Snap(barBg.left + (barBg.right - barBg.left) * normTh);
        canvas.Line(tx, barBg.top - 3.0f, tx, barBg.bottom + 3.0f, UiTheme::Amber, 1.8f, alpha);
        y += 58.0f;

        wchar_t th[20]{}, pm[20]{};
        std::swprintf(th, std::size(th), L"%.0f dB", ap.thresholdDb);
        std::swprintf(pm, std::size(pm), L"%u ms", static_cast<unsigned>(ap.persistenceMs));
        DrawStepperRow(canvas, RcW(L, y, R - L, 30.0f), L"Threshold dB", th,
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(36, condIdx) },
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(37, condIdx) },
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(80, condIdx) },
                       state, anim, hits, alpha, 80, ruleIdx, condIdx);
        y += 36.0f;
        DrawStepperRow(canvas, RcW(L, y, R - L, 30.0f), L"Persistence", pm,
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(38, condIdx) },
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(39, condIdx) },
                       UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(81, condIdx) },
                       state, anim, hits, alpha, 81, ruleIdx, condIdx);
    } else {
        const auto& sc = cond.stateCheck;
        static constexpr const wchar_t* kSc[5] = { L"Key Held", L"Layer Is", L"Var Compare", L"Cooldown", L"Random %" };
        const float cw5 = (R - L - 16.0f) / 5.0f;
        for (int i = 0; i < 5; ++i) {
            DrawGlassButton(canvas, RcW(L + static_cast<float>(i) * (cw5 + 4.0f), y, cw5, 24.0f), kSc[i],
                            UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(40 + i, condIdx) },
                            (static_cast<int>(sc.kind) == i) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                            state, anim, hits, canvas.fMini, alpha);
        }
        y += 32.0f;

        if (sc.kind == mask::rules::StateCheckKind::KeyHeld) {
            DrawGlassButton(canvas, RcW(L, y, R - L, 32.0f),
                            (L"Target Key: " + FormatVkDisplayName(sc.vkCode, sc.codeStr)).c_str(),
                            UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(45, condIdx) },
                            UiBtnStyle::Secondary, state, anim, hits, canvas.fBodyStrong, alpha);
        } else if (sc.kind == mask::rules::StateCheckKind::LayerIs) {
            wchar_t lb[24]{};
            std::swprintf(lb, std::size(lb), L"Layer %u", static_cast<unsigned>(sc.layerId));
            DrawStepperRow(canvas, RcW(L, y, R - L, 32.0f), L"Target Layer", lb,
                           UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(46, condIdx) },
                           UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(47, condIdx) },
                           UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(82, condIdx) },
                           state, anim, hits, alpha, 82, ruleIdx, condIdx);
        } else if (sc.kind == mask::rules::StateCheckKind::VarCompare) {
            DrawInlineTextBox(canvas, RcW(L, y, R - L, 28.0f), L"Variable name",
                              mask::rules::Utf8ToWide(sc.varName), false,
                              UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(51, condIdx) },
                              state, hits, pal, alpha);
            y += 34.0f;
            static constexpr const wchar_t* kOps[6] = { L"==", L"!=", L">", L">=", L"<", L"<=" };
            const wchar_t* opStr = kOps[std::min<int>(static_cast<int>(sc.compareOp), 5)];
            DrawGlassButton(canvas, RcW(L, y, 74.0f, 28.0f), opStr,
                            UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(48, condIdx) },
                            UiBtnStyle::ChipOn, state, anim, hits, canvas.fBodyStrong, alpha);
            wchar_t vb[24]{};
            std::swprintf(vb, std::size(vb), L"%.1f", sc.compareVal);
            DrawStepperRow(canvas, Rc(L + 80.0f, y, R, y + 28.0f), L"Value", vb,
                           UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(49, condIdx) },
                           UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(50, condIdx) },
                           UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(52, condIdx) },
                           state, anim, hits, alpha, 70, ruleIdx, condIdx);
        } else if (sc.kind == mask::rules::StateCheckKind::CooldownReady) {
            DrawInlineTextBox(canvas, RcW(L, y, R - L, 28.0f), L"Cooldown name",
                              mask::rules::Utf8ToWide(sc.varName), false,
                              UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(51, condIdx) },
                              state, hits, pal, alpha);
        } else {
            wchar_t pct[16]{};
            std::swprintf(pct, std::size(pct), L"%.0f%%", sc.compareVal);
            DrawStepperRow(canvas, RcW(L, y, R - L, 32.0f), L"Chance %", pct,
                           UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(49, condIdx) },
                           UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(50, condIdx) },
                           UiAction{ ActionKind::ConditionFieldEdit, ruleIdx, PackCondOp(83, condIdx) },
                           state, anim, hits, alpha, 83, ruleIdx, condIdx);
        }
    }
}

void RenderKeyActionInspectorBody(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& area,
    const mask::rules::RuleChain& rule,
    int32_t ruleIdx,
    int32_t nodeIdx,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float alpha
) noexcept {
    const auto& ka = rule.actions[static_cast<size_t>(nodeIdx)].keyAction;
    const bool hasCustom = ka.jitterOverride.has_value() ||
                           (ka.mode == mask::rules::KeyActionMode::Tap &&
                            (std::fabs(ka.downMs - 15.0) > 0.05 || ka.upMs > 0.05));

    const float L = area.left;
    const float R = area.right;
    float y = area.top;

    DrawOverrideBanner(canvas, RcW(L, y, R - L, 26.0f), hasCustom,
                       UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(0, nodeIdx) },
                       state, anim, hits, pal, alpha);
    y += 32.0f;

    const bool listening = (state.bindingListenRuleIdx == ruleIdx && state.bindingListenNodeIdx == nodeIdx);
    const std::wstring keyLbl = listening ? L"Listening\u2026" : FormatVkDisplayName(ka.vkCode, ka.codeStr);
    DrawGlassButton(canvas, RcW(L, y, R - L, 30.0f), keyLbl.c_str(),
                    UiAction{ ActionKind::ActionListenKey, ruleIdx, nodeIdx },
                    listening ? UiBtnStyle::Primary : UiBtnStyle::Secondary, state, anim, hits, canvas.fBodyStrong, alpha);
    y += 36.0f;

    static constexpr const wchar_t* kQuickLbl[7] = { L"LMB", L"RMB", L"MMB", L"M4", L"M5", L"Whl\u2191", L"Whl\u2193" };
    static constexpr uint16_t kQuickVk[7] = {
        VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2, mask::core::kVkWheelUp, mask::core::kVkWheelDown
    };
    const float qw = (R - L - 24.0f) / 7.0f;
    for (int i = 0; i < 7; ++i) {
        DrawGlassButton(canvas, RcW(L + static_cast<float>(i) * (qw + 4.0f), y, qw, 22.0f), kQuickLbl[i],
                        UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(20 + i, nodeIdx) },
                        (ka.vkCode == kQuickVk[i]) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                        state, anim, hits, canvas.fMini, alpha);
    }
    y += 28.0f;

    static constexpr const wchar_t* kModes[4] = { L"Tap", L"Hold Held", L"Down Only", L"Up Only" };
    const float mw = (R - L - 12.0f) / 4.0f;
    for (int i = 0; i < 4; ++i) {
        DrawGlassButton(canvas, RcW(L + static_cast<float>(i) * (mw + 4.0f), y, mw, 24.0f), kModes[i],
                        UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(10 + i, nodeIdx) },
                        (static_cast<int>(ka.mode) == i) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                        state, anim, hits, canvas.fMini, alpha);
    }
    y += 30.0f;

    wchar_t dBuf[24]{}, uBuf[24]{};
    FormatCompactMs(ka.downMs, dBuf, std::size(dBuf));
    FormatCompactMs(ka.upMs,   uBuf, std::size(uBuf));
    const float hw = (R - L - 8.0f) * 0.5f;
    DrawStepperRow(canvas, RcW(L, y, hw, 28.0f), L"Down ms", dBuf,
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(14, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(15, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(16, nodeIdx) },
                   state, anim, hits, alpha, 10, ruleIdx, nodeIdx);
    DrawStepperRow(canvas, RcW(L + hw + 8.0f, y, hw, 28.0f), L"Up ms", uBuf,
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(17, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(18, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(19, nodeIdx) },
                   state, anim, hits, alpha, 11, ruleIdx, nodeIdx);
    y += 34.0f;

    DrawLocalJitterRow(canvas, L, R, y, ruleIdx, nodeIdx, ka.jitterOverride, 12, state, anim, hits, alpha);
}

void RenderNodeKeyActionPopover(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float winW,
    float winH,
    float alpha
) noexcept {
    const auto* rule = GetPopoverRule(state);
    if (rule == nullptr || state.popoverNodeIdx < 0 ||
        static_cast<size_t>(state.popoverNodeIdx) >= rule->actions.size()) {
        return;
    }
    const float popW = 420.0f;
    const float popH = 266.0f;
    const D2D1_RECT_F r = ComputeAnchoredPopoverRect(state.popoverAnchorRect, popW, popH, winW, winH);
    DrawPopoverShell(canvas, r, L"Key Action Inspector", UiGlyph::Keyboard, state, anim, hits, pal, alpha);
    RenderKeyActionInspectorBody(canvas, Rc(r.left + 12.0f, r.top + 44.0f, r.right - 12.0f, r.bottom - 10.0f),
                                 *rule, state.popoverRuleIdx, state.popoverNodeIdx, state, anim, hits, pal, alpha);
}

void RenderRepeatInspectorBody(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& area,
    const mask::rules::RuleChain& rule,
    int32_t ruleIdx,
    int32_t nodeIdx,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float alpha
) noexcept {
    const auto& rep = rule.actions[static_cast<size_t>(nodeIdx)].repeatOutput;
    const bool unstable = rep.IsUnstableTiming();
    const bool hasCustom = rep.jitterOverride.has_value();

    const float L = area.left;
    const float R = area.right;
    float y = area.top;

    DrawOverrideBanner(canvas, RcW(L, y, R - L, 26.0f), hasCustom,
                       UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(0, nodeIdx) },
                       state, anim, hits, pal, alpha);
    y += 32.0f;

    const bool listening = (state.bindingListenRuleIdx == ruleIdx && state.bindingListenNodeIdx == nodeIdx);
    const std::wstring keyLbl = listening ? L"Listening\u2026" : FormatVkDisplayName(rep.vkCode, rep.codeStr);
    const float hw = (R - L - 8.0f) * 0.5f;
    DrawGlassButton(canvas, RcW(L, y, hw, 28.0f), keyLbl.c_str(),
                    UiAction{ ActionKind::ActionListenKey, ruleIdx, nodeIdx },
                    listening ? UiBtnStyle::Primary : UiBtnStyle::Secondary, state, anim, hits, canvas.fBodyStrong, alpha);
    const bool isDownUp = (rep.timingMode == mask::rules::RepeatTimingMode::DownUpMs);
    DrawGlassButton(canvas, RcW(L + hw + 8.0f, y, hw, 28.0f),
                    isDownUp ? L"Mode: Down / Up (ms)" : L"Mode: CPS + Duty %",
                    UiAction{ ActionKind::ActionToggleTimingMode, ruleIdx, nodeIdx },
                    UiBtnStyle::ChipOn, state, anim, hits, canvas.fSmall, alpha);
    y += 34.0f;

    const D2D1_RECT_F oscR = RcW(L, y, R - L, 56.0f);
    canvas.FillRoundRect(oscR, 8.0f, UiTheme::VoidBg, 0.90f * alpha);
    canvas.StrokeRoundRect(oscR, 8.0f, unstable ? UiTheme::Amber : pal.signal, 1.0f, 0.72f * alpha);
    const double jitPct = (rep.jitterOverride.has_value() && rep.jitterOverride->mode != mask::rules::JitterMode::Exact)
        ? static_cast<double>(rep.jitterOverride->percent)
        : 0.0;
    canvas.DrawOscilloscopeWave(oscR, rep.EffectiveCps(), rep.dutyPct, jitPct,
                                anim.AmbientEnabled() ? anim.ambientPhase : 0.0f,
                                unstable ? UiTheme::Amber : pal.signal);
    y += 62.0f;

    if (unstable) {
        const D2D1_RECT_F warnR = RcW(L, y, R - L, 28.0f);
        canvas.FillRoundRect(warnR, 6.0f, UiTheme::Amber, 0.16f * alpha);
        canvas.StrokeRoundRect(warnR, 6.0f, UiTheme::Amber, 1.0f, 0.85f * alpha);
        DrawUiGlyph(canvas, UiGlyph::Warning, RcW(warnR.left + 8.0f, warnR.top + 7.0f, 14.0f, 14.0f),
                    UiTheme::Amber, alpha, 1.4f);
        canvas.Text(L">1000 CPS or <0.05 ms \u2014 OS/game queues may coalesce",
                    canvas.fMini, Rc(warnR.left + 26.0f, warnR.top, warnR.right - 8.0f, warnR.bottom),
                    UiTheme::Amber, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        y += 34.0f;
    }

    if (!isDownUp) {
        wchar_t cpsBuf[24]{}, dutyBuf[24]{};
        FormatCompactCps(rep.cps, cpsBuf, std::size(cpsBuf));
        std::swprintf(dutyBuf, std::size(dutyBuf), L"%.0f%%", rep.dutyPct);
        DrawStepperRow(canvas, RcW(L, y, hw, 28.0f), L"Rate (CPS)", cpsBuf,
                       UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(30, nodeIdx) },
                       UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(31, nodeIdx) },
                       UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(32, nodeIdx) },
                       state, anim, hits, alpha, 20, ruleIdx, nodeIdx);
        DrawStepperRow(canvas, RcW(L + hw + 8.0f, y, hw, 28.0f), L"Duty %", dutyBuf,
                       UiAction{ ActionKind::ActionDutySlider, ruleIdx, PackNodeOp(static_cast<int32_t>(std::max(1.0, rep.dutyPct - 5.0)), nodeIdx) },
                       UiAction{ ActionKind::ActionDutySlider, ruleIdx, PackNodeOp(static_cast<int32_t>(std::min(99.0, rep.dutyPct + 5.0)), nodeIdx) },
                       UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(48, nodeIdx) },
                       state, anim, hits, alpha, 24, ruleIdx, nodeIdx);
    } else {
        wchar_t dBuf[24]{}, uBuf[24]{};
        FormatCompactMs(rep.downMs, dBuf, std::size(dBuf));
        FormatCompactMs(rep.upMs,   uBuf, std::size(uBuf));
        DrawStepperRow(canvas, RcW(L, y, hw, 28.0f), L"Down ms", dBuf,
                       UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(33, nodeIdx) },
                       UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(34, nodeIdx) },
                       UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(35, nodeIdx) },
                       state, anim, hits, alpha, 21, ruleIdx, nodeIdx);
        DrawStepperRow(canvas, RcW(L + hw + 8.0f, y, hw, 28.0f), L"Up ms", uBuf,
                       UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(36, nodeIdx) },
                       UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(37, nodeIdx) },
                       UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(38, nodeIdx) },
                       state, anim, hits, alpha, 22, ruleIdx, nodeIdx);
    }
    y += 34.0f;

    wchar_t repBuf[20]{}, dxBuf[20]{}, dyBuf[20]{};
    if (rep.repeats == 0U) std::swprintf(repBuf, std::size(repBuf), L"\u221E");
    else std::swprintf(repBuf, std::size(repBuf), L"%u", static_cast<unsigned>(rep.repeats));
    std::swprintf(dxBuf, std::size(dxBuf), L"%+d", rep.mouseDeltaX);
    std::swprintf(dyBuf, std::size(dyBuf), L"%+d", rep.mouseDeltaY);

    const float w3 = (R - L - 8.0f) / 3.0f;
    DrawStepperRow(canvas, RcW(L, y, w3, 26.0f), L"Repeats", repBuf,
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(39, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(40, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(41, nodeIdx) },
                   state, anim, hits, alpha, 23, ruleIdx, nodeIdx);
    DrawStepperRow(canvas, RcW(L + w3 + 4.0f, y, w3, 26.0f), L"Move X", dxBuf,
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(42, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(43, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(46, nodeIdx) },
                   state, anim, hits, alpha, 25, ruleIdx, nodeIdx);
    DrawStepperRow(canvas, RcW(L + (w3 + 4.0f) * 2.0f, y, w3, 26.0f), L"Move Y", dyBuf,
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(44, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(45, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(47, nodeIdx) },
                   state, anim, hits, alpha, 26, ruleIdx, nodeIdx);
    y += 32.0f;

    DrawLocalJitterRow(canvas, L, R, y, ruleIdx, nodeIdx, rep.jitterOverride, 27, state, anim, hits, alpha);
}

void RenderNodeRepeatPopover(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float winW,
    float winH,
    float alpha
) noexcept {
    const auto* rule = GetPopoverRule(state);
    if (rule == nullptr || state.popoverNodeIdx < 0 ||
        static_cast<size_t>(state.popoverNodeIdx) >= rule->actions.size()) {
        return;
    }
    const bool unstable = rule->actions[static_cast<size_t>(state.popoverNodeIdx)].repeatOutput.IsUnstableTiming();
    const float popW = 436.0f;
    const float popH = unstable ? 372.0f : 338.0f;
    const D2D1_RECT_F r = ComputeAnchoredPopoverRect(state.popoverAnchorRect, popW, popH, winW, winH);
    DrawPopoverShell(canvas, r, L"Repeat Output Inspector", UiGlyph::Repeat, state, anim, hits, pal, alpha);
    RenderRepeatInspectorBody(canvas, Rc(r.left + 12.0f, r.top + 44.0f, r.right - 12.0f, r.bottom - 10.0f),
                              *rule, state.popoverRuleIdx, state.popoverNodeIdx, state, anim, hits, pal, alpha);
}

void RenderPointerDeltaInspectorBody(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& area,
    const mask::rules::RuleChain& rule,
    int32_t ruleIdx,
    int32_t nodeIdx,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float alpha
) noexcept {
    const auto& pd = rule.actions[static_cast<size_t>(nodeIdx)].pointerDelta;
    const float L = area.left;
    const float R = area.right;
    float y = area.top;

    static constexpr const wchar_t* kPdModes[3] = { L"Relative Bezier", L"Absolute Move", L"Scroll" };
    const float mw3 = (R - L - 8.0f) / 3.0f;
    for (int i = 0; i < 3; ++i) {
        DrawGlassButton(canvas, RcW(L + static_cast<float>(i) * (mw3 + 4.0f), y, mw3, 24.0f), kPdModes[i],
                        UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(50 + i, nodeIdx) },
                        (static_cast<int>(pd.mode) == i) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                        state, anim, hits, canvas.fMini, alpha);
    }
    y += 30.0f;

    const D2D1_RECT_F graphR = RcW(L, y, R - L, 114.0f);
    canvas.FillRoundRect(graphR, 8.0f, UiTheme::VoidBg, 0.90f * alpha);
    canvas.StrokeRoundRect(graphR, 8.0f, pal.signal, 1.0f, 0.70f * alpha);
    std::vector<float> xy;
    xy.reserve(pd.curve.size() * 2U);
    for (const auto& pt : pd.curve) {
        xy.push_back(pt.x);
        xy.push_back(pt.y);
    }
    canvas.DrawOffsetCurveGraph(graphR, xy.empty() ? nullptr : xy.data(),
                                static_cast<int>(pd.curve.size()), pal.signal);
    y += 120.0f;

    const float hw = (R - L - 8.0f) * 0.5f;
    DrawGlassButton(canvas, RcW(L, y, hw, 24.0f), L"+ Add Bezier Point",
                    UiAction{ ActionKind::ActionCurveAddPoint, ruleIdx, nodeIdx },
                    UiBtnStyle::ChipOn, state, anim, hits, canvas.fMini, alpha);
    DrawGlassButton(canvas, RcW(L + hw + 8.0f, y, hw, 24.0f), L"Reset Curve",
                    UiAction{ ActionKind::ActionCurveReset, ruleIdx, nodeIdx },
                    UiBtnStyle::Ghost, state, anim, hits, canvas.fMini, alpha);
    y += 30.0f;

    float px = L;
    for (size_t p = 0U; p < std::min<size_t>(pd.curve.size(), 4U); ++p) {
        wchar_t ptLbl[24]{};
        std::swprintf(ptLbl, std::size(ptLbl), L"P%zu(%.0f,%.0f)", p, pd.curve[p].x, pd.curve[p].y);
        const float pw = (R - L - 12.0f) / 4.0f;
        DrawGlassButton(canvas, RcW(px, y, pw, 22.0f), ptLbl,
                        UiAction{ ActionKind::ActionCurveDrag, ruleIdx, PackNodeOp(static_cast<int32_t>(p), nodeIdx) },
                        UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
        px += pw + 4.0f;
    }
    y += 28.0f;

    wchar_t dur[20]{}, sm[20]{}, vx[20]{}, vy[20]{};
    FormatCompactMs(pd.durationMs, dur, std::size(dur));
    std::swprintf(sm, std::size(sm), L"%.2f", pd.smoothing);
    std::swprintf(vx, std::size(vx), L"%.1fpx", pd.variancePx[0]);
    std::swprintf(vy, std::size(vy), L"%.1fpx", pd.variancePx[1]);

    DrawStepperRow(canvas, RcW(L, y, hw, 26.0f), L"Duration", dur,
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(53, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(54, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(55, nodeIdx) },
                   state, anim, hits, alpha, 30, ruleIdx, nodeIdx);
    DrawStepperRow(canvas, RcW(L + hw + 8.0f, y, hw, 26.0f), L"Smoothing", sm,
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(56, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(57, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(62, nodeIdx) },
                   state, anim, hits, alpha, 31, ruleIdx, nodeIdx);
    y += 30.0f;
    DrawStepperRow(canvas, RcW(L, y, hw, 26.0f), L"Variance X", vx,
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(58, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(59, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(63, nodeIdx) },
                   state, anim, hits, alpha, 32, ruleIdx, nodeIdx);
    DrawStepperRow(canvas, RcW(L + hw + 8.0f, y, hw, 26.0f), L"Variance Y", vy,
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(60, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(61, nodeIdx) },
                   UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(64, nodeIdx) },
                   state, anim, hits, alpha, 33, ruleIdx, nodeIdx);
}

void RenderNodePointerDeltaPopover(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float winW,
    float winH,
    float alpha
) noexcept {
    const auto* rule = GetPopoverRule(state);
    if (rule == nullptr || state.popoverNodeIdx < 0 ||
        static_cast<size_t>(state.popoverNodeIdx) >= rule->actions.size()) {
        return;
    }
    const float popW = 428.0f;
    const float popH = 362.0f;
    const D2D1_RECT_F r = ComputeAnchoredPopoverRect(state.popoverAnchorRect, popW, popH, winW, winH);
    DrawPopoverShell(canvas, r, L"Pointer Delta & Offset Curve", UiGlyph::Curve, state, anim, hits, pal, alpha);
    RenderPointerDeltaInspectorBody(canvas, Rc(r.left + 12.0f, r.top + 44.0f, r.right - 12.0f, r.bottom - 10.0f),
                                    *rule, state.popoverRuleIdx, state.popoverNodeIdx, state, anim, hits, pal, alpha);
}

void RenderNodeWaitLoopInspectorBody(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& area,
    const mask::rules::RuleChain& rule,
    int32_t ruleIdx,
    int32_t nodeIdx,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float alpha
) noexcept {
    using K = mask::rules::ActionNodeKind;
    const auto& act = rule.actions[static_cast<size_t>(nodeIdx)];
    const float L = area.left;
    const float R = area.right;
    const float hw = (R - L - 8.0f) * 0.5f;
    float y = area.top;

    switch (act.kind) {
        case K::Wait: {
            const auto& w = act.wait;
            const bool hasCustom = w.jitterOverride.has_value();
            DrawOverrideBanner(canvas, RcW(L, y, R - L, 26.0f), hasCustom,
                               UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(0, nodeIdx) },
                               state, anim, hits, pal, alpha);
            y += 32.0f;

            wchar_t msBuf[20]{}, toBuf[20]{};
            FormatCompactMs(w.waitMs, msBuf, std::size(msBuf));
            std::swprintf(toBuf, std::size(toBuf), L"%ums", static_cast<unsigned>(w.timeoutMs));
            DrawStepperRow(canvas, RcW(L, y, R - L, 28.0f), L"Delay (ms)", msBuf,
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(70, nodeIdx) },
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(71, nodeIdx) },
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(72, nodeIdx) },
                           state, anim, hits, alpha, 40, ruleIdx, nodeIdx);
            y += 34.0f;

            DrawGlassButton(canvas, RcW(L, y, hw, 26.0f),
                            w.waitUntilCondition ? L"Wait Until: ON" : L"Wait Until: OFF",
                            UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(73, nodeIdx) },
                            w.waitUntilCondition ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                            state, anim, hits, canvas.fMini, alpha);
            DrawStepperRow(canvas, RcW(L + hw + 8.0f, y, hw, 26.0f), L"Timeout", toBuf,
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(74, nodeIdx) },
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(75, nodeIdx) },
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(79, nodeIdx) },
                           state, anim, hits, alpha, 41, ruleIdx, nodeIdx);
            y += 32.0f;

            if (w.waitUntilCondition) {
                static constexpr const wchar_t* kConds[3] = { L"Screen ROI", L"Audio Peak", L"State Check" };
                const float w3 = (R - L - 8.0f) / 3.0f;
                for (int i = 0; i < 3; ++i) {
                    DrawGlassButton(canvas, RcW(L + static_cast<float>(i) * (w3 + 4.0f), y, w3, 24.0f), kConds[i],
                                    UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(76 + i, nodeIdx) },
                                    (static_cast<int>(w.condition.kind) == i) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                                    state, anim, hits, canvas.fMini, alpha);
                }
                y += 30.0f;
            }
            DrawLocalJitterRow(canvas, L, R, y, ruleIdx, nodeIdx, w.jitterOverride, 42, state, anim, hits, alpha);
            break;
        }
        case K::LoopStart: {
            const auto& ls = act.loopStart;
            wchar_t cnt[20]{};
            if (ls.count == 0U) std::swprintf(cnt, std::size(cnt), L"\u221E (0)");
            else std::swprintf(cnt, std::size(cnt), L"%u\u00D7", static_cast<unsigned>(ls.count));
            DrawStepperRow(canvas, RcW(L, y, R - L, 28.0f), L"Loop Count", cnt,
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(80, nodeIdx) },
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(81, nodeIdx) },
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(82, nodeIdx) },
                           state, anim, hits, alpha, 50, ruleIdx, nodeIdx);
            y += 34.0f;
            DrawGlassButton(canvas, RcW(L, y, hw, 26.0f), L"While Trigger Held",
                            UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(83, nodeIdx) },
                            ls.whileHeld ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
            DrawGlassButton(canvas, RcW(L + hw + 8.0f, y, hw, 26.0f), L"While Condition",
                            UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(84, nodeIdx) },
                            ls.hasWhileCondition ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
            break;
        }
        case K::IfCheck: {
            const auto& ic = act.ifCheck;
            static constexpr const wchar_t* kConds[3] = { L"Screen ROI", L"Audio Peak", L"State Check" };
            const float w3 = (R - L - 8.0f) / 3.0f;
            for (int i = 0; i < 3; ++i) {
                DrawGlassButton(canvas, RcW(L + static_cast<float>(i) * (w3 + 4.0f), y, w3, 24.0f), kConds[i],
                                UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(85 + i, nodeIdx) },
                                (static_cast<int>(ic.condition.kind) == i) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                                state, anim, hits, canvas.fMini, alpha);
            }
            y += 30.0f;
            DrawGlassButton(canvas, RcW(L, y, R - L, 26.0f),
                            ic.condition.invert ? L"Invert Condition (NOT): ON" : L"Invert Condition (NOT): OFF",
                            UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(88, nodeIdx) },
                            ic.condition.invert ? UiBtnStyle::AmberPill : UiBtnStyle::Chip,
                            state, anim, hits, canvas.fSmall, alpha);
            break;
        }
        case K::LayerAction: {
            const auto& la = act.layerAction;
            static constexpr const wchar_t* kLModes[4] = { L"Momentary (MO)", L"Toggle (TG)", L"One-Shot (OSL)", L"Set" };
            const float w4 = (R - L - 12.0f) / 4.0f;
            for (int i = 0; i < 4; ++i) {
                DrawGlassButton(canvas, RcW(L + static_cast<float>(i) * (w4 + 4.0f), y, w4, 24.0f), kLModes[i],
                                UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(90 + i, nodeIdx) },
                                (static_cast<int>(la.mode) == i) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                                state, anim, hits, canvas.fMini, alpha);
            }
            y += 32.0f;
            const std::wstring ll = FormatLayerLabel(state.ActiveProfilePtr(), la.targetLayer);
            DrawStepperRow(canvas, RcW(L, y, R - L, 28.0f), L"Target Layer", ll.c_str(),
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(94, nodeIdx) },
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(95, nodeIdx) },
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(89, nodeIdx) },
                           state, anim, hits, alpha, 62, ruleIdx, nodeIdx);
            break;
        }
        case K::SetVar: {
            const auto& sv = act.setVar;
            DrawInlineTextBox(canvas, RcW(L, y, R - L, 28.0f), L"Variable name",
                              mask::rules::Utf8ToWide(sv.name), false,
                              UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(100, nodeIdx) },
                              state, hits, pal, alpha);
            y += 34.0f;
            static constexpr const wchar_t* kOps[4] = { L"Set", L"Inc (+)", L"Dec (-)", L"Toggle" };
            const float w4 = (R - L - 12.0f) / 4.0f;
            for (int i = 0; i < 4; ++i) {
                DrawGlassButton(canvas, RcW(L + static_cast<float>(i) * (w4 + 4.0f), y, w4, 24.0f), kOps[i],
                                UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(96 + i, nodeIdx) },
                                (static_cast<int>(sv.op) == i) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                                state, anim, hits, canvas.fMini, alpha);
            }
            y += 30.0f;
            wchar_t vb[24]{};
            std::swprintf(vb, std::size(vb), L"%.1f", sv.value);
            DrawStepperRow(canvas, RcW(L, y, R - L, 28.0f), L"Value", vb,
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(101, nodeIdx) },
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(102, nodeIdx) },
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(103, nodeIdx) },
                           state, anim, hits, alpha, 60, ruleIdx, nodeIdx);
            break;
        }
        case K::StartCooldown: {
            const auto& sc = act.startCooldown;
            DrawInlineTextBox(canvas, RcW(L, y, R - L, 28.0f), L"Cooldown name",
                              mask::rules::Utf8ToWide(sc.name), false,
                              UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(104, nodeIdx) },
                              state, hits, pal, alpha);
            y += 34.0f;
            wchar_t db[24]{};
            std::swprintf(db, std::size(db), L"%u ms", static_cast<unsigned>(sc.durationMs));
            DrawStepperRow(canvas, RcW(L, y, R - L, 28.0f), L"Duration", db,
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(105, nodeIdx) },
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(106, nodeIdx) },
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(107, nodeIdx) },
                           state, anim, hits, alpha, 61, ruleIdx, nodeIdx);
            break;
        }
        case K::GamepadOutput: {
            const auto& gp = act.gamepadOutput;
            static constexpr const wchar_t* kTgt[7] = { L"Btn", L"LS X", L"LS Y", L"RS X", L"RS Y", L"LT", L"RT" };
            const float tw = (R - L - 24.0f) / 7.0f;
            for (int i = 0; i < 7; ++i) {
                DrawGlassButton(canvas, RcW(L + static_cast<float>(i) * (tw + 4.0f), y, tw, 24.0f), kTgt[i],
                                UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(110 + i, nodeIdx) },
                                (static_cast<int>(gp.target) == i) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                                state, anim, hits, canvas.fMini, alpha);
            }
            y += 32.0f;
            DrawGlassButton(canvas, RcW(L, y, hw, 26.0f), gp.isHold ? L"Hold While Held" : L"Pulse / Set",
                            UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(117, nodeIdx) },
                            gp.isHold ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
            wchar_t gv[16]{};
            std::swprintf(gv, std::size(gv), L"%.2f", gp.value);
            DrawStepperRow(canvas, RcW(L + hw + 8.0f, y, hw, 26.0f), L"Value", gv,
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(118, nodeIdx) },
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(119, nodeIdx) },
                           UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(108, nodeIdx) },
                           state, anim, hits, alpha, 63, ruleIdx, nodeIdx);
            break;
        }
        case K::RadialMenu: {
            wchar_t sl[48]{};
            std::swprintf(sl, std::size(sl), L"Radial Wheel (%zu slices)", act.radialMenu.slices.size());
            canvas.Text(sl, canvas.fBodyStrong, RcW(L, y, R - L, 24.0f), UiTheme::Ice);
            DrawGlassButton(canvas, RcW(L, y + 30.0f, R - L, 28.0f), L"Add / Cycle Radial Slice",
                            UiAction{ ActionKind::ActionRadialEditSlice, ruleIdx, nodeIdx },
                            UiBtnStyle::ChipOn, state, anim, hits, canvas.fSmall, alpha);
            break;
        }
        case K::WarpToMonitor: {
            const int monCount = std::clamp<int>(static_cast<int>(state.monitorCount), 1, 8);
            const float mw = (R - L - static_cast<float>(monCount - 1) * 4.0f) / static_cast<float>(monCount);
            for (int m = 0; m < monCount; ++m) {
                wchar_t ml[12]{};
                std::swprintf(ml, std::size(ml), L"Mon %d", m + 1);
                DrawGlassButton(canvas, RcW(L + static_cast<float>(m) * (mw + 4.0f), y, mw, 28.0f), ml,
                                UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(120 + m, nodeIdx) },
                                (act.warpToMonitor.monitorIdx == m) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                                state, anim, hits, canvas.fSmall, alpha);
            }
            break;
        }
        case K::SwitchProfile: {
            const auto* ws = state.workspace;
            if (ws != nullptr) {
                for (size_t i = 0U; i < std::min<size_t>(ws->profiles.size(), 4U); ++i) {
                    const bool sel = (act.switchProfile.profileId == ws->profiles[i].profileId);
                    DrawGlassButton(canvas, RcW(L, y + static_cast<float>(i) * 28.0f, R - L, 24.0f),
                                    mask::rules::Utf8ToWide(ws->profiles[i].name).c_str(),
                                    UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(130 + static_cast<int32_t>(i), nodeIdx) },
                                    sel ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fSmall, alpha);
                }
            }
            break;
        }
        case K::LaunchProgram:
        case K::RunCommand: {
            DrawInlineTextBox(canvas, RcW(L, y, R - L, 28.0f),
                              act.kind == K::LaunchProgram ? L"C:\\Path\\App.exe" : L"powershell -c ...",
                              mask::rules::Utf8ToWide(act.command.commandText), false,
                              UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(140, nodeIdx) },
                              state, hits, pal, alpha);
            if (act.command.untrustedImport) {
                y += 34.0f;
                DrawGlassButton(canvas, RcW(L, y, R - L, 26.0f), L"Imported Untrusted \u2014 Click to Trust",
                                UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(141, nodeIdx) },
                                UiBtnStyle::AmberPill, state, anim, hits, canvas.fMini, alpha);
            }
            break;
        }
        case K::LoopEnd:
        case K::ElseBranch:
        case K::EndIf:
        default:
            canvas.Text(L"Structural flow marker node (pair with Loop Start or If Check).",
                        canvas.fSmall, RcW(L, y, R - L, 38.0f), UiTheme::Muted);
            break;
    }
}

void RenderNodeWaitLoopPopover(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float winW,
    float winH,
    float alpha
) noexcept {
    const auto* rule = GetPopoverRule(state);
    if (rule == nullptr || state.popoverNodeIdx < 0 ||
        static_cast<size_t>(state.popoverNodeIdx) >= rule->actions.size()) {
        return;
    }
    const auto& actNode = rule->actions[static_cast<size_t>(state.popoverNodeIdx)];
    const bool tallWait = (actNode.kind == mask::rules::ActionNodeKind::Wait && actNode.wait.waitUntilCondition);
    const float popW = 420.0f;
    const float popH = tallWait ? 264.0f : 236.0f;
    const D2D1_RECT_F r = ComputeAnchoredPopoverRect(state.popoverAnchorRect, popW, popH, winW, winH);
    DrawPopoverShell(canvas, r, L"Node Inspector", UiGlyph::Loop, state, anim, hits, pal, alpha);

    const D2D1_RECT_F body = Rc(r.left + 12.0f, r.top + 44.0f, r.right - 12.0f, r.bottom - 42.0f);
    RenderNodeWaitLoopInspectorBody(canvas, body, *rule, state.popoverRuleIdx, state.popoverNodeIdx,
                                    state, anim, hits, pal, alpha);

    // Bottom quick Delete / Duplicate bar
    const float fy = r.bottom - 34.0f;
    DrawGlassButton(canvas, RcW(r.left + 12.0f, fy, 88.0f, 24.0f), L"Duplicate",
                    UiAction{ ActionKind::ActionDuplicate, state.popoverRuleIdx, state.popoverNodeIdx },
                    UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
    DrawGlassButton(canvas, Rc(r.right - 92.0f, fy, r.right - 12.0f, fy + 24.0f), L"Delete Node",
                    UiAction{ ActionKind::ActionDelete, state.popoverRuleIdx, state.popoverNodeIdx },
                    UiBtnStyle::Danger, state, anim, hits, canvas.fMini, alpha);
}

void RenderChainSettingsPopover(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float winW,
    float winH,
    float alpha
) noexcept {
    const auto* rule = GetPopoverRule(state);
    if (rule == nullptr) return;
    const int32_t ruleIdx = state.popoverRuleIdx;
    const auto& cs = rule->settings;
    const bool isParallel = (cs.concurrency == mask::rules::ConcurrencyPolicy::Parallel);

    const float popW = 428.0f;
    const float popH = isParallel ? 454.0f : 424.0f;
    const D2D1_RECT_F r = ComputeAnchoredPopoverRect(state.popoverAnchorRect, popW, popH, winW, winH);
    DrawPopoverShell(canvas, r, L"Chain Settings & Modifiers", UiGlyph::Gear, state, anim, hits, pal, alpha);

    const float L = r.left + 12.0f;
    const float R = r.right - 12.0f;
    const float hw = (R - L - 8.0f) * 0.5f;
    float y = r.top + 44.0f;

    const wchar_t* prioLbl = L"Priority: Normal";
    if (cs.priority == mask::rules::ChainPriority::Low)      prioLbl = L"Priority: Low";
    if (cs.priority == mask::rules::ChainPriority::High)     prioLbl = L"Priority: High";
    if (cs.priority == mask::rules::ChainPriority::Realtime) prioLbl = L"Priority: Realtime";
    DrawGlassButton(canvas, RcW(L, y, hw, 26.0f), prioLbl,
                    UiAction{ ActionKind::RuleCyclePriority, ruleIdx, 0 },
                    UiBtnStyle::ChipOn, state, anim, hits, canvas.fMini, alpha);

    const wchar_t* concLbl = L"Concurrency: Ignore";
    if (cs.concurrency == mask::rules::ConcurrencyPolicy::Restart)  concLbl = L"Concurrency: Restart";
    if (cs.concurrency == mask::rules::ConcurrencyPolicy::Queue)    concLbl = L"Concurrency: Queue";
    if (cs.concurrency == mask::rules::ConcurrencyPolicy::Cancel)   concLbl = L"Concurrency: Cancel";
    if (cs.concurrency == mask::rules::ConcurrencyPolicy::Parallel) concLbl = L"Concurrency: Parallel";
    DrawGlassButton(canvas, RcW(L + hw + 8.0f, y, hw, 26.0f), concLbl,
                    UiAction{ ActionKind::RuleCycleConcurrency, ruleIdx, 0 },
                    UiBtnStyle::ChipOn, state, anim, hits, canvas.fMini, alpha);
    y += 32.0f;

    if (isParallel) {
        wchar_t maxParBuf[20]{};
        std::swprintf(maxParBuf, std::size(maxParBuf), L"%u", static_cast<unsigned>(std::clamp<uint8_t>(cs.maxParallelInstances, 1U, 8U)));
        DrawStepperRow(canvas, RcW(L, y, R - L, 24.0f), L"Max Parallel", maxParBuf,
                       UiAction{ ActionKind::RuleEditSetting, ruleIdx, 4 },
                       UiAction{ ActionKind::RuleEditSetting, ruleIdx, 5 },
                       UiAction{ ActionKind::RuleEditSetting, ruleIdx, 8 },
                       state, anim, hits, alpha, 92, ruleIdx, -1);
        y += 30.0f;
    }

    DrawGlassButton(canvas, RcW(L, y, hw, 26.0f), L"Suppress Original Trigger",
                    UiAction{ ActionKind::RuleToggleSuppress, ruleIdx, 0 },
                    cs.suppressTrigger ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
    DrawGlassButton(canvas, RcW(L + hw + 8.0f, y, hw, 26.0f), L"Release to Abort",
                    UiAction{ ActionKind::RuleToggleReleaseToAbort, ruleIdx, 0 },
                    cs.releaseToAbort ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
    y += 32.0f;

    wchar_t cdBuf[24]{}, spBuf[24]{};
    std::swprintf(cdBuf, std::size(cdBuf), L"%u ms", static_cast<unsigned>(cs.cooldownMs));
    std::swprintf(spBuf, std::size(spBuf), L"%.2fx", cs.speedScale);
    DrawStepperRow(canvas, RcW(L, y, hw, 26.0f), L"Cooldown", cdBuf,
                   UiAction{ ActionKind::RuleEditSetting, ruleIdx, 0 },
                   UiAction{ ActionKind::RuleEditSetting, ruleIdx, 1 },
                   UiAction{ ActionKind::RuleEditSetting, ruleIdx, 6 },
                   state, anim, hits, alpha, 90, ruleIdx, -1);
    DrawStepperRow(canvas, RcW(L + hw + 8.0f, y, hw, 26.0f), L"Speed", spBuf,
                   UiAction{ ActionKind::RuleEditSetting, ruleIdx, 2 },
                   UiAction{ ActionKind::RuleEditSetting, ruleIdx, 3 },
                   UiAction{ ActionKind::RuleEditSetting, ruleIdx, 7 },
                   state, anim, hits, alpha, 91, ruleIdx, -1);
    y += 32.0f;

    DrawGlassButton(canvas, RcW(L, y, hw, 26.0f), L"Exclusive Mouse Lock",
                    UiAction{ ActionKind::RuleToggleExclusiveMouse, ruleIdx, 0 },
                    cs.exclusiveMouseLock ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);

    const wchar_t* fbLbl = (cs.feedback == mask::rules::FeedbackMode::AudioTick) ? L"Feedback: Audio"
        : ((cs.feedback == mask::rules::FeedbackMode::Toast) ? L"Feedback: Toast" : L"Feedback: None");
    DrawGlassButton(canvas, RcW(L + hw + 8.0f, y, hw, 26.0f), fbLbl,
                    UiAction{ ActionKind::RuleCycleFeedback, ruleIdx, 0 },
                    cs.feedback != mask::rules::FeedbackMode::None ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                    state, anim, hits, canvas.fMini, alpha);
    y += 32.0f;

    // Device Scope
    const std::wstring devLbl = L"Device: " + ResolveDeviceLabel(state, cs.deviceId);
    DrawGlassButton(canvas, RcW(L, y, R - L, 26.0f), devLbl.c_str(),
                    UiAction{ ActionKind::RuleCycleDevice, ruleIdx, 0 },
                    (cs.deviceId != "any" && !cs.deviceId.empty()) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                    state, anim, hits, canvas.fMini, alpha);
    y += 32.0f;

    // App Override (.exe)
    const bool editingAppExe = (state.inlineEditTargetKind == 8 && state.inlineEditRuleIdx == ruleIdx);
    const std::wstring appVal = editingAppExe
        ? state.inlineEditBuffer
        : (cs.appOverrideExe.empty() ? std::wstring{} : mask::rules::Utf8ToWide(cs.appOverrideExe));
    DrawInlineTextBox(canvas, Rc(L, y, R - 134.0f, y + 26.0f), L"App Override: Any App (.exe)",
                      appVal, editingAppExe,
                      UiAction{ ActionKind::RuleEditAppOverride, ruleIdx, 0 },
                      state, hits, pal, alpha);
    DrawGlassButton(canvas, Rc(R - 128.0f, y, R - 56.0f, y + 26.0f), L"Type .exe",
                    UiAction{ ActionKind::RuleEditAppOverride, ruleIdx, 0 },
                    editingAppExe ? UiBtnStyle::ChipOn : UiBtnStyle::Secondary, state, anim, hits, canvas.fMini, alpha);
    DrawGlassButton(canvas, Rc(R - 52.0f, y, R, y + 26.0f), L"Clear",
                    UiAction{ ActionKind::RuleEditAppOverride, ruleIdx, 1 },
                    UiBtnStyle::Ghost, state, anim, hits, canvas.fMini, alpha);
    y += 32.0f;

    // Layer Gate Bitmask (All + L0..L15)
    canvas.Text(L"LAYER GATE", canvas.fMini, RcW(L, y, 86.0f, 16.0f), UiTheme::Faint);
    DrawGlassButton(canvas, Rc(R - 72.0f, y - 2.0f, R, y + 16.0f), L"All Layers",
                    UiAction{ ActionKind::RuleToggleLayerGateBit, ruleIdx, -1 },
                    (cs.layerGateMask == 0xFFFFFFFFU) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                    state, anim, hits, canvas.fMini, alpha);
    y += 18.0f;
    const float lw = (R - L - 7.0f * 4.0f) / 8.0f;
    for (int i = 0; i < 16; ++i) {
        const bool on = (cs.layerGateMask & (1U << static_cast<uint32_t>(i))) != 0U;
        wchar_t ll[8]{};
        std::swprintf(ll, std::size(ll), L"L%d", i);
        DrawGlassButton(canvas, RcW(L + static_cast<float>(i % 8) * (lw + 4.0f), y + static_cast<float>(i / 8) * 24.0f, lw, 20.0f),
                        ll, UiAction{ ActionKind::RuleToggleLayerGateBit, ruleIdx, i },
                        on ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
    }

    // Bottom Actions: Duplicate | Copy JSON | Delete
    const float fy = r.bottom - 38.0f;
    const float w3 = (R - L - 12.0f) / 3.0f;
    DrawGlassButton(canvas, RcW(L, fy, w3, 26.0f), L"Duplicate",
                    UiAction{ ActionKind::RuleDuplicate, ruleIdx, 0 }, UiBtnStyle::Secondary, state, anim, hits, canvas.fMini, alpha);
    DrawGlassButton(canvas, RcW(L + w3 + 6.0f, fy, w3, 26.0f), L"Copy as JSON",
                    UiAction{ ActionKind::RuleCopyJson, ruleIdx, 0 }, UiBtnStyle::Secondary, state, anim, hits, canvas.fMini, alpha);
    DrawGlassButton(canvas, RcW(L + (w3 + 6.0f) * 2.0f, fy, w3, 26.0f), L"Delete Rule",
                    UiAction{ ActionKind::RuleDelete, ruleIdx, 0 }, UiBtnStyle::Danger, state, anim, hits, canvas.fMini, alpha);
}

void RenderAddModifierPopover(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float winW,
    float winH,
    float alpha
) noexcept {
    const auto* rule = GetPopoverRule(state);
    if (rule == nullptr) return;
    const int32_t ruleIdx = state.popoverRuleIdx;
    const auto& cs = rule->settings;

    const bool isParallel = (cs.concurrency == mask::rules::ConcurrencyPolicy::Parallel);
    const float popW = 428.0f;
    const float popH = isParallel ? 486.0f : 458.0f;
    const D2D1_RECT_F r = ComputeAnchoredPopoverRect(state.popoverAnchorRect, popW, popH, winW, winH);
    DrawPopoverShell(canvas, r, L"Chain Modifiers & Execution", UiGlyph::Plus, state, anim, hits, pal, alpha);

    const float L = r.left + 12.0f;
    const float R = r.right - 12.0f;
    const float hw = (R - L - 8.0f) * 0.5f;
    float y = r.top + 42.0f;

    // ---- Section 1: EXECUTION & TIMING ----
    canvas.Text(L"EXECUTION & TIMING", canvas.fMini, RcW(L, y, 160.0f, 14.0f), UiTheme::Faint,
                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    canvas.Text(L"Preempts lower tiers", canvas.fMini, Rc(L + 160.0f, y, R, y + 14.0f), UiTheme::Faint,
                DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    y += 16.0f;

    // Priority segmented 4-chip bar
    canvas.Text(L"Priority", canvas.fMini, RcW(L, y, 56.0f, 24.0f), UiTheme::Muted,
                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    {
        static constexpr const wchar_t* kPrios[4] = { L"Low", L"Normal", L"High", L"Realtime" };
        const float px0 = L + 60.0f;
        const float pw = (R - px0 - 12.0f) / 4.0f;
        for (int i = 0; i < 4; ++i) {
            const bool sel = (static_cast<int>(cs.priority) == i);
            DrawGlassButton(canvas, RcW(px0 + static_cast<float>(i) * (pw + 4.0f), y, pw, 24.0f),
                            kPrios[i], UiAction{ ActionKind::RuleSetPriority, ruleIdx, i },
                            sel ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
        }
    }
    y += 28.0f;

    // Re-Trigger segmented 5-chip bar
    canvas.Text(L"Re-Trigger", canvas.fMini, RcW(L, y, 58.0f, 24.0f), UiTheme::Muted,
                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    {
        struct ConcOpt { mask::rules::ConcurrencyPolicy policy; const wchar_t* label; };
        static constexpr ConcOpt kConc[5] = {
            { mask::rules::ConcurrencyPolicy::Restart,  L"Restart"  },
            { mask::rules::ConcurrencyPolicy::Ignore,   L"Ignore"   },
            { mask::rules::ConcurrencyPolicy::Queue,    L"Queue"    },
            { mask::rules::ConcurrencyPolicy::Cancel,   L"Cancel"   },
            { mask::rules::ConcurrencyPolicy::Parallel, L"Parallel" },
        };
        const float cx0 = L + 60.0f;
        const float cw = (R - cx0 - 16.0f) / 5.0f;
        for (int i = 0; i < 5; ++i) {
            const bool sel = (cs.concurrency == kConc[i].policy);
            DrawGlassButton(canvas, RcW(cx0 + static_cast<float>(i) * (cw + 4.0f), y, cw, 24.0f),
                            kConc[i].label,
                            UiAction{ ActionKind::RuleSetConcurrency, ruleIdx, static_cast<int32_t>(kConc[i].policy) },
                            sel ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
        }
    }
    y += 28.0f;

    if (cs.concurrency == mask::rules::ConcurrencyPolicy::Parallel) {
        wchar_t maxParBuf[16]{};
        std::swprintf(maxParBuf, std::size(maxParBuf), L"%u",
                      static_cast<unsigned>(std::clamp<uint8_t>(cs.maxParallelInstances, 1U, 8U)));
        DrawStepperRow(canvas, RcW(L, y, R - L, 24.0f), L"Max Parallel", maxParBuf,
                       UiAction{ ActionKind::RuleEditSetting, ruleIdx, 4 },
                       UiAction{ ActionKind::RuleEditSetting, ruleIdx, 5 },
                       UiAction{ ActionKind::RuleEditSetting, ruleIdx, 8 },
                       state, anim, hits, alpha, 92, ruleIdx, -1);
        y += 28.0f;
    }

    // Side-by-side steppers: Cooldown & Speed Scale
    wchar_t cdBuf[24]{}, spBuf[24]{};
    std::swprintf(cdBuf, std::size(cdBuf), L"%u ms", static_cast<unsigned>(cs.cooldownMs));
    std::swprintf(spBuf, std::size(spBuf), L"%.2fx", cs.speedScale);
    DrawStepperRow(canvas, RcW(L, y, hw, 26.0f), L"Cooldown", cdBuf,
                   UiAction{ ActionKind::RuleEditSetting, ruleIdx, 0 },
                   UiAction{ ActionKind::RuleEditSetting, ruleIdx, 1 },
                   UiAction{ ActionKind::RuleEditSetting, ruleIdx, 6 },
                   state, anim, hits, alpha, 90, ruleIdx, -1);
    DrawStepperRow(canvas, RcW(L + hw + 8.0f, y, hw, 26.0f), L"Speed Scale", spBuf,
                   UiAction{ ActionKind::RuleEditSetting, ruleIdx, 2 },
                   UiAction{ ActionKind::RuleEditSetting, ruleIdx, 3 },
                   UiAction{ ActionKind::RuleEditSetting, ruleIdx, 7 },
                   state, anim, hits, alpha, 91, ruleIdx, -1);
    y += 30.0f;

    // Toggles row: Release to Abort + Exclusive Mouse Lock
    DrawGlassButton(canvas, RcW(L, y, hw, 24.0f), L"Release to Abort",
                    UiAction{ ActionKind::RuleToggleReleaseToAbort, ruleIdx, 0 },
                    cs.releaseToAbort ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
    DrawGlassButton(canvas, RcW(L + hw + 8.0f, y, hw, 24.0f), L"Exclusive Mouse Lock",
                    UiAction{ ActionKind::RuleToggleExclusiveMouse, ruleIdx, 0 },
                    cs.exclusiveMouseLock ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
    y += 29.0f;

    canvas.Line(L, Snap(y), R, Snap(y), 0xFFFFFFU, 1.0f, 0.07f * alpha);
    y += 5.0f;

    // ---- Section 2: INPUT & FEEDBACK ----
    canvas.Text(L"INPUT & FEEDBACK", canvas.fMini, RcW(L, y, R - L, 14.0f), UiTheme::Faint,
                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    y += 16.0f;

    DrawGlassButton(canvas, RcW(L, y, R - L, 24.0f),
                    cs.suppressTrigger ? L"Suppress Original Trigger: ON" : L"Suppress Original Trigger: OFF",
                    UiAction{ ActionKind::RuleToggleSuppress, ruleIdx, 0 },
                    cs.suppressTrigger ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
    y += 28.0f;

    canvas.Text(L"Feedback Cue", canvas.fMini, RcW(L, y, 78.0f, 24.0f), UiTheme::Muted,
                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    {
        static constexpr const wchar_t* kFb[3] = { L"None", L"Audio", L"Toast" };
        const float fx0 = L + 80.0f;
        const float fw = (R - fx0 - 8.0f) / 3.0f;
        for (int i = 0; i < 3; ++i) {
            const bool sel = (static_cast<int>(cs.feedback) == i);
            DrawGlassButton(canvas, RcW(fx0 + static_cast<float>(i) * (fw + 4.0f), y, fw, 24.0f),
                            kFb[i], UiAction{ ActionKind::RuleSetFeedback, ruleIdx, i },
                            sel ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
        }
    }
    y += 29.0f;

    canvas.Line(L, Snap(y), R, Snap(y), 0xFFFFFFU, 1.0f, 0.07f * alpha);
    y += 5.0f;

    // ---- Section 3: TARGETING & SCOPE ----
    canvas.Text(L"TARGETING & SCOPE", canvas.fMini, RcW(L, y, R - L, 14.0f), UiTheme::Faint,
                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    y += 16.0f;

    const std::wstring devLbl = L"Device Scope: " + ResolveDeviceLabel(state, cs.deviceId);
    DrawGlassButton(canvas, RcW(L, y, R - L, 26.0f),
                    TruncateFit(canvas, devLbl, canvas.fMini, R - L - 16.0f).c_str(),
                    UiAction{ ActionKind::RuleCycleDevice, ruleIdx, 0 },
                    (!cs.deviceId.empty() && cs.deviceId != "any") ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                    state, anim, hits, canvas.fMini, alpha);
    y += 30.0f;

    // Layer Gate row: All + L0..L7, then L8..L15
    {
        const bool allLayers = (cs.layerGateMask == 0xFFFFFFFFU);
        const float allW = 36.0f;
        DrawGlassButton(canvas, RcW(L, y, allW, 22.0f), L"All",
                        UiAction{ ActionKind::RuleToggleLayerGateBit, ruleIdx, -1 },
                        allLayers ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
        const float lx0 = L + allW + 4.0f;
        const float lw8 = (R - lx0 - 7.0f * 3.0f) / 8.0f;
        for (int i = 0; i < 8; ++i) {
            const bool on = (cs.layerGateMask & (1U << static_cast<uint32_t>(i))) != 0U;
            wchar_t ll[8]{};
            std::swprintf(ll, std::size(ll), L"L%d", i);
            DrawGlassButton(canvas, RcW(lx0 + static_cast<float>(i) * (lw8 + 3.0f), y, lw8, 22.0f),
                            ll, UiAction{ ActionKind::RuleToggleLayerGateBit, ruleIdx, i },
                            on ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
        }
        y += 25.0f;
        for (int i = 8; i < 16; ++i) {
            const bool on = (cs.layerGateMask & (1U << static_cast<uint32_t>(i))) != 0U;
            wchar_t ll[8]{};
            std::swprintf(ll, std::size(ll), L"L%d", i);
            DrawGlassButton(canvas, RcW(lx0 + static_cast<float>(i - 8) * (lw8 + 3.0f), y, lw8, 22.0f),
                            ll, UiAction{ ActionKind::RuleToggleLayerGateBit, ruleIdx, i },
                            on ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
        }
    }
    y += 27.0f;

    // App Override (.exe)
    const bool editingAppExe = (state.inlineEditTargetKind == 8 && state.inlineEditRuleIdx == ruleIdx);
    const std::wstring curAppW = cs.appOverrideExe.empty()
        ? L"Any App"
        : mask::rules::Utf8ToWide(cs.appOverrideExe);
    canvas.Text(L"APP OVERRIDE (.EXE)", canvas.fMini, RcW(L, y, 160.0f, 14.0f), UiTheme::Faint,
                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    canvas.Text(TruncateFit(canvas, curAppW, canvas.fMini, R - L - 160.0f).c_str(),
                canvas.fMini, Rc(L + 160.0f, y, R, y + 14.0f),
                cs.appOverrideExe.empty() ? UiTheme::Muted : pal.signalHi,
                DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    y += 16.0f;

    DrawInlineTextBox(canvas, Rc(L, y, R - 134.0f, y + 26.0f), L"Any App (type .exe)",
                      editingAppExe ? state.inlineEditBuffer : (cs.appOverrideExe.empty() ? std::wstring{} : curAppW),
                      editingAppExe,
                      UiAction{ ActionKind::RuleEditAppOverride, ruleIdx, 0 },
                      state, hits, pal, alpha);
    DrawGlassButton(canvas, Rc(R - 128.0f, y, R - 56.0f, y + 26.0f), L"Type .exe",
                    UiAction{ ActionKind::RuleEditAppOverride, ruleIdx, 0 },
                    editingAppExe ? UiBtnStyle::ChipOn : UiBtnStyle::Secondary, state, anim, hits, canvas.fMini, alpha);
    DrawGlassButton(canvas, Rc(R - 52.0f, y, R, y + 26.0f), L"Clear",
                    UiAction{ ActionKind::RuleEditAppOverride, ruleIdx, 1 },
                    UiBtnStyle::Ghost, state, anim, hits, canvas.fMini, alpha);
    y += 30.0f;

    // Quick clickable running desktop apps (up to 4 distinct visible .exe chips)
    auto toLowerW = [](std::wstring_view ws) noexcept -> std::wstring {
        std::wstring out;
        out.reserve(ws.size());
        for (wchar_t ch : ws) out.push_back(static_cast<wchar_t>(std::towlower(ch)));
        return out;
    };
    const std::wstring curAppLower = toLowerW(curAppW);
    std::vector<std::wstring> seenExes;
    std::vector<std::pair<int32_t, std::wstring>> appChips;
    if (state.runningApps != nullptr && state.runningAppCount > 0U) {
        for (size_t i = 0U; i < state.runningAppCount && appChips.size() < 4U; ++i) {
            const auto& app = state.runningApps[i];
            if (app.exeName.empty()) continue;
            const std::wstring low = toLowerW(app.exeName);
            if (std::find(seenExes.begin(), seenExes.end(), low) != seenExes.end()) continue;
            seenExes.push_back(low);
            appChips.emplace_back(static_cast<int32_t>(i), app.exeName);
        }
    }
    if (appChips.empty()) {
        canvas.Text(L"No running desktop apps detected", canvas.fMini, RcW(L, y, R - L, 22.0f),
                    UiTheme::Faint, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    } else {
        const float aw = (R - L - static_cast<float>(appChips.size() - 1U) * 4.0f) / static_cast<float>(appChips.size());
        for (size_t c = 0U; c < appChips.size(); ++c) {
            const bool activeApp = !cs.appOverrideExe.empty() && (toLowerW(appChips[c].second) == curAppLower);
            DrawGlassButton(canvas, RcW(L + static_cast<float>(c) * (aw + 4.0f), y, aw, 24.0f),
                            TruncateFit(canvas, appChips[c].second, canvas.fMini, aw - 10.0f).c_str(),
                            UiAction{ ActionKind::RuleSelectRunningApp, ruleIdx, appChips[c].first },
                            activeApp ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                            state, anim, hits, canvas.fMini, alpha);
        }
    }
}

// =====================================================================================
//  4. Right-Click Context Menus + Insert Menu + Recorder Post-Tools
// =====================================================================================

void RenderContextMenuCard(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float winW,
    float winH,
    float alpha
) noexcept {
    const auto* rule = GetPopoverRule(state);
    const int32_t ruleIdx = state.popoverRuleIdx;
    const float popW = 228.0f;
    const float popH = 312.0f;
    const D2D1_RECT_F r = ComputeAnchoredPopoverRect(state.popoverAnchorRect, popW, popH, winW, winH);
    DrawPopoverShell(canvas, r, L"Rule Chain Menu", UiGlyph::MenuDots, state, anim, hits, pal, alpha);

    struct MenuItem { const wchar_t* label; ActionKind kind; int32_t sec; UiBtnStyle st; };
    const MenuItem items[9] = {
        { (rule && rule->expanded) ? L"Collapse Card" : L"Expand Card", ActionKind::RuleToggleExpand, ruleIdx >= 0 ? 0 : 0, UiBtnStyle::Ghost },
        { (rule && rule->enabled)  ? L"Disable Chain" : L"Enable Chain", ActionKind::RuleToggleEnabled, 0, UiBtnStyle::Ghost },
        { (rule && rule->pinned)   ? L"Unpin from Top" : L"Pin to Top", ActionKind::RuleTogglePin, 0, UiBtnStyle::Ghost },
        { L"Pop-Out Sequence Editor", ActionKind::RuleTogglePopOut, 0, UiBtnStyle::Ghost },
        { L"Chain Settings\u2026",     ActionKind::RuleOpenSettings, 0, UiBtnStyle::Ghost },
        { L"Duplicate Chain",          ActionKind::RuleDuplicate, 0, UiBtnStyle::Ghost },
        { L"Copy Rule as JSON",        ActionKind::RuleCopyJson, 0, UiBtnStyle::Ghost },
        { L"Move Up / Down",           ActionKind::RuleMoveUp, 0, UiBtnStyle::Ghost },
        { L"Delete Chain",             ActionKind::RuleDelete, 0, UiBtnStyle::Danger },
    };
    float y = r.top + 42.0f;
    for (int i = 0; i < 9; ++i) {
        if (i == 7) {
            const float hw = (r.right - r.left - 26.0f) * 0.5f;
            DrawGlassButton(canvas, RcW(r.left + 10.0f, y, hw, 25.0f), L"Move Up",
                            UiAction{ ActionKind::RuleMoveUp, ruleIdx, 0 }, UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
            DrawGlassButton(canvas, RcW(r.left + 16.0f + hw, y, hw, 25.0f), L"Move Down",
                            UiAction{ ActionKind::RuleMoveDown, ruleIdx, 0 }, UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
        } else {
            DrawGlassButton(canvas, RcW(r.left + 10.0f, y, r.right - r.left - 20.0f, 25.0f), items[i].label,
                            UiAction{ items[i].kind, ruleIdx, items[i].sec }, items[i].st, state, anim, hits, canvas.fSmall, alpha);
        }
        y += 29.0f;
    }
}

void RenderContextMenuNode(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float winW,
    float winH,
    float alpha
) noexcept {
    const auto* rule = GetPopoverRule(state);
    const int32_t ruleIdx = state.popoverRuleIdx;
    const int32_t nodeIdx = std::max(0, state.popoverNodeIdx);
    const bool hasExistingNode = (rule != nullptr && state.popoverNodeIdx >= 0 &&
                                  static_cast<size_t>(state.popoverNodeIdx) < rule->actions.size());

    const float popW = 436.0f;
    const float popH = hasExistingNode ? 356.0f : 316.0f;
    const D2D1_RECT_F r = ComputeAnchoredPopoverRect(state.popoverAnchorRect, popW, popH, winW, winH);
    DrawPopoverShell(canvas, r, hasExistingNode ? L"Action Node & Insert Menu" : L"Insert Action Node",
                     UiGlyph::Plus, state, anim, hits, pal, alpha);

    const float L = r.left + 12.0f;
    const float R = r.right - 12.0f;
    float y = r.top + 44.0f;

    if (hasExistingNode) {
        const float w4 = (R - L - 12.0f) / 4.0f;
        DrawGlassButton(canvas, RcW(L, y, w4, 24.0f), L"Move \u2190",
                        UiAction{ ActionKind::ActionMoveLeft, ruleIdx, nodeIdx }, UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
        DrawGlassButton(canvas, RcW(L + w4 + 4.0f, y, w4, 24.0f), L"Move \u2192",
                        UiAction{ ActionKind::ActionMoveRight, ruleIdx, nodeIdx }, UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
        DrawGlassButton(canvas, RcW(L + (w4 + 4.0f) * 2.0f, y, w4, 24.0f), L"Duplicate",
                        UiAction{ ActionKind::ActionDuplicate, ruleIdx, nodeIdx }, UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
        DrawGlassButton(canvas, RcW(L + (w4 + 4.0f) * 3.0f, y, w4, 24.0f), L"Delete",
                        UiAction{ ActionKind::ActionDelete, ruleIdx, nodeIdx }, UiBtnStyle::Danger, state, anim, hits, canvas.fMini, alpha);
        y += 32.0f;
    }

    // Insert Action Grid (all 18 ActionNodeKind variants in 3 columns x 6 rows)
    canvas.Text(L"INSERT ACTION", canvas.fMini, RcW(L, y, R - L, 15.0f), UiTheme::Faint);
    y += 17.0f;
    struct InsDef { mask::rules::ActionNodeKind kind; const wchar_t* label; };
    static constexpr InsDef kInsert[18] = {
        { mask::rules::ActionNodeKind::KeyAction,     L"Key / Mouse"   },
        { mask::rules::ActionNodeKind::RepeatOutput,  L"Repeat Output" },
        { mask::rules::ActionNodeKind::PointerDelta,  L"Pointer Delta" },
        { mask::rules::ActionNodeKind::Wait,          L"Wait / Until"  },
        { mask::rules::ActionNodeKind::LoopStart,     L"Loop Start"    },
        { mask::rules::ActionNodeKind::LoopEnd,       L"Loop End"      },
        { mask::rules::ActionNodeKind::IfCheck,       L"If Check"      },
        { mask::rules::ActionNodeKind::ElseBranch,    L"Else Branch"   },
        { mask::rules::ActionNodeKind::EndIf,         L"End If"        },
        { mask::rules::ActionNodeKind::LayerAction,   L"Layer Action"  },
        { mask::rules::ActionNodeKind::SetVar,        L"Set Variable"  },
        { mask::rules::ActionNodeKind::StartCooldown, L"Start Cooldown"},
        { mask::rules::ActionNodeKind::GamepadOutput, L"Gamepad Out"   },
        { mask::rules::ActionNodeKind::RadialMenu,    L"Radial Menu"   },
        { mask::rules::ActionNodeKind::WarpToMonitor, L"Warp Monitor"  },
        { mask::rules::ActionNodeKind::SwitchProfile, L"Switch Profile"},
        { mask::rules::ActionNodeKind::LaunchProgram, L"Launch App"    },
        { mask::rules::ActionNodeKind::RunCommand,    L"Run Command"   },
    };
    const float w3 = (R - L - 8.0f) / 3.0f;
    for (int i = 0; i < 18; ++i) {
        const float cx = L + static_cast<float>(i % 3) * (w3 + 4.0f);
        const float cy = y + static_cast<float>(i / 3) * 28.0f;
        DrawGlassButton(canvas, RcW(cx, cy, w3, 24.0f), kInsert[i].label,
                        UiAction{ ActionKind::ActionInsertKind, ruleIdx, PackNodeOp(static_cast<int32_t>(kInsert[i].kind), nodeIdx) },
                        UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
    }
    y += 174.0f;

    // Recorder Post-Tools Bar (Quantize, Strip Micro-Pauses, Scale Speed)
    canvas.Text(L"RECORDER & TIMING POST-TOOLS", canvas.fMini, RcW(L, y, R - L, 15.0f), UiTheme::Faint);
    y += 17.0f;
    const float w4 = (R - L - 12.0f) / 4.0f;
    DrawGlassButton(canvas, RcW(L, y, w4, 24.0f), L"Quantize",
                    UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(200, 0) }, UiBtnStyle::ChipOn, state, anim, hits, canvas.fMini, alpha);
    DrawGlassButton(canvas, RcW(L + w4 + 4.0f, y, w4, 24.0f), L"Strip Pauses",
                    UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(201, 0) }, UiBtnStyle::ChipOn, state, anim, hits, canvas.fMini, alpha);
    DrawGlassButton(canvas, RcW(L + (w4 + 4.0f) * 2.0f, y, w4, 24.0f), L"Speed 0.5x",
                    UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(202, 0) }, UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
    DrawGlassButton(canvas, RcW(L + (w4 + 4.0f) * 3.0f, y, w4, 24.0f), L"Speed 2.0x",
                    UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(203, 0) }, UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
}

// =====================================================================================
//  5. Pop-Out Sequence Editor Modal (780 x 520 px)
// =====================================================================================

void RenderPopOutSequenceModal(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float winW,
    float winH,
    float alpha
) noexcept {
    const auto* rule = GetPopoverRule(state);
    if (rule == nullptr) return;
    const int32_t ruleIdx = state.popoverRuleIdx;

    // Centered 780 x 520 px Cosmic Glass Modal
    const float mw = std::min(780.0f, std::max(580.0f, winW - 32.0f));
    const float mh = std::min(520.0f, std::max(400.0f, winH - 32.0f));
    const float mx = (winW - mw) * 0.5f;
    const float my = (winH - mh) * 0.5f;
    const D2D1_RECT_F modal = RcW(mx, my, mw, mh);

    canvas.FillRectRgba(Rc(0.0f, 0.0f, winW, winH), 0.0f, 0x02040BC8U, alpha);
    PushHit(canvas, hits, Rc(0.0f, 0.0f, winW, winH), UiAction{ ActionKind::ModalBackdrop, 0, 0 }, false, false, HitRole::Action);

    const std::wstring title = L"Sequence Studio \u2014 " + mask::rules::Utf8ToWide(rule->name);
    DrawPopoverShell(canvas, modal, title.c_str(), UiGlyph::PopOut, state, anim, hits, pal, alpha,
                     UiAction{ ActionKind::RuleTogglePopOut, ruleIdx, 0 });

    const float L = modal.left + 14.0f;
    const float R = modal.right - 14.0f;
    float y = modal.top + 44.0f;

    // Top Toolbar: Record | Post-Tools (Quantize, Strip Micro-Pauses, Scale Speed) | + Add Step
    const bool recHere = state.recordingActive && (state.recordingRuleIdx == ruleIdx || state.recordingRuleIdx < 0);
    DrawGlassButton(canvas, RcW(L, y, 108.0f, 26.0f), recHere ? L"Stop Record" : L"Record Input",
                    UiAction{ recHere ? ActionKind::RecorderStop : ActionKind::RecorderStart, ruleIdx, 0 },
                    recHere ? UiBtnStyle::Danger : UiBtnStyle::Secondary, state, anim, hits, canvas.fMini, alpha);
    DrawGlassButton(canvas, RcW(L + 114.0f, y, 76.0f, 26.0f), L"Quantize",
                    UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(200, 0) },
                    UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
    DrawGlassButton(canvas, RcW(L + 194.0f, y, 114.0f, 26.0f), L"Strip Micro-Pauses",
                    UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(201, 0) },
                    UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
    DrawGlassButton(canvas, RcW(L + 312.0f, y, 86.0f, 26.0f), L"Scale Speed",
                    UiAction{ ActionKind::ActionFieldEdit, ruleIdx, PackNodeOp(203, 0) },
                    UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
    const int32_t insertPos = static_cast<int32_t>(rule->actions.size());
    DrawGlassButton(canvas, Rc(R - 100.0f, y, R, y + 26.0f), L"+ Add Step",
                    UiAction{ ActionKind::ActionOpenInsertMenu, ruleIdx, insertPos },
                    UiBtnStyle::Primary, state, anim, hits, canvas.fMini, alpha);
    y += 34.0f;

    // Split Two-Column Studio: Multi-Row Nested Timeline (Left) | Step Inspector (Right)
    const float leftW = std::floor((R - L - 12.0f) * 0.56f);
    const D2D1_RECT_F leftCard  = Rc(L, y, L + leftW, modal.bottom - 14.0f);
    const D2D1_RECT_F rightCard = Rc(leftCard.right + 12.0f, y, R, modal.bottom - 14.0f);

    canvas.FillGlassPanel(leftCard, 10.0f, UiTheme::GlassRgb, 0.72f * alpha, 0.24f * alpha, false);
    canvas.FillGlassPanel(rightCard, 10.0f, UiTheme::GlassRgb, 0.78f * alpha, 0.28f * alpha, false);

    // Inline Quick-Insert Step Palette at the bottom of Left Card (keeps Sequence Studio open)
    const float trayH = 74.0f;
    const D2D1_RECT_F trayR = Rc(leftCard.left + 6.0f, leftCard.bottom - trayH, leftCard.right - 6.0f, leftCard.bottom - 6.0f);
    canvas.Line(trayR.left, Snap(trayR.top), trayR.right, Snap(trayR.top), 0xFFFFFFU, 1.0f, 0.08f * alpha);
    canvas.Text(L"INSERT STEP", canvas.fMini, RcW(trayR.left + 4.0f, trayR.top + 3.0f, 120.0f, 14.0f), UiTheme::Faint);
    {
        struct QuickStepDef { mask::rules::ActionNodeKind kind; const wchar_t* label; };
        static constexpr QuickStepDef kQuickSteps[10] = {
            { mask::rules::ActionNodeKind::KeyAction,    L"+ Key"     },
            { mask::rules::ActionNodeKind::RepeatOutput, L"+ Repeat"  },
            { mask::rules::ActionNodeKind::PointerDelta, L"+ Pointer" },
            { mask::rules::ActionNodeKind::Wait,         L"+ Wait"    },
            { mask::rules::ActionNodeKind::LoopStart,    L"+ Loop"    },
            { mask::rules::ActionNodeKind::LoopEnd,      L"+ EndLoop" },
            { mask::rules::ActionNodeKind::IfCheck,      L"+ If"      },
            { mask::rules::ActionNodeKind::ElseBranch,   L"+ Else"    },
            { mask::rules::ActionNodeKind::EndIf,        L"+ EndIf"   },
            { mask::rules::ActionNodeKind::LayerAction,  L"+ Layer"   },
        };
        const float qw = (trayR.right - trayR.left - 16.0f) / 5.0f;
        for (int q = 0; q < 10; ++q) {
            const float qx = trayR.left + static_cast<float>(q % 5) * (qw + 4.0f);
            const float qy = trayR.top + 19.0f + static_cast<float>(q / 5) * 25.0f;
            DrawGlassButton(canvas, RcW(qx, qy, qw, 22.0f), kQuickSteps[q].label,
                            UiAction{ ActionKind::ActionInsertKind, ruleIdx, PackNodeOp(static_cast<int32_t>(kQuickSteps[q].kind), insertPos) },
                            UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
        }
    }

    // Left: Multi-Row Indented Sequence Rows with Nested Loops & Conditionals
    const D2D1_RECT_F listClip = Rc(leftCard.left + 6.0f, leftCard.top + 6.0f, leftCard.right - 6.0f, trayR.top - 4.0f);
    canvas.PushClip(listClip, false);
    int depth = 0;
    enum class Scope : uint8_t { Loop = 0, If = 1 };
    Scope scopeStack[16]{};
    float sy = leftCard.top + 8.0f;
    const int32_t selNode = (state.selectedNodeIdx >= 0 && static_cast<size_t>(state.selectedNodeIdx) < rule->actions.size())
        ? state.selectedNodeIdx : (rule->actions.empty() ? -1 : 0);

    for (size_t i = 0U; i < rule->actions.size(); ++i) {
        using K = mask::rules::ActionNodeKind;
        const auto& act = rule->actions[i];
        if (act.kind == K::LoopEnd && depth > 0 && scopeStack[depth - 1] == Scope::Loop) {
            --depth;
        } else if (act.kind == K::EndIf && depth > 0 && scopeStack[depth - 1] == Scope::If) {
            --depth;
        }
        int visDepth = depth;
        if (act.kind == K::ElseBranch && depth > 0 && scopeStack[depth - 1] == Scope::If) {
            visDepth = depth - 1;
        }
        const float indent = static_cast<float>(std::min(visDepth, 4)) * 18.0f;

        const D2D1_RECT_F rowR = Rc(leftCard.left + 8.0f + indent, sy, leftCard.right - 10.0f, sy + 28.0f);
        if (rowR.top <= listClip.bottom) {
            for (int d = 0; d < std::min(visDepth, 4); ++d) {
                const float gx = Snap(leftCard.left + 14.0f + static_cast<float>(d) * 18.0f);
                canvas.Line(gx, sy - 2.0f, gx, sy + 30.0f,
                            (scopeStack[d] == Scope::If) ? UiTheme::Cyan : UiTheme::Violet, 1.5f, 0.70f * alpha);
            }

            const UiAction sAct{ ActionKind::ActionSelect, ruleIdx, static_cast<int32_t>(i) };
            const bool sel = (static_cast<int32_t>(i) == selNode);
            const bool hov = state.IsHovered(sAct);
            canvas.FillRoundRect(rowR, 6.0f, sel ? pal.signal : (hov ? UiTheme::Raised : UiTheme::Inset),
                                 (sel ? 0.20f : 0.80f) * alpha);
            canvas.StrokeRoundRect(rowR, 6.0f, sel ? pal.signalHi : UiTheme::SlateLine, 1.0f, 0.72f * alpha);

            wchar_t idxBuf[8]{};
            std::swprintf(idxBuf, std::size(idxBuf), L"%zu", i + 1U);
            canvas.Text(idxBuf, canvas.fAxis, RcW(rowR.left + 6.0f, rowR.top, 22.0f, 28.0f), UiTheme::Faint,
                        DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

            std::wstring desc = L"Action";
            if (act.kind == K::KeyAction)     desc = L"Key: " + FormatVkDisplayName(act.keyAction.vkCode, act.keyAction.codeStr);
            else if (act.kind == K::RepeatOutput) desc = L"Repeat: " + FormatVkDisplayName(act.repeatOutput.vkCode, act.repeatOutput.codeStr);
            else if (act.kind == K::PointerDelta) desc = L"Pointer Delta";
            else if (act.kind == K::Wait)     { wchar_t b[16]{}; FormatCompactMs(act.wait.waitMs, b, std::size(b)); desc = std::wstring(L"Wait ") + b; }
            else if (act.kind == K::LoopStart) desc = L"Loop Start";
            else if (act.kind == K::LoopEnd)   desc = L"End Loop";
            else if (act.kind == K::IfCheck)   desc = L"If Check";
            else if (act.kind == K::ElseBranch) desc = L"Else";
            else if (act.kind == K::EndIf)     desc = L"End If";
            else if (act.kind == K::LayerAction) desc = L"Layer Action";
            else if (act.kind == K::SetVar)    desc = L"Set Variable";
            else if (act.kind == K::StartCooldown) desc = L"Start Cooldown";
            else if (act.kind == K::GamepadOutput) desc = L"Gamepad Output";
            else if (act.kind == K::LaunchProgram) desc = L"Launch App";
            else if (act.kind == K::RunCommand) desc = L"Run Command";

            canvas.Text(TruncateFit(canvas, desc, canvas.fSmall, rowR.right - rowR.left - 34.0f).c_str(),
                        canvas.fSmall, Rc(rowR.left + 30.0f, rowR.top, rowR.right - 8.0f, rowR.bottom),
                        sel ? UiTheme::White : UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
            PushHit(canvas, hits, rowR, sAct, true, false, HitRole::Action);
        }

        if (act.kind == K::LoopStart && depth < 16) scopeStack[depth++] = Scope::Loop;
        else if (act.kind == K::IfCheck && depth < 16) scopeStack[depth++] = Scope::If;
        sy += 32.0f;
    }
    canvas.PopClip();

    // Right: Selected Step Inspector + Reorder / Delete Footer
    if (selNode >= 0 && static_cast<size_t>(selNode) < rule->actions.size()) {
        const D2D1_RECT_F inspBody = Rc(rightCard.left + 12.0f, rightCard.top + 12.0f,
                                        rightCard.right - 12.0f, rightCard.bottom - 44.0f);
        using K = mask::rules::ActionNodeKind;
        const auto kind = rule->actions[static_cast<size_t>(selNode)].kind;
        if (kind == K::KeyAction) {
            RenderKeyActionInspectorBody(canvas, inspBody, *rule, ruleIdx, selNode, state, anim, hits, pal, alpha);
        } else if (kind == K::RepeatOutput) {
            RenderRepeatInspectorBody(canvas, inspBody, *rule, ruleIdx, selNode, state, anim, hits, pal, alpha);
        } else if (kind == K::PointerDelta) {
            RenderPointerDeltaInspectorBody(canvas, inspBody, *rule, ruleIdx, selNode, state, anim, hits, pal, alpha);
        } else {
            RenderNodeWaitLoopInspectorBody(canvas, inspBody, *rule, ruleIdx, selNode,
                                            state, anim, hits, pal, alpha);
        }

        const float fy = rightCard.bottom - 36.0f;
        const float fw = (rightCard.right - rightCard.left - 36.0f) / 4.0f;
        DrawGlassButton(canvas, RcW(rightCard.left + 12.0f, fy, fw, 26.0f), L"Up",
                        UiAction{ ActionKind::ActionMoveLeft, ruleIdx, selNode }, UiBtnStyle::Ghost, state, anim, hits, canvas.fMini, alpha);
        DrawGlassButton(canvas, RcW(rightCard.left + 16.0f + fw, fy, fw, 26.0f), L"Down",
                        UiAction{ ActionKind::ActionMoveRight, ruleIdx, selNode }, UiBtnStyle::Ghost, state, anim, hits, canvas.fMini, alpha);
        DrawGlassButton(canvas, RcW(rightCard.left + 20.0f + fw * 2.0f, fy, fw, 26.0f), L"Dup",
                        UiAction{ ActionKind::ActionDuplicate, ruleIdx, selNode }, UiBtnStyle::Ghost, state, anim, hits, canvas.fMini, alpha);
        DrawGlassButton(canvas, RcW(rightCard.left + 24.0f + fw * 3.0f, fy, fw, 26.0f), L"Del",
                        UiAction{ ActionKind::ActionDelete, ruleIdx, selNode }, UiBtnStyle::Danger, state, anim, hits, canvas.fMini, alpha);
    } else {
        canvas.Text(L"Click + Add Step above to begin.", canvas.fSmall, rightCard,
                    UiTheme::Faint, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    }
}

} // namespace

D2D1_RECT_F ComputeAnchoredPopoverRect(
    const D2D1_RECT_F& anchorRect,
    float popW,
    float popH,
    float winW,
    float winH
) noexcept {
    const float w = std::min(popW, std::max(180.0f, winW - 20.0f));
    const float h = std::min(popH, std::max(120.0f, winH - 20.0f));

    const bool hasAnchor = (anchorRect.right > anchorRect.left) && (anchorRect.bottom > anchorRect.top);
    if (!hasAnchor) {
        return RcW((winW - w) * 0.5f, (winH - h) * 0.5f, w, h);
    }

    float px = std::clamp(anchorRect.left, 10.0f, std::max(10.0f, winW - w - 10.0f));
    float py = anchorRect.bottom + 6.0f;
    if (py + h > winH - 10.0f) {
        const float aboveY = anchorRect.top - h - 6.0f;
        py = (aboveY >= 10.0f) ? aboveY : std::max(10.0f, winH - h - 10.0f);
    }
    return RcW(px, py, w, h);
}

void RenderPopoversAndMenus(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    float winW,
    float winH
) noexcept {
    const bool open = (state.activePopover != PopoverKind::None);
    const uint64_t popKey = open
        ? (static_cast<uint64_t>(state.activePopover) * 1009ULL +
           static_cast<uint64_t>(state.popoverRuleIdx + 10) * 37ULL +
           static_cast<uint64_t>(state.popoverNodeIdx + 10))
        : 0ULL;
    const bool instant = !state.windowFocused || !anim.AmbientEnabled();
    anim.SetPopoverOpen(open, popKey, instant);

    const float alpha = anim.PopoverAlpha();
    if (!open && alpha <= 0.005f) {
        return;
    }

    const auto pal = mask::ui::GetAccentPalette(state.AccentPreset());
    if (open && state.activePopover != PopoverKind::PopOutSequence) {
        PushHit(canvas, hits, Rc(0.0f, 0.0f, winW, winH),
                UiAction{ ActionKind::PopoverBackdrop, 0, 0 }, false, false, HitRole::Action);
    }

    switch (state.activePopover) {
        case PopoverKind::ProfilePicker:
            RenderProfilePickerPopover(canvas, state, anim, hits, pal, winW, winH, alpha);
            break;
        case PopoverKind::NewProfile:
            RenderNewProfilePopover(canvas, state, anim, hits, pal, winW, winH, alpha);
            break;
        case PopoverKind::RunningWindowPicker:
            RenderRunningWindowPickerPopover(canvas, state, anim, hits, pal, winW, winH, alpha);
            break;
        case PopoverKind::TemplatePicker:
            RenderTemplatePickerPopover(canvas, state, anim, hits, pal, winW, winH, alpha);
            break;
        case PopoverKind::SortFilter:
            RenderSortFilterPopover(canvas, state, anim, hits, pal, winW, winH, alpha);
            break;
        case PopoverKind::LayerFilter:
            RenderLayerFilterPopover(canvas, state, anim, hits, pal, winW, winH, alpha);
            break;
        case PopoverKind::NodeTrigger:
            RenderNodeTriggerPopover(canvas, state, anim, hits, pal, winW, winH, alpha);
            break;
        case PopoverKind::NodeCondition:
            RenderNodeConditionPopover(canvas, state, anim, hits, pal, winW, winH, alpha);
            break;
        case PopoverKind::NodeKeyAction:
            RenderNodeKeyActionPopover(canvas, state, anim, hits, pal, winW, winH, alpha);
            break;
        case PopoverKind::NodeRepeat:
            RenderNodeRepeatPopover(canvas, state, anim, hits, pal, winW, winH, alpha);
            break;
        case PopoverKind::NodePointerDelta:
            RenderNodePointerDeltaPopover(canvas, state, anim, hits, pal, winW, winH, alpha);
            break;
        case PopoverKind::NodeWaitLoop:
            RenderNodeWaitLoopPopover(canvas, state, anim, hits, pal, winW, winH, alpha);
            break;
        case PopoverKind::ChainSettings:
            RenderChainSettingsPopover(canvas, state, anim, hits, pal, winW, winH, alpha);
            break;
        case PopoverKind::AddModifier:
            RenderAddModifierPopover(canvas, state, anim, hits, pal, winW, winH, alpha);
            break;
        case PopoverKind::ContextMenuCard:
            RenderContextMenuCard(canvas, state, anim, hits, pal, winW, winH, alpha);
            break;
        case PopoverKind::ContextMenuNode:
            RenderContextMenuNode(canvas, state, anim, hits, pal, winW, winH, alpha);
            break;
        case PopoverKind::PopOutSequence:
            RenderPopOutSequenceModal(canvas, state, anim, hits, pal, winW, winH, alpha);
            break;
        case PopoverKind::None:
        default:
            break;
    }
}

} // namespace mask::app
