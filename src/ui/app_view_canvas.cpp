#include "ui/app_view.hpp"
#include "sensing/pixel_trigger_engine.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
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
    if (text.empty() || maxWidth <= 8.0f) {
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

[[nodiscard]] inline std::wstring DescribeRgbName(float r, float g, float b) noexcept {
    if (r > 190.0f && g < 110.0f && b < 110.0f) return L"Red";
    if (r > 200.0f && g > 175.0f && b < 100.0f) return L"Yellow";
    if (r < 110.0f && g > 180.0f && b < 130.0f) return L"Green";
    if (r < 110.0f && g > 160.0f && b > 190.0f) return L"Cyan";
    if (r > 140.0f && g < 115.0f && b > 185.0f) return L"Violet";
    if (r > 215.0f && g > 215.0f && b > 215.0f) return L"White";
    wchar_t buf[24]{};
    std::swprintf(buf, std::size(buf), L"#%06X", static_cast<unsigned>(PackRgb(r, g, b)));
    return buf;
}

[[nodiscard]] constexpr UiGlyph TriggerGlyph(mask::rules::TriggerType t) noexcept {
    switch (t) {
        case mask::rules::TriggerType::MouseButton:   return UiGlyph::Mouse;
        case mask::rules::TriggerType::MouseWheel:    return UiGlyph::Wheel;
        case mask::rules::TriggerType::GamepadButton:
        case mask::rules::TriggerType::GamepadAxis:   return UiGlyph::Gamepad;
        case mask::rules::TriggerType::MonitorWarp:   return UiGlyph::Monitor;
        case mask::rules::TriggerType::AlwaysActive:  return UiGlyph::Play;
        case mask::rules::TriggerType::Key:
        default:                                      return UiGlyph::Keyboard;
    }
}

[[nodiscard]] constexpr UiGlyph ActionGlyph(mask::rules::ActionNodeKind k) noexcept {
    switch (k) {
        case mask::rules::ActionNodeKind::RepeatOutput:  return UiGlyph::Repeat;
        case mask::rules::ActionNodeKind::PointerDelta:  return UiGlyph::Curve;
        case mask::rules::ActionNodeKind::Wait:          return UiGlyph::Clock;
        case mask::rules::ActionNodeKind::LoopStart:
        case mask::rules::ActionNodeKind::LoopEnd:       return UiGlyph::Loop;
        case mask::rules::ActionNodeKind::IfCheck:
        case mask::rules::ActionNodeKind::ElseBranch:
        case mask::rules::ActionNodeKind::EndIf:         return UiGlyph::Branch;
        case mask::rules::ActionNodeKind::LayerAction:   return UiGlyph::Layers;
        case mask::rules::ActionNodeKind::SetVar:        return UiGlyph::VarTag;
        case mask::rules::ActionNodeKind::StartCooldown: return UiGlyph::Clock;
        case mask::rules::ActionNodeKind::GamepadOutput: return UiGlyph::Gamepad;
        case mask::rules::ActionNodeKind::RadialMenu:    return UiGlyph::StateLogic;
        case mask::rules::ActionNodeKind::WarpToMonitor: return UiGlyph::Monitor;
        case mask::rules::ActionNodeKind::SwitchProfile: return UiGlyph::ShieldBadge;
        case mask::rules::ActionNodeKind::LaunchProgram:
        case mask::rules::ActionNodeKind::RunCommand:    return UiGlyph::Terminal;
        case mask::rules::ActionNodeKind::KeyAction:
        default:                                         return UiGlyph::Keyboard;
    }
}

struct ModifierTag {
    ChainModifierId id;
    std::wstring    text;
    UINT32          accentRgb;
};

[[nodiscard]] std::vector<ModifierTag> CollectActiveModifiers(
    const mask::rules::ChainSettings& cs,
    const UiFrameState& state,
    const mask::rules::RuleProfile* prof
) noexcept {
    std::vector<ModifierTag> out;
    if (cs.priority != mask::rules::ChainPriority::Normal) {
        const wchar_t* p = L"Normal";
        if (cs.priority == mask::rules::ChainPriority::Low)      p = L"Low";
        if (cs.priority == mask::rules::ChainPriority::High)     p = L"High";
        if (cs.priority == mask::rules::ChainPriority::Realtime) p = L"Realtime";
        out.push_back({ ChainModifierId::Priority, std::wstring(L"Priority: ") + p, UiTheme::Cyan });
    }
    if (cs.concurrency != mask::rules::ConcurrencyPolicy::Restart) {
        wchar_t cBuf[40]{};
        if (cs.concurrency == mask::rules::ConcurrencyPolicy::Ignore)        std::swprintf(cBuf, std::size(cBuf), L"Concurrency: Ignore");
        else if (cs.concurrency == mask::rules::ConcurrencyPolicy::Queue)    std::swprintf(cBuf, std::size(cBuf), L"Concurrency: Queue");
        else if (cs.concurrency == mask::rules::ConcurrencyPolicy::Cancel)   std::swprintf(cBuf, std::size(cBuf), L"Concurrency: Cancel");
        else if (cs.concurrency == mask::rules::ConcurrencyPolicy::Parallel) {
            std::swprintf(cBuf, std::size(cBuf), L"Concurrency: Parallel \u00D7%u",
                          static_cast<unsigned>(std::clamp<uint8_t>(cs.maxParallelInstances, 1U, 8U)));
        }
        out.push_back({ ChainModifierId::Concurrency, cBuf, UiTheme::Violet });
    }
    if (cs.cooldownMs > 0U) {
        wchar_t buf[32]{};
        std::swprintf(buf, std::size(buf), L"Cooldown: %ums", static_cast<unsigned>(cs.cooldownMs));
        out.push_back({ ChainModifierId::CooldownMs, buf, UiTheme::Amber });
    }
    if (cs.suppressTrigger) {
        out.push_back({ ChainModifierId::Suppress, L"Suppress Input", UiTheme::Crimson });
    }
    if (std::fabs(cs.speedScale - 1.0f) > 0.01f) {
        wchar_t buf[32]{};
        std::swprintf(buf, std::size(buf), L"Speed: %.2fx", cs.speedScale);
        out.push_back({ ChainModifierId::SpeedScale, buf, UiTheme::Cyan });
    }
    if (cs.releaseToAbort) {
        out.push_back({ ChainModifierId::ReleaseToAbort, L"Release Abort", UiTheme::Amber });
    }
    if (cs.exclusiveMouseLock) {
        out.push_back({ ChainModifierId::ExclusiveMouse, L"Exclusive Mouse", UiTheme::Cyan });
    }
    if (cs.feedback != mask::rules::FeedbackMode::None) {
        const wchar_t* fb = (cs.feedback == mask::rules::FeedbackMode::AudioTick) ? L"Audio Tick" : L"Toast";
        out.push_back({ ChainModifierId::Feedback, std::wstring(L"Feedback: ") + fb, UiTheme::Emerald });
    }
    if (!cs.deviceId.empty() && cs.deviceId != "any") {
        out.push_back({ ChainModifierId::Device, L"Device: " + ResolveDeviceLabel(state, cs.deviceId), UiTheme::Cyan });
    }
    if (cs.layerGateMask != 0xFFFFFFFFU) {
        int activeIdx = -1;
        int count = 0;
        for (int b = 0; b < 32; ++b) {
            if ((cs.layerGateMask & (1U << static_cast<uint32_t>(b))) != 0U) {
                activeIdx = b;
                ++count;
            }
        }
        wchar_t buf[48]{};
        if (count == 1 && activeIdx >= 0) {
            const std::wstring lbl = FormatLayerLabel(prof, static_cast<uint8_t>(activeIdx));
            std::swprintf(buf, std::size(buf), L"Layer: %ls", lbl.c_str());
        } else {
            std::swprintf(buf, std::size(buf), L"Layers: %d active", count);
        }
        out.push_back({ ChainModifierId::LayerGate, buf, UiTheme::Violet });
    }
    if (!cs.appOverrideExe.empty()) {
        out.push_back({ ChainModifierId::AppOverride,
                        L"App: " + mask::rules::Utf8ToWide(cs.appOverrideExe), UiTheme::Emerald });
    }
    return out;
}

[[nodiscard]] float ActionNodeWidth(const mask::rules::ActionNode& act) noexcept {
    using K = mask::rules::ActionNodeKind;
    switch (act.kind) {
        case K::RepeatOutput: return 226.0f;
        case K::PointerDelta: return 216.0f;
        case K::LoopStart:
        case K::IfCheck:      return 146.0f;
        case K::LoopEnd:
        case K::ElseBranch:
        case K::EndIf:        return 104.0f;
        case K::Wait:         return 152.0f;
        default:              return 176.0f;
    }
}

struct FlowBracketSpan {
    size_t       startIdx{0U};
    size_t       endIdx{0U};
    bool         isIf{false};
    std::wstring label{};
    UINT32       rgb{UiTheme::Violet};
};

[[nodiscard]] std::vector<FlowBracketSpan> CollectBracketSpans(const std::vector<mask::rules::ActionNode>& actions) noexcept {
    std::vector<FlowBracketSpan> spans;
    struct OpenEntry {
        size_t idx;
        bool   isIf;
    };
    std::vector<OpenEntry> stack;
    for (size_t i = 0U; i < actions.size(); ++i) {
        const auto kind = actions[i].kind;
        if (kind == mask::rules::ActionNodeKind::LoopStart) {
            stack.push_back({ i, false });
        } else if (kind == mask::rules::ActionNodeKind::IfCheck) {
            stack.push_back({ i, true });
        } else if (kind == mask::rules::ActionNodeKind::LoopEnd) {
            for (size_t s = stack.size(); s > 0U; --s) {
                if (!stack[s - 1U].isIf) {
                    const size_t openIdx = stack[s - 1U].idx;
                    stack.erase(stack.begin() + static_cast<ptrdiff_t>(s - 1U));
                    const auto& ls = actions[openIdx].loopStart;
                    wchar_t lbl[40]{};
                    if (ls.whileHeld) {
                        std::swprintf(lbl, std::size(lbl), L"LOOP WHILE HELD");
                    } else if (ls.count == 0U) {
                        std::swprintf(lbl, std::size(lbl), L"LOOP \u221E");
                    } else {
                        std::swprintf(lbl, std::size(lbl), L"LOOP \u00D7%u", static_cast<unsigned>(ls.count));
                    }
                    spans.push_back({ openIdx, i, false, lbl, UiTheme::Violet });
                    break;
                }
            }
        } else if (kind == mask::rules::ActionNodeKind::EndIf) {
            for (size_t s = stack.size(); s > 0U; --s) {
                if (stack[s - 1U].isIf) {
                    const size_t openIdx = stack[s - 1U].idx;
                    stack.erase(stack.begin() + static_cast<ptrdiff_t>(s - 1U));
                    spans.push_back({ openIdx, i, true, L"IF BLOCK", UiTheme::Cyan });
                    break;
                }
            }
        }
    }
    return spans;
}

[[nodiscard]] std::wstring FormatTriggerSummary(const mask::rules::TriggerNode& trig) noexcept {
    if (trig.type == mask::rules::TriggerType::AlwaysActive ||
        trig.mode == mask::rules::TriggerMode::AlwaysActive) {
        return L"Always Active";
    }
    std::wstring base = FormatVkDisplayName(trig.vkCode, trig.codeStr);
    if (!trig.secondaryCodes.empty() &&
        (trig.mode == mask::rules::TriggerMode::Chord || trig.mode == mask::rules::TriggerMode::Socd)) {
        const wchar_t* sep = (trig.mode == mask::rules::TriggerMode::Socd) ? L" \u21C4 " : L" + ";
        base += sep;
        base += FormatVkDisplayName(trig.secondaryCodes[0].vkCode, trig.secondaryCodes[0].codeStr);
        if (trig.secondaryCodes.size() > 1U) {
            wchar_t tail[16]{};
            std::swprintf(tail, std::size(tail), L" +%zu", trig.secondaryCodes.size() - 1U);
            base += tail;
        }
    }
    return base;
}

[[nodiscard]] std::wstring FormatPrimaryActionSummary(const mask::rules::ActionNode& act) noexcept {
    using K = mask::rules::ActionNodeKind;
    wchar_t buf[96]{};
    switch (act.kind) {
        case K::KeyAction: {
            const std::wstring k = FormatVkDisplayName(act.keyAction.vkCode, act.keyAction.codeStr);
            return L"Key: " + k;
        }
        case K::RepeatOutput: {
            const std::wstring k = FormatVkDisplayName(act.repeatOutput.vkCode, act.repeatOutput.codeStr);
            wchar_t cpsBuf[24]{};
            FormatCompactCps(act.repeatOutput.EffectiveCps(), cpsBuf, std::size(cpsBuf));
            std::swprintf(buf, std::size(buf), L"%ls %ls", k.c_str(), cpsBuf);
            return buf;
        }
        case K::PointerDelta: {
            if (act.pointerDelta.mode == mask::rules::PointerDeltaMode::Scroll) {
                std::swprintf(buf, std::size(buf), L"Scroll %d", act.pointerDelta.scrollWheel);
            } else if (act.pointerDelta.mode == mask::rules::PointerDeltaMode::AbsoluteMove) {
                std::swprintf(buf, std::size(buf), L"Move (%d,%d)", act.pointerDelta.absX, act.pointerDelta.absY);
            } else {
                const auto& pts = act.pointerDelta.curve;
                const int dx = pts.empty() ? 0 : static_cast<int>(std::lround(pts.back().x));
                const int dy = pts.empty() ? 0 : static_cast<int>(std::lround(pts.back().y));
                std::swprintf(buf, std::size(buf), L"Delta (%d, %d)", dx, dy);
            }
            return buf;
        }
        case K::Wait:
            FormatCompactMs(act.wait.waitMs, buf, std::size(buf));
            return std::wstring(L"Wait ") + buf;
        case K::LayerAction:
            std::swprintf(buf, std::size(buf), L"Layer %u", static_cast<unsigned>(act.layerAction.targetLayer));
            return buf;
        case K::GamepadOutput:
            return L"Gamepad";
        case K::RadialMenu:
            return L"Radial Menu";
        case K::WarpToMonitor:
            std::swprintf(buf, std::size(buf), L"Warp Mon %d", act.warpToMonitor.monitorIdx + 1);
            return buf;
        case K::SwitchProfile:
            return L"Switch Profile";
        case K::LaunchProgram:
            return L"Launch App";
        case K::RunCommand:
            return L"Run Cmd";
        default:
            return L"Action";
    }
}

[[nodiscard]] std::wstring FormatCompactConditionPill(const mask::rules::ConditionNode& c) noexcept {
    wchar_t buf[64]{};
    switch (c.kind) {
        case mask::rules::ConditionKind::ScreenRoi: {
            uint8_t tr = 0U, tg = 0U, tb = 0U;
            mask::triggers::PixelTriggerEngine::TargetColorToRgb(
                c.screenRoi.colorSpace, c.screenRoi.targetColor, tr, tg, tb);
            const std::wstring colName = DescribeRgbName(
                static_cast<float>(tr), static_cast<float>(tg), static_cast<float>(tb));
            std::swprintf(buf, std::size(buf), L"ROI %ls", colName.c_str());
            return buf;
        }
        case mask::rules::ConditionKind::AudioPeak:
            std::swprintf(buf, std::size(buf), L"Audio %.0fdB", c.audioPeak.thresholdDb);
            return buf;
        case mask::rules::ConditionKind::StateCheck:
            return L"State Check";
        default:
            return L"Condition";
    }
}

void DrawCompactPill(
    mask::ui::GpuCanvas& canvas,
    float x,
    float cy,
    const wchar_t* text,
    UINT32 borderRgb,
    UINT32 textRgb
) noexcept {
    const float w = std::ceil(canvas.MeasureWidth(text, canvas.fMini)) + 16.0f;
    const D2D1_RECT_F pr = RcW(x, cy - 11.0f, w, 22.0f);
    canvas.FillRoundRect(pr, 6.0f, UiTheme::Inset, 0.85f);
    canvas.StrokeRoundRect(pr, 6.0f, borderRgb, 1.0f, 0.55f);
    canvas.Text(text, canvas.fMini, pr, textRgb, DWRITE_TEXT_ALIGNMENT_CENTER);
}

void DrawInlineEditableTitle(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& r,
    const std::wstring& buffer,
    size_t caret,
    IDWriteTextFormat* fmt,
    UINT32 accentRgb
) noexcept {
    canvas.FillRoundRect(r, 6.0f, UiTheme::Inset, 0.94f);
    canvas.StrokeRoundRect(r, 6.0f, accentRgb, 1.4f, 0.92f);
    const D2D1_RECT_F tr = Rc(r.left + 8.0f, r.top, r.right - 8.0f, r.bottom);
    canvas.Text(buffer.c_str(), fmt, tr, UiTheme::White);
    const size_t clampedCaret = std::min(caret, buffer.size());
    const std::wstring prefix = buffer.substr(0U, clampedCaret);
    const float tw = canvas.MeasureWidth(prefix.c_str(), fmt);
    const float cx = Snap(std::min(tr.right - 2.0f, tr.left + tw + 1.0f));
    canvas.Line(cx, r.top + 5.0f, cx, r.bottom - 5.0f, UiTheme::IceCore, 1.5f, 0.95f);
}

// Builds a synthetic 15x15 target-color grid preview when live DXGI/GDI loupe pixels are not active.
void BuildTargetLoupePreview(
    const mask::rules::ScreenRoiCondition& roi,
    uint32_t outPixels[225]
) noexcept {
    uint8_t r8 = 0U, g8 = 0U, b8 = 0U;
    mask::triggers::PixelTriggerEngine::TargetColorToRgb(
        roi.colorSpace, roi.targetColor, r8, g8, b8);
    const float tr = static_cast<float>(r8);
    const float tg = static_cast<float>(g8);
    const float tb = static_cast<float>(b8);
    const int rad = std::clamp<int>(roi.radiusPx, 1, 6);
    for (int y = 0; y < 15; ++y) {
        for (int x = 0; x < 15; ++x) {
            const int dx = std::abs(x - 7);
            const int dy = std::abs(y - 7);
            const float dist = static_cast<float>(std::max(dx, dy));
            const float falloff = (dist <= static_cast<float>(rad))
                ? (1.0f - dist * 0.06f)
                : std::max(0.24f, 0.65f - (dist - static_cast<float>(rad)) * 0.08f);
            const uint32_t cr = static_cast<uint32_t>(std::clamp(tr * falloff, 6.0f, 255.0f));
            const uint32_t cg = static_cast<uint32_t>(std::clamp(tg * falloff, 8.0f, 255.0f));
            const uint32_t cb = static_cast<uint32_t>(std::clamp(tb * falloff, 14.0f, 255.0f));
            outPixels[static_cast<size_t>(y * 15 + x)] = (cr << 16) | (cg << 8) | cb;
        }
    }
}

void RenderTriggerNodeCard(
    mask::ui::GpuCanvas& canvas,
    const mask::rules::RuleChain& rule,
    int32_t ruleIdx,
    uint64_t ruleKey,
    const D2D1_RECT_F& cardRect,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal
) noexcept {
    const UiAction trigAct{ ActionKind::TriggerOpenPopover, ruleIdx, -1 };
    const bool listening = (state.bindingListenRuleIdx == ruleIdx && state.bindingListenNodeIdx == -1);
    const bool selected  = (state.activePopover == PopoverKind::NodeTrigger && state.popoverRuleIdx == ruleIdx);
    const bool hov       = state.IsHovered(trigAct);
    const float firing   = anim.GetFiringPulse(ruleKey, state.IsRuleFiring(static_cast<size_t>(ruleIdx)));

    canvas.FillGlassPanel(cardRect, UiTheme::NodeRadiusPx, UiTheme::GlassRgb, 0.80f,
                          (listening || selected || firing > 0.1f) ? 0.36f : 0.24f, hov);

    if (listening) {
        const float pulse = 0.65f + 0.35f * std::sin(anim.ambientPhase * 7.5f);
        canvas.FillRoundRect(cardRect, UiTheme::NodeRadiusPx, pal.signal, 0.14f * pulse);
        canvas.StrokeRoundRect(cardRect, UiTheme::NodeRadiusPx, pal.signalHi, 1.5f, 0.88f * pulse);
    } else if (selected || firing > 0.15f) {
        canvas.StrokeRoundRect(cardRect, UiTheme::NodeRadiusPx, pal.signal, 1.35f, 0.85f);
    }

    const float cy = (cardRect.top + cardRect.bottom) * 0.5f;
    const D2D1_RECT_F iconR = RcW(cardRect.left + 10.0f, cy - 11.0f, 22.0f, 22.0f);
    canvas.FillRoundRect(iconR, 6.0f, UiTheme::Inset, 0.88f);
    canvas.StrokeRoundRect(iconR, 6.0f, listening ? pal.signalHi : UiTheme::SubtleHi, 1.0f, 0.68f);
    DrawUiGlyph(canvas, TriggerGlyph(rule.trigger.type),
                RcW(iconR.left + 4.0f, iconR.top + 4.0f, 14.0f, 14.0f),
                listening ? pal.signalHi : pal.signal, 0.96f, 1.35f);

    const float textL = iconR.right + 10.0f;
    const float textR = cardRect.right - 10.0f;

    if (listening) {
        canvas.Text(L"Listening\u2026", canvas.fBodyStrong,
                    Rc(textL, cardRect.top + 10.0f, textR, cardRect.top + 34.0f), pal.signalHi);
        canvas.Text(L"Press key or click (Esc cancels)", canvas.fMini,
                    Rc(textL, cardRect.top + 34.0f, textR, cardRect.bottom - 10.0f), UiTheme::Muted);
    } else {
        const std::wstring trigTitle = TruncateFit(canvas, FormatTriggerSummary(rule.trigger),
                                                   canvas.fBodyStrong, textR - textL - 22.0f);
        canvas.Text(trigTitle.c_str(), canvas.fBodyStrong,
                    Rc(textL, cardRect.top + 10.0f, textR - 18.0f, cardRect.top + 34.0f), UiTheme::Ice);

        // Subtitle: Mode + optional timing tag
        wchar_t sub[64]{};
        const wchar_t* modeLbl = FormatTriggerModeLabel(rule.trigger.mode);
        if (rule.trigger.mode == mask::rules::TriggerMode::TapHold ||
            rule.trigger.mode == mask::rules::TriggerMode::TapThenHold ||
            rule.trigger.mode == mask::rules::TriggerMode::DoubleTap ||
            rule.trigger.mode == mask::rules::TriggerMode::TripleTap) {
            std::swprintf(sub, std::size(sub), L"%ls \u00B7 %ums", modeLbl,
                          static_cast<unsigned>(rule.trigger.tappingTermMs));
        } else if (rule.trigger.mode == mask::rules::TriggerMode::Chord) {
            std::swprintf(sub, std::size(sub), L"%ls \u00B7 %ums", modeLbl,
                          static_cast<unsigned>(rule.trigger.chordWindowMs));
        } else {
            std::swprintf(sub, std::size(sub), L"%ls", modeLbl);
        }
        canvas.Text(sub, canvas.fMini,
                    Rc(textL, cardRect.top + 33.0f, textR - 18.0f, cardRect.top + 52.0f), UiTheme::Muted);

        // Micro-tag row (device or SOCD mode)
        if (!rule.settings.deviceId.empty() && rule.settings.deviceId != "any") {
            const std::wstring dev = TruncateFit(canvas, ResolveDeviceLabel(state, rule.settings.deviceId),
                                                 canvas.fMini, textR - textL);
            canvas.FillCircle(textL + 3.0f, cardRect.bottom - 14.0f, 2.2f, pal.signalHi, 0.95f);
            canvas.Text(dev.c_str(), canvas.fMini,
                        Rc(textL + 9.0f, cardRect.bottom - 23.0f, textR, cardRect.bottom - 5.0f),
                        pal.signalHi);
        } else if (rule.trigger.permissiveHold || rule.trigger.holdOnOtherKey) {
            canvas.Text(rule.trigger.permissiveHold ? L"Permissive Hold" : L"Hold-on-Other", canvas.fMini,
                        Rc(textL, cardRect.bottom - 23.0f, textR, cardRect.bottom - 5.0f),
                        UiTheme::Faint);
        }

        // Physical live-held indicator dot on top-right
        bool physHeld = false;
        if (state.sharedState != nullptr && rule.trigger.vkCode > 0U && rule.trigger.vkCode < 256U) {
            physHeld = (state.sharedState->physicalKeyState[rule.trigger.vkCode & 0xFFU].load(std::memory_order_relaxed) != 0U);
        }
        const UINT32 dotCol = physHeld ? UiTheme::Emerald : (rule.enabled ? pal.signal : UiTheme::Faint);
        canvas.FillCircle(cardRect.right - 13.0f, cardRect.top + 22.0f, 3.2f, dotCol, physHeld ? 1.0f : 0.65f);
    }

    PushHit(canvas, hits, cardRect, trigAct, true, false, HitRole::Action);
}

void RenderConditionNodeCard(
    mask::ui::GpuCanvas& canvas,
    const mask::rules::ConditionNode& cond,
    int32_t ruleIdx,
    int32_t condIdx,
    const D2D1_RECT_F& cardRect,
    const UiFrameState& state,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal
) noexcept {
    const UiAction condAct{ ActionKind::ConditionOpenPopover, ruleIdx, condIdx };
    const bool selected = (state.activePopover == PopoverKind::NodeCondition &&
                           state.popoverRuleIdx == ruleIdx && state.popoverNodeIdx == condIdx);
    const bool matched  = state.IsConditionMatched(static_cast<size_t>(ruleIdx), static_cast<size_t>(condIdx));
    const bool hov      = state.IsHovered(condAct);

    canvas.FillGlassPanel(cardRect, UiTheme::NodeRadiusPx, UiTheme::GlassRgb, 0.80f, 0.24f, hov);
    if (matched) {
        canvas.StrokeRoundRect(cardRect, UiTheme::NodeRadiusPx, UiTheme::Emerald, 1.5f, 0.92f);
    } else if (selected || cond.kind == mask::rules::ConditionKind::ScreenRoi) {
        canvas.StrokeRoundRect(cardRect, UiTheme::NodeRadiusPx, pal.signal,
                               selected ? 1.5f : 1.15f, selected ? 0.92f : (hov ? 0.85f : 0.56f));
    }

    const float pad = 10.0f;

    if (cond.kind == mask::rules::ConditionKind::ScreenRoi) {
        const auto& roi = cond.screenRoi;
        const float loupeSz = std::min(52.0f, (cardRect.bottom - cardRect.top) - 16.0f);
        const D2D1_RECT_F loupeR = RcW(cardRect.right - pad - loupeSz,
                                       cardRect.top + ((cardRect.bottom - cardRect.top) - loupeSz) * 0.5f,
                                       loupeSz, loupeSz);

        // Live loupe if active for this rule/condition, else clean 15x15 target color grid
        const bool hasLivePreview = (state.roiPreviewRuleIdx == ruleIdx && state.roiPreviewCondIdx == condIdx) ||
                                    (state.eyedropperActive && state.popoverRuleIdx == ruleIdx && state.popoverNodeIdx == condIdx);
        uint32_t synthPixels[225]{};
        const uint32_t* pixelsPtr = nullptr;
        const uint8_t* maskPtr = nullptr;
        if (hasLivePreview) {
            pixelsPtr = state.roiPreview.loupePixels;
            maskPtr   = state.roiPreview.loupeMatchMask;
        } else {
            BuildTargetLoupePreview(roi, synthPixels);
            pixelsPtr = synthPixels;
        }

        uint8_t tr = 0U, tg = 0U, tb = 0U;
        mask::triggers::PixelTriggerEngine::TargetColorToRgb(
            roi.colorSpace, roi.targetColor, tr, tg, tb);
        const UINT32 targetRgb = PackRgb(
            static_cast<float>(tr), static_cast<float>(tg), static_cast<float>(tb));
        canvas.DrawColorSwatchAndLoupe(loupeR, targetRgb, pixelsPtr, maskPtr, 15,
                                       static_cast<int>(roi.radiusPx), pal.signal, matched, true);

        // "15x15" badge along bottom of loupe
        const D2D1_RECT_F badgeR = Rc(loupeR.left + 4.0f, loupeR.bottom - 14.0f, loupeR.right - 4.0f, loupeR.bottom - 2.0f);
        canvas.FillRoundRect(badgeR, 3.0f, UiTheme::VoidBg, 0.78f);
        canvas.Text(L"15\u00D715", canvas.fMini, badgeR, UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_CENTER);

        // Clickable Eyedropper button just left of loupe bottom
        const D2D1_RECT_F dropR = RcW(loupeR.left - 24.0f, cardRect.bottom - 24.0f, 20.0f, 18.0f);
        const UiAction dropAct{ ActionKind::ConditionPickPixel, ruleIdx, condIdx };
        const bool dropHov = state.IsHovered(dropAct) || (state.eyedropperActive && hasLivePreview);
        canvas.FillRoundRect(dropR, 4.0f, dropHov ? pal.signal : UiTheme::Inset, dropHov ? 0.28f : 0.85f);
        canvas.StrokeRoundRect(dropR, 4.0f, dropHov ? pal.signalHi : UiTheme::Subtle, 1.0f, 0.75f);
        DrawUiGlyph(canvas, UiGlyph::Eyedropper, RcW(dropR.left + 3.0f, dropR.top + 2.0f, 14.0f, 14.0f),
                    dropHov ? pal.signalHi : UiTheme::Muted, 0.95f, 1.25f);

        const float textL = cardRect.left + 10.0f;
        const float textR = dropR.left - 4.0f;
        DrawUiGlyph(canvas, UiGlyph::Camera, RcW(textL, cardRect.top + 11.0f, 16.0f, 16.0f), pal.signalHi, 0.95f, 1.35f);

        const int zoneDim = (roi.matchMode == mask::rules::RoiMatchMode::TemplateSad)
            ? static_cast<int>(roi.templateSize)
            : (static_cast<int>(roi.radiusPx) * 2 + 1);
        wchar_t titleBuf[40]{};
        std::swprintf(titleBuf, std::size(titleBuf), L"Screen ROI %d\u00D7%d", zoneDim, zoneDim);
        canvas.Text(titleBuf, canvas.fBodyStrong, Rc(textL + 20.0f, cardRect.top + 8.0f, loupeR.left - 6.0f, cardRect.top + 28.0f),
                    UiTheme::Ice);

        const std::wstring colDesc = DescribeRgbName(
            static_cast<float>(tr), static_cast<float>(tg), static_cast<float>(tb));
        wchar_t subBuf[48]{};
        std::swprintf(subBuf, std::size(subBuf), L"(Target: %ls)", colDesc.c_str());
        canvas.Text(subBuf, canvas.fMini, Rc(textL + 20.0f, cardRect.top + 27.0f, loupeR.left - 6.0f, cardRect.top + 43.0f),
                    UiTheme::Muted);

        const wchar_t* csName = (roi.colorSpace == mask::rules::ColorSpaceMode::Hsv)
            ? L"HSV" : ((roi.colorSpace == mask::rules::ColorSpaceMode::CieLab) ? L"LAB" : L"RGB");
        wchar_t tagBuf[40]{};
        if (cond.invert) {
            std::swprintf(tagBuf, std::size(tagBuf), L"NOT \u00B7 %ls Tol %.0f", csName, roi.tolerance[0]);
        } else {
            std::swprintf(tagBuf, std::size(tagBuf), L"%ls \u00B7 Tol %.0f", csName, roi.tolerance[0]);
        }
        canvas.Text(tagBuf, canvas.fMini, Rc(textL, cardRect.bottom - 23.0f, textR, cardRect.bottom - 5.0f),
                    cond.invert ? UiTheme::Amber : pal.signalHi);

        PushHit(canvas, hits, cardRect, condAct, true, false, HitRole::Action);
        PushHit(canvas, hits, dropR, dropAct, true, false, HitRole::Action);
        return;
    }

    if (cond.kind == mask::rules::ConditionKind::AudioPeak) {
        const auto& ap = cond.audioPeak;
        const wchar_t* bandLbl = L"Full";
        if (ap.band == mask::rules::AudioBand::Low)  bandLbl = L"Low";
        if (ap.band == mask::rules::AudioBand::Mid)  bandLbl = L"Mid";
        if (ap.band == mask::rules::AudioBand::High) bandLbl = L"High";

        DrawUiGlyph(canvas, UiGlyph::AudioWave, RcW(cardRect.left + 10.0f, cardRect.top + 11.0f, 16.0f, 16.0f),
                    pal.signalHi, 0.95f, 1.4f);
        wchar_t tBuf[40]{};
        std::swprintf(tBuf, std::size(tBuf), L"Audio Peak (%ls)", bandLbl);
        canvas.Text(tBuf, canvas.fBodyStrong,
                    Rc(cardRect.left + 30.0f, cardRect.top + 8.0f, cardRect.right - 10.0f, cardRect.top + 28.0f),
                    UiTheme::Ice);

        const size_t bandIdx = std::min<size_t>(static_cast<size_t>(ap.band), 3U);
        const float liveDb = static_cast<float>(state.audioDbX100[bandIdx]) / 100.0f;
        wchar_t sBuf[48]{};
        std::swprintf(sBuf, std::size(sBuf), L"%lsThresh %.0f dB (Live %.0f)",
                      cond.invert ? L"NOT \u00B7 " : L"", ap.thresholdDb, liveDb);
        canvas.Text(sBuf, canvas.fMini,
                    Rc(cardRect.left + 10.0f, cardRect.top + 27.0f, cardRect.right - 10.0f, cardRect.top + 43.0f),
                    UiTheme::Muted);

        // Live dB meter bar (-60 .. 0 dB)
        const D2D1_RECT_F meterBg = Rc(cardRect.left + 10.0f, cardRect.bottom - 16.0f, cardRect.right - 10.0f, cardRect.bottom - 9.0f);
        canvas.FillRoundRect(meterBg, 3.5f, UiTheme::Inset, 0.92f);
        const float normLive   = std::clamp((liveDb + 60.0f) / 60.0f, 0.0f, 1.0f);
        const float normThresh = std::clamp((ap.thresholdDb + 60.0f) / 60.0f, 0.0f, 1.0f);
        const float mw = (meterBg.right - meterBg.left) * normLive;
        if (mw > 1.0f) {
            canvas.FillRoundRect(Rc(meterBg.left, meterBg.top, meterBg.left + mw, meterBg.bottom),
                                 3.5f, (liveDb >= ap.thresholdDb) ? UiTheme::Emerald : pal.signal, 0.92f);
        }
        const float tx = Snap(meterBg.left + (meterBg.right - meterBg.left) * normThresh);
        canvas.Line(tx, meterBg.top - 2.0f, tx, meterBg.bottom + 2.0f, UiTheme::Amber, 1.4f, 0.95f);

        PushHit(canvas, hits, cardRect, condAct, true, false, HitRole::Action);
        return;
    }

    // StateCheck Condition
    const auto& sc = cond.stateCheck;
    DrawUiGlyph(canvas, UiGlyph::StateLogic, RcW(cardRect.left + 10.0f, cardRect.top + 11.0f, 16.0f, 16.0f),
                UiTheme::VioletHi, 0.95f, 1.4f);
    std::wstring stTitle = L"State Check";
    std::wstring stSub   = L"Condition";
    switch (sc.kind) {
        case mask::rules::StateCheckKind::KeyHeld:
            stTitle = L"Key Held";
            stSub   = FormatVkDisplayName(sc.vkCode, sc.codeStr);
            break;
        case mask::rules::StateCheckKind::LayerIs: {
            stTitle = L"Layer Active";
            wchar_t lb[24]{};
            std::swprintf(lb, std::size(lb), L"Layer %u", static_cast<unsigned>(sc.layerId));
            stSub = lb;
            break;
        }
        case mask::rules::StateCheckKind::VarCompare: {
            stTitle = L"Var Compare";
            wchar_t vb[64]{};
            std::swprintf(vb, std::size(vb), L"%ls %.1f",
                          mask::rules::Utf8ToWide(sc.varName).c_str(), sc.compareVal);
            stSub = vb;
            break;
        }
        case mask::rules::StateCheckKind::CooldownReady:
            stTitle = L"Cooldown Ready";
            stSub   = mask::rules::Utf8ToWide(sc.varName);
            break;
        case mask::rules::StateCheckKind::RandomChance: {
            stTitle = L"Random Chance";
            wchar_t rb[24]{};
            std::swprintf(rb, std::size(rb), L"%.0f%%", sc.compareVal);
            stSub = rb;
            break;
        }
    }
    if (cond.invert) {
        stTitle = L"NOT " + stTitle;
    }
    canvas.Text(stTitle.c_str(), canvas.fBodyStrong,
                Rc(cardRect.left + 30.0f, cardRect.top + 8.0f, cardRect.right - 10.0f, cardRect.top + 28.0f),
                UiTheme::Ice);
    canvas.Text(TruncateFit(canvas, stSub, canvas.fSmall, cardRect.right - cardRect.left - 20.0f).c_str(),
                canvas.fSmall,
                Rc(cardRect.left + 10.0f, cardRect.top + 30.0f, cardRect.right - 10.0f, cardRect.bottom - 8.0f),
                UiTheme::Muted);
    PushHit(canvas, hits, cardRect, condAct, true, false, HitRole::Action);
}

void RenderActionNodeCard(
    mask::ui::GpuCanvas& canvas,
    const mask::rules::ActionNode& act,
    int32_t ruleIdx,
    int32_t actionIdx,
    double /*chainJitterPct*/,
    const D2D1_RECT_F& cardRect,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal
) noexcept {
    using K = mask::rules::ActionNodeKind;

    const UiAction nodeAct{ ActionKind::ActionOpenPopover, ruleIdx, actionIdx };
    const UiAction dragAct{ ActionKind::ActionDragBegin, ruleIdx, actionIdx };
    const bool listening = (state.bindingListenRuleIdx == ruleIdx && state.bindingListenNodeIdx == actionIdx);
    const bool selected  = (state.popoverRuleIdx == ruleIdx && state.popoverNodeIdx == actionIdx &&
                            (state.activePopover == PopoverKind::NodeKeyAction ||
                             state.activePopover == PopoverKind::NodeRepeat ||
                             state.activePopover == PopoverKind::NodePointerDelta ||
                             state.activePopover == PopoverKind::NodeWaitLoop));
    const bool hov = state.IsHovered(nodeAct);

    canvas.FillGlassPanel(cardRect, UiTheme::NodeRadiusPx, UiTheme::GlassRgb, 0.80f, 0.24f, hov);
    if (listening || selected) {
        canvas.StrokeRoundRect(cardRect, UiTheme::NodeRadiusPx, pal.signalHi, 1.45f, 0.92f);
    }

    // Left Vertical Drag Grip (⋮)
    const D2D1_RECT_F gripR = Rc(cardRect.left + 2.0f, cardRect.top + 6.0f, cardRect.left + 15.0f, cardRect.bottom - 6.0f);
    DrawUiGlyph(canvas, UiGlyph::VerticalGrip,
                RcW(gripR.left + 2.0f, (gripR.top + gripR.bottom) * 0.5f - 8.0f, 10.0f, 16.0f),
                state.IsHovered(dragAct) ? UiTheme::Ice : UiTheme::Faint, 0.85f, 1.2f);

    // Top-right ⋮ menu button
    const D2D1_RECT_F menuR = Rc(cardRect.right - 22.0f, cardRect.top + 4.0f, cardRect.right - 4.0f, cardRect.top + 24.0f);
    DrawUiGlyph(canvas, UiGlyph::MenuDots, RcW(menuR.left + 4.0f, menuR.top + 3.0f, 10.0f, 14.0f),
                hov ? UiTheme::Ice : UiTheme::Muted, 0.85f, 1.2f);

    const float contentL = gripR.right + 2.0f;
    const float contentR = cardRect.right - 8.0f;
    const float titleR   = menuR.left - 2.0f;

    // Header Icon
    UINT32 iconRgb = pal.signal;
    if (act.kind == K::LoopStart || act.kind == K::LoopEnd || act.kind == K::IfCheck ||
        act.kind == K::ElseBranch || act.kind == K::EndIf) {
        iconRgb = UiTheme::VioletHi;
    } else if (act.kind == K::GamepadOutput) {
        iconRgb = UiTheme::Emerald;
    } else if ((act.kind == K::LaunchProgram || act.kind == K::RunCommand) && act.command.untrustedImport) {
        iconRgb = UiTheme::Amber;
    }
    DrawUiGlyph(canvas, ActionGlyph(act.kind), RcW(contentL, cardRect.top + 7.0f, 15.0f, 15.0f), iconRgb, 0.95f, 1.35f);

    const float tStart = contentL + 19.0f;

    if (act.kind == K::RepeatOutput) {
        const auto& rep = act.repeatOutput;
        const std::wstring keyW = FormatVkDisplayName(rep.vkCode, rep.codeStr);
        const std::wstring title = listening ? L"Listening\u2026" : (L"Repeat Output: " + keyW);
        const bool unstable = rep.IsUnstableTiming();

        const float badgeReserve = unstable ? 56.0f : 0.0f;
        const std::wstring fitTitle = TruncateFit(canvas, title, canvas.fSmall, std::max(36.0f, titleR - tStart - badgeReserve));
        canvas.Text(fitTitle.c_str(), canvas.fSmall,
                    Rc(tStart, cardRect.top + 5.0f, titleR - badgeReserve, cardRect.top + 22.0f),
                    listening ? pal.signalHi : UiTheme::Ice);

        if (unstable) {
            const D2D1_RECT_F warnR = Rc(titleR - 58.0f, cardRect.top + 6.0f, titleR - 2.0f, cardRect.top + 21.0f);
            canvas.FillRoundRect(warnR, 4.0f, UiTheme::Amber, 0.22f);
            canvas.StrokeRoundRect(warnR, 4.0f, UiTheme::Amber, 0.9f, 0.85f);
            DrawUiGlyph(canvas, UiGlyph::Warning, RcW(warnR.left + 4.0f, warnR.top + 3.0f, 9.0f, 9.0f),
                        UiTheme::Amber, 0.96f, 1.15f);
            canvas.Text(L">1kHz", canvas.fMini, Rc(warnR.left + 15.0f, warnR.top, warnR.right - 3.0f, warnR.bottom),
                        UiTheme::Amber);
        }

        wchar_t sub[64]{};
        const double effCps = rep.EffectiveCps();
        if (rep.timingMode == mask::rules::RepeatTimingMode::DownUpMs) {
            wchar_t dBuf[16]{}, uBuf[16]{};
            FormatCompactMs(rep.downMs, dBuf, std::size(dBuf));
            FormatCompactMs(rep.upMs, uBuf, std::size(uBuf));
            std::swprintf(sub, std::size(sub), L"%ls \u2193 \u00B7 %ls \u2191", dBuf, uBuf);
        } else {
            wchar_t cBuf[24]{};
            FormatCompactCps(effCps, cBuf, std::size(cBuf));
            std::swprintf(sub, std::size(sub), L"%ls \u00B7 %.0f%% duty", cBuf, rep.dutyPct);
        }
        const bool hasLocalJit = rep.jitterOverride.has_value() &&
                                 rep.jitterOverride->mode != mask::rules::JitterMode::Exact &&
                                 rep.jitterOverride->percent > 0U;
        const float jitReserve = hasLocalJit ? 42.0f : 0.0f;
        canvas.Text(sub, canvas.fMini,
                    Rc(tStart, cardRect.top + 22.0f, contentR - jitReserve, cardRect.top + 37.0f),
                    UiTheme::Muted);

        if (hasLocalJit) {
            wchar_t jBuf[16]{};
            std::swprintf(jBuf, std::size(jBuf), L"\u00B1%u%%", static_cast<unsigned>(rep.jitterOverride->percent));
            canvas.FillCircle(contentR - 36.0f, cardRect.top + 29.5f, 2.5f, pal.signalHi, 0.96f);
            canvas.Text(jBuf, canvas.fMini, Rc(contentR - 31.0f, cardRect.top + 22.0f, contentR, cardRect.top + 37.0f),
                        pal.signalHi);
        }

        // Inline Oscilloscope Waveform (cleanly above caption row, zero overlap on baseline)
        const D2D1_RECT_F waveR = Rc(contentL, cardRect.top + 38.0f, contentR, cardRect.bottom - 18.0f);
        const double jitPct = hasLocalJit ? static_cast<double>(rep.jitterOverride->percent) : 0.0;
        const float phase = anim.AmbientEnabled() ? anim.ambientPhase : 0.0f;
        canvas.DrawOscilloscopeWave(waveR, effCps, rep.dutyPct, jitPct, phase, pal.signal);

        canvas.Text(L"Pulse Waveform", canvas.fMini,
                    Rc(waveR.left, cardRect.bottom - 17.0f, waveR.right, cardRect.bottom - 3.0f),
                    UiTheme::Muted, DWRITE_TEXT_ALIGNMENT_CENTER);
    } else if (act.kind == K::PointerDelta) {
        const auto& pd = act.pointerDelta;
        const wchar_t* title = (pd.mode == mask::rules::PointerDeltaMode::AbsoluteMove)
            ? L"Pointer: Absolute"
            : ((pd.mode == mask::rules::PointerDeltaMode::Scroll) ? L"Pointer: Scroll" : L"Pointer Delta: Offset Curve");
        canvas.Text(TruncateFit(canvas, title, canvas.fSmall, titleR - tStart).c_str(),
                    canvas.fSmall, Rc(tStart, cardRect.top + 5.0f, titleR, cardRect.top + 22.0f), UiTheme::Ice);

        wchar_t sub[64]{};
        if (pd.mode == mask::rules::PointerDeltaMode::AbsoluteMove) {
            std::swprintf(sub, std::size(sub), L"(%d, %d) \u00B7 %.0fms", pd.absX, pd.absY, pd.durationMs);
        } else if (pd.mode == mask::rules::PointerDeltaMode::Scroll) {
            std::swprintf(sub, std::size(sub), L"Wheel %d / Pan %d", pd.scrollWheel, pd.scrollPan);
        } else {
            const int endX = pd.curve.empty() ? 0 : static_cast<int>(std::lround(pd.curve.back().x));
            const int endY = pd.curve.empty() ? 0 : static_cast<int>(std::lround(pd.curve.back().y));
            std::swprintf(sub, std::size(sub), L"%dpx, %dpx \u00B7 %.0fms", endX, endY, pd.durationMs);
        }
        canvas.Text(sub, canvas.fMini, Rc(tStart, cardRect.top + 22.0f, contentR, cardRect.top + 37.0f), UiTheme::Muted);

        // Inline Offset Curve Graph
        const D2D1_RECT_F graphR = Rc(contentL, cardRect.top + 40.0f, contentR, cardRect.bottom - 7.0f);
        std::vector<float> xy;
        if (pd.curve.size() >= 2U) {
            xy.reserve(pd.curve.size() * 2U);
            for (const auto& pt : pd.curve) {
                xy.push_back(pt.x);
                xy.push_back(pt.y);
            }
        }
        canvas.DrawOffsetCurveGraph(graphR, xy.empty() ? nullptr : xy.data(),
                                    static_cast<int>(pd.curve.size()), pal.signal);
    } else if (act.kind == K::KeyAction) {
        const auto& ka = act.keyAction;
        const std::wstring keyW = listening ? L"Listening\u2026" : FormatVkDisplayName(ka.vkCode, ka.codeStr);
        const std::wstring title = listening ? keyW : (L"Key: " + keyW);
        canvas.Text(TruncateFit(canvas, title, canvas.fBodyStrong, titleR - tStart).c_str(),
                    canvas.fBodyStrong, Rc(tStart, cardRect.top + 5.0f, titleR, cardRect.top + 24.0f),
                    listening ? pal.signalHi : UiTheme::Ice);

        const wchar_t* modeTxt = L"Tap";
        if (ka.mode == mask::rules::KeyActionMode::HoldWhileHeld) modeTxt = L"Hold While Held";
        if (ka.mode == mask::rules::KeyActionMode::DownOnly)      modeTxt = L"Key Down";
        if (ka.mode == mask::rules::KeyActionMode::UpOnly)        modeTxt = L"Key Up";
        canvas.Text(modeTxt, canvas.fMini, Rc(tStart, cardRect.top + 27.0f, contentR, cardRect.top + 43.0f), UiTheme::Muted);

        // Local timing & override dot
        const bool hasTimingOverride = (ka.mode == mask::rules::KeyActionMode::Tap) &&
                                       (std::fabs(ka.downMs - 15.0) > 0.05 || ka.upMs > 0.05);
        const bool hasJit = ka.jitterOverride.has_value() &&
                            ka.jitterOverride->mode != mask::rules::JitterMode::Exact &&
                            ka.jitterOverride->percent > 0U;
        if (hasTimingOverride || hasJit) {
            wchar_t dBuf[16]{}, uBuf[16]{}, tag[48]{};
            FormatCompactMs(ka.downMs, dBuf, std::size(dBuf));
            FormatCompactMs(ka.upMs, uBuf, std::size(uBuf));
            if (hasJit) {
                std::swprintf(tag, std::size(tag), L"%ls\u2193 %ls\u2191 \u00B7 \u00B1%u%%",
                              dBuf, uBuf, static_cast<unsigned>(ka.jitterOverride->percent));
            } else {
                std::swprintf(tag, std::size(tag), L"%ls \u2193 \u00B7 %ls \u2191", dBuf, uBuf);
            }
            canvas.FillRadialGlow(contentL + 4.0f, cardRect.bottom - 14.0f, 6.0f, 6.0f, pal.signal, 0.35f, pal.signal, 0.0f);
            canvas.FillCircle(contentL + 4.0f, cardRect.bottom - 14.0f, 2.5f, pal.signalHi, 0.98f);
            canvas.Text(tag, canvas.fMini,
                        Rc(contentL + 11.0f, cardRect.bottom - 24.0f, contentR, cardRect.bottom - 5.0f),
                        pal.signalHi);
        } else {
            const D2D1_RECT_F badge = RcW(contentL, cardRect.bottom - 26.0f, 64.0f, 18.0f);
            canvas.FillRoundRect(badge, 4.0f, UiTheme::Inset, 0.85f);
            canvas.StrokeRoundRect(badge, 4.0f, UiTheme::Subtle, 1.0f, 0.65f);
            canvas.Text(keyW.c_str(), canvas.fMini, badge, pal.signalHi, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    } else if (act.kind == K::Wait) {
        const auto& w = act.wait;
        wchar_t msBuf[24]{};
        FormatCompactMs(w.waitMs, msBuf, std::size(msBuf));
        const std::wstring title = w.waitUntilCondition ? L"Wait Until" : (std::wstring(L"Wait ") + msBuf);
        canvas.Text(TruncateFit(canvas, title, canvas.fBodyStrong, titleR - tStart).c_str(),
                    canvas.fBodyStrong, Rc(tStart, cardRect.top + 6.0f, titleR, cardRect.top + 25.0f), UiTheme::Ice);

        wchar_t sub[48]{};
        if (w.waitUntilCondition) {
            std::swprintf(sub, std::size(sub), L"Timeout %ums", static_cast<unsigned>(w.timeoutMs));
        } else {
            std::swprintf(sub, std::size(sub), L"Precise delay");
        }
        canvas.Text(sub, canvas.fMini, Rc(tStart, cardRect.top + 28.0f, contentR, cardRect.top + 44.0f), UiTheme::Muted);
        if (w.jitterOverride.has_value() &&
            w.jitterOverride->mode != mask::rules::JitterMode::Exact &&
            w.jitterOverride->percent > 0U) {
            wchar_t jb[24]{};
            std::swprintf(jb, std::size(jb), L"\u00B1%u%%", static_cast<unsigned>(w.jitterOverride->percent));
            canvas.FillCircle(contentL + 4.0f, cardRect.bottom - 14.0f, 2.5f, pal.signalHi, 0.96f);
            canvas.Text(jb, canvas.fMini, Rc(contentL + 11.0f, cardRect.bottom - 24.0f, contentR, cardRect.bottom - 5.0f),
                        pal.signalHi);
        }
    } else if (act.kind == K::LoopStart || act.kind == K::LoopEnd ||
               act.kind == K::IfCheck || act.kind == K::ElseBranch || act.kind == K::EndIf) {
        std::wstring title = L"Control";
        std::wstring sub   = L"Flow";
        if (act.kind == K::LoopStart) {
            title = L"Loop Start";
            if (act.loopStart.whileHeld) sub = L"While Held";
            else if (act.loopStart.count == 0U) sub = L"Infinite";
            else {
                wchar_t lb[24]{};
                std::swprintf(lb, std::size(lb), L"%u cycles", static_cast<unsigned>(act.loopStart.count));
                sub = lb;
            }
        } else if (act.kind == K::LoopEnd) {
            title = L"End Loop";
            sub   = L"Repeat / Exit";
        } else if (act.kind == K::IfCheck) {
            title = L"If Check";
            sub   = FormatCompactConditionPill(act.ifCheck.condition);
        } else if (act.kind == K::ElseBranch) {
            title = L"Else";
            sub   = L"Alt branch";
        } else {
            title = L"End If";
            sub   = L"Merge";
        }
        canvas.Text(TruncateFit(canvas, title, canvas.fBodyStrong, titleR - tStart).c_str(),
                    canvas.fBodyStrong, Rc(tStart, cardRect.top + 8.0f, titleR, cardRect.top + 28.0f), UiTheme::VioletHi);
        canvas.Text(TruncateFit(canvas, sub, canvas.fMini, contentR - contentL).c_str(),
                    canvas.fMini, Rc(contentL, cardRect.top + 32.0f, contentR, cardRect.bottom - 10.0f), UiTheme::Muted);
    } else {
        // LayerAction, SetVar, StartCooldown, GamepadOutput, RadialMenu, WarpToMonitor, SwitchProfile, LaunchProgram, RunCommand
        std::wstring title = L"Action";
        std::wstring sub   = L"Configure";
        wchar_t buf[64]{};
        switch (act.kind) {
            case K::LayerAction: {
                const wchar_t* m = L"MO";
                if (act.layerAction.mode == mask::rules::LayerActionMode::Toggle)  m = L"TG";
                if (act.layerAction.mode == mask::rules::LayerActionMode::OneShot) m = L"OSL";
                if (act.layerAction.mode == mask::rules::LayerActionMode::Set)     m = L"SET";
                std::swprintf(buf, std::size(buf), L"Layer %ls", m);
                title = buf;
                sub   = FormatLayerLabel(state.ActiveProfilePtr(), act.layerAction.targetLayer);
                break;
            }
            case K::SetVar:
                title = L"Set Variable";
                std::swprintf(buf, std::size(buf), L"%ls = %.1f",
                              mask::rules::Utf8ToWide(act.setVar.name).c_str(), act.setVar.value);
                sub = buf;
                break;
            case K::StartCooldown:
                title = L"Cooldown";
                std::swprintf(buf, std::size(buf), L"%ls (%ums)",
                              mask::rules::Utf8ToWide(act.startCooldown.name).c_str(),
                              static_cast<unsigned>(act.startCooldown.durationMs));
                sub = buf;
                break;
            case K::GamepadOutput:
                title = L"Virtual Gamepad";
                sub   = act.gamepadOutput.controlStr.empty()
                    ? L"Button / Axis"
                    : mask::rules::Utf8ToWide(act.gamepadOutput.controlStr);
                break;
            case K::RadialMenu:
                title = L"Radial Menu";
                std::swprintf(buf, std::size(buf), L"%zu slices", act.radialMenu.slices.size());
                sub = buf;
                break;
            case K::WarpToMonitor:
                title = L"Warp Cursor";
                std::swprintf(buf, std::size(buf), L"Monitor %d", act.warpToMonitor.monitorIdx + 1);
                sub = buf;
                break;
            case K::SwitchProfile:
                title = L"Switch Profile";
                sub   = act.switchProfile.profileId.empty()
                    ? L"Select Profile"
                    : mask::rules::Utf8ToWide(act.switchProfile.profileId);
                break;
            case K::LaunchProgram:
            case K::RunCommand:
                title = (act.kind == K::LaunchProgram) ? L"Launch App" : L"Run Command";
                sub   = act.command.commandText.empty()
                    ? L"No command"
                    : mask::rules::Utf8ToWide(act.command.commandText);
                break;
            default:
                break;
        }
        canvas.Text(TruncateFit(canvas, title, canvas.fBodyStrong, titleR - tStart).c_str(),
                    canvas.fBodyStrong, Rc(tStart, cardRect.top + 8.0f, titleR, cardRect.top + 28.0f), UiTheme::Ice);
        canvas.Text(TruncateFit(canvas, sub, canvas.fMini, contentR - contentL).c_str(),
                    canvas.fMini, Rc(contentL, cardRect.top + 32.0f, contentR, cardRect.bottom - 22.0f), UiTheme::Muted);
        if ((act.kind == K::LaunchProgram || act.kind == K::RunCommand) && act.command.untrustedImport) {
            const D2D1_RECT_F untR = RcW(contentL, cardRect.bottom - 22.0f, 92.0f, 16.0f);
            canvas.FillRoundRect(untR, 4.0f, UiTheme::Amber, 0.20f);
            DrawUiGlyph(canvas, UiGlyph::Warning, RcW(untR.left + 5.0f, untR.top + 3.0f, 10.0f, 10.0f),
                        UiTheme::Amber, 0.96f, 1.15f);
            canvas.Text(L"Untrusted", canvas.fMini, Rc(untR.left + 18.0f, untR.top, untR.right - 4.0f, untR.bottom),
                        UiTheme::Amber);
        }
    }

    PushHit(canvas, hits, cardRect, nodeAct, true, false, HitRole::Action);
    PushHit(canvas, hits, gripR, dragAct, true, true, HitRole::Action);
    PushHit(canvas, hits, menuR, nodeAct, true, false, HitRole::Action);
}

struct ActionsRowLayout {
    size_t startIdx{0U}; // inclusive action index
    size_t endIdx{0U};   // exclusive action index
    bool   hasTrailingAdd{false};
    float  yOffset{0.0f};
    float  rowH{90.0f};
    bool   hasBrackets{false};
};

struct ExpandedLayoutPlan {
    float triggerW{186.0f};
    float arrowW{26.0f};
    float condW{124.0f};
    float actionsX{0.0f};
    float actionsW{300.0f};
    float pipelineTop{0.0f};
    float pipelineH{96.0f};
    float condStackH{36.0f};
    float actionsTotalH{96.0f};
    float railContentW{0.0f};
    float modifierY{0.0f};
    float totalH{226.0f};
    std::vector<ActionsRowLayout> rows{};
    std::vector<FlowBracketSpan>  brackets{};
    std::vector<ModifierTag>      modifiers{};
};

[[nodiscard]] ExpandedLayoutPlan BuildExpandedLayoutPlan(
    const mask::rules::RuleProfile* prof,
    const mask::rules::RuleChain& rule,
    float cardWidth,
    const UiFrameState& state
) noexcept {
    ExpandedLayoutPlan plan;
    const float innerW = std::max(540.0f, cardWidth - 28.0f);
    plan.triggerW = std::clamp(innerW * 0.165f, 166.0f, 194.0f);
    plan.arrowW   = 26.0f;
    plan.condW    = rule.conditions.nodes.empty()
        ? 118.0f
        : std::clamp(innerW * 0.21f, 204.0f, 236.0f);

    plan.actionsX = 14.0f + plan.triggerW + plan.arrowW + plan.condW + plan.arrowW;
    plan.actionsW = std::max(240.0f, cardWidth - 14.0f - plan.actionsX);

    plan.brackets  = CollectBracketSpans(rule.actions);
    plan.modifiers = CollectActiveModifiers(rule.settings, state, prof);

    // Condition Stack Height
    if (rule.conditions.nodes.empty()) {
        plan.condStackH = 36.0f;
    } else {
        float ch = 0.0f;
        for (size_t c = 0U; c < rule.conditions.nodes.size(); ++c) {
            const float nodeH = (rule.conditions.nodes[c].kind == mask::rules::ConditionKind::ScreenRoi) ? 80.0f : 68.0f;
            ch += nodeH;
            if (c + 1U < rule.conditions.nodes.size()) {
                ch += 20.0f; // AND / OR connector pill
            }
        }
        plan.condStackH = ch;
    }

    constexpr float kNodeH    = 96.0f;
    constexpr float kGapX     = 26.0f;
    constexpr float kAddChipW = 86.0f;
    constexpr float kRowGapY  = 12.0f;

    auto rowHasBracket = [&](size_t sIdx, size_t eIdx) noexcept -> bool {
        for (const auto& sp : plan.brackets) {
            if (sp.endIdx >= sIdx && sp.startIdx < eIdx) {
                return true;
            }
        }
        return false;
    };

    if (!rule.wrapRows || rule.actions.empty()) {
        const bool hasBr = !plan.brackets.empty();
        float w = hasBr ? 16.0f : 0.0f;
        for (size_t i = 0U; i < rule.actions.size(); ++i) {
            w += ActionNodeWidth(rule.actions[i]);
            w += kGapX;
        }
        w += kAddChipW;
        plan.railContentW = w;

        const float rH = hasBr ? (kNodeH + 28.0f) : kNodeH;
        const float sbExtra = (!rule.wrapRows && w > plan.actionsW) ? 14.0f : 0.0f;
        plan.rows.push_back(ActionsRowLayout{ 0U, rule.actions.size(), true, 0.0f, rH, hasBr });
        plan.actionsTotalH = rH + sbExtra;
    } else {
        size_t rowStart = 0U;
        float curX = 0.0f;
        float curY = 0.0f;

        for (size_t i = 0U; i < rule.actions.size(); ++i) {
            const float nw = ActionNodeWidth(rule.actions[i]);
            const float needed = (i == rowStart) ? nw : (kGapX + nw);
            if (i > rowStart && curX + needed > plan.actionsW) {
                const bool br = rowHasBracket(rowStart, i);
                const float rH = br ? (kNodeH + 28.0f) : kNodeH;
                plan.rows.push_back(ActionsRowLayout{ rowStart, i, false, curY, rH, br });
                curY += rH + kRowGapY;
                rowStart = i;
                curX = nw;
            } else {
                curX += needed;
            }
        }

        // Check if trailing + Add fits on last row
        const float addNeeded = (rowStart < rule.actions.size()) ? (kGapX + kAddChipW) : kAddChipW;
        if (rowStart < rule.actions.size() && curX + addNeeded > plan.actionsW) {
            const bool br = rowHasBracket(rowStart, rule.actions.size());
            const float rH = br ? (kNodeH + 28.0f) : kNodeH;
            plan.rows.push_back(ActionsRowLayout{ rowStart, rule.actions.size(), false, curY, rH, br });
            curY += rH + kRowGapY;
            plan.rows.push_back(ActionsRowLayout{ rule.actions.size(), rule.actions.size(), true, curY, 44.0f, false });
            curY += 44.0f;
        } else {
            const bool br = rowHasBracket(rowStart, rule.actions.size());
            const float rH = br ? (kNodeH + 28.0f) : kNodeH;
            plan.rows.push_back(ActionsRowLayout{ rowStart, rule.actions.size(), true, curY, rH, br });
            curY += rH;
        }
        plan.actionsTotalH = std::max(kNodeH, curY);
    }

    plan.pipelineH   = std::max({ 86.0f, plan.condStackH, plan.actionsTotalH });
    plan.pipelineTop = 74.0f;
    plan.modifierY   = plan.pipelineTop + plan.pipelineH + 10.0f;
    plan.totalH      = plan.modifierY + 30.0f + 12.0f;
    return plan;
}

void RenderCollapsedRuleCard(
    mask::ui::GpuCanvas& canvas,
    const mask::rules::RuleChain& rule,
    int32_t ruleIdx,
    uint64_t ruleKey,
    const D2D1_RECT_F& cardRect,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal
) noexcept {
    const UiAction expandTitleAct{ ActionKind::RuleToggleExpand, ruleIdx, 1 };
    const UiAction expandChevAct{ ActionKind::RuleToggleExpand, ruleIdx, 0 };
    const bool isSelected = (state.selectedRuleIdx == ruleIdx);
    const bool isFiring   = state.IsRuleFiring(static_cast<size_t>(ruleIdx));
    const float firingG   = anim.GetFiringPulse(ruleKey, isFiring);
    const bool hov        = state.IsHovered(expandTitleAct) || state.IsHovered(expandChevAct);

    canvas.FillGlassPanel(cardRect, UiTheme::CardRadiusPx, UiTheme::GlassRgb, 0.72f,
                          (isSelected || hov) ? 0.34f : 0.22f, hov);
    if (firingG > 0.05f) {
        canvas.StrokeRoundRect(cardRect, UiTheme::CardRadiusPx, pal.signalHi, 1.5f, firingG * 0.85f);
    } else if (isSelected) {
        canvas.StrokeRoundRect(cardRect, UiTheme::CardRadiusPx, pal.signal, 1.15f, 0.72f);
    }

    const float cy = (cardRect.top + cardRect.bottom) * 0.5f;
    float lx = cardRect.left + 12.0f;

    // Drag handle (≡)
    const D2D1_RECT_F dragR = RcW(lx, cy - 12.0f, 22.0f, 24.0f);
    const UiAction dragAct{ ActionKind::RuleDragBegin, ruleIdx, 0 };
    DrawUiGlyph(canvas, UiGlyph::DragGrip, RcW(dragR.left + 3.0f, cy - 8.0f, 16.0f, 16.0f),
                state.IsHovered(dragAct) ? UiTheme::Ice : UiTheme::Muted, 0.88f, 1.35f);
    PushHit(canvas, hits, dragR, dragAct, true, true, HitRole::Action);
    lx += 28.0f;

    // Enable Toggle Switch
    DrawGlassToggle(canvas, lx, cy - 10.0f, rule.enabled,
                    UiAction{ ActionKind::RuleToggleEnabled, ruleIdx, 0 },
                    ruleKey, state, anim, hits, isFiring, 1.0f);
    lx += 44.0f;

    // Right Controls: Pin + Expand Chevron
    float rx = cardRect.right - 12.0f;
    const D2D1_RECT_F chevR = Rc(rx - 28.0f, cy - 13.0f, rx, cy + 13.0f);
    if (state.IsHovered(expandChevAct)) {
        canvas.FillRoundRect(chevR, 6.0f, UiTheme::Raised, 0.78f);
    }
    DrawUiGlyph(canvas, UiGlyph::ChevronDown, RcW(chevR.left + 7.0f, cy - 6.0f, 14.0f, 12.0f),
                state.IsHovered(expandChevAct) ? UiTheme::Ice : UiTheme::Muted, 0.92f, 1.4f);
    PushHit(canvas, hits, chevR, expandChevAct, true, false, HitRole::Action);
    rx -= 32.0f;

    const D2D1_RECT_F pinR = Rc(rx - 28.0f, cy - 13.0f, rx, cy + 13.0f);
    const UiAction pinAct{ ActionKind::RuleTogglePin, ruleIdx, 0 };
    if (state.IsHovered(pinAct) || rule.pinned) {
        canvas.FillRoundRect(pinR, 6.0f, rule.pinned ? pal.signal : UiTheme::Raised, rule.pinned ? 0.18f : 0.72f);
    }
    DrawUiGlyph(canvas, UiGlyph::Pin, RcW(pinR.left + 7.0f, cy - 7.0f, 14.0f, 14.0f),
                rule.pinned ? pal.signalHi : (state.IsHovered(pinAct) ? UiTheme::Ice : UiTheme::Muted), 0.92f, 1.35f);
    PushHit(canvas, hits, pinR, pinAct, true, false, HitRole::Action);
    rx -= 38.0f;

    // Rule Icon
    DrawUiGlyph(canvas, TriggerGlyph(rule.trigger.type), RcW(lx, cy - 8.0f, 16.0f, 16.0f),
                rule.enabled ? pal.signalHi : UiTheme::Muted, 0.90f, 1.35f);
    lx += 22.0f;

    // Title + Compact Inline Pipeline Preview Pills
    const float availW = std::max(120.0f, rx - lx);
    const float titleMaxW = std::min(320.0f, availW * 0.45f);
    const D2D1_RECT_F titleR = RcW(lx, cy - 14.0f, titleMaxW, 28.0f);

    if (state.inlineEditTargetKind == 0 && state.inlineEditRuleIdx == ruleIdx) {
        DrawInlineEditableTitle(canvas, titleR, state.inlineEditBuffer, state.inlineEditCaret,
                                canvas.fBodyStrong, pal.signalHi);
        PushHit(canvas, hits, titleR, UiAction{ ActionKind::RuleRename, ruleIdx, 0 }, true, false, HitRole::Action);
    } else {
        const std::wstring wName = mask::rules::Utf8ToWide(rule.name);
        const std::wstring fitName = TruncateFit(canvas, wName, canvas.fBodyStrong, titleMaxW - 8.0f);
        canvas.Text(fitName.c_str(), canvas.fBodyStrong, titleR,
                    rule.enabled ? UiTheme::Ice : UiTheme::Muted);
        PushHit(canvas, hits, titleR, expandTitleAct, true, false, HitRole::Action);
    }

    // Inline Pipeline Preview Pills (right of title)
    const float pillsL = lx + titleMaxW + 12.0f;
    if (rx - pillsL >= 150.0f) {
        canvas.PushClip(Rc(pillsL, cardRect.top + 4.0f, rx - 4.0f, cardRect.bottom - 4.0f), false);
        float px = pillsL;

        // Trigger pill
        const std::wstring trigSum = FormatTriggerSummary(rule.trigger) + L" (" + FormatTriggerModeLabel(rule.trigger.mode) + L")";
        const float trigW = std::ceil(canvas.MeasureWidth(trigSum.c_str(), canvas.fMini)) + 16.0f;
        DrawCompactPill(canvas, px, cy, trigSum.c_str(), pal.signal, UiTheme::Ice);
        px += trigW + 4.0f;

        // Condition pill (if any)
        if (!rule.conditions.nodes.empty() && px + 80.0f < rx) {
            canvas.DrawFlowArrow(px, cy, px + 16.0f, cy, UiTheme::Muted, 0.72f, false);
            px += 20.0f;
            const std::wstring condTxt = FormatCompactConditionPill(rule.conditions.nodes[0]);
            const float cw = std::ceil(canvas.MeasureWidth(condTxt.c_str(), canvas.fMini)) + 16.0f;
            DrawCompactPill(canvas, px, cy, condTxt.c_str(), UiTheme::Cyan, pal.signalHi);
            px += cw + 4.0f;
        }

        // Primary Action pill
        if (!rule.actions.empty() && px + 80.0f < rx) {
            canvas.DrawFlowArrow(px, cy, px + 16.0f, cy, UiTheme::Muted, 0.72f, false);
            px += 20.0f;
            std::wstring actTxt = FormatPrimaryActionSummary(rule.actions[0]);
            if (rule.actions.size() > 1U) {
                wchar_t tail[16]{};
                std::swprintf(tail, std::size(tail), L" +%zu", rule.actions.size() - 1U);
                actTxt += tail;
            }
            DrawCompactPill(canvas, px, cy, actTxt.c_str(), UiTheme::Violet, UiTheme::Ice);
        } else if (rule.actions.empty() && px + 80.0f < rx) {
            canvas.DrawFlowArrow(px, cy, px + 16.0f, cy, UiTheme::Faint, 0.60f, false);
            px += 20.0f;
            DrawCompactPill(canvas, px, cy, L"No Actions", UiTheme::SlateLine, UiTheme::Faint);
        }
        canvas.PopClip();
    }
}

void RenderExpandedRuleCard(
    mask::ui::GpuCanvas& canvas,
    const mask::rules::RuleChain& rule,
    int32_t ruleIdx,
    uint64_t ruleKey,
    const D2D1_RECT_F& cardRect,
    const ExpandedLayoutPlan& plan,
    float expandT,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    RuleCanvasMetrics& outMetrics
) noexcept {
    const bool isFiring = state.IsRuleFiring(static_cast<size_t>(ruleIdx));
    const float firingGlow = anim.GetFiringPulse(ruleKey, isFiring);

    canvas.FillGlassPanel(cardRect, UiTheme::CardRadiusPx, UiTheme::GlassRgb, 0.80f, 0.14f, false);
    canvas.StrokeGradientRoundRect(cardRect, UiTheme::CardRadiusPx,
                                   pal.signal, UiTheme::Violet,
                                   isFiring ? 2.2f : 1.8f,
                                   1.0f,
                                   0.30f + firingGlow * 0.25f);

    if (expandT < 0.99f) {
        canvas.PushClip(cardRect, false);
    }

    // ---- Header Row (42 px) ----
    const D2D1_RECT_F hdr = Rc(cardRect.left + 12.0f, cardRect.top + 8.0f, cardRect.right - 12.0f, cardRect.top + 48.0f);
    const float hcy = (hdr.top + hdr.bottom) * 0.5f;
    float lx = hdr.left;

    // Drag Handle
    const D2D1_RECT_F dragR = RcW(lx, hcy - 12.0f, 22.0f, 24.0f);
    const UiAction dragAct{ ActionKind::RuleDragBegin, ruleIdx, 0 };
    DrawUiGlyph(canvas, UiGlyph::DragGrip, RcW(dragR.left + 3.0f, hcy - 8.0f, 16.0f, 16.0f),
                state.IsHovered(dragAct) ? UiTheme::Ice : UiTheme::Muted, 0.90f, 1.4f);
    PushHit(canvas, hits, dragR, dragAct, true, true, HitRole::Action);
    lx += 28.0f;

    // Enable Toggle Switch
    DrawGlassToggle(canvas, lx, hcy - 10.0f, rule.enabled,
                    UiAction{ ActionKind::RuleToggleEnabled, ruleIdx, 0 },
                    ruleKey, state, anim, hits, isFiring, 1.0f);
    lx += 46.0f;

    // Rule Trigger Glyph
    DrawUiGlyph(canvas, TriggerGlyph(rule.trigger.type), RcW(lx, hcy - 9.0f, 18.0f, 18.0f),
                pal.signalHi, 0.95f, 1.4f);
    lx += 24.0f;

    // Header Right Buttons (Right-to-Left)
    float rx = hdr.right;

    // Collapse Chevron (▴)
    const D2D1_RECT_F chevR = Rc(rx - 28.0f, hcy - 13.0f, rx, hcy + 13.0f);
    const UiAction expAct{ ActionKind::RuleToggleExpand, ruleIdx, 0 };
    if (state.IsHovered(expAct)) {
        canvas.FillRoundRect(chevR, 6.0f, UiTheme::Raised, 0.78f);
    }
    DrawUiGlyph(canvas, UiGlyph::ChevronUp, RcW(chevR.left + 7.0f, hcy - 6.0f, 14.0f, 12.0f),
                state.IsHovered(expAct) ? UiTheme::Ice : UiTheme::Muted, 0.95f, 1.45f);
    PushHit(canvas, hits, chevR, expAct, true, false, HitRole::Action);
    rx -= 32.0f;

    // Pin Toggle (📌)
    const D2D1_RECT_F pinR = Rc(rx - 28.0f, hcy - 13.0f, rx, hcy + 13.0f);
    const UiAction pinAct{ ActionKind::RuleTogglePin, ruleIdx, 0 };
    if (state.IsHovered(pinAct) || rule.pinned) {
        canvas.FillRoundRect(pinR, 6.0f, rule.pinned ? pal.signal : UiTheme::Raised, rule.pinned ? 0.18f : 0.72f);
    }
    DrawUiGlyph(canvas, UiGlyph::Pin, RcW(pinR.left + 7.0f, hcy - 7.0f, 14.0f, 14.0f),
                rule.pinned ? pal.signalHi : (state.IsHovered(pinAct) ? UiTheme::Ice : UiTheme::Muted), 0.95f, 1.35f);
    PushHit(canvas, hits, pinR, pinAct, true, false, HitRole::Action);
    rx -= 34.0f;

    // Chain Settings Button (vector gear + label)
    const D2D1_RECT_F setR = Rc(rx - 86.0f, hcy - 13.0f, rx, hcy + 13.0f);
    const UiAction setAct{ ActionKind::RuleOpenSettings, ruleIdx, 0 };
    const bool setOpen = (state.activePopover == PopoverKind::ChainSettings && state.popoverRuleIdx == ruleIdx);
    const bool setHov = state.IsHovered(setAct);
    if (setOpen) {
        canvas.FillLinearRect(setR, 13.0f, pal.signal, 0.22f, UiTheme::Violet, 0.12f, true);
        canvas.StrokeRoundRect(setR, 13.0f, pal.signal, 1.1f, 0.92f);
    } else {
        canvas.FillGlassPanel(setR, 13.0f, UiTheme::GlassRgb, 0.68f, 0.22f, setHov);
    }
    DrawUiGlyph(canvas, UiGlyph::Gear, RcW(setR.left + 9.0f, hcy - 6.0f, 12.0f, 12.0f),
                setOpen ? pal.signalHi : (setHov ? UiTheme::Ice : UiTheme::Muted), 0.95f, 1.3f);
    canvas.Text(L"Settings", canvas.fSmall, Rc(setR.left + 25.0f, setR.top, setR.right - 8.0f, setR.bottom),
                (setOpen || setHov) ? UiTheme::Ice : UiTheme::Muted);
    PushHit(canvas, hits, setR, setAct, true, false, HitRole::Action);
    rx -= 92.0f;

    // Pop-Out Toggle (highlighted cleanly when actions.size() > 6 or active)
    const bool longChain = (rule.actions.size() > 6U);
    const bool popActive = (state.activePopover == PopoverKind::PopOutSequence && state.popoverRuleIdx == ruleIdx) ||
                           rule.popOutEditor;
    const D2D1_RECT_F popR = Rc(rx - 86.0f, hcy - 13.0f, rx, hcy + 13.0f);
    const UiAction popAct{ ActionKind::RuleTogglePopOut, ruleIdx, 0 };
    const bool popHov = state.IsHovered(popAct);
    if (popActive || longChain) {
        canvas.FillLinearRect(popR, 13.0f, pal.signal, popActive ? 0.28f : 0.16f,
                              UiTheme::Violet, popActive ? 0.22f : 0.14f, true);
        canvas.StrokeRoundRect(popR, 13.0f, longChain ? UiTheme::VioletHi : pal.signal, 1.0f,
                               (popActive || popHov) ? 0.92f : 0.72f);
    } else {
        canvas.FillGlassPanel(popR, 13.0f, UiTheme::GlassRgb, 0.68f, 0.22f, popHov);
    }
    DrawUiGlyph(canvas, UiGlyph::PopOut, RcW(popR.left + 9.0f, hcy - 6.0f, 12.0f, 12.0f),
                (popActive || longChain) ? UiTheme::Ice : UiTheme::Muted, 0.95f, 1.3f);
    canvas.Text(L"Pop-Out", canvas.fMini, Rc(popR.left + 23.0f, popR.top, popR.right - 6.0f, popR.bottom),
                (popActive || longChain || popHov) ? UiTheme::Ice : UiTheme::Muted);
    PushHit(canvas, hits, popR, popAct, true, false, HitRole::Action);
    rx -= 92.0f;

    // Wrap Rows Toggle Button
    const D2D1_RECT_F wrapR = Rc(rx - 90.0f, hcy - 13.0f, rx, hcy + 13.0f);
    const UiAction wrapAct{ ActionKind::RuleToggleWrapRows, ruleIdx, 0 };
    const bool wrapHov = state.IsHovered(wrapAct);
    if (rule.wrapRows) {
        canvas.FillLinearRect(wrapR, 13.0f, pal.signal, 0.20f, UiTheme::Violet, 0.12f, true);
        canvas.StrokeRoundRect(wrapR, 13.0f, pal.signal, 1.0f, 0.80f);
    } else {
        canvas.FillGlassPanel(wrapR, 13.0f, UiTheme::GlassRgb, 0.68f, 0.22f, wrapHov);
    }
    DrawUiGlyph(canvas, UiGlyph::WrapRows, RcW(wrapR.left + 9.0f, hcy - 6.0f, 12.0f, 12.0f),
                rule.wrapRows ? pal.signalHi : UiTheme::Muted, 0.95f, 1.3f);
    canvas.Text(L"Wrap Rows", canvas.fMini, Rc(wrapR.left + 23.0f, wrapR.top, wrapR.right - 6.0f, wrapR.bottom),
                (rule.wrapRows || wrapHov) ? UiTheme::Ice : UiTheme::Muted);
    PushHit(canvas, hits, wrapR, wrapAct, true, false, HitRole::Action);
    rx -= 96.0f;

    // Inline Record Button
    const bool isRecHere = state.recordingActive && (state.recordingRuleIdx == ruleIdx || state.recordingRuleIdx < 0);
    wchar_t recLabel[32]{};
    if (isRecHere) {
        std::swprintf(recLabel, std::size(recLabel), L"Stop (%zu)", state.recordedEventCount);
    } else {
        std::swprintf(recLabel, std::size(recLabel), L"Record");
    }
    const float recW = isRecHere ? 88.0f : 74.0f;
    const D2D1_RECT_F recR = Rc(rx - recW, hcy - 13.0f, rx, hcy + 13.0f);
    const UiAction recAct{ isRecHere ? ActionKind::RecorderStop : ActionKind::RecorderStart, ruleIdx, 0 };
    const bool recHov = state.IsHovered(recAct);
    if (isRecHere) {
        canvas.FillRoundRect(recR, 13.0f, UiTheme::Crimson, 0.24f);
        canvas.StrokeRoundRect(recR, 13.0f, UiTheme::Crimson, 1.15f, 0.92f);
    } else {
        canvas.FillGlassPanel(recR, 13.0f, UiTheme::GlassRgb, 0.68f, 0.22f, recHov);
    }
    DrawUiGlyph(canvas, isRecHere ? UiGlyph::StopSquare : UiGlyph::RecordDot,
                RcW(recR.left + 9.0f, hcy - 5.5f, 11.0f, 11.0f),
                UiTheme::Crimson, 0.96f, 1.3f);
    canvas.Text(recLabel, canvas.fMini, Rc(recR.left + 23.0f, recR.top, recR.right - 6.0f, recR.bottom),
                isRecHere ? UiTheme::White : (recHov ? UiTheme::Ice : UiTheme::Muted));
    PushHit(canvas, hits, recR, recAct, true, false, HitRole::Action);
    rx -= recW + 10.0f;

    // Editable Rule Title
    const D2D1_RECT_F titleR = Rc(lx, hcy - 14.0f, std::max(lx + 80.0f, rx), hcy + 14.0f);
    if (state.inlineEditTargetKind == 0 && state.inlineEditRuleIdx == ruleIdx) {
        DrawInlineEditableTitle(canvas, titleR, state.inlineEditBuffer, state.inlineEditCaret,
                                canvas.fHeading, pal.signalHi);
        PushHit(canvas, hits, titleR, UiAction{ ActionKind::RuleRename, ruleIdx, 0 }, true, false, HitRole::Action);
    } else {
        const std::wstring wName = mask::rules::Utf8ToWide(rule.name);
        const std::wstring fitName = TruncateFit(canvas, wName, canvas.fHeading, titleR.right - titleR.left - 8.0f);
        canvas.Text(fitName.c_str(), canvas.fHeading, titleR, UiTheme::Ice);
        PushHit(canvas, hits, titleR, UiAction{ ActionKind::RuleToggleExpand, ruleIdx, 1 }, true, false, HitRole::Action);
    }

    // Subtle divider under header
    canvas.Line(cardRect.left + 12.0f, Snap(cardRect.top + 51.0f),
                cardRect.right - 12.0f, Snap(cardRect.top + 51.0f), 0xFFFFFFU, 1.0f, 0.06f);

    // ---- 3-Zone Horizontal Pipeline ----
    const float lblY   = cardRect.top + 54.0f;
    const float pipeY  = cardRect.top + plan.pipelineTop;
    const float trigX  = cardRect.left + 14.0f;
    const float condX  = trigX + plan.triggerW + plan.arrowW;
    const float actsX  = cardRect.left + plan.actionsX;
    const float axisY  = pipeY + std::min(45.0f, plan.pipelineH * 0.5f);

    // Zone Headers
    canvas.Text(L"TRIGGER", canvas.fMini, RcW(trigX, lblY, plan.triggerW, 16.0f), UiTheme::Muted);
    canvas.Text(L"CONDITION (optional)", canvas.fMini, RcW(condX, lblY, std::max(140.0f, plan.condW), 16.0f), UiTheme::Muted);
    canvas.Text(L"ACTIONS", canvas.fMini, RcW(actsX, lblY, 120.0f, 16.0f), UiTheme::Muted);

    if (!rule.conditions.nodes.empty() && rule.conditions.nodes.size() < mask::rules::kMaxConditionNodesPerGroup) {
        const D2D1_RECT_F addCondSmall = RcW(condX + plan.condW - 22.0f, lblY - 1.0f, 22.0f, 16.0f);
        const UiAction addCAct{ ActionKind::ConditionAdd, ruleIdx, static_cast<int32_t>(rule.conditions.nodes.size()) };
        if (state.IsHovered(addCAct)) {
            canvas.FillRoundRect(addCondSmall, 4.0f, pal.signal, 0.22f);
        }
        DrawUiGlyph(canvas, UiGlyph::Plus, RcW(addCondSmall.left + 6.0f, lblY + 2.0f, 10.0f, 10.0f),
                    state.IsHovered(addCAct) ? pal.signalHi : UiTheme::Muted, 0.95f, 1.3f);
        PushHit(canvas, hits, addCondSmall, addCAct, true, false, HitRole::Action);
    }

    // Zone 1: TRIGGER Card
    const D2D1_RECT_F trigCard = RcW(trigX, pipeY, plan.triggerW, 86.0f);
    RenderTriggerNodeCard(canvas, rule, ruleIdx, ruleKey, trigCard, state, anim, hits, pal);

    // Connector Arrow: Trigger -> Condition
    canvas.DrawFlowArrow(trigCard.right + 4.0f, axisY, condX - 4.0f, axisY, pal.signal, 0.85f, false);

    // Zone 2: CONDITION Stack OR Slim "+ Condition" Chip
    if (rule.conditions.nodes.empty()) {
        const D2D1_RECT_F addChip = RcW(condX, axisY - 17.0f, plan.condW, 34.0f);
        const UiAction addAct{ ActionKind::ConditionAdd, ruleIdx, 0 };
        const bool chov = state.IsHovered(addAct);
        canvas.FillRoundRect(addChip, 8.0f, UiTheme::Inset, chov ? 0.85f : 0.62f);
        canvas.StrokeRoundRect(addChip, 8.0f, chov ? pal.signal : UiTheme::SubtleHi, 1.0f, chov ? 0.85f : 0.55f);
        canvas.Text(L"+ Condition", canvas.fSmall, addChip, chov ? pal.signalHi : UiTheme::Muted,
                    DWRITE_TEXT_ALIGNMENT_CENTER);
        PushHit(canvas, hits, addChip, addAct, true, false, HitRole::Action);

        canvas.DrawFlowArrow(addChip.right + 4.0f, axisY, actsX - 4.0f, axisY, UiTheme::Muted, 0.72f, false);
    } else {
        float cy = pipeY;
        for (size_t c = 0U; c < rule.conditions.nodes.size(); ++c) {
            const float ch = (rule.conditions.nodes[c].kind == mask::rules::ConditionKind::ScreenRoi) ? 80.0f : 68.0f;
            const D2D1_RECT_F condR = RcW(condX, cy, plan.condW, ch);
            RenderConditionNodeCard(canvas, rule.conditions.nodes[c], ruleIdx, static_cast<int32_t>(c),
                                    condR, state, hits, pal);
            cy += ch;
            if (c + 1U < rule.conditions.nodes.size()) {
                const D2D1_RECT_F opR = RcW(condX + plan.condW * 0.5f - 24.0f, cy + 2.0f, 48.0f, 16.0f);
                const UiAction opAct{ ActionKind::ConditionCycleOp, ruleIdx, static_cast<int32_t>(c) };
                const bool isOr = (rule.conditions.op == mask::rules::ConditionGroupOp::Or);
                const bool ohov = state.IsHovered(opAct);
                canvas.FillRoundRect(opR, 8.0f, isOr ? UiTheme::Violet : pal.signal, ohov ? 0.30f : 0.18f);
                canvas.StrokeRoundRect(opR, 8.0f, isOr ? UiTheme::VioletHi : pal.signal, 1.0f, 0.78f);
                canvas.Text(isOr ? L"OR" : L"AND", canvas.fMini, opR, UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_CENTER);
                PushHit(canvas, hits, opR, opAct, true, false, HitRole::Action);
                cy += 20.0f;
            }
        }
        canvas.DrawFlowArrow(condX + plan.condW + 4.0f, axisY, actsX - 4.0f, axisY, pal.signal, 0.85f, false);
    }

    // Zone 3: ACTIONS Rail / Wrapped Flow
    const D2D1_RECT_F actionsArea = RcW(actsX, pipeY, plan.actionsW, plan.actionsTotalH);
    const size_t rIdxSz = static_cast<size_t>(ruleIdx);
    if (rIdxSz < outMetrics.actionRailRects.size()) {
        outMetrics.actionRailRects[rIdxSz] = actionsArea;
    }
    if (rIdxSz < outMetrics.actionNodeRects.size()) {
        outMetrics.actionNodeRects[rIdxSz].assign(rule.actions.size(), D2D1_RECT_F{});
    }

    const float railScrollX = rule.wrapRows ? 0.0f : state.ActionRailScroll(rIdxSz);
    const float maxRailScroll = (!rule.wrapRows) ? std::max(0.0f, plan.railContentW - plan.actionsW) : 0.0f;
    if (rIdxSz < outMetrics.actionRailMaxScroll.size()) {
        outMetrics.actionRailMaxScroll[rIdxSz] = maxRailScroll;
    }
    if (rIdxSz < outMetrics.actionRailViewportW.size()) {
        outMetrics.actionRailViewportW[rIdxSz] = plan.actionsW;
    }
    if (rIdxSz < outMetrics.actionRailContentW.size()) {
        outMetrics.actionRailContentW[rIdxSz] = plan.railContentW;
    }
    const float clampedRailX = std::clamp(railScrollX, 0.0f, maxRailScroll);

    canvas.PushClip(Rc(actionsArea.left - 2.0f, actionsArea.top - 4.0f,
                       actionsArea.right + 2.0f, actionsArea.bottom + 4.0f), false);

    // Precompute X coordinates for all action nodes across rows
    std::vector<D2D1_RECT_F> nodeRects(rule.actions.size());
    std::vector<size_t> nodeRowIdx(rule.actions.size(), 0U);
    constexpr float kGapX     = 26.0f;
    constexpr float kNodeH    = 96.0f;
    constexpr float kAddChipW = 86.0f;

    for (size_t ri = 0U; ri < plan.rows.size(); ++ri) {
        const auto& row = plan.rows[ri];
        const float rowTopPad = row.hasBrackets ? 20.0f : 0.0f;
        const float ny = pipeY + row.yOffset + rowTopPad;
        float nx = actsX - clampedRailX + (row.hasBrackets ? 8.0f : 0.0f);

        for (size_t a = row.startIdx; a < row.endIdx; ++a) {
            const float nw = ActionNodeWidth(rule.actions[a]);
            nodeRects[a] = RcW(nx, ny, nw, kNodeH);
            nodeRowIdx[a] = ri;
            if (rIdxSz < outMetrics.actionNodeRects.size() && a < outMetrics.actionNodeRects[rIdxSz].size()) {
                outMetrics.actionNodeRects[rIdxSz][a] = nodeRects[a];
            }
            nx += nw + kGapX;
        }
    }

    // Draw Loop / If Container Brackets behind nodes
    for (size_t ri = 0U; ri < plan.rows.size(); ++ri) {
        const auto& row = plan.rows[ri];
        if (!row.hasBrackets || row.startIdx >= row.endIdx) continue;
        for (const auto& sp : plan.brackets) {
            if (sp.endIdx < row.startIdx || sp.startIdx >= row.endIdx) continue;
            const size_t firstOnRow = std::max(sp.startIdx, row.startIdx);
            const size_t lastOnRow  = std::min(sp.endIdx, row.endIdx - 1U);
            if (firstOnRow <= lastOnRow && lastOnRow < nodeRects.size()) {
                const D2D1_RECT_F br = Rc(
                    nodeRects[firstOnRow].left - 8.0f,
                    nodeRects[firstOnRow].top - 20.0f,
                    nodeRects[lastOnRow].right + 8.0f,
                    nodeRects[lastOnRow].bottom + 8.0f
                );
                canvas.DrawLoopBracket(br, sp.label.c_str(), sp.rgb);
            }
        }
    }

    // Draw Action Nodes, Flow Arrows with + insert hover, and trailing + Add chip
    for (size_t ri = 0U; ri < plan.rows.size(); ++ri) {
        const auto& row = plan.rows[ri];
        const float rowTopPad = row.hasBrackets ? 20.0f : 0.0f;
        const float ny = pipeY + row.yOffset + rowTopPad;
        const float rowAxisY = ny + kNodeH * 0.5f;

        for (size_t a = row.startIdx; a < row.endIdx; ++a) {
            RenderActionNodeCard(canvas, rule.actions[a], ruleIdx, static_cast<int32_t>(a),
                                 0.0,
                                 nodeRects[a], state, anim, hits, pal);

            // Connector arrow to next node on same row (with + insert trigger on hover)
            if (a + 1U < row.endIdx) {
                const float ax1 = nodeRects[a].right + 3.0f;
                const float ax2 = nodeRects[a + 1U].left - 3.0f;
                const UiAction insAct{ ActionKind::ActionOpenInsertMenu, ruleIdx, static_cast<int32_t>(a + 1U) };
                const bool plusHov = state.IsHovered(insAct);
                canvas.DrawFlowArrow(ax1, rowAxisY, ax2, rowAxisY, pal.signal, 0.85f, plusHov);
                PushHit(canvas, hits, Rc(ax1 - 2.0f, rowAxisY - 14.0f, ax2 + 2.0f, rowAxisY + 14.0f),
                        insAct, true, false, HitRole::Action);
            }
        }

        if (row.hasTrailingAdd) {
            float addX = actsX - clampedRailX;
            float addCy = ny + 22.0f;
            if (row.endIdx > row.startIdx) {
                const D2D1_RECT_F& lastR = nodeRects[row.endIdx - 1U];
                const float ax1 = lastR.right + 3.0f;
                const float ax2 = lastR.right + kGapX - 3.0f;
                addCy = (lastR.top + lastR.bottom) * 0.5f;
                const UiAction tailIns{ ActionKind::ActionOpenInsertMenu, ruleIdx, static_cast<int32_t>(rule.actions.size()) };
                canvas.DrawFlowArrow(ax1, addCy, ax2, addCy, UiTheme::Muted, 0.72f, state.IsHovered(tailIns));
                PushHit(canvas, hits, Rc(ax1 - 2.0f, addCy - 14.0f, ax2 + 2.0f, addCy + 14.0f),
                        tailIns, true, false, HitRole::Action);
                addX = lastR.right + kGapX;
            }
            const D2D1_RECT_F addChip = RcW(addX, addCy - 17.0f, kAddChipW, 34.0f);
            const UiAction addAct{ ActionKind::ActionOpenInsertMenu, ruleIdx, static_cast<int32_t>(rule.actions.size()) };
            const bool ahov = state.IsHovered(addAct);
            canvas.FillRoundRect(addChip, 8.0f, UiTheme::Inset, ahov ? 0.86f : 0.62f);
            canvas.StrokeRoundRect(addChip, 8.0f, ahov ? pal.signal : UiTheme::SubtleHi, 1.0f, ahov ? 0.90f : 0.58f);
            canvas.Text(L"+ Add", canvas.fSmall, addChip, ahov ? pal.signalHi : UiTheme::Muted,
                        DWRITE_TEXT_ALIGNMENT_CENTER);
            PushHit(canvas, hits, addChip, addAct, true, false, HitRole::Action);
        }
    }

    // Edge fade gradients & clickable scroll chevrons (< / >) when rail overflows horizontally
    if (!rule.wrapRows && maxRailScroll > 1.0f) {
        const float fadeBot = actionsArea.bottom - 12.0f;
        const float chevCy  = pipeY + (fadeBot - pipeY) * 0.5f;
        if (clampedRailX > 1.0f) {
            const D2D1_RECT_F leftFade = Rc(actionsArea.left, actionsArea.top,
                                            std::min(actionsArea.right, actionsArea.left + 30.0f), fadeBot);
            canvas.FillLinearRect(leftFade, 0.0f, UiTheme::GlassRgb, 0.88f, UiTheme::GlassRgb, 0.0f, true);

            const UiAction stepL{ ActionKind::ActionRailScrollStep, ruleIdx, -1 };
            const bool lHov = state.IsHovered(stepL);
            const D2D1_RECT_F leftBtn = RcW(actionsArea.left + 2.0f, chevCy - 18.0f, 22.0f, 36.0f);
            canvas.FillGlassPanel(leftBtn, 7.0f, UiTheme::GlassRgb, lHov ? 0.94f : 0.82f, lHov ? 0.42f : 0.24f, lHov);
            canvas.StrokeRoundRect(leftBtn, 7.0f, lHov ? pal.signalHi : UiTheme::SubtleHi, 1.0f, lHov ? 0.92f : 0.60f);
            DrawUiGlyph(canvas, UiGlyph::ChevronLeft, RcW(leftBtn.left + 5.0f, chevCy - 6.0f, 12.0f, 12.0f),
                        lHov ? pal.signalHi : UiTheme::Ice, 0.96f, 1.5f);
            PushHit(canvas, hits, leftBtn, stepL, true, false, HitRole::Action);
        }
        if (clampedRailX < maxRailScroll - 1.0f) {
            const D2D1_RECT_F rightFade = Rc(std::max(actionsArea.left, actionsArea.right - 30.0f), actionsArea.top,
                                             actionsArea.right, fadeBot);
            canvas.FillLinearRect(rightFade, 0.0f, UiTheme::GlassRgb, 0.0f, UiTheme::GlassRgb, 0.88f, true);

            const UiAction stepR{ ActionKind::ActionRailScrollStep, ruleIdx, +1 };
            const bool rHov = state.IsHovered(stepR);
            const D2D1_RECT_F rightBtn = RcW(actionsArea.right - 24.0f, chevCy - 18.0f, 22.0f, 36.0f);
            canvas.FillGlassPanel(rightBtn, 7.0f, UiTheme::GlassRgb, rHov ? 0.94f : 0.82f, rHov ? 0.42f : 0.24f, rHov);
            canvas.StrokeRoundRect(rightBtn, 7.0f, rHov ? pal.signalHi : UiTheme::SubtleHi, 1.0f, rHov ? 0.92f : 0.60f);
            DrawUiGlyph(canvas, UiGlyph::ChevronRight, RcW(rightBtn.left + 5.0f, chevCy - 6.0f, 12.0f, 12.0f),
                        rHov ? pal.signalHi : UiTheme::Ice, 0.96f, 1.5f);
            PushHit(canvas, hits, rightBtn, stepR, true, false, HitRole::Action);
        }
    }

    canvas.PopClip();

    // Sleek Horizontal Scrollbar for non-wrapped rails (6px default, 8px hovered)
    if (!rule.wrapRows && maxRailScroll > 1.0f) {
        const UiAction sbAct{ ActionKind::RuleSelect, ruleIdx, 0 };
        const bool sbHov = state.IsRoleHovered(HitRole::ScrollbarActionRail, sbAct);
        const float sbH = sbHov ? 8.0f : 6.0f;
        const D2D1_RECT_F sbTrack = Rc(actionsArea.left, actionsArea.bottom - sbH - 1.0f,
                                       actionsArea.right, actionsArea.bottom - 1.0f);
        if (rIdxSz < outMetrics.actionRailScrollbarRects.size()) {
            outMetrics.actionRailScrollbarRects[rIdxSz] = sbTrack;
        }
        canvas.FillRoundRect(sbTrack, sbH * 0.5f, UiTheme::Inset, sbHov ? 0.90f : 0.78f);
        canvas.StrokeRoundRect(sbTrack, sbH * 0.5f, UiTheme::SlateLine, 0.8f, sbHov ? 0.65f : 0.35f);
        const float ratio = std::clamp(plan.actionsW / std::max(1.0f, plan.railContentW), 0.10f, 1.0f);
        const float thumbW = std::max(28.0f, (sbTrack.right - sbTrack.left) * ratio);
        const float travel = std::max(0.0f, (sbTrack.right - sbTrack.left) - thumbW);
        const float thumbX = sbTrack.left + (clampedRailX / maxRailScroll) * travel;
        const D2D1_RECT_F sbThumb = RcW(thumbX, sbTrack.top, thumbW, sbH);
        canvas.FillLinearRect(sbThumb, sbH * 0.5f, pal.signal, sbHov ? 0.96f : 0.78f,
                              UiTheme::Violet, sbHov ? 0.86f : 0.65f, true);
        PushHit(canvas, hits, Rc(sbTrack.left, sbTrack.top - 4.0f, sbTrack.right, sbTrack.bottom + 4.0f),
                sbAct, true, true, HitRole::ScrollbarActionRail);
    }

    // ---- Bottom Modifier Strip (Progressive Disclosure) ----
    const float modY = cardRect.top + plan.modifierY;
    float mx = cardRect.left + 14.0f;
    const float maxModX = cardRect.right - 14.0f;

    for (const auto& mod : plan.modifiers) {
        const float pillW = std::ceil(canvas.MeasureWidth(mod.text.c_str(), canvas.fMini)) + 30.0f;
        if (mx + pillW > maxModX - 110.0f) {
            break;
        }
        const D2D1_RECT_F modR = RcW(mx, modY, pillW, 24.0f);
        const int32_t modId = static_cast<int32_t>(mod.id);
        const UiAction cycAct{ ActionKind::ModifierPillCycle, ruleIdx, modId };
        const UiAction remAct{ ActionKind::ModifierPillToggle, ruleIdx, modId };
        const bool mhov = state.IsHovered(cycAct) || state.IsHovered(remAct);

        canvas.FillRoundRect(modR, 12.0f, mod.accentRgb, mhov ? 0.20f : 0.12f);
        canvas.StrokeRoundRect(modR, 12.0f, mod.accentRgb, 1.0f, mhov ? 0.85f : 0.58f);
        canvas.Text(mod.text.c_str(), canvas.fMini,
                    Rc(modR.left + 10.0f, modR.top, modR.right - 20.0f, modR.bottom),
                    UiTheme::Ice);

        const D2D1_RECT_F xBtn = Rc(modR.right - 20.0f, modR.top + 3.0f, modR.right - 3.0f, modR.bottom - 3.0f);
        DrawUiGlyph(canvas, UiGlyph::Cross, RcW(xBtn.left + 4.0f, modY + 7.5f, 9.0f, 9.0f),
                    state.IsHovered(remAct) ? UiTheme::White : UiTheme::Muted, 0.92f, 1.25f);

        PushHit(canvas, hits, Rc(modR.left, modR.top, xBtn.left, modR.bottom), cycAct, true, false, HitRole::Action);
        PushHit(canvas, hits, xBtn, remAct, true, false, HitRole::Action);
        mx += pillW + 7.0f;
    }

    // Trailing "+ Add Modifier" pill
    const float addModW = 104.0f;
    if (mx + addModW <= maxModX) {
        const D2D1_RECT_F addModR = RcW(mx, modY, addModW, 24.0f);
        const UiAction addModAct{ ActionKind::ModifierPillToggle, ruleIdx, -1 };
        const bool amHov = state.IsRoleHovered(HitRole::OpenAddModifierPopover, addModAct) ||
                           (state.activePopover == PopoverKind::AddModifier && state.popoverRuleIdx == ruleIdx);
        canvas.FillGlassPanel(addModR, 12.0f, UiTheme::GlassRgb, 0.68f, 0.24f, amHov);
        canvas.Text(L"+ Add Modifier", canvas.fMini, addModR,
                    amHov ? pal.signalHi : UiTheme::Muted, DWRITE_TEXT_ALIGNMENT_CENTER);
        PushHit(canvas, hits, addModR, addModAct, true, false, HitRole::OpenAddModifierPopover);
    }

    if (expandT < 0.99f) {
        canvas.PopClip();
    }
}

} // namespace

// =====================================================================================
//  Band 3: Full-Width Horizontal Rule Chain Canvas (`RenderRuleChainCanvas`)
// =====================================================================================

void RenderRuleChainCanvas(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const D2D1_RECT_F& contentRect,
    RuleCanvasMetrics& outMetrics
) noexcept {
    const auto pal = mask::ui::GetAccentPalette(state.AccentPreset());
    const auto* prof = state.ActiveProfilePtr();

    if (prof == nullptr || prof->rules.empty()) {
        const float cardW = std::min(520.0f, contentRect.right - contentRect.left - 32.0f);
        const float cardH = 196.0f;
        const float cx = (contentRect.left + contentRect.right - cardW) * 0.5f;
        const float cy = (contentRect.top + contentRect.bottom - cardH) * 0.5f;
        const D2D1_RECT_F emptyR = RcW(cx, cy, cardW, cardH);

        canvas.FillGlassPanel(emptyR, 14.0f, UiTheme::GlassRgb, 0.78f, 0.28f, false);
        canvas.StrokeGradientRoundRect(emptyR, 14.0f, pal.signal, UiTheme::Violet, 1.4f, 0.65f, 0.18f);
        DrawMaskShieldLogo(canvas, (emptyR.left + emptyR.right) * 0.5f - 20.0f, emptyR.top + 22.0f,
                           40.0f, pal.signal, pal.signalHi);
        canvas.Text(L"Build Your First Automation Rule Chain", canvas.fTitle,
                    Rc(emptyR.left + 24.0f, emptyR.top + 72.0f, emptyR.right - 24.0f, emptyR.top + 102.0f),
                    UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_CENTER);
        canvas.Text(L"Chain any Trigger \u2192 Screen ROI / Audio / State Condition \u2192 Macros, Curves & Layers.",
                    canvas.fSmall,
                    Rc(emptyR.left + 24.0f, emptyR.top + 102.0f, emptyR.right - 24.0f, emptyR.top + 128.0f),
                    UiTheme::Muted, DWRITE_TEXT_ALIGNMENT_CENTER);
        DrawGlassButton(canvas,
                        RcW((emptyR.left + emptyR.right) * 0.5f - 82.0f, emptyR.bottom - 52.0f, 164.0f, 34.0f),
                        L"+ Add New Rule",
                        UiAction{ ActionKind::OpenNewRulePicker, -1, 0 },
                        UiBtnStyle::Primary, state, anim, hits, canvas.fBodyStrong);
        outMetrics.canvasMaxScroll = 0.0f;
        return;
    }

    const std::vector<int32_t> displayOrder = BuildDisplayRuleOrder(*prof, state);
    if (displayOrder.empty()) {
        const float cardW = std::min(440.0f, contentRect.right - contentRect.left - 32.0f);
        const float cardH = 144.0f;
        const float cx = (contentRect.left + contentRect.right - cardW) * 0.5f;
        const float cy = (contentRect.top + contentRect.bottom - cardH) * 0.5f;
        const D2D1_RECT_F filtR = RcW(cx, cy, cardW, cardH);
        canvas.FillGlassPanel(filtR, 12.0f, UiTheme::GlassRgb, 0.78f, 0.28f, false);
        canvas.Text(L"No rule chains match the active filters", canvas.fHeading,
                    Rc(filtR.left + 20.0f, filtR.top + 24.0f, filtR.right - 20.0f, filtR.top + 56.0f),
                    UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_CENTER);
        canvas.Text(L"Try clearing the search box, category chip, or layer filter.", canvas.fSmall,
                    Rc(filtR.left + 20.0f, filtR.top + 54.0f, filtR.right - 20.0f, filtR.top + 78.0f),
                    UiTheme::Muted, DWRITE_TEXT_ALIGNMENT_CENTER);
        DrawGlassButton(canvas,
                        RcW((filtR.left + filtR.right) * 0.5f - 68.0f, filtR.bottom - 48.0f, 136.0f, 30.0f),
                        L"Reset Filters",
                        UiAction{ ActionKind::FilterCategory, 0, 0 },
                        UiBtnStyle::ChipOn, state, anim, hits, canvas.fSmall);
        outMetrics.canvasMaxScroll = 0.0f;
        return;
    }

    const size_t totalRules = prof->rules.size();
    outMetrics.ruleCardRects.assign(totalRules, D2D1_RECT_F{});
    outMetrics.actionRailRects.assign(totalRules, D2D1_RECT_F{});
    outMetrics.actionRailMaxScroll.assign(totalRules, 0.0f);
    outMetrics.actionRailScrollbarRects.assign(totalRules, D2D1_RECT_F{});
    outMetrics.actionRailViewportW.assign(totalRules, 0.0f);
    outMetrics.actionRailContentW.assign(totalRules, 0.0f);
    outMetrics.actionNodeRects.assign(totalRules, {});

    const float viewW = contentRect.right - contentRect.left;
    const float viewH = std::max(1.0f, contentRect.bottom - contentRect.top);
    const bool needsScrollRoom = (displayOrder.size() > 1U);
    const float cardW = std::max(540.0f, viewW - (needsScrollRoom ? 12.0f : 0.0f));

    struct CardEntry {
        int32_t            ruleIdx{0};
        uint64_t           entityKey{0ULL};
        float              expandT{0.0f};
        float              height{UiTheme::CollapsedCardH};
        ExpandedLayoutPlan plan{};
    };
    std::vector<CardEntry> entries;
    entries.reserve(displayOrder.size());

    float totalContentH = 4.0f;
    for (int32_t rIdx : displayOrder) {
        const auto& rule = prof->rules[static_cast<size_t>(rIdx)];
        const uint64_t key = RuleEntityKey(rule, rIdx);
        anim.EnsureEntity(key, rule.enabled, rule.expanded);
        anim.SetEntityExpanded(key, rule.expanded, false);
        anim.SetToggle(key, rule.enabled, false);
        anim.SetFiring(key, state.IsRuleFiring(static_cast<size_t>(rIdx)), false);

        const float expT = anim.GetExpand(key, rule.expanded);
        CardEntry ce{};
        ce.ruleIdx   = rIdx;
        ce.entityKey = key;
        ce.expandT   = expT;
        if (expT > 0.01f) {
            ce.plan   = BuildExpandedLayoutPlan(prof, rule, cardW, state);
            ce.height = UiTheme::CollapsedCardH + (ce.plan.totalH - UiTheme::CollapsedCardH) * expT;
        } else {
            ce.height = UiTheme::CollapsedCardH;
        }
        totalContentH += ce.height + UiTheme::CardGapPx;
        entries.push_back(std::move(ce));
    }

    outMetrics.canvasMaxScroll = std::max(0.0f, totalContentH - viewH);
    const float scrollY = std::clamp(state.canvasScrollY, 0.0f, outMetrics.canvasMaxScroll);

    canvas.PushClip(contentRect, false);

    float curY = contentRect.top + 4.0f - scrollY;
    for (size_t i = 0U; i < entries.size(); ++i) {
        const auto& ce = entries[i];
        const auto& rule = prof->rules[static_cast<size_t>(ce.ruleIdx)];
        const float reorderOff = anim.GetReorderOffsetY(ce.entityKey);
        const D2D1_RECT_F cardR = RcW(contentRect.left, curY + reorderOff, cardW, ce.height);
        outMetrics.ruleCardRects[static_cast<size_t>(ce.ruleIdx)] = cardR;

        // Drag reorder insertion guide
        if (state.dragRuleIdx >= 0 && state.dragRuleTargetIdx == ce.ruleIdx) {
            const float dropY = Snap(cardR.top - 5.0f);
            canvas.DrawGlowSegment(cardR.left + 8.0f, dropY, cardR.right - 8.0f, dropY, pal.signalHi, 2.0f, 6.5f, 0.95f);
        }

        if (cardR.bottom >= contentRect.top - 12.0f && cardR.top <= contentRect.bottom + 12.0f) {
            if (ce.expandT > 0.05f) {
                RenderExpandedRuleCard(canvas, rule, ce.ruleIdx, ce.entityKey, cardR,
                                       ce.plan, ce.expandT, state, anim, hits, pal, outMetrics);
            } else {
                RenderCollapsedRuleCard(canvas, rule, ce.ruleIdx, ce.entityKey, cardR,
                                        state, anim, hits, pal);
            }
        }

        curY += ce.height + UiTheme::CardGapPx;
    }

    canvas.PopClip();

    // Vertical Canvas Scrollbar (right edge)
    if (outMetrics.canvasMaxScroll > 1.0f) {
        const D2D1_RECT_F sbTrack = Rc(contentRect.right - 6.0f, contentRect.top + 4.0f,
                                       contentRect.right - 1.0f, contentRect.bottom - 4.0f);
        canvas.FillRoundRect(sbTrack, 2.5f, UiTheme::Inset, 0.72f);
        const float ratio = std::clamp(viewH / std::max(1.0f, totalContentH), 0.12f, 1.0f);
        const float thumbH = std::max(30.0f, (sbTrack.bottom - sbTrack.top) * ratio);
        const float travel = (sbTrack.bottom - sbTrack.top) - thumbH;
        const float thumbY = sbTrack.top + (scrollY / outMetrics.canvasMaxScroll) * travel;
        canvas.FillRoundRect(RcW(sbTrack.left, thumbY, 5.0f, thumbH), 2.5f, pal.signal, 0.68f);
        PushHit(canvas, hits, Rc(sbTrack.left - 4.0f, sbTrack.top, sbTrack.right + 2.0f, sbTrack.bottom),
                UiAction{}, true, true, HitRole::ScrollbarCanvas);
    }
}

} // namespace mask::app

