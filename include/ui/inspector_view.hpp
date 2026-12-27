#pragma once

// Context inspector content and the Settings modal (owner: inspector specialist).
//
// The workspace shell draws the inspector frame (header row, collapse rail, scroll clip and
// the pinned RUN STATE footer) and calls RenderInspectorBody for the content. All edits go
// through EditorServices so the App keeps ownership of the document, settings and side
// effects (recompile, autosave, eyedropper, file dialogs).

#include "ui/ui_kernel.hpp"
#include "ui/widgets.hpp"

#include <string>

namespace mask::graph {
class GraphDocument;
} // namespace mask::graph

namespace mask::settings {
struct AppSettings;
} // namespace mask::settings

namespace mask::ui {

/// Implemented by the App. Handlers call these instead of touching App internals.
class EditorServices {
public:
    virtual ~EditorServices() = default;

    [[nodiscard]] virtual mask::graph::GraphDocument& Doc() noexcept = 0;
    [[nodiscard]] virtual mask::settings::AppSettings& Settings() noexcept = 0;
    /// Persist settings and apply side effects (theme, topmost, run key, engine flags).
    virtual void SettingsChanged() noexcept = 0;

    virtual void BeginKeyCapture(const Cmd& target) noexcept = 0;
    virtual void BeginTextEdit(const Cmd& target, const std::wstring& initial, bool numeric) noexcept = 0;
    virtual void StartEyedropper(mask::graph::NodeId node) noexcept = 0;
    virtual void BrowseForPath(mask::graph::NodeId node, uint16_t paramIdx) noexcept = 0;

    virtual void SelectNone() noexcept = 0;
    virtual void SelectNode(mask::graph::NodeId id) noexcept = 0;
    virtual void Toast(const wchar_t* message) noexcept = 0;

    /// Runs `--self-test` / `--bench` inside the app; result text appears in diagnostics.
    virtual void RunSelfTest() noexcept = 0;
    virtual void RunBenchmark() noexcept = 0;
    virtual void CopyText(const std::wstring& text) noexcept = 0;
    virtual void RefreshHardware() noexcept = 0;
    virtual void RestartAsAdmin() noexcept = 0;
    virtual void OpenDataFolder() noexcept = 0;
    virtual void ResetAllSettings() noexcept = 0;
    virtual void CloseSettings() noexcept = 0;
    virtual void SetSettingsTab(int tab) noexcept = 0;
    virtual void ToggleDiagnostics() noexcept = 0;
    /// Shows the MessageBoxW trust confirmation for an imported command node.
    [[nodiscard]] virtual bool ConfirmTrustCommand(mask::graph::NodeId id) noexcept = 0;
};

/// Inspector header text for the current selection, e.g. L"NODE CONFIGURATION // #04",
/// L"CONNECTION // NODE #02 -> #05", L"PROFILE // BANK 01".
[[nodiscard]] std::wstring InspectorTitle(const UiFrame& frame);

/// Draws the inspector content into `rect` (already clipped), starting `frame.inspectorScroll`
/// DIPs down. Returns the total content height so the shell can clamp scrolling.
float RenderInspectorBody(ViewCtx& ctx, const D2D1_RECT_F& rect);

/// Draws the centered Settings modal over a dimmed backdrop when frame.settingsOpen.
/// Returns how far the current tab can scroll (0 = everything fits).
float RenderSettingsModal(ViewCtx& ctx);

/// Handles Node* / Link* / Bank* commands. Returns true when handled.
bool HandleInspectorCmd(EditorServices& svc, const Cmd& cmd, const std::wstring* text);
/// Handles Settings* commands. Returns true when handled.
bool HandleSettingsCmd(EditorServices& svc, const Cmd& cmd, const std::wstring* text);

/// Self-test for the inspector / settings command handlers and titles (no GPU needed).
[[nodiscard]] bool RunInspectorSelfTest() noexcept;

} // namespace mask::ui
