// Self-test for the inspector / settings command handlers and InspectorTitle (no GPU needed).

#include "inspector_internal.hpp"

#include "engine/rule_model.hpp"
#include "graph/graph_compiler.hpp"
#include "graph/graph_templates.hpp"
#include "persist/app_model.hpp"
#include "persist/app_settings.hpp"

#include <cmath>
#include <cwchar>

namespace mask::ui {

namespace {

using namespace mask::graph;

class FakeServices final : public EditorServices {
public:
    GraphDocument              doc{};
    mask::settings::AppSettings settings{};
    int                        settingsChanged{0};
    int                        captures{0};
    int                        toasts{0};
    int                        eyedroppers{0};
    bool                       trustAnswer{true};
    NodeId                     selected{kInvalidNode};

    GraphDocument& Doc() noexcept override { return doc; }
    mask::settings::AppSettings& Settings() noexcept override { return settings; }
    void SettingsChanged() noexcept override { ++settingsChanged; }
    void BeginKeyCapture(const Cmd&) noexcept override { ++captures; }
    void BeginTextEdit(const Cmd&, const std::wstring&, bool) noexcept override {}
    void StartEyedropper(NodeId) noexcept override { ++eyedroppers; }
    void BrowseForPath(NodeId, uint16_t) noexcept override {}
    void SelectNone() noexcept override { selected = kInvalidNode; }
    void SelectNode(NodeId id) noexcept override { selected = id; }
    void Toast(const wchar_t*) noexcept override { ++toasts; }
    void RunSelfTest() noexcept override {}
    void RunBenchmark() noexcept override {}
    void CopyText(const std::wstring&) noexcept override {}
    void RefreshHardware() noexcept override {}
    void RestartAsAdmin() noexcept override {}
    void OpenDataFolder() noexcept override {}
    void ResetAllSettings() noexcept override {}
    void CloseSettings() noexcept override {}
    void SetSettingsTab(int) noexcept override {}
    void ToggleDiagnostics() noexcept override {}
    bool ConfirmTrustCommand(NodeId) noexcept override { return trustAnswer; }
};

Cmd C(CmdKind k, int32_t a = -1, int32_t b = -1, double v = 0.0) { return Cmd{k, a, b, v}; }

bool Near(double a, double b) { return std::fabs(a - b) < 1e-9; }

bool RunChecks() {
    FakeServices svc;
    GraphDocument& doc = svc.doc;
    doc.Reset(GraphData{});
    const NodeId trig = doc.AddNode(NodeKind::MouseTrigger, 0, 0);
    const NodeId click = doc.AddNode(NodeKind::MouseClick, 300, 0);
    const auto ic = static_cast<int32_t>(click);

    // Slider drag on one param collapses into a single undo step.
    HandleInspectorCmd(svc, C(CmdKind::NodeParamSet, ic, p::MouseClick::HoldMs, 5.0), nullptr);
    HandleInspectorCmd(svc, C(CmdKind::NodeParamSet, ic, p::MouseClick::HoldMs, 6.0), nullptr);
    if (!Near(ParamNum(*doc.FindNode(click), p::MouseClick::HoldMs), 6.0)) return false;
    doc.Undo();
    if (!Near(ParamNum(*doc.FindNode(click), p::MouseClick::HoldMs), 18.0)) return false;

    // Typed number with unit, out of range clamps, garbage is rejected.
    const std::wstring t1 = L"2.5 ms";
    HandleInspectorCmd(svc, C(CmdKind::NodeParamSet, ic, p::MouseClick::HoldMs), &t1);
    if (!Near(ParamNum(*doc.FindNode(click), p::MouseClick::HoldMs), 2.5)) return false;
    const std::wstring t2 = L"99999";
    HandleInspectorCmd(svc, C(CmdKind::NodeParamSet, ic, p::MouseClick::HoldMs), &t2);
    if (!Near(ParamNum(*doc.FindNode(click), p::MouseClick::HoldMs), 1000.0)) return false;
    const std::wstring bad = L"abc";
    HandleInspectorCmd(svc, C(CmdKind::NodeParamSet, ic, p::MouseClick::HoldMs), &bad);
    if (!Near(ParamNum(*doc.FindNode(click), p::MouseClick::HoldMs), 1000.0) || svc.toasts == 0) return false;
    // Left end of a log slider with a zero minimum means zero.
    HandleInspectorCmd(svc, C(CmdKind::NodeParamSet, ic, p::MouseClick::HoldMs, insp::LogSliderMin(0.0, 0.01)), nullptr);
    if (!Near(ParamNum(*doc.FindNode(click), p::MouseClick::HoldMs), 0.0)) return false;

    // Enum: valid value applies, invalid is ignored.
    HandleInspectorCmd(svc, C(CmdKind::NodeParamSet, ic, p::MouseClick::Button, 2.0), nullptr);
    HandleInspectorCmd(svc, C(CmdKind::NodeParamSet, ic, p::MouseClick::Button, 3.0), nullptr);
    if (!Near(ParamNum(*doc.FindNode(click), p::MouseClick::Button), 2.0)) return false;

    // Key params: capture arms, result stores VK and code string.
    const NodeId key = doc.AddNode(NodeKind::Keystroke, 0, 200);
    HandleInspectorCmd(svc, C(CmdKind::NodeParamCapture, static_cast<int32_t>(key), p::Keystroke::Key), nullptr);
    if (svc.captures != 1) return false;
    HandleInspectorCmd(svc, C(CmdKind::NodeParamSet, static_cast<int32_t>(key), p::Keystroke::Key, 0x41), nullptr);
    {
        const GraphNode* n = doc.FindNode(key);
        if (!Near(n->params[p::Keystroke::Key].num, 65.0)) return false;
        if (mask::rules::CodeStringToVk(n->params[p::Keystroke::Key].text) != 0x41U) return false;
    }

    // Color hex text, bad hex rejected, lock center.
    const NodeId color = doc.AddNode(NodeKind::ColorMatch, 0, 400);
    const auto icol = static_cast<int32_t>(color);
    const std::wstring hex = L"#00ff80";
    HandleInspectorCmd(svc, C(CmdKind::NodeParamSet, icol, p::ColorMatch::TargetColor), &hex);
    if (static_cast<uint32_t>(ParamNum(*doc.FindNode(color), p::ColorMatch::TargetColor)) != 0x00FF80U) return false;
    const std::wstring badHex = L"#12";
    HandleInspectorCmd(svc, C(CmdKind::NodeParamSet, icol, p::ColorMatch::TargetColor), &badHex);
    if (static_cast<uint32_t>(ParamNum(*doc.FindNode(color), p::ColorMatch::TargetColor)) != 0x00FF80U) return false;
    HandleInspectorCmd(svc, C(CmdKind::NodeParamSet, icol, p::ColorMatch::Anchor, 1.0), nullptr);
    HandleInspectorCmd(svc, C(CmdKind::NodeLockCenter, icol), nullptr);
    if (!Near(ParamNum(*doc.FindNode(color), p::ColorMatch::Anchor), 0.0)) return false;
    HandleInspectorCmd(svc, C(CmdKind::NodePickColor, icol), nullptr);
    if (svc.eyedroppers != 1) return false;

    // Rename, disable, duplicate, delete.
    const std::wstring name = L"  Autoclicker  ";
    HandleInspectorCmd(svc, C(CmdKind::NodeRename, static_cast<int32_t>(trig)), &name);
    if (doc.FindNode(trig)->name != "Autoclicker") return false;
    HandleInspectorCmd(svc, C(CmdKind::NodeToggleDisabled, ic), nullptr);
    if (!doc.FindNode(click)->disabled) return false;
    const size_t before = doc.Data().nodes.size();
    HandleInspectorCmd(svc, C(CmdKind::NodeDuplicate, ic), nullptr);
    if (doc.Data().nodes.size() != before + 1 || svc.selected == kInvalidNode) return false;
    HandleInspectorCmd(svc, C(CmdKind::NodeDelete, static_cast<int32_t>(svc.selected)), nullptr);
    if (doc.Data().nodes.size() != before) return false;

    // Trust gate.
    const NodeId cmdNode = doc.AddNode(NodeKind::RunCommand, 0, 600);
    {
        GraphData d = doc.Data();
        for (GraphNode& n : d.nodes) {
            if (n.id == cmdNode) n.untrusted = true;
        }
        doc.Reset(d);
    }
    svc.trustAnswer = false;
    HandleInspectorCmd(svc, C(CmdKind::NodeTrustCommand, static_cast<int32_t>(cmdNode)), nullptr);
    if (!doc.FindNode(cmdNode)->untrusted) return false;
    svc.trustAnswer = true;
    HandleInspectorCmd(svc, C(CmdKind::NodeTrustCommand, static_cast<int32_t>(cmdNode)), nullptr);
    if (doc.FindNode(cmdNode)->untrusted) return false;

    // Links.
    const LinkId link = doc.Connect(trig, 0, click, 0);
    const auto il = static_cast<int32_t>(link);
    const std::wstring delay = L"12.5";
    HandleInspectorCmd(svc, C(CmdKind::LinkSetDelay, il), &delay);
    if (!Near(doc.FindLink(link)->delayMs, 12.5)) return false;
    HandleInspectorCmd(svc, C(CmdKind::LinkSetFlow, il, -1, 2.0), nullptr);
    if (doc.FindLink(link)->flow != FlowMode::CancelPrevious) return false;
    HandleInspectorCmd(svc, C(CmdKind::LinkSetJitter, il, -1, 11.0), nullptr);
    if (doc.FindLink(link)->delayJitterPct != 10U) return false;
    HandleInspectorCmd(svc, C(CmdKind::LinkSetCondition, il, -1, 3.0), nullptr);
    if (doc.FindLink(link)->condArg != 50) return false;
    const std::wstring pct = L"70 %";
    HandleInspectorCmd(svc, C(CmdKind::LinkSetConditionArg, il), &pct);
    if (doc.FindLink(link)->condArg != 70) return false;
    HandleInspectorCmd(svc, C(CmdKind::LinkSetCondition, il, -1, 2.0), nullptr);
    HandleInspectorCmd(svc, C(CmdKind::LinkSetConditionArg, il, -1, 0xA0), nullptr);
    if (doc.FindLink(link)->condArg != 0xA0 || doc.FindLink(link)->condText.empty()) return false;
    const std::wstring label = L"fast";
    HandleInspectorCmd(svc, C(CmdKind::LinkSetLabel, il), &label);
    HandleInspectorCmd(svc, C(CmdKind::LinkToggleMute, il), nullptr);
    if (doc.FindLink(link)->label != "fast" || !doc.FindLink(link)->muted) return false;
    HandleInspectorCmd(svc, C(CmdKind::LinkDelete, il), nullptr);
    if (doc.FindLink(link) != nullptr) return false;

    // Bank settings, clear (undoable) and reset to starter (undoable).
    const std::wstring bankName = L"Shooter";
    HandleInspectorCmd(svc, C(CmdKind::BankRename), &bankName);
    HandleInspectorCmd(svc, C(CmdKind::BankSetConcurrency, -1, -1, 2.0), nullptr);
    if (doc.Data().bank.name != "Shooter" || doc.Data().bank.concurrency != FlowConcurrency::Queue) return false;
    const size_t nodesBefore = doc.Data().nodes.size();
    HandleInspectorCmd(svc, C(CmdKind::BankClearGraph), nullptr);
    if (!doc.Data().nodes.empty()) return false;
    doc.Undo();
    if (doc.Data().nodes.size() != nodesBefore) return false;
    insp::Shared().bankIndex = 0;
    HandleInspectorCmd(svc, C(CmdKind::BankResetStarter), nullptr);
    {
        const GraphData starter = MakeStarterGraph(0);
        if (doc.Data().nodes.size() != starter.nodes.size() || doc.Data().links.size() != starter.links.size()) return false;
        if (doc.Data().bank.name != "Shooter") return false; // Profile settings are kept
    }
    doc.Undo();
    if (doc.Data().nodes.size() != nodesBefore) return false;

    // Ready-made flows: added below what is there, one undo step, and nothing left to fix.
    for (size_t i = 0; i < FlowTemplates().size(); ++i) {
        const GraphData t = MakeTemplateGraph(i);
        if (!CompileGraph(t, "selftest").diagnostics.empty()) return false;
        HandleInspectorCmd(svc, C(CmdKind::LoadTemplate, static_cast<int32_t>(i)), nullptr);
        if (doc.Data().nodes.size() != nodesBefore + t.nodes.size()) return false;
        doc.Undo();
        if (doc.Data().nodes.size() != nodesBefore) return false;
    }

    // Settings: clamping, snapping, protected hotkeys, presets.
    mask::settings::AppSettings& s = svc.settings;
    HandleSettingsCmd(svc, C(CmdKind::SettingsSetValue, static_cast<int32_t>(SettingsField::PollHz), -1, 600.0), nullptr);
    if (s.armedPollHz != 500U) return false;
    HandleSettingsCmd(svc, C(CmdKind::SettingsSetValue, static_cast<int32_t>(SettingsField::WatchdogTimeoutMs), -1, 99999.0), nullptr);
    if (s.watchdogTimeoutMs != 5000U) return false;
    const bool tray = s.minimizeToTray;
    HandleSettingsCmd(svc, C(CmdKind::SettingsToggle, static_cast<int32_t>(SettingsFlag::MinimizeToTray)), nullptr);
    if (s.minimizeToTray == tray) return false;
    HandleSettingsCmd(svc, C(CmdKind::SettingsToggle, static_cast<int32_t>(SettingsFlag::WindowsInput)), nullptr);
    if (s.windowsInput != 1U) return false;
    HandleSettingsCmd(svc, C(CmdKind::SettingsSetTheme, -1, -1, 1.0), nullptr);
    if (s.accentPreset != 1U) return false;
    const std::wstring scale = L"200";
    HandleSettingsCmd(svc, C(CmdKind::SettingsSetUiScale), &scale);
    if (s.uiScalePct != 125U) return false;
    HandleSettingsCmd(svc, C(CmdKind::SettingsCaptureHotkey, 1, -1, 0x1B), nullptr); // Esc is reserved
    if (s.stopAllHotkeyVk != 0U) return false;
    HandleSettingsCmd(svc, C(CmdKind::SettingsCaptureHotkey, 1, -1, 0x7A), nullptr);
    if (s.stopAllHotkeyVk != 0x7AU) return false;
    HandleSettingsCmd(svc, C(CmdKind::SettingsClearHotkey, 0), nullptr);
    if (s.pauseHotkeyVk != mask::core::kVkDefaultPause) return false;
    HandleSettingsCmd(svc, C(CmdKind::SettingsSelectHardware, 2, -1, 1.0), nullptr);
    if (std::wcscmp(s.gamepadProfileId, mask::app::kGamepadProfiles[1].id) != 0) return false;
    HandleSettingsCmd(svc, C(CmdKind::SettingsSetValue, static_cast<int32_t>(SettingsField::RegistrationMode), -1, 1.0), nullptr);
    HandleSettingsCmd(svc, C(CmdKind::SettingsSetValue, static_cast<int32_t>(SettingsField::FrameSafeHoldMs), -1, 900.0), nullptr);
    if (s.registrationMode != 1U || s.frameSafeHoldMs != 100U) return false;
    if (svc.settingsChanged < 9) return false;

    // Titles.
    UiFrame fr{};
    fr.doc = &doc;
    fr.bankIndex = 1;
    if (InspectorTitle(fr) != L"Profile settings") return false;
    fr.inspectorMode = InspectorMode::Node;
    fr.selectedNodes = {4};
    if (InspectorTitle(fr) != L"Node settings") return false;
    const LinkId l2 = doc.Connect(trig, 0, click, 0);
    fr.inspectorMode = InspectorMode::Link;
    fr.selectedLink = l2;
    if (InspectorTitle(fr) != L"Connection settings") return false;

    // Formatting helpers.
    if (insp::Thousands(1250.0, 0) != L"1,250" || insp::Thousands(1234567.5, 1) != L"1,234,567.5") return false;
    uint32_t rgb = 0;
    if (!insp::ParseHexColor(L"#f80", rgb) || rgb != 0xFF8800U) return false;
    return true;
}

} // namespace

bool RunInspectorSelfTest() noexcept {
    try {
        return RunChecks();
    } catch (...) {
        return false;
    }
}

} // namespace mask::ui
