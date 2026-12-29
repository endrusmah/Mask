// Settings modal: centered 760x540 panel over a dimmed backdrop with a tab rail
// (General / Appearance / Performance / Safety and hotkeys / Devices). Engineering detail is
// only shown inside the collapsed Diagnostics section of the Devices tab.

#include "inspector_internal.hpp"
#include "shell_internal.hpp"

#include "persist/app_model.hpp"
#include "persist/app_settings.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cwchar>

namespace mask::ui {

namespace {

using mask::settings::AppSettings;
using insp::Flow;
using insp::RowArea;

constexpr float kModalW   = 760.0f;
constexpr float kModalH   = 540.0f;
constexpr float kHeaderH  = 48.0f;
constexpr float kTabRailW = 176.0f;
constexpr float kTabH     = 34.0f;
constexpr float kPadX     = 24.0f;
constexpr int   kTabCount = 5;

const wchar_t* const kTabNames[kTabCount] = {L"General", L"Appearance", L"Performance", L"Safety and hotkeys", L"Devices"};

/// Static dropdown tables for the hardware presets (0 mouse, 1 keyboard, 2 gamepad).
template <size_t N>
std::array<DropdownOption, N> MakePresetOptions(const mask::app::HardwareProfilePreset (&presets)[N]) {
    std::array<DropdownOption, N> o{};
    for (size_t i = 0; i < N; ++i) {
        o[i] = DropdownOption{presets[i].label, static_cast<double>(i)};
    }
    return o;
}

const DropdownOption* PresetOptions(int which) {
    static const auto kMouse = MakePresetOptions(mask::app::kMouseProfiles);
    static const auto kKb = MakePresetOptions(mask::app::kKbProfiles);
    static const auto kPad = MakePresetOptions(mask::app::kGamepadProfiles);
    return which == 0 ? kMouse.data() : (which == 1 ? kKb.data() : kPad.data());
}

template <size_t N>
int PresetIndex(const mask::app::HardwareProfilePreset (&presets)[N], const wchar_t* id) {
    for (size_t i = 0; i < N; ++i) {
        if (std::wcscmp(presets[i].id, id) == 0) {
            return static_cast<int>(i);
        }
    }
    // Older ids ("xbox-360") match by prefix before falling back to the first preset.
    for (size_t i = 0; i < N; ++i) {
        if (id[0] != L'\0' && std::wcsncmp(presets[i].id, id, std::wcslen(id)) == 0) {
            return static_cast<int>(i);
        }
    }
    return 0;
}

Cmd Tog(SettingsFlag flag) { return Cmd{CmdKind::SettingsToggle, static_cast<int32_t>(flag), -1, 0.0}; }
Cmd Val(SettingsField field) { return Cmd{CmdKind::SettingsSetValue, static_cast<int32_t>(field), -1, 0.0}; }

std::wstring HotkeyName(uint16_t vk) { return vk != 0U ? mask::graph::KeyDisplayName(vk) : std::wstring(L"Click to set"); }

void HotkeyRow(Flow& f, const wchar_t* label, uint16_t vk, int which, const wchar_t* clearLabel) {
    const RowArea a = insp::Row(f, label);
    if (!a.visible) {
        return;
    }
    constexpr float kClearW = 84.0f;
    const D2D1_RECT_F key = D2D1::RectF(a.ctl.left, a.ctl.top, a.ctl.right - kClearW - 8.0f, a.ctl.bottom);
    const D2D1_RECT_F clr = D2D1::RectF(a.ctl.right - kClearW, a.ctl.top, a.ctl.right, a.ctl.bottom);
    KeyCapture(f.ctx, key, vk, HotkeyName(vk), Cmd{CmdKind::SettingsCaptureHotkey, which, -1, 0.0});
    Button(f.ctx, clr, clearLabel, Cmd{CmdKind::SettingsClearHotkey, which, -1, 0.0}, ButtonStyle::Ghost);
}

void TabGeneral(Flow& f, const AppSettings& s) {
    insp::Section(f, L"Startup");
    insp::ToggleRow(f, L"Start with Windows", s.startWithWindows, Tog(SettingsFlag::StartWithWindows));
    insp::ToggleRow(f, L"Start minimized", s.startMinimized, Tog(SettingsFlag::StartMinimized));
    insp::Section(f, L"Window");
    insp::ToggleRow(f, L"Minimize to the system tray", s.minimizeToTray, Tog(SettingsFlag::MinimizeToTray));
    insp::ToggleRow(f, L"Always on top", s.alwaysOnTop, Tog(SettingsFlag::AlwaysOnTop));
    insp::ToggleRow(f, L"Remember window size and position", s.rememberWindowBounds, Tog(SettingsFlag::RememberBounds));
    insp::Section(f, L"Editing");
    insp::ToggleRow(f, L"Ask before deleting nodes", s.confirmDelete, Tog(SettingsFlag::ConfirmDelete));
    insp::NumberSpec ns{};
    ns.value = static_cast<double>(s.autosaveDelayMs);
    ns.min = 200.0;
    ns.max = 30000.0;
    ns.step = 100.0;
    ns.decimals = 0;
    ns.unit = L"ms";
    ns.logScale = true;
    insp::NumberRow(f, L"Autosave after", ns, Val(SettingsField::AutosaveDelayMs));
    insp::Section(f, L"Data");
    insp::ButtonPair(f, L"Open data folder", Cmd{CmdKind::SettingsOpenDataFolder, -1, -1, 0.0}, ButtonStyle::Outline,
                     Icon::Folder, L"Reset all settings", Cmd{CmdKind::SettingsResetAll, -1, -1, 0.0}, ButtonStyle::Hazard,
                     Icon::Warning);
}

void TabAppearance(Flow& f, const AppSettings& s) {
    insp::Section(f, L"Look");
    {
        static const wchar_t* const kL[] = {L"Dark", L"Light"};
        insp::ChoiceSpec c{};
        c.labels = kL;
        c.count = 2;
        c.current = s.accentPreset == 1U ? 1.0 : 0.0;
        c.allowDropdown = false;
        insp::ChoiceRow(f, L"Theme", c, Cmd{CmdKind::SettingsSetTheme, -1, -1, 0.0});
    }
    {
        static const wchar_t* const kL[] = {L"Full", L"Reduced", L"Off"};
        insp::ChoiceSpec c{};
        c.labels = kL;
        c.count = 3;
        c.current = static_cast<double>(std::min<uint8_t>(s.animationQuality, 2U));
        c.allowDropdown = false;
        insp::ChoiceRow(f, L"Animations", c, Cmd{CmdKind::SettingsSetAnimation, -1, -1, 0.0});
    }
    {
        insp::NumberSpec ns{};
        ns.value = static_cast<double>(s.uiScalePct);
        ns.min = 90.0;
        ns.max = 125.0;
        ns.step = 5.0;
        ns.decimals = 0;
        ns.unit = L"%";
        insp::NumberRow(f, L"Interface size", ns, Cmd{CmdKind::SettingsSetUiScale, -1, -1, 0.0});
    }
    insp::Section(f, L"Settings panel");
    insp::ToggleRow(f, L"Open it when you double-click a node", s.showSignalView,
                    Tog(SettingsFlag::InspectorAutoExpand));
}

void TabPerformance(Flow& f, const AppSettings& s) {
    // ---- Registration: does every click and key press count, and how long is each held ----
    insp::Section(f, L"Sending clicks and keys");
    {
        static const wchar_t* const kL[] = {L"Every input counts", L"Slower, for games"};
        insp::ChoiceSpec c{};
        c.labels = kL;
        c.count = 2;
        c.current = static_cast<double>(s.registrationMode);
        c.allowDropdown = false;
        insp::ChoiceRow(f, L"Priority", c, Val(SettingsField::RegistrationMode));
    }
    if (s.registrationMode == 0U) {
        insp::Paragraph(f, L"Every press and release is sent and checked, for clicks and key presses alike. "
                           L"When too much is asked at once, Mask slows down instead of skipping.", f.ctx.pal.inkSecondary);
    } else {
        insp::Paragraph(f, L"Also keeps every click and key press down, and up, long enough for a game that only looks "
                           L"once per frame. Fast flows run slower.", f.ctx.pal.inkSecondary);
        insp::NumberSpec ns{};
        ns.min = 1.0;
        ns.max = 100.0;
        ns.step = 1.0;
        ns.unit = L"ms";
        ns.value = static_cast<double>(s.frameSafeHoldMs);
        insp::NumberRow(f, L"Hold at least", ns, Val(SettingsField::FrameSafeHoldMs));
        ns.value = static_cast<double>(s.frameSafeGapMs);
        insp::NumberRow(f, L"Wait at least", ns, Val(SettingsField::FrameSafeGapMs));
    }
    insp::Section(f, L"Power");
    {
        static const wchar_t* const kL[] = {L"Balanced", L"Fastest", L"Eco"};
        static const wchar_t* const kS[] = {L"Balanced", L"Fast", L"Eco"};
        static const DropdownOption kO[] = {{L"Balanced", 0.0}, {L"Fastest", 1.0}, {L"Eco", 2.0}};
        insp::ChoiceSpec c{};
        c.labels = kL;
        c.shortLabels = kS;
        c.count = 3;
        c.current = static_cast<double>(s.powerMode);
        c.options = kO;
        c.optionCount = 3;
        insp::ChoiceRow(f, L"Power mode", c, Val(SettingsField::PowerMode));
    }
    {
        static const wchar_t* const kL[] = {L"250 Hz", L"500 Hz", L"1000 Hz"};
        static const double kV[] = {250.0, 500.0, 1000.0};
        static const DropdownOption kO[] = {{L"250 Hz", 250.0}, {L"500 Hz", 500.0}, {L"1000 Hz", 1000.0}};
        insp::ChoiceSpec c{};
        c.labels = kL;
        c.values = kV;
        c.count = 3;
        c.current = static_cast<double>(s.armedPollHz);
        c.options = kO;
        c.optionCount = 3;
        insp::ChoiceRow(f, L"Input checks per second", c, Val(SettingsField::PollHz));
    }
    {
        static const wchar_t* const kL[] = {L"Automatic", L"Highest", L"Eco"};
        static const DropdownOption kO[] = {{L"Automatic", 0.0}, {L"Highest", 1.0}, {L"Eco", 2.0}};
        insp::ChoiceSpec c{};
        c.labels = kL;
        c.count = 3;
        c.current = static_cast<double>(s.spinPolicy);
        c.options = kO;
        c.optionCount = 3;
        insp::ChoiceRow(f, L"Timing precision", c, Val(SettingsField::SpinPolicy));
    }
    insp::Paragraph(f,
                    L"Highest precision keeps clicks and delays exact at the cost of more CPU while a flow runs. "
                    L"Eco saves power and is accurate to about a millisecond.",
                    f.ctx.pal.inkMuted);
    insp::Section(f, L"In the background");
    insp::ToggleRow(f, L"Use fewer resources when Mask is not focused", s.lowResourceWhenUnfocused,
                    Tog(SettingsFlag::LowResourceUnfocused));
    insp::ToggleRow(f, L"Free memory when minimized", s.trimMemoryWhenMinimized, Tog(SettingsFlag::TrimMemoryMinimized));
}

void TabSafety(Flow& f, const AppSettings& s) {
    ViewCtx& ctx = f.ctx;
    insp::Section(f, L"Emergency stop");
    {
        const D2D1_RECT_F r = f.Take(f.rowH);
        if (f.Visible(r)) {
            ctx.canvas.TextEx(ctx.frame.panicLabel.c_str(), GpuCanvas::UiFont::MonoBold,
                              D2D1::RectF(r.left, r.top, r.right - insp::kToggleW - 8.0f, r.bottom), ctx.pal.inkPrimary);
            const float cy = std::floor((r.top + r.bottom) * 0.5f - insp::kToggleH * 0.5f);
            Toggle(ctx, D2D1::RectF(r.right - insp::kToggleW, cy, r.right, cy + insp::kToggleH), s.panicChordEnabled,
                   Tog(SettingsFlag::PanicChord));
        }
    }
    if (s.panicChordEnabled) {
        insp::Paragraph(f, L"Hold both Ctrl keys and press Esc to stop everything and release all keys and buttons.",
                        ctx.pal.inkMuted);
    } else {
        insp::Paragraph(f,
                        L"Warning: the keyboard emergency stop is off. Only the stop button in the top bar can end "
                        L"a runaway flow.",
                        ctx.pal.inkPrimary, GpuCanvas::UiFont::BodyStrong);
    }
    insp::Section(f, L"Hotkeys");
    HotkeyRow(f, L"Pause / resume", s.pauseHotkeyVk, 0, L"Default");
    HotkeyRow(f, L"Stop all flows", s.stopAllHotkeyVk, 1, L"Clear");
    insp::Section(f, L"Protection");
    insp::ToggleRow(f, L"Stop everything when the PC is locked", s.stopOnSessionLock, Tog(SettingsFlag::StopOnSessionLock));
    insp::ToggleRow(f, L"Pause while typing in Mask", s.suppressWhileTypingInApp, Tog(SettingsFlag::SuppressWhileTyping));
    insp::ToggleRow(f, L"Play a sound on start and stop", s.soundFeedback, Tog(SettingsFlag::SoundFeedback));
    insp::ToggleRow(f, L"Ask before running imported commands", s.promptUntrustedCommands, Tog(SettingsFlag::PromptUntrusted));
    insp::NumberSpec ns{};
    ns.value = static_cast<double>(s.watchdogTimeoutMs);
    ns.min = 100.0;
    ns.max = 5000.0;
    ns.step = 50.0;
    ns.decimals = 0;
    ns.unit = L"ms";
    ns.logScale = true;
    insp::NumberRow(f, L"Stop if Mask freezes for", ns, Val(SettingsField::WatchdogTimeoutMs));
}

void TabHardware(Flow& f, const AppSettings& s) {
    ViewCtx& ctx = f.ctx;
    const UiFrame& fr = ctx.frame;
    const MonoPalette& pal = ctx.pal;
    insp::Section(f, L"Status");
    {
        const wchar_t* state = L"Starting";
        const wchar_t* help = L"Setting up the virtual mouse and keyboard.";
        switch (fr.hardware) {
        case HardwareState::Connected:
            state = L"Connected";
            help = fr.windowsInput ? L"Mouse and keyboard go through Windows. A virtual gamepad still needs administrator rights."
                                   : L"Virtual mouse and keyboard are ready.";
            break;
        case HardwareState::Disconnected:
            state = L"Not connected";
            help = L"The virtual devices are not available. Try again, or restart Mask as administrator.";
            break;
        case HardwareState::AdminRequired:
            state = L"Needs administrator";
            help = L"Mask needs administrator rights to turn on its virtual mouse and keyboard.";
            break;
        case HardwareState::Starting:
        default:
            break;
        }
        const D2D1_RECT_F r = f.Take(24.0f, 2.0f);
        if (f.Visible(r)) {
            const float cy = std::floor((r.top + r.bottom) * 0.5f);
            const D2D1_RECT_F sq = D2D1::RectF(r.left, cy - 4.0f, r.left + 8.0f, cy + 4.0f);
            if (fr.hardware == HardwareState::Connected) {
                ctx.canvas.FillRoundRect(sq, 0.0f, pal.inkPrimary);
            } else {
                ctx.canvas.StrokeRoundRect(Snap(ctx.canvas, sq), 0.0f, pal.inkPrimary);
            }
            ctx.canvas.TextEx(state, GpuCanvas::UiFont::Brand, D2D1::RectF(r.left + 16.0f, r.top, r.right, r.bottom),
                              pal.inkPrimary);
        }
        insp::Paragraph(f, help, pal.inkSecondary);
    }
    if (fr.elevated) {
        const D2D1_RECT_F r = f.Take(f.rowH);
        if (f.Visible(r)) {
            const float half = std::floor((r.right - r.left - 8.0f) * 0.5f);
            Button(ctx, insp::CenterCtl(D2D1::RectF(r.left, r.top, r.left + half, r.bottom), f.rowH - 4.0f), L"Try again",
                   Cmd{CmdKind::SettingsRefreshHardware, -1, -1, 0.0}, ButtonStyle::Outline, false, Icon::Redo);
            ctx.canvas.TextEx(L"Running as administrator", GpuCanvas::UiFont::Body,
                              D2D1::RectF(r.right - half, r.top, r.right, r.bottom), pal.inkSecondary,
                              DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    } else {
        insp::ButtonPair(f, L"Try again", Cmd{CmdKind::SettingsRefreshHardware, -1, -1, 0.0}, ButtonStyle::Outline, Icon::Redo,
                         L"Restart as administrator", Cmd{CmdKind::SettingsRestartAsAdmin, -1, -1, 0.0},
                         fr.hardware == HardwareState::AdminRequired ? ButtonStyle::Primary : ButtonStyle::Outline, Icon::Lock);
    }
    insp::ToggleRow(f, L"Start as administrator automatically", s.autoElevateTask, Tog(SettingsFlag::AutoElevate));

    insp::Section(f, L"Experimental");
    insp::ToggleRow(f, L"Send input through Windows", s.windowsInput != 0U, Tog(SettingsFlag::WindowsInput));
    insp::Paragraph(f, L"Works without administrator rights. A key node can choose for itself under Send with. Apps can tell this input is simulated, and apps running as "
                       L"administrator may ignore it.", pal.inkSecondary);

    insp::Section(f, L"What the virtual devices look like");
    struct DevRow {
        const wchar_t*        label;
        const DropdownOption* opts;
        uint16_t              count;
        int                   current;
    };
    const DevRow rows[3] = {
        {L"Mouse", PresetOptions(0), static_cast<uint16_t>(mask::app::kMouseProfileCount),
         PresetIndex(mask::app::kMouseProfiles, s.mouseProfileId)},
        {L"Keyboard", PresetOptions(1), static_cast<uint16_t>(mask::app::kKbProfileCount),
         PresetIndex(mask::app::kKbProfiles, s.keyboardProfileId)},
        {L"Gamepad", PresetOptions(2), static_cast<uint16_t>(mask::app::kGamepadProfileCount),
         PresetIndex(mask::app::kGamepadProfiles, s.gamepadProfileId)},
    };
    for (int i = 0; i < 3; ++i) {
        const RowArea a = insp::Row(f, rows[i].label);
        if (a.visible) {
            Dropdown(ctx, a.ctl, rows[i].opts, rows[i].count, static_cast<double>(rows[i].current),
                     Cmd{CmdKind::SettingsSelectHardware, i, -1, 0.0});
        }
    }

    // ---- Collapsed diagnostics (the only place engineering detail may appear) ----
    f.Space(10.0f);
    {
        const D2D1_RECT_F r = f.Take(f.rowH, 4.0f);
        if (f.Visible(r)) {
            Divider(ctx, D2D1::RectF(r.left, r.top, r.right, r.top + 1.0f));
            Button(ctx, insp::CenterCtl(D2D1::RectF(r.left, r.top + 2.0f, r.right, r.bottom)), L"Diagnostics",
                   Cmd{CmdKind::SettingsToggleDiagnostics, -1, -1, 0.0}, ButtonStyle::Ghost, false,
                   fr.diagnosticsExpanded ? Icon::ChevronDown : Icon::ChevronRight);
        }
    }
    if (!fr.diagnosticsExpanded) {
        return;
    }
    {
        const D2D1_RECT_F r = f.Take(f.rowH);
        if (f.Visible(r)) {
            const float w = std::floor((r.right - r.left - 16.0f) / 3.0f);
            const D2D1_RECT_F b1 = insp::CenterCtl(D2D1::RectF(r.left, r.top, r.left + w, r.bottom));
            const D2D1_RECT_F b2 = insp::CenterCtl(D2D1::RectF(r.left + w + 8.0f, r.top, r.left + 2.0f * w + 8.0f, r.bottom));
            const D2D1_RECT_F b3 = insp::CenterCtl(D2D1::RectF(r.right - w, r.top, r.right, r.bottom));
            Button(ctx, b1, L"Run self-test", Cmd{CmdKind::SettingsRunSelfTest, -1, -1, 0.0}, ButtonStyle::Outline, false, Icon::Play);
            Button(ctx, b2, L"Run benchmark", Cmd{CmdKind::SettingsRunBenchmark, -1, -1, 0.0}, ButtonStyle::Outline, false, Icon::Play);
            Button(ctx, b3, L"Copy", Cmd{CmdKind::SettingsCopyDiagnostics, -1, -1, 0.0}, ButtonStyle::Outline, false,
                   Icon::Duplicate);
        }
    }
    // Fixed-height text box; when the text is longer, its last lines show
    // (results and the final verdict are at the end).
    const float boxTop = f.y + 2.0f;
    const float boxBottom = boxTop + 180.0f;
    const D2D1_RECT_F box = D2D1::RectF(f.left, boxTop, f.right, boxBottom);
    ctx.canvas.FillRoundRect(box, metrics::kRadiusControl, pal.recessBg);
    ctx.canvas.StrokeRoundRect(Snap(ctx.canvas, box), metrics::kRadiusControl, pal.borderSubtle);
    constexpr float kMonoLineH = 14.0f;
    std::vector<std::wstring> lines;
    {
        const std::wstring& t = fr.diagnosticsText.empty() ? std::wstring(L"No results yet. Run the self-test or the benchmark.")
                                                           : fr.diagnosticsText;
        size_t start = 0;
        while (start <= t.size()) {
            size_t end = t.find(L'\n', start);
            if (end == std::wstring::npos) {
                end = t.size();
            }
            std::wstring line = t.substr(start, end - start);
            if (!line.empty() && line.back() == L'\r') {
                line.pop_back();
            }
            lines.push_back(std::move(line));
            start = end + 1;
        }
        while (!lines.empty() && lines.back().empty()) {
            lines.pop_back();
        }
    }
    const auto fit = static_cast<size_t>(std::max(0.0f, std::floor((box.bottom - box.top - 12.0f) / kMonoLineH)));
    const size_t first = lines.size() > fit ? lines.size() - fit : 0;
    ctx.canvas.PushClip(box);
    float y = box.top + 6.0f;
    for (size_t i = first; i < lines.size(); ++i) {
        ctx.canvas.TextEx(lines[i].c_str(), GpuCanvas::UiFont::MonoSmall, D2D1::RectF(box.left + 8.0f, y, box.right - 8.0f, y + kMonoLineH),
                          pal.inkSecondary);
        y += kMonoLineH;
    }
    ctx.canvas.PopClip();
    f.y = box.bottom + 4.0f;
}

} // namespace

// =====================================================================================
//  Render
// =====================================================================================

float RenderSettingsModal(ViewCtx& ctx) {
    const UiFrame& fr = ctx.frame;
    if (!fr.settingsOpen) {
        return 0.0f;
    }
    const MonoPalette& pal = ctx.pal;
    static const AppSettings kDefaults{};
    const AppSettings& s = fr.settings != nullptr ? *fr.settings : kDefaults;
    insp::Shared().diagnostics = fr.diagnosticsText;

    // Backdrop: dims the workspace and closes the modal when clicked.
    const D2D1_RECT_F full = D2D1::RectF(0.0f, 0.0f, fr.windowW, fr.windowH);
    ctx.canvas.FillRoundRect(full, 0.0f, 0x000000U, fr.theme == ThemeMode::Paper ? 0.35f : 0.62f);
    ctx.hits.PushClick(full, Cmd{CmdKind::ModalBackdrop, -1, -1, 0.0}, HitCursor::Arrow);

    const float w = std::floor(std::min(kModalW, fr.windowW - 16.0f));
    const float h = std::floor(std::min(kModalH, fr.windowH - 16.0f));
    const float x0 = std::floor((fr.windowW - w) * 0.5f);
    const float y0 = std::floor((fr.windowH - h) * 0.5f);
    const D2D1_RECT_F panel = D2D1::RectF(x0, y0, x0 + w, y0 + h);
    ctx.canvas.FillRoundRect(panel, 8.0f, pal.panelBg);
    ctx.canvas.StrokeRoundRect(Snap(ctx.canvas, panel), 8.0f, pal.borderHover);
    ctx.hits.PushPassive(panel);

    // Header
    const D2D1_RECT_F header = D2D1::RectF(panel.left, panel.top, panel.right, panel.top + kHeaderH);
    ctx.canvas.TextEx(L"Settings", GpuCanvas::UiFont::Title, D2D1::RectF(header.left + 20.0f, header.top, header.right - 60.0f, header.bottom),
                      pal.inkPrimary);
    const float cb = 28.0f;
    const D2D1_RECT_F closeR = D2D1::RectF(header.right - 12.0f - cb, header.top + (kHeaderH - cb) * 0.5f, header.right - 12.0f,
                                           header.top + (kHeaderH + cb) * 0.5f);
    IconButton(ctx, closeR, Icon::Close, Cmd{CmdKind::SettingsClose, -1, -1, 0.0}, false, L"Close (Esc)");
    Divider(ctx, D2D1::RectF(panel.left + 1.0f, header.bottom, panel.right - 1.0f, header.bottom + 1.0f));

    // Tab rail
    const int tab = std::clamp(fr.settingsTab, 0, kTabCount - 1);
    const D2D1_RECT_F rail = D2D1::RectF(panel.left + 1.0f, header.bottom + 1.0f, panel.left + kTabRailW, panel.bottom - 1.0f);
    Divider(ctx, D2D1::RectF(rail.right, rail.top, rail.right + 1.0f, rail.bottom));
    for (int i = 0; i < kTabCount; ++i) {
        const float ty = rail.top + 12.0f + static_cast<float>(i) * (kTabH + 2.0f);
        const D2D1_RECT_F tr = D2D1::RectF(rail.left + 8.0f, ty, rail.right - 8.0f, ty + kTabH);
        const Cmd cmd{CmdKind::SettingsTab, i, -1, 0.0};
        if (i == tab) {
            ctx.canvas.FillRoundRect(tr, metrics::kRadiusControl, pal.selectFill);
        } else if (fr.IsHovered(cmd)) {
            ctx.canvas.FillRoundRect(tr, metrics::kRadiusControl, pal.surfaceElevated);
        }
        ctx.canvas.TextEx(kTabNames[i], i == tab ? GpuCanvas::UiFont::BodyStrong : GpuCanvas::UiFont::Body,
                          D2D1::RectF(tr.left + 12.0f, tr.top, tr.right - 8.0f, tr.bottom), i == tab ? pal.selectInk : pal.inkSecondary);
        ctx.hits.PushClick(tr, cmd);
    }
    ctx.canvas.TextEx(L"Mask 3.0", GpuCanvas::UiFont::Small,
                      D2D1::RectF(rail.left + 16.0f, rail.bottom - 30.0f, rail.right - 8.0f, rail.bottom - 10.0f), pal.inkMuted);

    // Content
    const D2D1_RECT_F content = D2D1::RectF(rail.right + 1.0f, header.bottom + 1.0f, panel.right - 1.0f, panel.bottom - 1.0f);
    Flow f{ctx};
    f.clip = content;
    f.left = content.left + kPadX;
    f.right = content.right - kPadX;
    f.y = content.top + 6.0f - fr.settingsScroll;
    f.rowH = 32.0f;
    f.labelW = std::clamp(std::floor((f.right - f.left) * 0.42f), 150.0f, 230.0f);
    ctx.canvas.PushClip(content);
    ctx.hits.SetClip(&content);
    switch (tab) {
    case 0: TabGeneral(f, s); break;
    case 1: TabAppearance(f, s); break;
    case 2: TabPerformance(f, s); break;
    case 3: TabSafety(f, s); break;
    default: TabHardware(f, s); break;
    }
    ctx.hits.SetClip(nullptr);
    const float contentH = f.y + fr.settingsScroll - content.top + 16.0f;
    shell::ScrollThumb(ctx.canvas, pal, content, contentH, fr.settingsScroll);
    ctx.canvas.PopClip();
    return std::max(0.0f, contentH - (content.bottom - content.top));
}

// =====================================================================================
//  Commands
// =====================================================================================

namespace {

bool NumberArg(EditorServices& svc, const Cmd& cmd, const std::wstring* text, double& out) {
    out = cmd.value;
    if (text != nullptr && !insp::ParseNumber(*text, out)) {
        svc.Toast(L"Enter a number");
        return false;
    }
    return std::isfinite(out);
}

bool IsReservedHotkey(uint16_t vk) noexcept {
    // Primary mouse buttons and Esc / Ctrl (part of the panic chord) cannot be hotkeys.
    return vk == 0x01U || vk == 0x02U || vk == 0x1BU || vk == 0x11U || vk == 0xA2U || vk == 0xA3U;
}

} // namespace

bool HandleSettingsCmd(EditorServices& svc, const Cmd& cmd, const std::wstring* text) {
    AppSettings& s = svc.Settings();
    switch (cmd.kind) {
    case CmdKind::SettingsClose:
        svc.CloseSettings();
        return true;
    case CmdKind::SettingsTab:
        svc.SetSettingsTab(std::clamp(static_cast<int>(cmd.a), 0, kTabCount - 1));
        return true;
    case CmdKind::SettingsToggleDiagnostics:
        svc.ToggleDiagnostics();
        return true;
    case CmdKind::SettingsRunSelfTest:
        svc.RunSelfTest();
        return true;
    case CmdKind::SettingsRunBenchmark:
        svc.RunBenchmark();
        return true;
    case CmdKind::SettingsCopyDiagnostics:
        if (!insp::Shared().diagnostics.empty()) {
            svc.CopyText(insp::Shared().diagnostics);
            svc.Toast(L"Diagnostics copied");
        }
        return true;
    case CmdKind::SettingsRefreshHardware:
        svc.RefreshHardware();
        return true;
    case CmdKind::SettingsRestartAsAdmin:
        svc.RestartAsAdmin();
        return true;
    case CmdKind::SettingsOpenDataFolder:
        svc.OpenDataFolder();
        return true;
    case CmdKind::SettingsResetAll:
        svc.ResetAllSettings();
        return true;

    case CmdKind::SettingsSetTheme:
        s.accentPreset = cmd.value >= 0.5 ? 1U : 0U;
        break;
    case CmdKind::SettingsSetAnimation: {
        const int q = std::clamp(static_cast<int>(std::lround(cmd.value)), 0, 2);
        s.animationQuality = static_cast<uint8_t>(q);
        s.reducedMotion = q != 0;
        break;
    }
    case CmdKind::SettingsSetUiScale: {
        double v = 0.0;
        if (!NumberArg(svc, cmd, text, v)) {
            return true;
        }
        s.uiScalePct = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(v)), 90, 125));
        break;
    }
    case CmdKind::SettingsToggle:
        switch (static_cast<SettingsFlag>(cmd.a)) {
        case SettingsFlag::StartWithWindows:     s.startWithWindows = !s.startWithWindows; break;
        case SettingsFlag::StartMinimized:       s.startMinimized = !s.startMinimized; break;
        case SettingsFlag::MinimizeToTray:       s.minimizeToTray = !s.minimizeToTray; break;
        case SettingsFlag::AlwaysOnTop:          s.alwaysOnTop = !s.alwaysOnTop; break;
        case SettingsFlag::RememberBounds:       s.rememberWindowBounds = !s.rememberWindowBounds; break;
        case SettingsFlag::ConfirmDelete:        s.confirmDelete = !s.confirmDelete; break;
        case SettingsFlag::InspectorAutoExpand:  s.showSignalView = !s.showSignalView; break;
        case SettingsFlag::LowResourceUnfocused: s.lowResourceWhenUnfocused = !s.lowResourceWhenUnfocused; break;
        case SettingsFlag::TrimMemoryMinimized:  s.trimMemoryWhenMinimized = !s.trimMemoryWhenMinimized; break;
        case SettingsFlag::PanicChord:           s.panicChordEnabled = !s.panicChordEnabled; break;
        case SettingsFlag::StopOnSessionLock:    s.stopOnSessionLock = !s.stopOnSessionLock; break;
        case SettingsFlag::SuppressWhileTyping:  s.suppressWhileTypingInApp = !s.suppressWhileTypingInApp; break;
        case SettingsFlag::SoundFeedback:        s.soundFeedback = !s.soundFeedback; break;
        case SettingsFlag::AutoElevate:          s.autoElevateTask = !s.autoElevateTask; break;
        case SettingsFlag::PromptUntrusted:      s.promptUntrustedCommands = !s.promptUntrustedCommands; break;
        case SettingsFlag::SimulateOnlyDefault:  s.simulateOnlyDefault = !s.simulateOnlyDefault; break;
        case SettingsFlag::WindowsInput:         s.windowsInput = s.windowsInput != 0U ? 0U : 1U; break;
        case SettingsFlag::Count:
        default:
            return true;
        }
        break;
    case CmdKind::SettingsSetValue: {
        double v = 0.0;
        if (!NumberArg(svc, cmd, text, v)) {
            return true;
        }
        const long iv = std::lround(v);
        switch (static_cast<SettingsField>(cmd.a)) {
        case SettingsField::PowerMode:
            s.powerMode = static_cast<uint8_t>(std::clamp(iv, 0L, 2L));
            break;
        case SettingsField::PollHz:
            s.armedPollHz = iv < 375 ? 250U : (iv < 750 ? 500U : 1000U);
            break;
        case SettingsField::SpinPolicy:
            s.spinPolicy = static_cast<uint8_t>(std::clamp(iv, 0L, 2L));
            break;
        case SettingsField::WatchdogTimeoutMs:
            s.watchdogTimeoutMs = static_cast<uint32_t>(std::clamp(iv, 100L, 5000L));
            break;
        case SettingsField::AutosaveDelayMs:
            s.autosaveDelayMs = static_cast<uint32_t>(std::clamp(iv, 200L, 30000L));
            break;
        case SettingsField::RegistrationMode:
            s.registrationMode = static_cast<uint8_t>(std::clamp(iv, 0L, 1L));
            break;
        case SettingsField::FrameSafeHoldMs:
            s.frameSafeHoldMs = static_cast<uint8_t>(std::clamp(iv, 1L, 100L));
            break;
        case SettingsField::FrameSafeGapMs:
            s.frameSafeGapMs = static_cast<uint8_t>(std::clamp(iv, 1L, 100L));
            break;
        case SettingsField::Count:
        default:
            return true;
        }
        break;
    }
    case CmdKind::SettingsCaptureHotkey: {
        if (cmd.a != 0 && cmd.a != 1) {
            return true;
        }
        if (cmd.value <= 0.0) {
            svc.BeginKeyCapture(cmd);
            return true;
        }
        const auto vk = static_cast<uint16_t>(static_cast<uint32_t>(std::clamp(cmd.value, 0.0, 255.0)) & 0xFFU);
        if (IsReservedHotkey(vk)) {
            svc.Toast(L"That key is reserved and cannot be a hotkey");
            return true;
        }
        const uint16_t other = cmd.a == 0 ? s.stopAllHotkeyVk : s.pauseHotkeyVk;
        if (vk == other) {
            svc.Toast(cmd.a == 0 ? L"That key already stops all flows" : L"That key already pauses Mask");
            return true;
        }
        (cmd.a == 0 ? s.pauseHotkeyVk : s.stopAllHotkeyVk) = vk;
        break;
    }
    case CmdKind::SettingsClearHotkey:
        if (cmd.a == 0) {
            // Pause stays protected: "clear" restores the default key instead of removing it.
            s.pauseHotkeyVk = s.stopAllHotkeyVk == mask::core::kVkDefaultPause ? s.pauseHotkeyVk : mask::core::kVkDefaultPause;
        } else if (cmd.a == 1) {
            s.stopAllHotkeyVk = 0U;
        } else {
            return true;
        }
        break;
    case CmdKind::SettingsSelectHardware: {
        const int idx = cmd.b >= 0 ? static_cast<int>(cmd.b) : static_cast<int>(std::lround(cmd.value));
        if (cmd.a == 0 && idx >= 0 && idx < mask::app::kMouseProfileCount) {
            wcscpy_s(s.mouseProfileId, mask::app::kMouseProfiles[idx].id);
        } else if (cmd.a == 1 && idx >= 0 && idx < mask::app::kKbProfileCount) {
            wcscpy_s(s.keyboardProfileId, mask::app::kKbProfiles[idx].id);
        } else if (cmd.a == 2 && idx >= 0 && idx < mask::app::kGamepadProfileCount) {
            wcscpy_s(s.gamepadProfileId, mask::app::kGamepadProfiles[idx].id);
        } else {
            return true;
        }
        break;
    }
    default:
        return false;
    }
    mask::settings::SanitizeSettings(s);
    svc.SettingsChanged();
    return true;
}

} // namespace mask::ui
