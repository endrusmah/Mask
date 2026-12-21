#include "ui/app_view_settings.hpp"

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

constexpr UINT32 kLayerColorPresets[8] = {
    0x38BDF8U, 0xA855F7U, 0x34D399U, 0xF59E0BU,
    0xEC4899U, 0x60A5FAU, 0x2DD4BFU, 0xFB923CU
};

void DrawSettingToggleRow(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& r,
    const wchar_t* title,
    const wchar_t* sub,
    bool on,
    ActionKind kind,
    uint64_t keySeed,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    float alpha
) noexcept {
    const UiAction act{ kind, 0, 0 };
    const bool hov = state.IsHovered(act);
    canvas.FillRoundRect(r, 8.0f, UiTheme::Inset, (hov ? 0.88f : 0.74f) * alpha);
    canvas.StrokeRoundRect(r, 8.0f, hov ? UiTheme::SubtleHi : UiTheme::SlateLine, 1.0f, 0.72f * alpha);

    if (sub != nullptr && sub[0] != L'\0') {
        canvas.Text(title, canvas.fSmall, Rc(r.left + 10.0f, r.top + 4.0f, r.right - 50.0f, r.top + 20.0f),
                    UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        canvas.Text(sub, canvas.fMini, Rc(r.left + 10.0f, r.top + 19.0f, r.right - 50.0f, r.bottom - 3.0f),
                    UiTheme::Faint, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    } else {
        canvas.Text(title, canvas.fSmall, Rc(r.left + 10.0f, r.top, r.right - 50.0f, r.bottom),
                    UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    }

    const uint64_t entKey = mask::ui::HashEntityKey(mask::ui::AnimEntityCategory::Button, keySeed, 0U);
    DrawGlassToggle(canvas, r.right - 44.0f, (r.top + r.bottom) * 0.5f - 10.0f,
                    on, act, entKey, state, anim, hits, false, alpha);
}

void DrawStepperTile(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& r,
    const wchar_t* label,
    const wchar_t* valStr,
    UiAction decAct,
    UiAction incAct,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    float alpha
) noexcept {
    canvas.FillRoundRect(r, 6.0f, UiTheme::Inset, 0.82f * alpha);
    canvas.StrokeRoundRect(r, 6.0f, UiTheme::SlateLine, 1.0f, 0.65f * alpha);
    canvas.Text(label, canvas.fMini, Rc(r.left + 8.0f, r.top, r.left + 68.0f, r.bottom),
                UiTheme::Muted, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

    const float btnW = 20.0f;
    const float cy = (r.top + r.bottom) * 0.5f;
    const D2D1_RECT_F incR = Rc(r.right - 24.0f, cy - 10.0f, r.right - 4.0f, cy + 10.0f);
    const D2D1_RECT_F decR = Rc(incR.left - 22.0f, cy - 10.0f, incR.left - 2.0f, cy + 10.0f);
    canvas.Text(valStr, canvas.fSmall, Rc(r.left + 64.0f, r.top, decR.left - 4.0f, r.bottom),
                UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

    DrawGlassButton(canvas, decR, L"-", decAct, UiBtnStyle::Chip, state, anim, hits, canvas.fSmall, alpha);
    DrawGlassButton(canvas, incR, L"+", incAct, UiBtnStyle::Chip, state, anim, hits, canvas.fSmall, alpha);
    (void)btnW;
}

void RenderTab0EngineAndHid(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& area,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float alpha
) noexcept {
    const float L = area.left;
    const float R = area.right;
    float y = area.top;

    // ---- Card 1: Native C++23 UMDF2 Shared-Memory Transport ----
    const D2D1_RECT_F hidCard = Rc(L, y, R, y + 178.0f);
    canvas.FillGlassPanel(hidCard, 9.0f, UiTheme::GlassRgb, 0.78f * alpha, 0.28f * alpha, false);
    canvas.StrokeRoundRect(hidCard, 9.0f,
                           state.umdf2Live ? UiTheme::Emerald : UiTheme::Amber,
                           1.15f, (state.umdf2Live ? 0.65f : 0.70f) * alpha);

    const float cL = hidCard.left + 12.0f;
    const float cR = hidCard.right - 12.0f;

    DrawUiGlyph(canvas, UiGlyph::ShieldBadge, RcW(cL, hidCard.top + 10.0f, 16.0f, 16.0f),
                state.umdf2Live ? UiTheme::Emerald : UiTheme::Amber, alpha, 1.4f);
    canvas.Text(L"Native C++23 UMDF2 Shared-Memory Transport", canvas.fBodyStrong,
                Rc(cL + 22.0f, hidCard.top + 7.0f, cR - 116.0f, hidCard.top + 28.0f),
                UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

    // Status Pill
    const wchar_t* stLabel = L"Admin Required";
    UINT32 stCol = UiTheme::Amber;
    if (state.isElevated && state.umdf2Live) {
        stLabel = L"UMDF2 LIVE";
        stCol   = UiTheme::Emerald;
    } else if (state.isElevated && !state.umdf2Installed) {
        stLabel = L"Driver Missing";
        stCol   = UiTheme::Amber;
    } else if (state.isElevated) {
        stLabel = L"HID Offline";
        stCol   = UiTheme::Crimson;
    }
    const D2D1_RECT_F stPill = Rc(cR - 108.0f, hidCard.top + 8.0f, cR, hidCard.top + 28.0f);
    canvas.FillRoundRect(stPill, 10.0f, stCol, 0.18f * alpha);
    canvas.StrokeRoundRect(stPill, 10.0f, stCol, 1.0f, 0.85f * alpha);
    canvas.Text(stLabel, canvas.fMini, stPill, stCol,
                DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

    // Lock-free seqlock + Transport #N indices
    auto fmtIdx = [](int32_t idx, wchar_t* out, size_t cap) noexcept {
        if (idx >= 0) std::swprintf(out, cap, L"#%d", idx);
        else std::swprintf(out, cap, L"--");
    };
    wchar_t mIdx[16]{}, kIdx[16]{}, gIdx[16]{}, ipcLine[128]{};
    fmtIdx(state.mouseTransportIdx, mIdx, std::size(mIdx));
    fmtIdx(state.kbTransportIdx, kIdx, std::size(kIdx));
    fmtIdx(state.gamepadTransportIdx, gIdx, std::size(gIdx));
    std::swprintf(ipcLine, std::size(ipcLine),
                  L"Global\\HIDMaestroInput<N> | UMDF2: %ls | M %ls  KB %ls  Pad %ls",
                  state.umdf2Installed ? L"Installed" : L"Missing", mIdx, kIdx, gIdx);
    canvas.Text(ipcLine, canvas.fAxis,
                Rc(cL, hidCard.top + 31.0f, cR, hidCard.top + 48.0f),
                pal.signalHi, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

    // 3 Columns of Hardware Presets: Mouse, Keyboard, Gamepad
    const float colGap = 8.0f;
    const float colW = (cR - cL - 2.0f * colGap) / 3.0f;
    const float colTop = hidCard.top + 52.0f;
    const wchar_t* curMouse = (state.settings != nullptr) ? state.settings->mouseProfileId : L"logitech-g502-hero";
    const wchar_t* curKb    = (state.settings != nullptr) ? state.settings->keyboardProfileId : L"keychron-q6";
    const wchar_t* curPad   = (state.settings != nullptr) ? state.settings->gamepadProfileId : L"xbox-360";

    auto drawPresetCol = [&](int col, const wchar_t* hdr, const std::array<HardwarePresetDef, 4>& presets,
                             const wchar_t* activeId, ActionKind actKind) noexcept {
        const float cx = cL + static_cast<float>(col) * (colW + colGap);
        canvas.Text(hdr, canvas.fMini, RcW(cx, colTop, colW, 15.0f), UiTheme::Muted,
                    DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        for (int i = 0; i < 4; ++i) {
            const D2D1_RECT_F pr = RcW(cx, colTop + 17.0f + static_cast<float>(i) * 25.0f, colW, 22.0f);
            const bool active = (_wcsicmp(activeId, presets[static_cast<size_t>(i)].id) == 0);
            DrawGlassButton(canvas, pr, presets[static_cast<size_t>(i)].label,
                            UiAction{ actKind, i, 0 },
                            active ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                            state, anim, hits, canvas.fMini, alpha);
        }
    };

    drawPresetCol(0, L"MOUSE PRESET",    kMouseProfilePresets,   curMouse, ActionKind::SetSelectMouseProfile);
    drawPresetCol(1, L"KEYBOARD PRESET", kKbProfilePresets,      curKb,    ActionKind::SetSelectKbProfile);
    drawPresetCol(2, L"GAMEPAD PRESET",  kGamepadProfilePresets, curPad,   ActionKind::SetSelectGamepadProfile);

    y = hidCard.bottom + 10.0f;

    // ---- 2-Column Toggles (6 required lifecycle/OS toggles) ----
    const auto* s = state.settings;
    const float togW = (R - L - 8.0f) * 0.5f;
    const float togH = 38.0f;
    struct ToggleItem {
        const wchar_t* title;
        bool           val;
        ActionKind     kind;
        uint64_t       seed;
    };
    const ToggleItem toggles[6] = {
        { L"Start with Windows",          s ? s->startWithWindows : false,         ActionKind::SetToggleStartWin,     101ULL },
        { L"Start Minimized",             s ? s->startMinimized : false,           ActionKind::SetToggleStartMin,     102ULL },
        { L"Minimize to Tray",            s ? s->minimizeToTray : true,            ActionKind::SetToggleMinTray,      103ULL },
        { L"Trim GPU + Memory on Min",    s ? s->trimMemoryWhenMinimized : true,   ActionKind::SetToggleTrimMem,      104ULL },
        { L"Auto-Elevate Scheduled Task", s ? s->autoElevateTask : false,          ActionKind::SetToggleAutoElevate,  105ULL },
        { L"Suppress While Typing",       s ? s->suppressWhileTypingInApp : true,  ActionKind::SetToggleSuppressType, 106ULL },
    };
    for (int i = 0; i < 6; ++i) {
        const float tx = L + static_cast<float>(i % 2) * (togW + 8.0f);
        const float ty = y + static_cast<float>(i / 2) * (togH + 6.0f);
        DrawSettingToggleRow(canvas, RcW(tx, ty, togW, togH), toggles[i].title, nullptr,
                             toggles[i].val, toggles[i].kind, toggles[i].seed, state, anim, hits, alpha);
    }
    y += (togH + 6.0f) * 3.0f + 4.0f;

    // ---- Action Buttons: Run Self-Test | Run Latency Bench | Refresh HID ----
    const float btnH = 28.0f;
    DrawGlassButton(canvas, RcW(L, y, 134.0f, btnH), L"Run Self-Test",
                    UiAction{ ActionKind::OutputAction, 3, 0 },
                    UiBtnStyle::Primary, state, anim, hits, canvas.fSmall, alpha);
    DrawGlassButton(canvas, RcW(L + 142.0f, y, 148.0f, btnH), L"Run Latency Bench",
                    UiAction{ ActionKind::OutputAction, 4, 0 },
                    UiBtnStyle::Secondary, state, anim, hits, canvas.fSmall, alpha);
    DrawGlassButton(canvas, Rc(R - 110.0f, y, R, y + btnH), L"Refresh HID",
                    UiAction{ ActionKind::SetRefreshHw, 0, 0 },
                    UiBtnStyle::Chip, state, anim, hits, canvas.fSmall, alpha);
    y += btnH + 8.0f;

    // ---- Monospace Self-Test / Latency Bench Output Box ----
    const D2D1_RECT_F outBox = Rc(L, y, R, area.bottom);
    canvas.FillRoundRect(outBox, 8.0f, UiTheme::VoidBg, 0.92f * alpha);
    canvas.StrokeRoundRect(outBox, 8.0f, UiTheme::SlateLine, 1.0f, 0.78f * alpha);
    std::wstring diagText = L"Click Run Self-Test or Run Latency Bench to display Native C++23 diagnostics.";
    UINT32 diagCol = UiTheme::Muted;
    if (!state.lastBenchOutput.empty() && !state.lastSelfTestOutput.empty()) {
        diagText = state.lastSelfTestOutput + L"\n" + state.lastBenchOutput;
        diagCol  = UiTheme::Ice;
    } else if (!state.lastSelfTestOutput.empty()) {
        diagText = state.lastSelfTestOutput;
        diagCol  = UiTheme::Ice;
    } else if (!state.lastBenchOutput.empty()) {
        diagText = state.lastBenchOutput;
        diagCol  = UiTheme::Ice;
    }
    canvas.Text(diagText.c_str(), canvas.fAxis,
                Rc(outBox.left + 10.0f, outBox.top + 6.0f, outBox.right - 10.0f, outBox.bottom - 6.0f),
                diagCol, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR, alpha);
}

void RenderTab1DevicesAndLayers(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& area,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float alpha
) noexcept {
    const float L = area.left;
    const float R = area.right;
    float y = area.top;

    // ---- Card 1: Physical HID Devices & Editable Nicknames ----
    const D2D1_RECT_F devCard = Rc(L, y, R, y + 132.0f);
    canvas.FillGlassPanel(devCard, 9.0f, UiTheme::GlassRgb, 0.76f * alpha, 0.24f * alpha, false);
    canvas.Text(L"Physical HID Devices (Raw Input / GameInput)", canvas.fBodyStrong,
                Rc(devCard.left + 12.0f, devCard.top + 6.0f, devCard.right - 100.0f, devCard.top + 26.0f),
                UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    DrawGlassButton(canvas, Rc(devCard.right - 88.0f, devCard.top + 6.0f, devCard.right - 10.0f, devCard.top + 26.0f),
                    L"Refresh", UiAction{ ActionKind::SetRefreshHw, 0, 0 },
                    UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);

    float dy = devCard.top + 30.0f;
    if (state.physicalDevices == nullptr || state.physicalDeviceCount == 0U) {
        canvas.Text(L"No physical devices enumerated yet. Click Refresh to scan Raw Input / GameInput.",
                    canvas.fSmall, Rc(devCard.left + 12.0f, dy, devCard.right - 12.0f, devCard.bottom - 8.0f),
                    UiTheme::Faint, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    } else {
        const size_t shown = std::min<size_t>(state.physicalDeviceCount, 3U);
        for (size_t i = 0U; i < shown; ++i) {
            const auto& d = state.physicalDevices[i];
            const D2D1_RECT_F rr = Rc(devCard.left + 10.0f, dy, devCard.right - 10.0f, dy + 28.0f);
            canvas.FillRoundRect(rr, 6.0f, UiTheme::Inset, 0.78f * alpha);

            const UiGlyph dg = d.isGamepad ? UiGlyph::Gamepad : (d.isMouse ? UiGlyph::Mouse : UiGlyph::Keyboard);
            DrawUiGlyph(canvas, dg, RcW(rr.left + 8.0f, rr.top + 7.0f, 14.0f, 14.0f), pal.signalHi, alpha, 1.3f);

            wchar_t vidPid[24]{};
            std::swprintf(vidPid, std::size(vidPid), L"%04X:%04X",
                          static_cast<unsigned>(d.vendorId), static_cast<unsigned>(d.productId));
            const D2D1_RECT_F vpR = RcW(rr.left + 28.0f, rr.top + 4.0f, 76.0f, 20.0f);
            canvas.FillRoundRect(vpR, 4.0f, UiTheme::Raised, 0.85f * alpha);
            canvas.Text(vidPid, canvas.fAxis, vpR, pal.signalHi,
                        DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

            const std::wstring devName = d.displayName[0] ? std::wstring(d.displayName) : std::wstring(L"HID Device");
            canvas.Text(TruncateFit(canvas, devName, canvas.fSmall, 180.0f).c_str(), canvas.fSmall,
                        Rc(vpR.right + 8.0f, rr.top, rr.right - 160.0f, rr.bottom),
                        UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

            // Editable Nickname Pill
            const wchar_t* nick = (d.nickname[0] != L'\0') ? d.nickname : L"Set Nickname\u2026";
            const D2D1_RECT_F nickR = Rc(rr.right - 152.0f, rr.top + 3.0f, rr.right - 4.0f, rr.bottom - 3.0f);
            DrawGlassButton(canvas, nickR, TruncateFit(canvas, nick, canvas.fMini, 136.0f).c_str(),
                            UiAction{ ActionKind::SetCycleDeviceNickname, static_cast<int32_t>(i), 0 },
                            (d.nickname[0] != L'\0') ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                            state, anim, hits, canvas.fMini, alpha);
            dy += 32.0f;
        }
    }
    y = devCard.bottom + 10.0f;

    // ---- Card 2: 16+ Layers Manager (Rename, Color Swatch, Per-Layer Mouse Curve) ----
    const auto* prof = state.ActiveProfilePtr();
    const uint8_t selLayer = state.keymapSelectedLayer;
    const mask::rules::LayerDef* layerDef = (prof != nullptr) ? prof->FindLayer(selLayer) : nullptr;
    const UINT32 layerRgb = (layerDef && layerDef->colorRgb != 0U)
        ? layerDef->colorRgb : kLayerColorPresets[selLayer & 7U];

    const D2D1_RECT_F layerCard = Rc(L, y, R, y + 178.0f);
    canvas.FillGlassPanel(layerCard, 9.0f, UiTheme::GlassRgb, 0.76f * alpha, 0.24f * alpha, false);
    canvas.Text(L"Layers Manager & Per-Layer Mouse Curve", canvas.fBodyStrong,
                Rc(layerCard.left + 12.0f, layerCard.top + 6.0f, layerCard.right - 140.0f, layerCard.top + 26.0f),
                UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    DrawGlassButton(canvas, Rc(layerCard.right - 74.0f, layerCard.top + 6.0f, layerCard.right - 10.0f, layerCard.top + 26.0f),
                    L"+ Layer", UiAction{ ActionKind::AddLayer, 0, 0 },
                    UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);

    // 16+ Layer Pills row
    float lx = layerCard.left + 10.0f;
    const float lRowY = layerCard.top + 30.0f;
    std::vector<uint8_t> layers;
    for (uint8_t i = 0U; i < 16U; ++i) layers.push_back(i);
    if (prof != nullptr) {
        for (const auto& l : prof->layers) {
            if (l.id >= 16U && l.id <= 31U && std::find(layers.begin(), layers.end(), l.id) == layers.end()) {
                layers.push_back(l.id);
            }
        }
        std::sort(layers.begin(), layers.end());
    }
    const float lpW = std::min(32.0f, ((layerCard.right - layerCard.left - 20.0f) - static_cast<float>(layers.size() - 1) * 3.0f) /
                                      static_cast<float>(std::max<size_t>(1U, layers.size())));
    for (uint8_t lid : layers) {
        if (lx + lpW > layerCard.right - 8.0f) break;
        const D2D1_RECT_F pr = RcW(lx, lRowY, lpW, 22.0f);
        const bool sel = (lid == selLayer);
        wchar_t lbl[8]{};
        std::swprintf(lbl, std::size(lbl), L"%u", static_cast<unsigned>(lid));
        DrawGlassButton(canvas, pr, lbl, UiAction{ ActionKind::SelectLayer, static_cast<int32_t>(lid), 0 },
                        sel ? UiBtnStyle::ChipOn : UiBtnStyle::Chip, state, anim, hits, canvas.fMini, alpha);
        lx += lpW + 3.0f;
    }

    // Selected Layer Name + Swatch Row
    const float metaY = lRowY + 28.0f;
    const std::wstring layerName = FormatLayerLabel(prof, selLayer);
    DrawGlassButton(canvas, RcW(layerCard.left + 10.0f, metaY, 152.0f, 24.0f),
                    TruncateFit(canvas, layerName, canvas.fSmall, 138.0f).c_str(),
                    UiAction{ ActionKind::RenameLayer, static_cast<int32_t>(selLayer), 0 },
                    UiBtnStyle::Secondary, state, anim, hits, canvas.fSmall, alpha);

    // 8 Color Swatches
    float sx = layerCard.left + 172.0f;
    for (int c = 0; c < 8; ++c) {
        const D2D1_RECT_F swR = RcW(sx, metaY + 2.0f, 20.0f, 20.0f);
        const bool cSel = (layerRgb == kLayerColorPresets[c]);
        canvas.FillRoundRect(swR, 5.0f, kLayerColorPresets[c], alpha);
        if (cSel) {
            canvas.StrokeRoundRect(swR, 5.0f, UiTheme::White, 1.6f, alpha);
        }
        PushHit(canvas, hits, swR,
                UiAction{ ActionKind::KeymapLayerCurveEdit, static_cast<int32_t>(selLayer), 20 + c },
                true, false, HitRole::Action);
        sx += 24.0f;
    }

    // Per-Layer Mouse Curve Controls
    const mask::rules::MouseCurveConfig mc = layerDef ? layerDef->mouseCurve : mask::rules::MouseCurveConfig{};
    const float mcY = metaY + 30.0f;
    {
        const D2D1_RECT_F mcRow = RcW(layerCard.left + 10.0f, mcY, 180.0f, 30.0f);
        const UiAction mcAct{ ActionKind::KeymapLayerCurveEdit, static_cast<int32_t>(selLayer), 0 };
        const bool hov = state.IsHovered(mcAct);
        canvas.FillRoundRect(mcRow, 8.0f, UiTheme::Inset, (hov ? 0.88f : 0.74f) * alpha);
        canvas.StrokeRoundRect(mcRow, 8.0f, hov ? UiTheme::SubtleHi : UiTheme::SlateLine, 1.0f, 0.72f * alpha);
        canvas.Text(L"Mouse Curve", canvas.fSmall, Rc(mcRow.left + 10.0f, mcRow.top, mcRow.right - 50.0f, mcRow.bottom),
                    UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        const uint64_t mcKey = mask::ui::HashEntityKey(mask::ui::AnimEntityCategory::Button, 210ULL + selLayer, 0U);
        DrawGlassToggle(canvas, mcRow.right - 44.0f, mcY + 5.0f, mc.enabled, mcAct, mcKey, state, anim, hits, false, alpha);
    }

    const float stW = (layerCard.right - layerCard.left - 28.0f) * 0.5f;
    wchar_t sensBuf[24]{}, accBuf[24]{}, xsBuf[24]{}, ysBuf[24]{};
    std::swprintf(sensBuf, std::size(sensBuf), L"%.2fx", mc.sensMultiplier);
    std::swprintf(accBuf,  std::size(accBuf),  L"%.2f",  mc.accelStrength);
    std::swprintf(xsBuf,   std::size(xsBuf),   L"%.2fx", mc.xScale);
    std::swprintf(ysBuf,   std::size(ysBuf),   L"%.2fx", mc.yScale);

    DrawStepperTile(canvas, RcW(layerCard.left + 10.0f, mcY + 36.0f, stW, 24.0f), L"Sens", sensBuf,
                    UiAction{ ActionKind::KeymapLayerCurveEdit, static_cast<int32_t>(selLayer), 1 },
                    UiAction{ ActionKind::KeymapLayerCurveEdit, static_cast<int32_t>(selLayer), 2 },
                    state, anim, hits, alpha);
    DrawStepperTile(canvas, RcW(layerCard.left + 18.0f + stW, mcY + 36.0f, stW, 24.0f), L"Accel", accBuf,
                    UiAction{ ActionKind::KeymapLayerCurveEdit, static_cast<int32_t>(selLayer), 3 },
                    UiAction{ ActionKind::KeymapLayerCurveEdit, static_cast<int32_t>(selLayer), 4 },
                    state, anim, hits, alpha);
    DrawStepperTile(canvas, RcW(layerCard.left + 10.0f, mcY + 64.0f, stW, 24.0f), L"X Scale", xsBuf,
                    UiAction{ ActionKind::KeymapLayerCurveEdit, static_cast<int32_t>(selLayer), 5 },
                    UiAction{ ActionKind::KeymapLayerCurveEdit, static_cast<int32_t>(selLayer), 6 },
                    state, anim, hits, alpha);
    DrawStepperTile(canvas, RcW(layerCard.left + 18.0f + stW, mcY + 64.0f, stW, 24.0f), L"Y Scale", ysBuf,
                    UiAction{ ActionKind::KeymapLayerCurveEdit, static_cast<int32_t>(selLayer), 7 },
                    UiAction{ ActionKind::KeymapLayerCurveEdit, static_cast<int32_t>(selLayer), 8 },
                    state, anim, hits, alpha);

    y = layerCard.bottom + 10.0f;

    // ---- Card 3: Gamepad <-> KBM Translation ----
    const mask::rules::GamepadProfileConfig gp = layerDef ? layerDef->gamepadProfile : mask::rules::GamepadProfileConfig{};
    const D2D1_RECT_F gpCard = Rc(L, y, R, area.bottom);
    canvas.FillGlassPanel(gpCard, 9.0f, UiTheme::GlassRgb, 0.76f * alpha, 0.24f * alpha, false);
    canvas.Text(L"Gamepad \u21C4 KBM Translation (Layer Profile)", canvas.fBodyStrong,
                Rc(gpCard.left + 12.0f, gpCard.top + 6.0f, gpCard.right - 12.0f, gpCard.top + 26.0f),
                UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

    const float chipY = gpCard.top + 30.0f;
    const float gpChipW = (gpCard.right - gpCard.left - 36.0f) / 3.0f;
    struct GpTog { const wchar_t* lbl; bool on; int32_t op; };
    const GpTog gpTogs[5] = {
        { L"Stick \u2192 WASD + Sprint", gp.stickToWasd,      0 },
        { L"Stick \u2192 Mouse",         gp.stickToMouse,     1 },
        { L"Gyro \u2192 Mouse",          gp.gyroToMouse,      2 },
        { L"Dual-Stage Triggers",        gp.dualStageTrigger, 3 },
        { L"KBM \u2192 Gamepad",         gp.kbmToGamepad,     4 },
    };
    for (int i = 0; i < 5; ++i) {
        const float gx = gpCard.left + 10.0f + static_cast<float>(i % 3) * (gpChipW + 8.0f);
        const float gy = chipY + static_cast<float>(i / 3) * 28.0f;
        DrawGlassButton(canvas, RcW(gx, gy, gpChipW, 24.0f), gpTogs[i].lbl,
                        UiAction{ ActionKind::KeymapGamepadProfileEdit, static_cast<int32_t>(selLayer), gpTogs[i].op },
                        gpTogs[i].on ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                        state, anim, hits, canvas.fMini, alpha);
    }

    // Deadzones + Gamma steppers along bottom of Gamepad card
    const float gzY = chipY + 58.0f;
    const float gzW = (gpCard.right - gpCard.left - 36.0f) / 3.0f;
    wchar_t idz[16]{}, odz[16]{}, gam[16]{};
    std::swprintf(idz, std::size(idz), L"%.0f%%", gp.innerDeadzone * 100.0f);
    std::swprintf(odz, std::size(odz), L"%.0f%%", gp.outerDeadzone * 100.0f);
    std::swprintf(gam, std::size(gam), L"%.2f",   gp.responseGamma);

    DrawStepperTile(canvas, RcW(gpCard.left + 10.0f, gzY, gzW, 24.0f), L"Inner DZ", idz,
                    UiAction{ ActionKind::KeymapGamepadProfileEdit, static_cast<int32_t>(selLayer), 5 },
                    UiAction{ ActionKind::KeymapGamepadProfileEdit, static_cast<int32_t>(selLayer), 6 },
                    state, anim, hits, alpha);
    DrawStepperTile(canvas, RcW(gpCard.left + 18.0f + gzW, gzY, gzW, 24.0f), L"Outer DZ", odz,
                    UiAction{ ActionKind::KeymapGamepadProfileEdit, static_cast<int32_t>(selLayer), 7 },
                    UiAction{ ActionKind::KeymapGamepadProfileEdit, static_cast<int32_t>(selLayer), 8 },
                    state, anim, hits, alpha);
    DrawStepperTile(canvas, RcW(gpCard.left + 26.0f + gzW * 2.0f, gzY, gzW, 24.0f), L"Gamma", gam,
                    UiAction{ ActionKind::KeymapGamepadProfileEdit, static_cast<int32_t>(selLayer), 9 },
                    UiAction{ ActionKind::KeymapGamepadProfileEdit, static_cast<int32_t>(selLayer), 10 },
                    state, anim, hits, alpha);
}

void RenderTab2SafetyAndHotkeys(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& area,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const mask::ui::AccentPalette& pal,
    float alpha
) noexcept {
    const auto* s = state.settings;
    const float L = area.left;
    const float R = area.right;
    float y = area.top;

    // Pause Hotkey Row
    {
        const D2D1_RECT_F box = Rc(L, y, R, y + 48.0f);
        canvas.FillRoundRect(box, 8.0f, UiTheme::Inset, 0.78f * alpha);
        canvas.StrokeRoundRect(box, 8.0f, UiTheme::SlateLine, 1.0f, 0.75f * alpha);
        canvas.Text(L"Global Pause / Resume Hotkey", canvas.fBodyStrong,
                    Rc(L + 12.0f, y + 5.0f, R - 260.0f, y + 24.0f), UiTheme::Ice,
                    DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        canvas.Text(L"Toggle all rule chains globally without closing Mask.", canvas.fMini,
                    Rc(L + 12.0f, y + 24.0f, R - 260.0f, y + 42.0f), UiTheme::Faint,
                    DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        const std::wstring pk = (state.bindingListenRuleIdx == -1 && state.bindingListenNodeIdx == -2)
            ? L"Listening\u2026"
            : FormatVkDisplayName(s ? s->pauseHotkeyVk : mask::core::kVkDefaultPause);
        DrawGlassButton(canvas, Rc(R - 252.0f, y + 9.0f, R - 134.0f, y + 39.0f), pk.c_str(),
                        UiAction{ ActionKind::SetBindPauseVk, 0, 0 },
                        UiBtnStyle::Secondary, state, anim, hits, canvas.fSmall, alpha);
        DrawGlassButton(canvas, Rc(R - 128.0f, y + 10.0f, R - 68.0f, y + 38.0f), L"Reset",
                        UiAction{ ActionKind::SetResetPauseVk, 0, 0 },
                        UiBtnStyle::Ghost, state, anim, hits, canvas.fMini, alpha);
        DrawGlassButton(canvas, Rc(R - 62.0f, y + 10.0f, R - 8.0f, y + 38.0f), L"Clear",
                        UiAction{ ActionKind::SetClearPauseVk, 0, 0 },
                        UiBtnStyle::Ghost, state, anim, hits, canvas.fMini, alpha);
        y += 54.0f;
    }

    // Stop-All Hotkey Row
    {
        const D2D1_RECT_F box = Rc(L, y, R, y + 48.0f);
        canvas.FillRoundRect(box, 8.0f, UiTheme::Inset, 0.78f * alpha);
        canvas.StrokeRoundRect(box, 8.0f, UiTheme::SlateLine, 1.0f, 0.75f * alpha);
        canvas.Text(L"Global Stop-All Hotkey", canvas.fBodyStrong,
                    Rc(L + 12.0f, y + 5.0f, R - 200.0f, y + 24.0f), UiTheme::Ice,
                    DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        canvas.Text(L"Immediately abort every running macro and release all held keys.", canvas.fMini,
                    Rc(L + 12.0f, y + 24.0f, R - 200.0f, y + 42.0f), UiTheme::Faint,
                    DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        const std::wstring sk = (state.bindingListenRuleIdx == -1 && state.bindingListenNodeIdx == -3)
            ? L"Listening\u2026"
            : FormatVkDisplayName(s ? s->stopAllHotkeyVk : 0U);
        DrawGlassButton(canvas, Rc(R - 192.0f, y + 9.0f, R - 68.0f, y + 39.0f), sk.c_str(),
                        UiAction{ ActionKind::SetBindStopAllVk, 0, 0 },
                        UiBtnStyle::Secondary, state, anim, hits, canvas.fSmall, alpha);
        DrawGlassButton(canvas, Rc(R - 62.0f, y + 10.0f, R - 8.0f, y + 38.0f), L"Clear",
                        UiAction{ ActionKind::SetClearStopAllVk, 0, 0 },
                        UiBtnStyle::Ghost, state, anim, hits, canvas.fMini, alpha);
        y += 54.0f;
    }

    // Panic Chord, Session Lock, Sound Feedback
    DrawSettingToggleRow(canvas, Rc(L, y, R, y + 42.0f),
                         L"Emergency Panic Chord (L-Ctrl + R-Ctrl + Esc)",
                         L"Hardware-level instant disarm & neutral HID release.",
                         s ? s->panicChordEnabled : true, ActionKind::SetTogglePanic, 201ULL, state, anim, hits, alpha);
    y += 48.0f;

    // Watchdog Timeout (ms): 100..5000
    {
        const uint32_t wdMs = s ? std::clamp(s->watchdogTimeoutMs, 100U, 5000U) : 400U;
        const D2D1_RECT_F box = Rc(L, y, R, y + 52.0f);
        canvas.FillRoundRect(box, 8.0f, UiTheme::Inset, 0.78f * alpha);
        canvas.StrokeRoundRect(box, 8.0f, UiTheme::SlateLine, 1.0f, 0.75f * alpha);
        wchar_t wdTitle[64]{};
        std::swprintf(wdTitle, std::size(wdTitle), L"Watchdog Timeout: %u ms", static_cast<unsigned>(wdMs));
        canvas.Text(wdTitle, canvas.fBodyStrong, Rc(L + 12.0f, y + 6.0f, L + 220.0f, y + 25.0f),
                    pal.signalHi, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        canvas.Text(L"Auto-releases outputs if real-time loop stalls (100..5000 ms).", canvas.fMini,
                    Rc(L + 12.0f, y + 25.0f, L + 260.0f, y + 44.0f), UiTheme::Faint,
                    DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

        static constexpr uint32_t kWdPresets[4] = { 200U, 400U, 1000U, 2500U };
        float wx = R - 10.0f;
        for (int i = 3; i >= 0; --i) {
            wchar_t pl[16]{};
            std::swprintf(pl, std::size(pl), L"%ums", static_cast<unsigned>(kWdPresets[i]));
            const float pw = 54.0f;
            DrawGlassButton(canvas, Rc(wx - pw, y + 12.0f, wx, y + 40.0f), pl,
                            UiAction{ ActionKind::SetWatchdogTimeoutMs, static_cast<int32_t>(kWdPresets[i]), 0 },
                            (wdMs == kWdPresets[i]) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                            state, anim, hits, canvas.fMini, alpha);
            wx -= pw + 5.0f;
        }
        y += 58.0f;
    }

    const float halfW = (R - L - 8.0f) * 0.5f;
    DrawSettingToggleRow(canvas, RcW(L, y, halfW, 42.0f), L"Stop on Session Lock", L"Release on Win+L.",
                         s ? s->stopOnSessionLock : true, ActionKind::SetToggleSessionLock, 202ULL, state, anim, hits, alpha);
    DrawSettingToggleRow(canvas, RcW(L + halfW + 8.0f, y, halfW, 42.0f), L"Audio Tick Feedback", L"Tone on trigger/stop.",
                         s ? s->soundFeedback : false, ActionKind::SetToggleSound, 203ULL, state, anim, hits, alpha);
    y += 50.0f;

    // Protected Safety Keys Card
    const D2D1_RECT_F protCard = Rc(L, y, R, area.bottom);
    canvas.FillGlassPanel(protCard, 9.0f, UiTheme::GlassRgb, 0.72f * alpha, 0.24f * alpha, false);
    canvas.StrokeRoundRect(protCard, 9.0f, UiTheme::Crimson, 1.0f, 0.45f * alpha);
    canvas.Text(L"Protected Safety Keys (Non-Suppressible)", canvas.fBodyStrong,
                Rc(protCard.left + 12.0f, protCard.top + 8.0f, protCard.right - 12.0f, protCard.top + 28.0f),
                UiTheme::Crimson, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    canvas.Text(L"Esc, L-Ctrl, R-Ctrl, and your active Pause / Stop-All hotkeys are kernel/hook protected so you can never lock yourself out of Windows.",
                canvas.fSmall,
                Rc(protCard.left + 12.0f, protCard.top + 28.0f, protCard.right - 12.0f, protCard.top + 62.0f),
                UiTheme::Muted, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

    const wchar_t* protKeys[4] = { L"Esc", L"L-Ctrl", L"R-Ctrl", L"Pause / Panic" };
    float px = protCard.left + 12.0f;
    const float py = protCard.bottom - 34.0f;
    for (int i = 0; i < 4; ++i) {
        const float kw = std::ceil(canvas.MeasureWidth(protKeys[i], canvas.fMini)) + 26.0f;
        const D2D1_RECT_F kr = RcW(px, py, kw, 22.0f);
        canvas.FillRoundRect(kr, 6.0f, UiTheme::Crimson, 0.14f * alpha);
        canvas.StrokeRoundRect(kr, 6.0f, UiTheme::Crimson, 1.0f, 0.60f * alpha);
        canvas.Text(protKeys[i], canvas.fMini, kr, UiTheme::Ice,
                    DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        px += kw + 8.0f;
    }
}

void RenderTab3AppearanceAndShader(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& area,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    float alpha
) noexcept {
    const auto* s = state.settings;
    const float L = area.left;
    const float R = area.right;
    float y = area.top;

    // 5 Cosmic Palettes
    {
        const D2D1_RECT_F box = Rc(L, y, R, y + 74.0f);
        canvas.FillGlassPanel(box, 9.0f, UiTheme::GlassRgb, 0.76f * alpha, 0.24f * alpha, false);
        canvas.Text(L"Cosmic Nebula Palette", canvas.fBodyStrong,
                    Rc(L + 12.0f, y + 6.0f, R - 12.0f, y + 26.0f), UiTheme::Ice,
                    DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

        const float swW = (R - L - 24.0f - 4.0f * 6.0f) / 5.0f;
        const uint8_t curAcc = s ? s->accentPreset : 0U;
        for (int i = 0; i < 5; ++i) {
            const auto p = mask::ui::GetAccentPalette(static_cast<uint8_t>(i));
            const D2D1_RECT_F sr = RcW(L + 12.0f + static_cast<float>(i) * (swW + 6.0f), y + 32.0f, swW, 32.0f);
            const UiAction act{ ActionKind::SetAccent, i, 0 };
            const bool sel = (curAcc == static_cast<uint8_t>(i));
            const bool hov = state.IsHovered(act);
            canvas.FillRoundRect(sr, 7.0f, sel ? p.signal : UiTheme::Inset, (sel ? 0.22f : (hov ? 0.88f : 0.72f)) * alpha);
            canvas.StrokeRoundRect(sr, 7.0f, sel ? p.signalHi : (hov ? UiTheme::SubtleHi : UiTheme::SlateLine),
                                   sel ? 1.4f : 1.0f, alpha);
            canvas.FillCircle(sr.left + 12.0f, (sr.top + sr.bottom) * 0.5f, 4.5f, p.signal, alpha);
            canvas.Text(mask::ui::GetAccentName(static_cast<uint8_t>(i)), canvas.fMini,
                        Rc(sr.left + 21.0f, sr.top, sr.right - 4.0f, sr.bottom),
                        sel ? UiTheme::White : UiTheme::Muted,
                        DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
            PushHit(canvas, hits, sr, act, true, false, HitRole::Action);
        }
        y += 82.0f;
    }

    // Shader Quality (Full / Reduced / Static)
    {
        const D2D1_RECT_F box = Rc(L, y, R, y + 52.0f);
        canvas.FillRoundRect(box, 8.0f, UiTheme::Inset, 0.78f * alpha);
        canvas.StrokeRoundRect(box, 8.0f, UiTheme::SlateLine, 1.0f, 0.75f * alpha);
        canvas.Text(L"HLSL Nebula Shader Quality", canvas.fBodyStrong,
                    Rc(L + 12.0f, y + 5.0f, R - 260.0f, y + 25.0f), UiTheme::Ice,
                    DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        canvas.Text(L"Full Fbm4 + 3 star layers, Reduced Fbm2, or Static frozen backdrop.", canvas.fMini,
                    Rc(L + 12.0f, y + 25.0f, R - 260.0f, y + 45.0f), UiTheme::Faint,
                    DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

        static constexpr const wchar_t* kShaderLbls[3] = { L"Full", L"Reduced", L"Static" };
        const uint8_t sq = s ? s->shaderQuality : 0U;
        float qx = R - 244.0f;
        for (int i = 0; i < 3; ++i) {
            DrawGlassButton(canvas, RcW(qx, y + 12.0f, 76.0f, 28.0f), kShaderLbls[i],
                            UiAction{ ActionKind::SetShaderQuality, i, 0 },
                            (sq == static_cast<uint8_t>(i)) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                            state, anim, hits, canvas.fSmall, alpha);
            qx += 80.0f;
        }
        y += 60.0f;
    }

    // UI Scale (90%..125%)
    {
        const uint8_t sc = s ? std::clamp<uint8_t>(s->uiScalePct, 90U, 125U) : 100U;
        const D2D1_RECT_F box = Rc(L, y, R, y + 52.0f);
        canvas.FillRoundRect(box, 8.0f, UiTheme::Inset, 0.78f * alpha);
        canvas.StrokeRoundRect(box, 8.0f, UiTheme::SlateLine, 1.0f, 0.75f * alpha);
        wchar_t scTitle[48]{};
        std::swprintf(scTitle, std::size(scTitle), L"UI Scale (%u%%)", static_cast<unsigned>(sc));
        canvas.Text(scTitle, canvas.fBodyStrong, Rc(L + 12.0f, y + 5.0f, R - 260.0f, y + 25.0f), UiTheme::Ice,
                    DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        canvas.Text(L"Scales Direct2D & DirectWrite layout cleanly (90% to 125%).", canvas.fMini,
                    Rc(L + 12.0f, y + 25.0f, R - 260.0f, y + 45.0f), UiTheme::Faint,
                    DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

        static constexpr uint8_t kScales[4] = { 90U, 100U, 110U, 125U };
        float sx = R - 246.0f;
        for (int i = 0; i < 4; ++i) {
            wchar_t sl[12]{};
            std::swprintf(sl, std::size(sl), L"%u%%", static_cast<unsigned>(kScales[i]));
            DrawGlassButton(canvas, RcW(sx, y + 12.0f, 56.0f, 28.0f), sl,
                            UiAction{ ActionKind::SetUiScalePct, static_cast<int32_t>(kScales[i]), 0 },
                            (sc == kScales[i]) ? UiBtnStyle::ChipOn : UiBtnStyle::Chip,
                            state, anim, hits, canvas.fSmall, alpha);
            sx += 60.0f;
        }
        y += 60.0f;
    }

    DrawSettingToggleRow(canvas, Rc(L, y, R, y + 44.0f),
                         L"Reduced Motion", L"Accelerate springs 3x and disable decorative ripples & aura.",
                         s ? s->reducedMotion : false, ActionKind::SetToggleReducedMotion, 301ULL, state, anim, hits, alpha);
    y += 50.0f;
    DrawSettingToggleRow(canvas, Rc(L, y, R, y + 44.0f),
                         L"Oscilloscope Signal View", L"Render live pulse waveforms on Repeat Output nodes.",
                         s ? s->showSignalView : true, ActionKind::SetToggleSignal, 302ULL, state, anim, hits, alpha);
    y += 50.0f;
    DrawSettingToggleRow(canvas, Rc(L, y, R, y + 44.0f),
                         L"Low Resource When Unfocused", L"Freeze shader animation & preview capture in background.",
                         s ? s->lowResourceWhenUnfocused : true, ActionKind::SetToggleLowRes, 303ULL, state, anim, hits, alpha);
}

void RenderTab4ProfilesAndSecurity(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& area,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    float alpha
) noexcept {
    const auto* s = state.settings;
    const float L = area.left;
    const float R = area.right;
    float y = area.top;

    // Card 1: JSON Import / Export & Backup Folder
    const D2D1_RECT_F jsonCard = Rc(L, y, R, y + 144.0f);
    canvas.FillGlassPanel(jsonCard, 9.0f, UiTheme::GlassRgb, 0.76f * alpha, 0.24f * alpha, false);
    canvas.Text(L"Schema v3 Profiles & Workspace JSON", canvas.fBodyStrong,
                Rc(L + 12.0f, y + 8.0f, R - 12.0f, y + 28.0f), UiTheme::Ice,
                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    canvas.Text(L"Import v1\u2013v3 profile JSONs or export portable Schema v3 workspaces.", canvas.fSmall,
                Rc(L + 12.0f, y + 28.0f, R - 12.0f, y + 46.0f), UiTheme::Muted,
                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

    const float bw = (R - L - 32.0f) * 0.5f;
    DrawGlassButton(canvas, RcW(L + 12.0f, y + 54.0f, bw, 34.0f), L"Import JSON (v1\u2013v3)",
                    UiAction{ ActionKind::ImportProfileJson, 0, 0 },
                    UiBtnStyle::Secondary, state, anim, hits, canvas.fBodyStrong, alpha);
    DrawGlassButton(canvas, RcW(L + 20.0f + bw, y + 54.0f, bw, 34.0f), L"Export Profile JSON (v3)",
                    UiAction{ ActionKind::ExportProfileJson, 0, 0 },
                    UiBtnStyle::Secondary, state, anim, hits, canvas.fBodyStrong, alpha);
    DrawGlassButton(canvas, RcW(L + 12.0f, y + 96.0f, bw, 34.0f), L"Export Workspace JSON",
                    UiAction{ ActionKind::ExportWorkspaceJson, 0, 0 },
                    UiBtnStyle::Secondary, state, anim, hits, canvas.fBodyStrong, alpha);
    DrawGlassButton(canvas, RcW(L + 20.0f + bw, y + 96.0f, bw, 34.0f), L"Open Backup Folder",
                    UiAction{ ActionKind::SetOpenDataFolder, 0, 0 },
                    UiBtnStyle::Secondary, state, anim, hits, canvas.fBodyStrong, alpha);
    y = jsonCard.bottom + 12.0f;

    // Security Toggle
    DrawSettingToggleRow(canvas, Rc(L, y, R, y + 52.0f),
                         L"Prompt Before Untrusted Launch / Run Commands",
                         L"Imported profiles mark shell/launch steps untrusted until explicitly approved.",
                         s ? s->promptUntrustedCommands : true,
                         ActionKind::SetTogglePromptUntrusted, 401ULL, state, anim, hits, alpha);
    y += 62.0f;

    // Legacy Migration & Reset
    const D2D1_RECT_F migCard = Rc(L, y, R, y + 76.0f);
    canvas.FillGlassPanel(migCard, 9.0f, UiTheme::GlassRgb, 0.74f * alpha, 0.24f * alpha, false);
    canvas.Text(L"Legacy Binary Migration & Reset", canvas.fBodyStrong,
                Rc(L + 12.0f, y + 8.0f, R - 12.0f, y + 26.0f), UiTheme::Ice,
                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    canvas.Text(L"Convert v1/v2 profiles*.bin, sequences*.bin, triggers*.bin & remaps*.bin into Schema v3 (.bin.bak preserved).",
                canvas.fMini, Rc(L + 12.0f, y + 24.0f, R - 12.0f, y + 40.0f), UiTheme::Faint,
                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

    DrawGlassButton(canvas, RcW(L + 12.0f, y + 42.0f, 168.0f, 26.0f), L"Migrate Legacy .bin",
                    UiAction{ ActionKind::ImportWorkspaceJson, 1, 0 },
                    UiBtnStyle::ChipOn, state, anim, hits, canvas.fSmall, alpha);
    DrawGlassButton(canvas, Rc(R - 140.0f, y + 42.0f, R - 12.0f, y + 68.0f),
                    state.pendingResetConfirm ? L"Confirm Reset?" : L"Reset All Settings",
                    UiAction{ ActionKind::SetResetAll, 0, 0 },
                    UiBtnStyle::Danger, state, anim, hits, canvas.fSmall, alpha);
}

} // namespace

void RenderSettingsModal(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    float winW,
    float winH
) noexcept {
    anim.SetSettingsOpen(state.settingsOpen, false);
    const float openT = std::clamp(anim.settingsOpen.value, 0.0f, 1.0f);
    if (!state.settingsOpen && openT <= 0.005f) {
        return;
    }

    const auto pal = mask::ui::GetAccentPalette(state.AccentPreset());

    // Dimmed Backdrop (0x02040BC8)
    const D2D1_RECT_F full = Rc(0.0f, 0.0f, winW, winH);
    canvas.FillRectRgba(full, 0.0f, 0x02040BC8U, openT);
    if (state.settingsOpen) {
        PushHit(canvas, hits, full, UiAction{ ActionKind::ModalBackdrop, 0, 0 }, false, false, HitRole::Action);
    }

    // Centered 760 x 540 px Cosmic Glass Modal
    const float scale = 0.94f + 0.06f * openT;
    const float baseW = std::min(760.0f, std::max(540.0f, winW - 32.0f));
    const float baseH = std::min(540.0f, std::max(420.0f, winH - 32.0f));
    const float mw = baseW * scale;
    const float mh = baseH * scale;
    const float mx = (winW - mw) * 0.5f;
    const float my = (winH - mh) * 0.5f + (1.0f - openT) * 10.0f;
    const D2D1_RECT_F modal = RcW(mx, my, mw, mh);

    canvas.FillRadialGlow(mx + mw * 0.5f, my + mh * 0.5f, mw * 0.60f, mh * 0.62f,
                          pal.signal, 0.16f * openT, UiTheme::Violet, 0.0f);
    canvas.FillRectRgba(modal, 14.0f, UiTheme::GlassModal, openT);
    canvas.StrokeGradientRoundRect(modal, 14.0f, pal.signal, UiTheme::Violet, 1.6f, openT, 0.24f * openT);

    if (state.settingsOpen) {
        PushHit(canvas, hits, modal, UiAction{ ActionKind::ModalSurface, 0, 0 }, false, false, HitRole::Action);
    }

    // Modal Header
    const float hdrH = 44.0f;
    DrawUiGlyph(canvas, UiGlyph::Gear, RcW(modal.left + 16.0f, modal.top + 14.0f, 16.0f, 16.0f),
                pal.signalHi, openT, 1.45f);
    canvas.Text(L"Settings", canvas.fHeading,
                Rc(modal.left + 38.0f, modal.top + 6.0f, modal.right - 100.0f, modal.top + hdrH),
                UiTheme::Ice, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, openT);
    DrawGlassButton(canvas, Rc(modal.right - 82.0f, modal.top + 9.0f, modal.right - 14.0f, modal.top + 35.0f),
                    L"Done", UiAction{ ActionKind::ToggleSettings, 0, 0 },
                    UiBtnStyle::Secondary, state, anim, hits, canvas.fSmall, openT);
    canvas.Line(modal.left + 1.0f, Snap(modal.top + hdrH), modal.right - 1.0f, Snap(modal.top + hdrH),
                0xFFFFFFU, 1.0f, 0.08f * openT);

    // Left Navigation Rail (192 px)
    const float railW = 192.0f;
    const D2D1_RECT_F navRail = Rc(modal.left + 10.0f, modal.top + hdrH + 10.0f,
                                   modal.left + 10.0f + railW, modal.bottom - 12.0f);
    canvas.FillRoundRect(navRail, 10.0f, UiTheme::Inset, 0.65f * openT);
    canvas.StrokeRoundRect(navRail, 10.0f, UiTheme::SlateLine, 1.0f, 0.55f * openT);

    struct NavDef {
        const wchar_t* label;
        UiGlyph        glyph;
    };
    static constexpr NavDef kNav[5] = {
        { L"Engine & HID Hardware",       UiGlyph::ShieldBadge },
        { L"Devices & Layers",            UiGlyph::Layers      },
        { L"Safety & Hotkeys",            UiGlyph::Warning     },
        { L"Appearance & Shader",         UiGlyph::AudioWave   },
        { L"Profiles, Import & Security", UiGlyph::PopOut      },
    };

    const int curTab = std::clamp(state.settingsActiveTab, 0, 4);
    float ny = navRail.top + 10.0f;
    for (int i = 0; i < 5; ++i) {
        const D2D1_RECT_F tr = Rc(navRail.left + 8.0f, ny, navRail.right - 8.0f, ny + 38.0f);
        const UiAction tAct{ ActionKind::SettingsTab, i, 0 };
        const bool sel = (curTab == i);
        const bool hov = state.IsHovered(tAct);

        if (sel) {
            canvas.FillLinearRect(tr, 8.0f, pal.signal, 0.24f * openT, UiTheme::Violet, 0.14f * openT, true);
            canvas.StrokeRoundRect(tr, 8.0f, pal.signal, 1.15f, 0.88f * openT);
        } else if (hov) {
            canvas.FillRoundRect(tr, 8.0f, UiTheme::Raised, 0.72f * openT);
        }

        DrawUiGlyph(canvas, kNav[i].glyph, RcW(tr.left + 10.0f, tr.top + 12.0f, 14.0f, 14.0f),
                    sel ? pal.signalHi : (hov ? UiTheme::Ice : UiTheme::Muted), openT, 1.35f);
        canvas.Text(kNav[i].label, sel ? canvas.fSmall : canvas.fMini,
                    Rc(tr.left + 30.0f, tr.top, tr.right - 6.0f, tr.bottom),
                    sel ? UiTheme::Ice : (hov ? UiTheme::Ice : UiTheme::Muted),
                    DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, openT);
        PushHit(canvas, hits, tr, tAct, true, false, HitRole::Action);
        ny += 44.0f;
    }

    // Content Panel on right
    const D2D1_RECT_F content = Rc(navRail.right + 14.0f, modal.top + hdrH + 10.0f,
                                   modal.right - 14.0f, modal.bottom - 12.0f);
    canvas.PushClip(content, false);
    switch (curTab) {
        case 0: RenderTab0EngineAndHid(canvas, content, state, anim, hits, pal, openT); break;
        case 1: RenderTab1DevicesAndLayers(canvas, content, state, anim, hits, pal, openT); break;
        case 2: RenderTab2SafetyAndHotkeys(canvas, content, state, anim, hits, pal, openT); break;
        case 3: RenderTab3AppearanceAndShader(canvas, content, state, anim, hits, openT); break;
        case 4:
        default: RenderTab4ProfilesAndSecurity(canvas, content, state, anim, hits, openT); break;
    }
    canvas.PopClip();
}

} // namespace mask::app
