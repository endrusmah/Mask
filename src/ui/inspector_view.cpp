// Context inspector + Settings modal.
// CONTRACT STUB (lead): the inspector specialist replaces this file (and may split it into
// inspector_node.cpp / inspector_link.cpp / inspector_profile.cpp / settings_modal.cpp).

#include "ui/inspector_view.hpp"

namespace mask::ui {

std::wstring InspectorTitle(const UiFrame& frame) {
    switch (frame.inspectorMode) {
    case InspectorMode::Node: return L"NODE CONFIGURATION // INSPECTOR";
    case InspectorMode::Link: return L"CONNECTION // INSPECTOR";
    default: return L"PROFILE // INSPECTOR";
    }
}

float RenderInspectorBody(ViewCtx&, const D2D1_RECT_F&) { return 0.0f; }
void RenderSettingsModal(ViewCtx&) {}
bool HandleInspectorCmd(EditorServices&, const Cmd&, const std::wstring*) { return false; }
bool HandleSettingsCmd(EditorServices&, const Cmd&, const std::wstring*) { return false; }

} // namespace mask::ui
