// Command dispatch, EditorServices adapter, generic slider/text/key-capture handling,
// and Settings side-effect application for the Mask v3 monochrome UI.

#include "app/app.hpp"

#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace mask::app {

class App::ServicesAdapter final : public mask::ui::EditorServices {
public:
    ServicesAdapter(App& app, HWND hwnd) noexcept : app_(app), hwnd_(hwnd) {}

    mask::graph::GraphDocument& Doc() noexcept override { return app_.ActiveDoc(); }
    mask::settings::AppSettings& Settings() noexcept override { return app_.model_.settings; }
    void SettingsChanged() noexcept override { app_.HandleSettingsChanged(hwnd_); }
    void BeginKeyCapture(const mask::ui::Cmd& target) noexcept override { app_.BeginKeyCapture(hwnd_, target); }
    void BeginTextEdit(const mask::ui::Cmd& target, const std::wstring& initial, bool numeric) noexcept override {
        app_.BeginTextEdit(hwnd_, target, initial, numeric);
    }
    void StartEyedropper(mask::graph::NodeId node) noexcept override { app_.StartEyedropper(hwnd_, node); }
    void BrowseForPath(mask::graph::NodeId node, uint16_t paramIdx) noexcept override {
        app_.BrowsePathForNode(hwnd_, node, paramIdx);
    }
    void SelectNone() noexcept override {
        app_.selectedNodes_.clear();
        app_.selectedLink_ = mask::graph::kInvalidLink;
    }
    void SelectNode(mask::graph::NodeId id) noexcept override {
        app_.selectedNodes_.clear();
        if (id != mask::graph::kInvalidNode) {
            app_.selectedNodes_.push_back(id);
        }
        app_.selectedLink_ = mask::graph::kInvalidLink;
    }
    void Toast(const wchar_t* message) noexcept override { app_.ShowToast(hwnd_, message); }
    void RunSelfTest() noexcept override {
        app_.RunSelfTestInUi(hwnd_);
        app_.diagnosticsText_ = app_.model_.lastSelfTestOutput;
        app_.diagnosticsExpanded_ = true;
    }
    void RunBenchmark() noexcept override {
        app_.RunBenchmarkInUi(hwnd_);
        app_.diagnosticsText_ = app_.model_.lastBenchOutput;
        app_.diagnosticsExpanded_ = true;
    }
    void CopyText(const std::wstring& text) noexcept override { app_.CopyTextToClipboard(hwnd_, text); }
    void RefreshHardware() noexcept override { app_.StartOutputWorker(); }
    void RestartAsAdmin() noexcept override { app_.RestartAsAdministrator(hwnd_); }
    void OpenDataFolder() noexcept override { app_.OpenDataFolder(hwnd_); }
    void ResetAllSettings() noexcept override { app_.ResetAllSettingsWithConfirm(hwnd_); }
    void CloseSettings() noexcept override { app_.CloseSettings(hwnd_); }
    void SetSettingsTab(int tab) noexcept override {
        app_.settingsTab_ = std::clamp(tab, 0, 4);
        app_.settingsScroll_ = 0.0f;
    }
    void ToggleDiagnostics() noexcept override { app_.diagnosticsExpanded_ = !app_.diagnosticsExpanded_; }
    bool ConfirmTrustCommand(mask::graph::NodeId id) noexcept override {
        return app_.ConfirmTrustCommandNode(hwnd_, id);
    }

private:
    App& app_;
    HWND hwnd_;
};

namespace {

[[nodiscard]] std::wstring FormatTrimmedNumber(double v) {
    wchar_t buf[64]{};
    if (std::fabs(v - std::round(v)) < 1e-6) {
        swprintf_s(buf, L"%lld", static_cast<long long>(std::llround(v)));
    } else {
        swprintf_s(buf, L"%.3f", v);
        std::wstring s(buf);
        while (s.size() > 1U && s.back() == L'0') {
            s.pop_back();
        }
        if (!s.empty() && s.back() == L'.') {
            s.pop_back();
        }
        return s;
    }
    return buf;
}

} // namespace

void App::DispatchCmd(HWND hwnd, const mask::ui::Cmd& cmd, const std::wstring* text) noexcept {
    using mask::ui::CmdKind;

    // Dropdown selection re-dispatches the stored target command with chosen option value.
    if (cmd.kind == CmdKind::DropdownSelect) {
        const mask::ui::Cmd target = dropdown_.target;
        dropdown_.open = false;
        mask::ui::Cmd resolved = target;
        resolved.value = cmd.value;
        DispatchCmd(hwnd, resolved, nullptr);
        return;
    }

    // Any command closes an open menu, except the ones that belong to it.
    const mask::ui::Popover openBefore = shellState_.popover;
    if (cmd.kind != CmdKind::SettingsRefreshHardware) {
        shellState_.popover = mask::ui::Popover::None;
    }
    const auto togglePopover = [&](mask::ui::Popover p) {
        shellState_.popover = openBefore == p ? mask::ui::Popover::None : p;
    };

    // First try inspector & settings specialists.
    {
        ServicesAdapter svc(*this, hwnd);
        const uint64_t revBefore = ActiveDoc().Revision();
        if (mask::ui::HandleInspectorCmd(svc, cmd, text)) {
            if (ActiveDoc().Revision() != revBefore) {
                PruneSelectionToDoc();
                MarkGraphDirty();
            }
            if (cmd.kind == CmdKind::LoadTemplate || cmd.kind == CmdKind::BankResetStarter) {
                fitPending_ = true;
            }
            if (hwnd != nullptr && IsWindow(hwnd)) {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return;
        }
        if (mask::ui::HandleSettingsCmd(svc, cmd, text)) {
            if (hwnd != nullptr && IsWindow(hwnd)) {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return;
        }
    }

    switch (cmd.kind) {
        case CmdKind::ModalBackdrop:
            if (dropdown_.open) {
                dropdown_.open = false;
            } else if (openBefore == mask::ui::Popover::None && settingsOpen_) {
                CloseSettings(hwnd);
            }
            break;

        // ---- Top bar ----
        case CmdKind::OpenSettings:
            if (settingsOpen_) {
                CloseSettings(hwnd);
            } else {
                OpenSettings(hwnd, settingsTab_);
            }
            break;
        case CmdKind::OpenFileMenu:
            togglePopover(mask::ui::Popover::FileMenu);
            break;
        case CmdKind::StatusDetails:
            togglePopover(mask::ui::Popover::Status);
            break;
        case CmdKind::OpenShortcuts:
            togglePopover(mask::ui::Popover::Shortcuts);
            break;
        case CmdKind::ImportJson:
            ImportGraphFromDialog(hwnd);
            break;
        case CmdKind::ExportJson:
            ExportGraphFromDialog(hwnd);
            break;
        case CmdKind::SelectBank:
            SwitchToBank(hwnd, cmd.a);
            break;
        case CmdKind::RunToggle: {
            runActive_ = !runActive_;
            if (runActive_) {
                sharedState_.automationPaused.store(false, std::memory_order_release);
                sharedState_.safeStopReason.store(0U, std::memory_order_release);
                CompileAndPublishActiveGraph();
                ShowToast(hwnd, compileResult_.hasUntrustedCommands
                    ? L"Running. Imported commands stay blocked until you trust them"
                    : L"Running");
            } else {
                StopEverythingRunning();
                sharedState_.automationPaused.store(true, std::memory_order_release);
                CompileAndPublishActiveGraph();
                ShowToast(hwnd, L"Stopped");
            }
            UpdateTrayTooltip(hwnd);
            break;
        }
        case CmdKind::PauseToggle: {
            if (!runActive_) {
                runActive_ = true;
                sharedState_.automationPaused.store(false, std::memory_order_release);
                CompileAndPublishActiveGraph();
                ShowToast(hwnd, L"Running");
            } else {
                const bool paused = !sharedState_.automationPaused.load(std::memory_order_acquire);
                sharedState_.automationPaused.store(paused, std::memory_order_release);
                if (paused) {
                    StopEverythingRunning();
                    ShowToast(hwnd, L"Paused");
                } else {
                    sharedState_.safeStopReason.store(0U, std::memory_order_release);
                    ShowToast(hwnd, L"Resumed");
                }
            }
            UpdateTrayTooltip(hwnd);
            break;
        }
        case CmdKind::Panic:
            runActive_ = false;
            sharedState_.automationPaused.store(true, std::memory_order_release);
            StopEverythingRunning();
            CompileAndPublishActiveGraph();
            ShowToast(hwnd, L"All flows stopped");
            UpdateTrayTooltip(hwnd);
            break;
        case CmdKind::WindowMinimize:
            if (model_.settings.minimizeToTray) {
                HideToTray(hwnd);
            } else {
                ShowWindow(hwnd, SW_MINIMIZE);
            }
            return;
        case CmdKind::WindowMaximize:
            ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
            return;
        case CmdKind::WindowClose:
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return;

        // ---- Left palette ----
        case CmdKind::TogglePalette:
            shellState_.ToggleLeft();
            ActiveDoc().MutableView().leftCollapsed = shellState_.leftCollapsed;
            motion_.RequestFrames(0.35f);
            EnsureAnimTimer(hwnd);
            break;
        case CmdKind::PaletteFilterEdit:
            if (text != nullptr || cmd.a == 1) { // a = 1: the clear button
                shellState_.paletteFilter = text != nullptr ? *text : std::wstring();
                shellState_.paletteScroll = 0.0f;
            }
            break;
        case CmdKind::PaletteSectionToggle: {
            const int idx = std::clamp(cmd.a, 0, 3);
            shellState_.sectionOpen[idx] = !shellState_.sectionOpen[idx];
            break;
        }
        case CmdKind::PaletteRailCategory: {
            const int idx = std::clamp(cmd.a, 0, 3);
            if (shellState_.leftRail) {
                shellState_.ToggleLeft();
            }
            shellState_.paletteFilter.clear();
            shellState_.paletteJump = idx;
            shellState_.sectionOpen[idx] = true;
            ActiveDoc().MutableView().leftCollapsed = false;
            motion_.RequestFrames(0.35f);
            EnsureAnimTimer(hwnd);
            break;
        }
        case CmdKind::PaletteSpawn: {
            mask::graph::NodeId created = mask::graph::kInvalidNode;
            if (SpawnPaletteNodeAtCenter(canvasState_, ActiveDoc(),
                                         static_cast<mask::graph::NodeKind>(cmd.a),
                                         lastLayout_.canvasBody, created)) {
                selectedNodes_ = {created};
                selectedLink_ = mask::graph::kInvalidLink;
                MarkGraphDirty();
            }
            break;
        }
        case CmdKind::ToggleGridSnap:
            canvasState_.gridSnap = !canvasState_.gridSnap;
            shellState_.gridSnap  = canvasState_.gridSnap;
            ActiveDoc().MutableView().gridSnap = canvasState_.gridSnap;
            break;

        // ---- Canvas toolbar, zoom and context menu ----
        case CmdKind::ZoomIn:
        case CmdKind::ZoomOut:
        case CmdKind::ZoomReset: {
            const D2D1_RECT_F& b = lastLayout_.canvasBody;
            const float halfW = (b.right - b.left) * 0.5f;
            const float halfH = (b.bottom - b.top) * 0.5f;
            const float old = canvasState_.targetZoom;
            const float zoom = std::clamp(cmd.kind == CmdKind::ZoomReset ? 1.0f : old * (cmd.kind == CmdKind::ZoomIn ? 1.2f : 1.0f / 1.2f),
                                          mask::ui::metrics::kZoomMin, mask::ui::metrics::kZoomMax);
            canvasState_.targetCamX += halfW / old - halfW / zoom;
            canvasState_.targetCamY += halfH / old - halfH / zoom;
            canvasState_.targetZoom = zoom;
            motion_.RequestFrames(0.35f);
            EnsureAnimTimer(hwnd);
            break;
        }
        case CmdKind::QuickAddOpen: {
            const D2D1_RECT_F& b = lastLayout_.canvasBody;
            const float worldX = canvasState_.camX + (b.right - b.left) * 0.5f / canvasState_.zoom - mask::ui::metrics::kNodeWidth * 0.5f;
            const float worldY = canvasState_.camY + (b.bottom - b.top) * 0.4f / canvasState_.zoom;
            OpenQuickAdd(canvasState_, b.left + 8.0f, b.top + 8.0f, worldX, worldY);
            BeginTextEdit(hwnd, mask::ui::Cmd{CmdKind::QuickAddFilterEdit}, {}, false);
            break;
        }
        case CmdKind::EditCopy:
            CopySelectedNodes(hwnd);
            break;
        case CmdKind::EditDuplicate:
            DuplicateSelectedNodes(hwnd);
            break;
        case CmdKind::EditDelete:
            DeleteSelection(hwnd);
            break;
        case CmdKind::FitView:
            FitCanvasToView(canvasState_, ActiveDoc(), lastLayout_.canvasBody, false, selectedNodes_);
            motion_.RequestFrames(0.35f);
            EnsureAnimTimer(hwnd);
            break;
        case CmdKind::AutoLayout:
            ActiveDoc().AutoLayout();
            MarkGraphDirty();
            FitCanvasToView(canvasState_, ActiveDoc(), lastLayout_.canvasBody, false, selectedNodes_);
            motion_.RequestFrames(0.35f);
            EnsureAnimTimer(hwnd);
            break;
        case CmdKind::Undo:
            if (ActiveDoc().Undo()) {
                PruneSelectionToDoc();
                MarkGraphDirty();
            }
            break;
        case CmdKind::Redo:
            if (ActiveDoc().Redo()) {
                PruneSelectionToDoc();
                MarkGraphDirty();
            }
            break;
        case CmdKind::ZenMode:
            shellState_.ToggleZen();
            ActiveDoc().MutableView().leftCollapsed  = shellState_.leftCollapsed;
            ActiveDoc().MutableView().rightCollapsed = shellState_.rightCollapsed;
            motion_.RequestFrames(0.35f);
            EnsureAnimTimer(hwnd);
            break;

        // ---- Right inspector frame ----
        case CmdKind::ToggleInspector:
            shellState_.ToggleRight();
            ActiveDoc().MutableView().rightCollapsed = shellState_.rightCollapsed;
            motion_.RequestFrames(0.35f);
            EnsureAnimTimer(hwnd);
            break;

        // ---- Quick-Add popover ----
        case CmdKind::QuickAddFilterEdit:
            if (text != nullptr) {
                QuickAddFilterChanged(canvasState_, *text);
            }
            break;
        case CmdKind::QuickAddSelect: {
            mask::graph::NodeId created = mask::graph::kInvalidNode;
            if (QuickAddPick(canvasState_, ActiveDoc(),
                             static_cast<mask::graph::NodeKind>(cmd.a), created)) {
                selectedNodes_ = {created};
                selectedLink_ = mask::graph::kInvalidLink;
                MarkGraphDirty();
            }
            CancelTextEdit(hwnd);
            break;
        }
        case CmdKind::QuickAddClose:
            CloseQuickAdd(canvasState_);
            CancelTextEdit(hwnd);
            break;

        default:
            break;
    }

    if (hwnd != nullptr && IsWindow(hwnd)) {
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void App::ApplySliderValueFromCursor(HWND hwnd, float dipX) noexcept {
    if (!sliderDragging_) {
        return;
    }
    const float w = (std::max)(1.0f, activeSliderRect_.right - activeSliderRect_.left);
    const double t = std::clamp(static_cast<double>(dipX - activeSliderRect_.left) / static_cast<double>(w), 0.0, 1.0);

    double val = activeSliderMin_;
    if (activeSliderLog_) {
        const double lo = (activeSliderMin_ > 0.0) ? activeSliderMin_ : 0.01;
        const double hi = (std::max)(lo * 1.01, activeSliderMax_);
        val = (t <= 0.0 && activeSliderMin_ <= 0.0)
            ? 0.0
            : lo * std::pow(hi / lo, t);
    } else {
        val = activeSliderMin_ + (activeSliderMax_ - activeSliderMin_) * t;
    }
    if (activeSliderStep_ > 0.0) {
        val = std::round(val / activeSliderStep_) * activeSliderStep_;
    }
    val = std::clamp(val, activeSliderMin_, activeSliderMax_);

    mask::ui::Cmd c = activeSliderCmd_;
    c.value = val;
    DispatchCmd(hwnd, c, nullptr);
}

std::wstring App::InitialTextForCmd(const mask::ui::Cmd& cmd) const {
    using mask::ui::CmdKind;
    const auto& doc = ActiveDoc();
    switch (cmd.kind) {
        case CmdKind::PaletteFilterEdit:
            return shellState_.paletteFilter;
        case CmdKind::QuickAddFilterEdit:
            return canvasState_.quickAdd.filter;
        case CmdKind::NodeRename:
            if (const auto* n = doc.FindNode(static_cast<mask::graph::NodeId>((std::max)(0, cmd.a)))) {
                return mask::rules::Utf8ToWide(n->name);
            }
            return {};
        case CmdKind::NodeParamSet: {
            const auto* n = doc.FindNode(static_cast<mask::graph::NodeId>((std::max)(0, cmd.a)));
            if (n == nullptr || cmd.b < 0) {
                return {};
            }
            const auto& desc = mask::graph::Describe(n->kind);
            const auto idx = static_cast<uint16_t>(cmd.b);
            if (idx >= desc.paramCount) {
                return {};
            }
            const auto type = desc.params[idx].type;
            if (type == mask::graph::ParamType::Color) {
                wchar_t hex[16]{};
                swprintf_s(hex, L"#%06X", static_cast<unsigned>(std::lround(mask::graph::ParamNum(*n, idx))) & 0xFFFFFFU);
                return hex;
            }
            if (type == mask::graph::ParamType::Text || type == mask::graph::ParamType::Path ||
                type == mask::graph::ParamType::Device) {
                return mask::rules::Utf8ToWide(mask::graph::ParamText(*n, idx));
            }
            return FormatTrimmedNumber(mask::graph::ParamNum(*n, idx));
        }
        case CmdKind::LinkSetDelay:
            if (const auto* l = doc.FindLink(static_cast<mask::graph::LinkId>((std::max)(0, cmd.a)))) {
                return FormatTrimmedNumber(l->delayMs);
            }
            return {};
        case CmdKind::LinkSetJitter:
            if (const auto* l = doc.FindLink(static_cast<mask::graph::LinkId>((std::max)(0, cmd.a)))) {
                return std::to_wstring(l->delayJitterPct);
            }
            return {};
        case CmdKind::LinkSetConditionArg:
            if (const auto* l = doc.FindLink(static_cast<mask::graph::LinkId>((std::max)(0, cmd.a)))) {
                return std::to_wstring(l->condArg);
            }
            return {};
        case CmdKind::LinkSetLabel:
            if (const auto* l = doc.FindLink(static_cast<mask::graph::LinkId>((std::max)(0, cmd.a)))) {
                return mask::rules::Utf8ToWide(l->label);
            }
            return {};
        case CmdKind::BankRename:
            return mask::rules::Utf8ToWide(doc.Data().bank.name);
        case CmdKind::BankSetLayerName:
            if (cmd.a >= 0 && cmd.a < static_cast<int>(mask::graph::kLayerCount)) {
                return mask::rules::Utf8ToWide(doc.Data().bank.layerNames[static_cast<size_t>(cmd.a)]);
            }
            return {};
        case CmdKind::BankSetAutoSwitchExe:
            return mask::rules::Utf8ToWide(doc.Data().bank.autoSwitchExe);
        case CmdKind::SettingsSetUiScale:
            return std::to_wstring(model_.settings.uiScalePct);
        case CmdKind::SettingsSetValue:
            if (static_cast<mask::ui::SettingsField>(cmd.a) == mask::ui::SettingsField::WatchdogTimeoutMs) {
                return std::to_wstring(model_.settings.watchdogTimeoutMs);
            }
            if (static_cast<mask::ui::SettingsField>(cmd.a) == mask::ui::SettingsField::AutosaveDelayMs) {
                return std::to_wstring(model_.settings.autosaveDelayMs);
            }
            if (static_cast<mask::ui::SettingsField>(cmd.a) == mask::ui::SettingsField::FrameSafeHoldMs) {
                return std::to_wstring(model_.settings.frameSafeHoldMs);
            }
            if (static_cast<mask::ui::SettingsField>(cmd.a) == mask::ui::SettingsField::FrameSafeGapMs) {
                return std::to_wstring(model_.settings.frameSafeGapMs);
            }
            return {};
        default:
            return {};
    }
}

void App::BeginTextEdit(HWND hwnd, const mask::ui::Cmd& target, const std::wstring& initial, bool numeric) noexcept {
    CancelKeyCapture(hwnd);
    dropdown_.open      = false;
    textEdit_.active    = true;
    textEdit_.target    = target;
    textEdit_.numeric   = numeric;
    textEdit_.buffer    = initial;
    textEdit_.caret     = initial.size();
    textEdit_.selectAll = !initial.empty();
    UpdateTriggerSuppression();
    motion_.RequestFrames(0.15f);
    EnsureAnimTimer(hwnd);
    if (hwnd != nullptr && IsWindow(hwnd)) {
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void App::CommitTextEdit(HWND hwnd) noexcept {
    if (!textEdit_.active) {
        return;
    }
    const mask::ui::Cmd target = textEdit_.target;
    const std::wstring value   = textEdit_.buffer;
    textEdit_.active    = false;
    textEdit_.target    = {};
    textEdit_.selectAll = false;
    UpdateTriggerSuppression();
    DispatchCmd(hwnd, target, &value);
}

void App::CancelTextEdit(HWND hwnd) noexcept {
    if (!textEdit_.active) {
        return;
    }
    textEdit_.active    = false;
    textEdit_.target    = {};
    textEdit_.buffer.clear();
    textEdit_.caret     = 0U;
    textEdit_.selectAll = false;
    UpdateTriggerSuppression();
    if (hwnd != nullptr && IsWindow(hwnd)) {
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void App::BeginKeyCapture(HWND hwnd, const mask::ui::Cmd& target) noexcept {
    CancelTextEdit(hwnd);
    dropdown_.open  = false;
    captureTarget_  = target;
    captureArmTick_ = GetTickCount64();
    if (hwnd != nullptr && IsWindow(hwnd)) {
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void App::CancelKeyCapture(HWND hwnd) noexcept {
    if (captureTarget_.IsNone()) {
        return;
    }
    captureTarget_ = {};
    if (hwnd != nullptr && IsWindow(hwnd)) {
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void App::CompleteKeyCapture(HWND hwnd, uint16_t vk) noexcept {
    if (captureTarget_.IsNone()) {
        return;
    }
    mask::ui::Cmd c = captureTarget_;
    c.value = static_cast<double>(vk);
    captureTarget_ = {};
    DispatchCmd(hwnd, c, nullptr);
}

void App::PasteIntoTextEdit() noexcept {
    if (!textEdit_.active) {
        return;
    }
    const std::wstring clip = ReadTextFromClipboard();
    if (clip.empty()) {
        return;
    }
    std::wstring clean;
    clean.reserve((std::min<size_t>)(clip.size(), 120U));
    for (wchar_t ch : clip) {
        if (ch == L'\r' || ch == L'\n') {
            break;
        }
        if (ch < 32 || ch == 127) {
            continue;
        }
        if (textEdit_.numeric && !((ch >= L'0' && ch <= L'9') || ch == L'.' || ch == L'-')) {
            continue;
        }
        clean.push_back(ch);
        if (clean.size() >= 120U) {
            break;
        }
    }
    if (clean.empty()) {
        return;
    }
    if (textEdit_.selectAll) {
        textEdit_.buffer    = clean;
        textEdit_.caret     = textEdit_.buffer.size();
        textEdit_.selectAll = false;
    } else {
        const size_t pos = (std::min)(textEdit_.caret, textEdit_.buffer.size());
        textEdit_.buffer.insert(pos, clean);
        textEdit_.caret = pos + clean.size();
    }
    if (textEdit_.target.kind == mask::ui::CmdKind::PaletteFilterEdit) {
        shellState_.paletteFilter = textEdit_.buffer;
        shellState_.paletteScroll = 0.0f;
    } else if (textEdit_.target.kind == mask::ui::CmdKind::QuickAddFilterEdit) {
        QuickAddFilterChanged(canvasState_, textEdit_.buffer);
    }
}

void App::HandleSettingsChanged(HWND hwnd) noexcept {
    model_.ApplySettings();
    auto& transport = mask::hid::NativeHidTransport::Instance();
    if (const bool viaWindows = model_.settings.windowsInput != 0U; viaWindows != transport.WindowsInputOn()) {
        outputHub_.ReleaseAllNeutral();
        transport.SetWindowsInput(viaWindows);
    }
    (void)model_.SaveSettingsOnly();

    canvas_.SetUiScale(static_cast<float>(model_.settings.uiScalePct) / 100.0f);
    radialOverlay_.SetReducedMotion(model_.settings.reducedMotion);
    if (watchdog_) {
        watchdog_->SetTimeoutMs(model_.settings.watchdogTimeoutMs);
    }
    if (hwnd != nullptr && IsWindow(hwnd)) {
        ApplyWin11Chrome(hwnd);
        ApplyAlwaysOnTop(hwnd);
        if (model_.settings.minimizeToTray) {
            AddTrayIcon(hwnd);
        } else if (!hiddenToTray_) {
            RemoveTrayIcon(hwnd);
        }
        UpdateUiTimerCadence(hwnd);
        motion_.RequestFrames(0.15f);
        EnsureAnimTimer(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    UpdateTriggerSuppression();
}

void App::OpenSettings(HWND hwnd, int tab) noexcept {
    CancelTextEdit(hwnd);
    CancelKeyCapture(hwnd);
    dropdown_.open = false;
    settingsOpen_  = true;
    settingsTab_   = std::clamp(tab, 0, 4);
    settingsScroll_ = 0.0f;
    shellState_.popover = mask::ui::Popover::None;
    pendingResetSettingsConfirm_ = false;
    model_.RefreshDevicesAndMonitors(&remapEngine_);
    motion_.RequestFrames(0.15f);
    EnsureAnimTimer(hwnd);
}

void App::CloseSettings(HWND hwnd) noexcept {
    settingsOpen_ = false;
    pendingResetSettingsConfirm_ = false;
    CancelTextEdit(hwnd);
    CancelKeyCapture(hwnd);
    dropdown_.open = false;
    if (hwnd != nullptr && IsWindow(hwnd)) {
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void App::ResetAllSettingsWithConfirm(HWND hwnd) noexcept {
    if (!pendingResetSettingsConfirm_) {
        pendingResetSettingsConfirm_ = true;
        ShowToast(hwnd, L"Click \u201CReset all settings\u201D again to confirm");
        return;
    }
    pendingResetSettingsConfirm_ = false;
    mask::settings::AppSettings fresh{};
    mask::settings::SanitizeSettings(fresh);
    model_.settings = fresh;
    HandleSettingsChanged(hwnd);
    ShowToast(hwnd, L"Settings reset to defaults");
}

void App::OpenDataFolder(HWND hwnd) noexcept {
    const wchar_t* dir = (model_.dataDir[0] != L'\0') ? model_.dataDir : model_.fallbackDir;
    if (dir[0] != L'\0') {
        (void)CreateDirectoryW(dir, nullptr);
        (void)ShellExecuteW(hwnd, L"open", dir, nullptr, nullptr, SW_SHOWNORMAL);
    }
}

} // namespace mask::app
