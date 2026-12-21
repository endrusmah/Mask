#include "ui/app_view_keymap.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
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

[[nodiscard]] constexpr UINT32 DefaultLayerColor(uint8_t layerId) noexcept {
    constexpr UINT32 kLayerPalette[8] = {
        0x38BDF8U, // Cyan
        0xA855F7U, // Violet
        0x34D399U, // Emerald
        0xF59E0BU, // Amber
        0xEC4899U, // Pink
        0x60A5FAU, // Azure
        0x2DD4BFU, // Teal
        0xFB923CU  // Coral
    };
    return kLayerPalette[layerId & 7U];
}

[[nodiscard]] UINT32 ResolveLayerColor(const mask::rules::RuleProfile* prof, uint8_t layerId) noexcept {
    if (prof != nullptr) {
        if (const auto* def = prof->FindLayer(layerId)) {
            if (def->colorRgb != 0U) {
                return def->colorRgb;
            }
        }
    }
    return DefaultLayerColor(layerId);
}

[[nodiscard]] bool IsProtectedSafetyKey(uint16_t vk, const mask::settings::AppSettings* settings) noexcept {
    const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
    if (b == 0U) {
        return false;
    }
    if (b == VK_ESCAPE || b == VK_CONTROL || b == VK_LCONTROL || b == VK_RCONTROL) {
        return true;
    }
    if (settings != nullptr) {
        if (settings->pauseHotkeyVk != 0U && (settings->pauseHotkeyVk & 0xFFU) == b) {
            return true;
        }
        if (settings->stopAllHotkeyVk != 0U && (settings->stopAllHotkeyVk & 0xFFU) == b) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool IsPhysicalKeyPressed(const UiFrameState& state, uint16_t vk) noexcept {
    if (state.sharedState == nullptr || vk == 0U || vk >= 256U) {
        return false;
    }
    if (vk == mask::core::kVkWheelUp || vk == mask::core::kVkWheelDown) {
        return false;
    }
    return state.sharedState->physicalKeyState[vk & 0xFFU].load(std::memory_order_relaxed) != 0U;
}

/// Draws a crisp Direct2D vector padlock glyph (zero font-dependent Unicode symbols).
void DrawVectorLockGlyph(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& r,
    UINT32 rgb,
    float alpha
) noexcept {
    const float w = r.right - r.left;
    const float h = r.bottom - r.top;
    if (w < 6.0f || h < 6.0f) {
        return;
    }
    const float cx = (r.left + r.right) * 0.5f;
    const float bodyTop = r.top + h * 0.44f;
    const float bodyW = w * 0.72f;
    const D2D1_RECT_F body = Rc(cx - bodyW * 0.5f, bodyTop, cx + bodyW * 0.5f, r.bottom - 1.0f);
    canvas.FillRoundRect(body, 1.5f, rgb, 0.85f * alpha);

    // Shackle arch (top loop)
    const float shW = bodyW * 0.56f;
    const D2D1_RECT_F shackle = Rc(cx - shW * 0.5f, r.top + 1.0f, cx + shW * 0.5f, bodyTop + 2.0f);
    canvas.StrokeRoundRect(shackle, shW * 0.48f, rgb, 1.25f, 0.92f * alpha);
}

enum class KeyBindKind : uint8_t {
    None = 0,
    Remap,
    TapHold,
    Socd,
    MacroSeq
};

struct KeyBindingInfo {
    int32_t     ruleIdx{-1};
    KeyBindKind kind{KeyBindKind::None};
    bool        enabled{false};
    bool        firing{false};
    UINT32      accentRgb{UiTheme::Muted};
    std::wstring shortTag{};
    std::wstring ruleName{};
};

[[nodiscard]] KeyBindingInfo ResolveKeyBinding(
    const mask::rules::RuleProfile* prof,
    const UiFrameState& state,
    uint8_t layerId,
    uint16_t vk
) noexcept {
    KeyBindingInfo info{};
    if (prof == nullptr || vk == 0U) {
        return info;
    }
    const uint32_t layerBit = 1U << static_cast<uint32_t>(layerId & 31U);

    int32_t bestIdx = -1;
    bool bestEnabled = false;
    bool isSecondary = false;

    for (size_t i = 0U; i < prof->rules.size(); ++i) {
        const auto& r = prof->rules[i];
        if ((r.settings.layerGateMask & layerBit) == 0U) {
            continue;
        }
        bool matchPrimary = ((r.trigger.vkCode & 0xFFU) == (vk & 0xFFU)) && (r.trigger.vkCode != 0U);
        bool matchSec = false;
        if (!matchPrimary) {
            for (const auto& sc : r.trigger.secondaryCodes) {
                if (sc.vkCode != 0U && (sc.vkCode & 0xFFU) == (vk & 0xFFU)) {
                    matchSec = true;
                    break;
                }
            }
        }
        if (!matchPrimary && !matchSec) {
            continue;
        }
        if (bestIdx < 0 || (!bestEnabled && r.enabled)) {
            bestIdx = static_cast<int32_t>(i);
            bestEnabled = r.enabled;
            isSecondary = matchSec;
            if (r.enabled) {
                break;
            }
        }
    }

    if (bestIdx < 0) {
        return info;
    }

    const auto& r = prof->rules[static_cast<size_t>(bestIdx)];
    info.ruleIdx  = bestIdx;
    info.enabled  = r.enabled;
    info.firing   = state.IsRuleFiring(static_cast<size_t>(bestIdx));
    info.ruleName = mask::rules::Utf8ToWide(r.name);

    using TM = mask::rules::TriggerMode;
    using AK = mask::rules::ActionNodeKind;

    if (r.trigger.mode == TM::Socd) {
        info.kind      = KeyBindKind::Socd;
        info.accentRgb = UiTheme::Amber;
        if (isSecondary) {
            info.shortTag = L"SOCD\u21C4" + FormatVkDisplayName(r.trigger.vkCode, r.trigger.codeStr);
        } else if (!r.trigger.secondaryCodes.empty()) {
            info.shortTag = L"SOCD\u21C4" + FormatVkDisplayName(r.trigger.secondaryCodes[0].vkCode,
                                                                 r.trigger.secondaryCodes[0].codeStr);
        } else {
            info.shortTag = L"SOCD";
        }
        return info;
    }

    if (r.trigger.mode == TM::TapHold || r.trigger.mode == TM::TapThenHold) {
        info.kind      = KeyBindKind::TapHold;
        info.accentRgb = UiTheme::Violet;
        if (!r.actions.empty() && r.actions[0].kind == AK::KeyAction) {
            info.shortTag = L"T/H:" + FormatVkDisplayName(r.actions[0].keyAction.vkCode,
                                                          r.actions[0].keyAction.codeStr);
        } else {
            info.shortTag = L"TAP/HOLD";
        }
        return info;
    }

    if (r.EffectiveCategory() == mask::rules::CategoryHint::Remap && !r.actions.empty() &&
        r.actions[0].kind == AK::KeyAction) {
        info.kind      = KeyBindKind::Remap;
        info.accentRgb = UiTheme::Cyan;
        info.shortTag  = L"\u2192" + FormatVkDisplayName(r.actions[0].keyAction.vkCode,
                                                         r.actions[0].keyAction.codeStr);
        return info;
    }

    info.kind      = KeyBindKind::MacroSeq;
    info.accentRgb = UiTheme::Emerald;
    if (!r.actions.empty()) {
        const auto& a0 = r.actions[0];
        if (a0.kind == AK::RepeatOutput) {
            wchar_t cb[20]{};
            FormatCompactCps(a0.repeatOutput.EffectiveCps(), cb, std::size(cb));
            info.shortTag = cb;
        } else if (a0.kind == AK::LayerAction) {
            wchar_t lb[16]{};
            std::swprintf(lb, std::size(lb), L"L%u", static_cast<unsigned>(a0.layerAction.targetLayer));
            info.shortTag = lb;
        } else if (a0.kind == AK::KeyAction) {
            info.shortTag = FormatVkDisplayName(a0.keyAction.vkCode, a0.keyAction.codeStr);
        } else if (r.EffectiveCategory() == mask::rules::CategoryHint::Trigger) {
            info.shortTag = L"TRIG";
        } else {
            wchar_t sb[16]{};
            std::swprintf(sb, std::size(sb), L"SEQ(%zu)", r.actions.size());
            info.shortTag = sb;
        }
    } else {
        info.shortTag = FormatTriggerModeLabel(r.trigger.mode);
    }
    return info;
}

struct AnsiKeyDef {
    uint16_t       vk;
    const wchar_t* label;
    float          xU;
    float          yU;
    float          wU;
    float          hU;
};

// Complete ANSI 104-key layout in key-cap units (width = 22.7u, height = 6.3u)
inline constexpr AnsiKeyDef kAnsiKeys[] = {
    // Row 0: Function Row (y = 0.0)
    { VK_ESCAPE,   L"Esc",   0.00f, 0.0f, 1.00f, 1.0f },
    { VK_F1,       L"F1",    1.50f, 0.0f, 1.00f, 1.0f },
    { VK_F2,       L"F2",    2.50f, 0.0f, 1.00f, 1.0f },
    { VK_F3,       L"F3",    3.50f, 0.0f, 1.00f, 1.0f },
    { VK_F4,       L"F4",    4.50f, 0.0f, 1.00f, 1.0f },
    { VK_F5,       L"F5",    6.00f, 0.0f, 1.00f, 1.0f },
    { VK_F6,       L"F6",    7.00f, 0.0f, 1.00f, 1.0f },
    { VK_F7,       L"F7",    8.00f, 0.0f, 1.00f, 1.0f },
    { VK_F8,       L"F8",    9.00f, 0.0f, 1.00f, 1.0f },
    { VK_F9,       L"F9",   10.50f, 0.0f, 1.00f, 1.0f },
    { VK_F10,      L"F10",  11.50f, 0.0f, 1.00f, 1.0f },
    { VK_F11,      L"F11",  12.50f, 0.0f, 1.00f, 1.0f },
    { VK_F12,      L"F12",  13.50f, 0.0f, 1.00f, 1.0f },
    { VK_SNAPSHOT, L"PrtSc",15.35f, 0.0f, 1.00f, 1.0f },
    { VK_SCROLL,   L"ScrLk",16.35f, 0.0f, 1.00f, 1.0f },
    { VK_PAUSE,    L"Pause",17.35f, 0.0f, 1.00f, 1.0f },

    // Row 1: Number Row (y = 1.3)
    { VK_OEM_3,    L"`",     0.00f, 1.3f, 1.00f, 1.0f },
    { '1',         L"1",     1.00f, 1.3f, 1.00f, 1.0f },
    { '2',         L"2",     2.00f, 1.3f, 1.00f, 1.0f },
    { '3',         L"3",     3.00f, 1.3f, 1.00f, 1.0f },
    { '4',         L"4",     4.00f, 1.3f, 1.00f, 1.0f },
    { '5',         L"5",     5.00f, 1.3f, 1.00f, 1.0f },
    { '6',         L"6",     6.00f, 1.3f, 1.00f, 1.0f },
    { '7',         L"7",     7.00f, 1.3f, 1.00f, 1.0f },
    { '8',         L"8",     8.00f, 1.3f, 1.00f, 1.0f },
    { '9',         L"9",     9.00f, 1.3f, 1.00f, 1.0f },
    { '0',         L"0",    10.00f, 1.3f, 1.00f, 1.0f },
    { VK_OEM_MINUS,L"-",    11.00f, 1.3f, 1.00f, 1.0f },
    { VK_OEM_PLUS, L"=",    12.00f, 1.3f, 1.00f, 1.0f },
    { VK_BACK,     L"Bksp", 13.00f, 1.3f, 2.00f, 1.0f },
    { VK_INSERT,   L"Ins",  15.35f, 1.3f, 1.00f, 1.0f },
    { VK_HOME,     L"Home", 16.35f, 1.3f, 1.00f, 1.0f },
    { VK_PRIOR,    L"PgUp", 17.35f, 1.3f, 1.00f, 1.0f },
    { VK_NUMLOCK,  L"Num",  18.70f, 1.3f, 1.00f, 1.0f },
    { VK_DIVIDE,   L"/",    19.70f, 1.3f, 1.00f, 1.0f },
    { VK_MULTIPLY, L"*",    20.70f, 1.3f, 1.00f, 1.0f },
    { VK_SUBTRACT, L"-",    21.70f, 1.3f, 1.00f, 1.0f },

    // Row 2: QWERTY (y = 2.3)
    { VK_TAB,      L"Tab",   0.00f, 2.3f, 1.50f, 1.0f },
    { 'Q',         L"Q",     1.50f, 2.3f, 1.00f, 1.0f },
    { 'W',         L"W",     2.50f, 2.3f, 1.00f, 1.0f },
    { 'E',         L"E",     3.50f, 2.3f, 1.00f, 1.0f },
    { 'R',         L"R",     4.50f, 2.3f, 1.00f, 1.0f },
    { 'T',         L"T",     5.50f, 2.3f, 1.00f, 1.0f },
    { 'Y',         L"Y",     6.50f, 2.3f, 1.00f, 1.0f },
    { 'U',         L"U",     7.50f, 2.3f, 1.00f, 1.0f },
    { 'I',         L"I",     8.50f, 2.3f, 1.00f, 1.0f },
    { 'O',         L"O",     9.50f, 2.3f, 1.00f, 1.0f },
    { 'P',         L"P",    10.50f, 2.3f, 1.00f, 1.0f },
    { VK_OEM_4,    L"[",    11.50f, 2.3f, 1.00f, 1.0f },
    { VK_OEM_6,    L"]",    12.50f, 2.3f, 1.00f, 1.0f },
    { VK_OEM_5,    L"\\",   13.50f, 2.3f, 1.50f, 1.0f },
    { VK_DELETE,   L"Del",  15.35f, 2.3f, 1.00f, 1.0f },
    { VK_END,      L"End",  16.35f, 2.3f, 1.00f, 1.0f },
    { VK_NEXT,     L"PgDn", 17.35f, 2.3f, 1.00f, 1.0f },
    { VK_NUMPAD7,  L"7",    18.70f, 2.3f, 1.00f, 1.0f },
    { VK_NUMPAD8,  L"8",    19.70f, 2.3f, 1.00f, 1.0f },
    { VK_NUMPAD9,  L"9",    20.70f, 2.3f, 1.00f, 1.0f },
    { VK_ADD,      L"+",    21.70f, 2.3f, 1.00f, 2.0f },

    // Row 3: Home Row (y = 3.3)
    { VK_CAPITAL,  L"Caps",  0.00f, 3.3f, 1.75f, 1.0f },
    { 'A',         L"A",     1.75f, 3.3f, 1.00f, 1.0f },
    { 'S',         L"S",     2.75f, 3.3f, 1.00f, 1.0f },
    { 'D',         L"D",     3.75f, 3.3f, 1.00f, 1.0f },
    { 'F',         L"F",     4.75f, 3.3f, 1.00f, 1.0f },
    { 'G',         L"G",     5.75f, 3.3f, 1.00f, 1.0f },
    { 'H',         L"H",     6.75f, 3.3f, 1.00f, 1.0f },
    { 'J',         L"J",     7.75f, 3.3f, 1.00f, 1.0f },
    { 'K',         L"K",     8.75f, 3.3f, 1.00f, 1.0f },
    { 'L',         L"L",     9.75f, 3.3f, 1.00f, 1.0f },
    { VK_OEM_1,    L";",    10.75f, 3.3f, 1.00f, 1.0f },
    { VK_OEM_7,    L"'",    11.75f, 3.3f, 1.00f, 1.0f },
    { VK_RETURN,   L"Enter",12.75f, 3.3f, 2.25f, 1.0f },
    { VK_NUMPAD4,  L"4",    18.70f, 3.3f, 1.00f, 1.0f },
    { VK_NUMPAD5,  L"5",    19.70f, 3.3f, 1.00f, 1.0f },
    { VK_NUMPAD6,  L"6",    20.70f, 3.3f, 1.00f, 1.0f },

    // Row 4: Shift Row (y = 4.3)
    { VK_LSHIFT,   L"L-Shf", 0.00f, 4.3f, 2.25f, 1.0f },
    { 'Z',         L"Z",     2.25f, 4.3f, 1.00f, 1.0f },
    { 'X',         L"X",     3.25f, 4.3f, 1.00f, 1.0f },
    { 'C',         L"C",     4.25f, 4.3f, 1.00f, 1.0f },
    { 'V',         L"V",     5.25f, 4.3f, 1.00f, 1.0f },
    { 'B',         L"B",     6.25f, 4.3f, 1.00f, 1.0f },
    { 'N',         L"N",     7.25f, 4.3f, 1.00f, 1.0f },
    { 'M',         L"M",     8.25f, 4.3f, 1.00f, 1.0f },
    { VK_OEM_COMMA,L",",     9.25f, 4.3f, 1.00f, 1.0f },
    { VK_OEM_PERIOD,L".",   10.25f, 4.3f, 1.00f, 1.0f },
    { VK_OEM_2,    L"/",    11.25f, 4.3f, 1.00f, 1.0f },
    { VK_RSHIFT,   L"R-Shf",12.25f, 4.3f, 2.75f, 1.0f },
    { VK_UP,       L"Up",   16.35f, 4.3f, 1.00f, 1.0f },
    { VK_NUMPAD1,  L"1",    18.70f, 4.3f, 1.00f, 1.0f },
    { VK_NUMPAD2,  L"2",    19.70f, 4.3f, 1.00f, 1.0f },
    { VK_NUMPAD3,  L"3",    20.70f, 4.3f, 1.00f, 1.0f },
    { VK_DECIMAL,  L"Ent",  21.70f, 4.3f, 1.00f, 2.0f }, // NumEnter / Decimal alias rendered clearly

    // Row 5: Bottom Row (y = 5.3)
    { VK_LCONTROL, L"L-Ctrl",0.00f, 5.3f, 1.25f, 1.0f },
    { VK_LWIN,     L"Win",   1.25f, 5.3f, 1.25f, 1.0f },
    { VK_LMENU,    L"L-Alt", 2.50f, 5.3f, 1.25f, 1.0f },
    { VK_SPACE,    L"Space", 3.75f, 5.3f, 6.25f, 1.0f },
    { VK_RMENU,    L"R-Alt",10.00f, 5.3f, 1.25f, 1.0f },
    { VK_RWIN,     L"Fn",   11.25f, 5.3f, 1.25f, 1.0f },
    { VK_APPS,     L"Menu", 12.50f, 5.3f, 1.25f, 1.0f },
    { VK_RCONTROL, L"R-Ctrl",13.75f,5.3f, 1.25f, 1.0f },
    { VK_LEFT,     L"Left", 15.35f, 5.3f, 1.00f, 1.0f },
    { VK_DOWN,     L"Down", 16.35f, 5.3f, 1.00f, 1.0f },
    { VK_RIGHT,    L"Right",17.35f, 5.3f, 1.00f, 1.0f },
    { VK_NUMPAD0,  L"0",    18.70f, 5.3f, 2.00f, 1.0f },
    { VK_OEM_CLEAR,L".",    20.70f, 5.3f, 1.00f, 1.0f },
};

void RenderKeycap(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& r,
    uint16_t vk,
    const wchar_t* baseLabel,
    const KeyBindingInfo& bind,
    bool isProtected,
    bool isPressed,
    bool isSelected,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    UINT32 layerRgb
) noexcept {
    const UiAction act{ ActionKind::KeymapSelectKey, static_cast<int32_t>(vk), 0 };
    const uint64_t entKey = mask::ui::HashEntityKey(mask::ui::AnimEntityCategory::KeymapKey, vk, 0U);
    anim.EnsureEntity(entKey, bind.enabled, false);
    anim.SetFiring(entKey, isPressed || bind.firing, false);
    const float livePulse = anim.GetFiringPulse(entKey, isPressed || bind.firing);
    const bool hov = state.IsHovered(act);

    const D2D1_RECT_F sr = anim.ApplySqueeze(r, EncodeUiActionKey(act));

    // Live cyan glow when physically pressed
    if (isPressed || livePulse > 0.08f) {
        const float cx = (sr.left + sr.right) * 0.5f;
        const float cy = (sr.top + sr.bottom) * 0.5f;
        canvas.FillRadialGlow(cx, cy, (sr.right - sr.left) * 0.72f, (sr.bottom - sr.top) * 0.78f,
                              UiTheme::Cyan, 0.42f * std::max(isPressed ? 1.0f : 0.0f, livePulse),
                              UiTheme::Cyan, 0.0f);
    }

    UINT32 fillCol = UiTheme::GlassRgb;
    float fillAlpha = hov ? 0.88f : 0.72f;
    UINT32 borderCol = UiTheme::Subtle;
    float borderAlpha = hov ? 0.82f : 0.50f;
    float borderW = 1.0f;

    if (bind.ruleIdx >= 0) {
        fillCol = mask::ui::LerpRgb(UiTheme::GlassRgb, bind.accentRgb, bind.enabled ? 0.16f : 0.07f);
        borderCol = bind.enabled ? bind.accentRgb : UiTheme::SlateLine;
        borderAlpha = bind.enabled ? 0.85f : 0.55f;
        borderW = bind.enabled ? 1.25f : 1.0f;
    } else if (isProtected) {
        borderCol = UiTheme::Crimson;
        borderAlpha = 0.42f;
    }

    if (isPressed) {
        fillCol = mask::ui::LerpRgb(fillCol, UiTheme::Cyan, 0.30f);
        borderCol = UiTheme::CyanHi;
        borderAlpha = 0.98f;
        borderW = 1.6f;
    } else if (isSelected) {
        borderCol = UiTheme::IceCore;
        borderAlpha = 0.96f;
        borderW = 1.7f;
    }

    canvas.FillRoundRect(sr, 6.0f, fillCol, fillAlpha);
    // Subtle inner top specular edge
    canvas.Line(sr.left + 4.0f, Snap(sr.top + 1.0f), sr.right - 4.0f, Snap(sr.top + 1.0f),
                0xFFFFFFU, 1.0f, isPressed ? 0.24f : 0.07f);
    canvas.StrokeRoundRect(sr, 6.0f, borderCol, borderW, borderAlpha);

    // Top accent bar matching layer or binding category color
    if (bind.ruleIdx >= 0) {
        const float barW = std::max(8.0f, (sr.right - sr.left) - 10.0f);
        canvas.FillRoundRect(RcW(sr.left + 5.0f, sr.top + 2.5f, barW, 2.2f), 1.1f,
                             bind.enabled ? bind.accentRgb : layerRgb, bind.enabled ? 0.90f : 0.45f);
    }

    const float kw = sr.right - sr.left;
    const float kh = sr.bottom - sr.top;

    // Protected lock glyph on top-right
    if (isProtected && kw >= 24.0f && kh >= 24.0f) {
        DrawVectorLockGlyph(canvas, Rc(sr.right - 11.0f, sr.top + 4.0f, sr.right - 3.5f, sr.top + 12.5f),
                            UiTheme::Crimson, 0.88f);
    }

    // Key base label
    const float lblRight = isProtected ? (sr.right - 12.0f) : (sr.right - 3.0f);
    const std::wstring fitBase = TruncateFit(canvas, baseLabel, canvas.fMini, std::max(10.0f, lblRight - sr.left - 4.0f));
    if (bind.ruleIdx >= 0 && kh >= 30.0f) {
        canvas.Text(fitBase.c_str(), canvas.fMini,
                    Rc(sr.left + 4.0f, sr.top + 4.0f, lblRight, sr.top + kh * 0.50f),
                    isPressed ? UiTheme::White : UiTheme::Ice);
        const std::wstring fitTag = TruncateFit(canvas, bind.shortTag, canvas.fMini, std::max(10.0f, kw - 6.0f));
        canvas.Text(fitTag.c_str(), canvas.fMini,
                    Rc(sr.left + 3.0f, sr.top + kh * 0.48f, sr.right - 3.0f, sr.bottom - 2.0f),
                    bind.enabled ? bind.accentRgb : UiTheme::Muted,
                    DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    } else {
        canvas.Text(fitBase.c_str(), kw >= 38.0f ? canvas.fSmall : canvas.fMini,
                    Rc(sr.left + 3.0f, sr.top + 2.0f, sr.right - 3.0f, sr.bottom - 2.0f),
                    isPressed ? UiTheme::IceCore : (hov ? UiTheme::Ice : pal.signalHi),
                    DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        // Slightly mute unbound labels compared to bound ones
        if (!isPressed && !hov && !isSelected) {
            canvas.FillRoundRect(sr, 6.0f, UiTheme::VoidBg, 0.14f);
        }
    }

    PushHit(canvas, hits, r, act, true, false, HitRole::Action);
}

void RenderVirtualMouseDiagram(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& panelRect,
    const mask::rules::RuleProfile* prof,
    uint8_t selectedLayer,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    UINT32 layerRgb
) noexcept {
    canvas.FillGlassPanel(panelRect, 10.0f, UiTheme::GlassRgb, 0.72f, 0.22f, false);
    canvas.Text(L"VIRTUAL MOUSE", canvas.fMini,
                Rc(panelRect.left + 12.0f, panelRect.top + 8.0f, panelRect.right - 12.0f, panelRect.top + 24.0f),
                UiTheme::Muted);

    const float bodyW = std::min(156.0f, (panelRect.right - panelRect.left) - 72.0f);
    const float bodyH = std::min(256.0f, (panelRect.bottom - panelRect.top) - 42.0f);
    const float bodyX = std::min(panelRect.right - bodyW - 10.0f,
                                 panelRect.left + ((panelRect.right - panelRect.left) - bodyW) * 0.5f + 22.0f);
    const float bodyY = panelRect.top + 28.0f + (((panelRect.bottom - panelRect.top) - 36.0f) - bodyH) * 0.5f;

    const D2D1_RECT_F shell = RcW(bodyX, bodyY, bodyW, bodyH);
    canvas.FillRoundRect(shell, bodyW * 0.42f, UiTheme::Panel, 0.90f);
    canvas.StrokeGradientRoundRect(shell, bodyW * 0.42f, pal.signal, UiTheme::Violet, 1.3f, 0.55f, 0.15f);

    // Lower palm rest subtle crest
    canvas.Line(shell.left + 14.0f, Snap(shell.top + bodyH * 0.48f),
                shell.right - 14.0f, Snap(shell.top + bodyH * 0.48f), UiTheme::SlateLine, 1.0f, 0.50f);
    DrawMaskShieldLogo(canvas, (shell.left + shell.right) * 0.5f - 11.0f, shell.bottom - 44.0f, 22.0f,
                       layerRgb, pal.signalHi);

    // Helper for mouse button tiles
    auto drawMouseBtn = [&](const D2D1_RECT_F& br, uint16_t vk, const wchar_t* lbl) noexcept {
        const KeyBindingInfo b = ResolveKeyBinding(prof, state, selectedLayer, vk);
        const bool prot = IsProtectedSafetyKey(vk, state.settings);
        const bool press = IsPhysicalKeyPressed(state, vk);
        const bool sel = (state.keymapSelectedVk == vk);
        RenderKeycap(canvas, br, vk, lbl, b, prot, press, sel, state, anim, hits, pal, layerRgb);
    };

    const float splitW = (bodyW - 14.0f) * 0.5f;
    const float topBtnH = bodyH * 0.36f;

    // LMB & RMB
    drawMouseBtn(RcW(shell.left + 5.0f, shell.top + 8.0f, splitW, topBtnH), VK_LBUTTON, L"LMB");
    drawMouseBtn(RcW(shell.right - 5.0f - splitW, shell.top + 8.0f, splitW, topBtnH), VK_RBUTTON, L"RMB");

    // Center Wheel Column: Wheel Up / MMB / Wheel Down
    const float whW = std::min(58.0f, bodyW * 0.40f);
    const float whX = (shell.left + shell.right - whW) * 0.5f;
    const float whTop = shell.top + topBtnH + 12.0f;
    const float whCellH = 26.0f;
    drawMouseBtn(RcW(whX, whTop, whW, whCellH), mask::core::kVkWheelUp, L"Whl \u2191");
    drawMouseBtn(RcW(whX, whTop + whCellH + 4.0f, whW, whCellH), VK_MBUTTON, L"MMB");
    drawMouseBtn(RcW(whX, whTop + (whCellH + 4.0f) * 2.0f, whW, whCellH), mask::core::kVkWheelDown, L"Whl \u2193");

    // Side Thumb Buttons M5 (Forward) & M4 (Back) protruding cleanly on the left flank
    const float sideW = std::min(64.0f, std::max(54.0f, shell.left - panelRect.left - 2.0f));
    const float sideX = std::max(panelRect.left + 8.0f, shell.left - sideW + 6.0f);
    const float sideY = shell.top + bodyH * 0.44f;
    drawMouseBtn(RcW(sideX, sideY, sideW, 34.0f), VK_XBUTTON2, L"M5");
    drawMouseBtn(RcW(sideX, sideY + 38.0f, sideW, 34.0f), VK_XBUTTON1, L"M4");
}

} // namespace

void RenderKeymapGrid(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const D2D1_RECT_F& contentRect
) noexcept {
    const auto pal = mask::ui::GetAccentPalette(state.AccentPreset());
    const auto* prof = state.ActiveProfilePtr();

    anim.SetActiveLayerMask(state.activeLayerMask, false);

    // Collect layer IDs (always at least 0..15, plus any >15 defined in profile->layers)
    std::vector<uint8_t> layerIds;
    layerIds.reserve(24U);
    for (uint8_t i = 0U; i < 16U; ++i) {
        layerIds.push_back(i);
    }
    if (prof != nullptr) {
        for (const auto& l : prof->layers) {
            if (l.id >= 16U && l.id <= 31U &&
                std::find(layerIds.begin(), layerIds.end(), l.id) == layerIds.end()) {
                layerIds.push_back(l.id);
            }
        }
        std::sort(layerIds.begin(), layerIds.end());
    }

    const float L = contentRect.left;
    const float R = contentRect.right;
    const float T = contentRect.top;
    const float B = contentRect.bottom;
    const float availW = std::max(400.0f, R - L);

    // =================================================================================
    //  1. Top Layer Bar (Layer Selector Pills 0..15+ & Legend)
    // =================================================================================
    const D2D1_RECT_F layerBar = Rc(L, T, R, T + 66.0f);
    canvas.FillGlassPanel(layerBar, 10.0f, UiTheme::GlassRgb, 0.74f, 0.22f, false);

    // Row 1 inside Layer Bar: Layer Selector Pills + "+ Layer"
    float lx = layerBar.left + 10.0f;
    const float row1Y = layerBar.top + 6.0f;
    const float pillH = 26.0f;
    const float addBtnW = 58.0f;
    const float pillsMaxR = layerBar.right - 10.0f - addBtnW - 6.0f;
    const float pillGap = 4.0f;
    const int count = static_cast<int>(layerIds.size());
    const float perPillW = std::clamp((pillsMaxR - lx - static_cast<float>(std::max(0, count - 1)) * pillGap) /
                                      static_cast<float>(std::max(1, count)), 36.0f, 68.0f);

    for (uint8_t lid : layerIds) {
        if (lx + 32.0f > pillsMaxR) {
            break;
        }
        const float w = (lid == state.keymapSelectedLayer && perPillW < 58.0f)
            ? std::min(68.0f, pillsMaxR - lx) : perPillW;
        const D2D1_RECT_F pr = RcW(lx, row1Y, w, pillH);
        const UiAction lAct{ ActionKind::SelectLayer, static_cast<int32_t>(lid), 0 };
        const bool sel = (state.keymapSelectedLayer == lid);
        const bool live = ((state.activeLayerMask & (1U << static_cast<uint32_t>(lid))) != 0U);
        const float liveGlow = anim.GetLayerHighlight(lid);
        const bool hov = state.IsHovered(lAct);
        const UINT32 lCol = ResolveLayerColor(prof, lid);

        if (sel) {
            canvas.FillLinearRect(pr, 6.0f, lCol, 0.28f, UiTheme::Violet, 0.14f, true);
            canvas.StrokeRoundRect(pr, 6.0f, lCol, 1.35f, 0.94f);
        } else if (live || liveGlow > 0.08f) {
            canvas.FillRoundRect(pr, 6.0f, lCol, 0.14f * std::max(0.5f, liveGlow));
            canvas.StrokeRoundRect(pr, 6.0f, lCol, 1.0f, 0.65f);
        } else {
            canvas.FillRoundRect(pr, 6.0f, UiTheme::Inset, hov ? 0.88f : 0.72f);
            canvas.StrokeRoundRect(pr, 6.0f, hov ? lCol : UiTheme::SlateLine, 1.0f, hov ? 0.75f : 0.45f);
        }

        canvas.FillCircle(pr.left + 8.0f, row1Y + pillH * 0.5f, 3.0f, lCol, (sel || live) ? 1.0f : 0.70f);
        wchar_t lTxt[16]{};
        std::swprintf(lTxt, std::size(lTxt), L"L%u", static_cast<unsigned>(lid));
        canvas.Text(lTxt, sel ? canvas.fBodyStrong : canvas.fMini,
                    Rc(pr.left + 14.0f, pr.top, pr.right - 3.0f, pr.bottom),
                    sel ? UiTheme::White : (hov ? UiTheme::Ice : UiTheme::Muted),
                    DWRITE_TEXT_ALIGNMENT_CENTER);
        PushHit(canvas, hits, pr, lAct, true, false, HitRole::Action);
        lx += w + pillGap;
    }

    if (layerIds.size() < 32U) {
        DrawGlassButton(canvas, Rc(layerBar.right - 10.0f - addBtnW, row1Y, layerBar.right - 10.0f, row1Y + pillH),
                        L"+ Layer", UiAction{ ActionKind::AddLayer, 0, 0 },
                        UiBtnStyle::Chip, state, anim, hits, canvas.fMini);
    }

    // Row 2 inside Layer Bar: Active Layer Name + Legend
    const float row2Y = layerBar.top + 38.0f;
    const std::wstring activeLayerStr = FormatLayerLabel(prof, state.keymapSelectedLayer);
    const UINT32 selLayerRgb = ResolveLayerColor(prof, state.keymapSelectedLayer);
    canvas.FillCircle(layerBar.left + 14.0f, row2Y + 10.0f, 3.5f, selLayerRgb, 0.95f);
    canvas.Text((L"Editing: " + activeLayerStr).c_str(), canvas.fSmall,
                Rc(layerBar.left + 23.0f, row2Y, layerBar.left + 210.0f, row2Y + 20.0f),
                UiTheme::Ice);

    // Layer Curve & Gamepad shortcut pill
    const D2D1_RECT_F curveBtn = RcW(layerBar.left + 214.0f, row2Y, 134.0f, 20.0f);
    DrawGlassButton(canvas, curveBtn, L"Layer Curve & Pad",
                    UiAction{ ActionKind::SettingsTab, 1, static_cast<int32_t>(state.keymapSelectedLayer) },
                    UiBtnStyle::Chip, state, anim, hits, canvas.fMini);

    // Legend (Right-aligned)
    struct LegendEntry {
        const wchar_t* label;
        UINT32         color;
        bool           lockGlyph;
    };
    static constexpr LegendEntry kLegend[5] = {
        { L"Remap",         UiTheme::Cyan,    false },
        { L"Tap-Hold",      UiTheme::Violet,  false },
        { L"SOCD",          UiTheme::Amber,   false },
        { L"Macro/Seq",     UiTheme::Emerald, false },
        { L"Protected Key", UiTheme::Crimson, true  },
    };
    float legX = layerBar.right - 12.0f;
    for (int i = 4; i >= 0; --i) {
        const float tw = std::ceil(canvas.MeasureWidth(kLegend[i].label, canvas.fMini)) + 20.0f;
        if (legX - tw < curveBtn.right + 12.0f) {
            break;
        }
        const float itemL = legX - tw;
        if (kLegend[i].lockGlyph) {
            DrawVectorLockGlyph(canvas, Rc(itemL, row2Y + 4.0f, itemL + 10.0f, row2Y + 15.0f),
                                kLegend[i].color, 0.95f);
        } else {
            canvas.FillCircle(itemL + 5.0f, row2Y + 10.0f, 3.5f, kLegend[i].color, 0.95f);
        }
        canvas.Text(kLegend[i].label, canvas.fMini,
                    Rc(itemL + 13.0f, row2Y, legX, row2Y + 20.0f), UiTheme::Muted);
        legX = itemL - 10.0f;
    }

    // =================================================================================
    //  2. Main Split: ANSI 104-Key Keyboard (Left) + Virtual Mouse Diagram (Right)
    // =================================================================================
    const float bodyTop = layerBar.bottom + 10.0f;
    const float inspH   = 58.0f;
    const float bodyBot = std::max(bodyTop + 180.0f, B - inspH - 8.0f);

    const float mouseW = std::clamp(availW * 0.24f, 220.0f, 276.0f);
    const D2D1_RECT_F kbPanel    = Rc(L, bodyTop, R - mouseW - 10.0f, bodyBot);
    const D2D1_RECT_F mousePanel = Rc(kbPanel.right + 10.0f, bodyTop, R, bodyBot);

    canvas.FillGlassPanel(kbPanel, 10.0f, UiTheme::GlassRgb, 0.72f, 0.22f, false);
    canvas.Text(L"ANSI KEYBOARD", canvas.fMini,
                Rc(kbPanel.left + 12.0f, kbPanel.top + 8.0f, kbPanel.left + 160.0f, kbPanel.top + 24.0f),
                UiTheme::Muted);

    // Compute uniform key unit size inside kbPanel
    const float kbPadX = 14.0f;
    const float kbPadTop = 28.0f;
    const float kbPadBot = 12.0f;
    const float kbAvailW = std::max(200.0f, (kbPanel.right - kbPanel.left) - 2.0f * kbPadX);
    const float kbAvailH = std::max(120.0f, (kbPanel.bottom - kbPanel.top) - kbPadTop - kbPadBot);

    constexpr float kTotalUnitsW = 22.70f;
    constexpr float kTotalUnitsH = 6.30f;
    const float u = std::min(kbAvailW / kTotalUnitsW, kbAvailH / kTotalUnitsH);
    const float kbStartX = kbPanel.left + ((kbPanel.right - kbPanel.left) - kTotalUnitsW * u) * 0.5f;
    const float kbStartY = kbPanel.top + kbPadTop + (kbAvailH - kTotalUnitsH * u) * 0.5f;
    const float keyGap = std::clamp(u * 0.08f, 2.0f, 4.0f);

    for (const auto& k : kAnsiKeys) {
        const D2D1_RECT_F kr = Rc(
            kbStartX + k.xU * u + keyGap * 0.5f,
            kbStartY + k.yU * u + keyGap * 0.5f,
            kbStartX + (k.xU + k.wU) * u - keyGap * 0.5f,
            kbStartY + (k.yU + k.hU) * u - keyGap * 0.5f
        );
        const KeyBindingInfo bind = ResolveKeyBinding(prof, state, state.keymapSelectedLayer, k.vk);
        const bool prot = IsProtectedSafetyKey(k.vk, state.settings);
        const bool press = IsPhysicalKeyPressed(state, k.vk);
        const bool sel = (state.keymapSelectedVk == k.vk);
        RenderKeycap(canvas, kr, k.vk, k.label, bind, prot, press, sel, state, anim, hits, pal, selLayerRgb);
    }

    // Virtual Mouse Diagram on right
    RenderVirtualMouseDiagram(canvas, mousePanel, prof, state.keymapSelectedLayer,
                              state, anim, hits, pal, selLayerRgb);

    // =================================================================================
    //  3. Bottom Selected-Key Inspector Strip
    // =================================================================================
    const D2D1_RECT_F inspR = Rc(L, bodyBot + 8.0f, R, B);
    canvas.FillGlassPanel(inspR, 10.0f, UiTheme::GlassRgb, 0.80f, 0.28f, false);

    const float icy = (inspR.top + inspR.bottom) * 0.5f;
    const uint16_t selVk = state.keymapSelectedVk;
    if (selVk == 0U) {
        canvas.Text(L"Select any keycap or mouse button above to inspect its Layer binding or create a new Rule Chain.",
                    canvas.fBody, Rc(inspR.left + 16.0f, inspR.top, inspR.right - 16.0f, inspR.bottom),
                    UiTheme::Muted);
        return;
    }

    const KeyBindingInfo selBind = ResolveKeyBinding(prof, state, state.keymapSelectedLayer, selVk);
    const bool selProt = IsProtectedSafetyKey(selVk, state.settings);
    const bool selPress = IsPhysicalKeyPressed(state, selVk);

    float ix = inspR.left + 14.0f;
    const std::wstring vkName = FormatVkDisplayName(selVk);
    const float badgeW = std::clamp(canvas.MeasureWidth(vkName.c_str(), canvas.fBodyStrong) + 26.0f, 76.0f, 150.0f);
    const D2D1_RECT_F keyPill = RcW(ix, icy - 15.0f, badgeW, 30.0f);
    canvas.FillRoundRect(keyPill, 7.0f, UiTheme::Inset, 0.90f);
    canvas.StrokeRoundRect(keyPill, 7.0f, selPress ? UiTheme::CyanHi : pal.signal, 1.25f, 0.88f);
    canvas.Text(vkName.c_str(), canvas.fBodyStrong, keyPill, UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_CENTER);
    ix += badgeW + 10.0f;

    if (selProt) {
        const D2D1_RECT_F protR = RcW(ix, icy - 11.0f, 88.0f, 22.0f);
        canvas.FillRoundRect(protR, 6.0f, UiTheme::Crimson, 0.16f);
        canvas.StrokeRoundRect(protR, 6.0f, UiTheme::Crimson, 1.0f, 0.72f);
        DrawVectorLockGlyph(canvas, Rc(protR.left + 6.0f, icy - 5.0f, protR.left + 15.0f, icy + 5.0f),
                            UiTheme::Crimson, 0.95f);
        canvas.Text(L"Protected", canvas.fMini, Rc(protR.left + 18.0f, protR.top, protR.right - 4.0f, protR.bottom),
                    UiTheme::Crimson);
        ix += 96.0f;
    }

    // Right CTA button: "+ Bind / Edit Chain" (or "Open Chain" when bound)
    const float ctaW = 156.0f;
    const D2D1_RECT_F ctaR = Rc(inspR.right - 14.0f - ctaW, icy - 16.0f, inspR.right - 14.0f, icy + 16.0f);
    const wchar_t* ctaLbl = (selBind.ruleIdx >= 0) ? L"Edit Rule Chain" : L"+ Bind / Edit Chain";
    DrawGlassButton(canvas, ctaR, ctaLbl,
                    UiAction{ ActionKind::KeymapJumpRule, selBind.ruleIdx, static_cast<int32_t>(selVk) },
                    UiBtnStyle::Primary, state, anim, hits, canvas.fBodyStrong);

    float infoRight = ctaR.left - 12.0f;
    if (selBind.ruleIdx >= 0) {
        const D2D1_RECT_F togR = Rc(infoRight - 84.0f, icy - 13.0f, infoRight, icy + 13.0f);
        DrawGlassButton(canvas, togR, selBind.enabled ? L"Enabled" : L"Disabled",
                        UiAction{ ActionKind::RuleToggleEnabled, selBind.ruleIdx, 0 },
                        selBind.enabled ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                        state, anim, hits, canvas.fMini);
        infoRight = togR.left - 12.0f;

        wchar_t summary[128]{};
        std::swprintf(summary, std::size(summary), L"Bound to \u201C%ls\u201D \u00B7 %ls",
                      selBind.ruleName.c_str(), selBind.shortTag.c_str());
        canvas.Text(TruncateFit(canvas, summary, canvas.fBody, std::max(60.0f, infoRight - ix)).c_str(),
                    canvas.fBody, Rc(ix, inspR.top, infoRight, inspR.bottom), UiTheme::Ice);
    } else {
        wchar_t unb[96]{};
        std::swprintf(unb, std::size(unb), L"Unbound on %ls (VK 0x%02X) \u2014 click + Bind / Edit Chain to create.",
                      activeLayerStr.c_str(), static_cast<unsigned>(selVk));
        canvas.Text(TruncateFit(canvas, unb, canvas.fBody, std::max(60.0f, infoRight - ix)).c_str(),
                    canvas.fBody, Rc(ix, inspR.top, infoRight, inspR.bottom), UiTheme::Muted);
    }
}

} // namespace mask::app
