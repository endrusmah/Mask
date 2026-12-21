// Context inspector entry points: title, body dispatch by mode, and command routing.
// Mode renderers live in inspector_node.cpp / inspector_link.cpp / inspector_profile.cpp,
// shared layout helpers in inspector_layout.cpp, the Settings modal in settings_modal.cpp.

#include "inspector_internal.hpp"

#include <cstdio>

namespace mask::ui {

using namespace mask::graph;

std::wstring InspectorTitle(const UiFrame& frame) {
    switch (frame.inspectorMode) {
    case InspectorMode::Node: {
        if (frame.selectedNodes.size() > 1) {
            wchar_t buf[64];
            std::swprintf(buf, 64, L"NODE CONFIGURATION // %zu NODES", frame.selectedNodes.size());
            return buf;
        }
        if (!frame.selectedNodes.empty()) {
            return L"NODE CONFIGURATION // #" + NodeDisplayId(frame.selectedNodes.front());
        }
        break;
    }
    case InspectorMode::Link: {
        const GraphLink* l = frame.doc != nullptr ? frame.doc->FindLink(frame.selectedLink) : nullptr;
        if (l != nullptr) {
            return L"CONNECTION // NODE #" + NodeDisplayId(l->fromNode) + L" -> #" + NodeDisplayId(l->toNode);
        }
        break;
    }
    case InspectorMode::Profile:
    default:
        break;
    }
    wchar_t buf[48];
    std::swprintf(buf, 48, L"PROFILE // BANK %02d", frame.bankIndex + 1);
    return buf;
}

float RenderInspectorBody(ViewCtx& ctx, const D2D1_RECT_F& rect) {
    const UiFrame& fr = ctx.frame;
    insp::SharedUiState& shared = insp::Shared();
    shared.selection = fr.selectedNodes;
    shared.bankIndex = fr.bankIndex;

    const float top = rect.top - fr.inspectorScroll;
    insp::Flow f{ctx};
    f.clip = rect;
    f.left = rect.left + insp::kSidePad;
    f.right = rect.right - insp::kSidePad;
    f.y = top;
    if (f.right - f.left < 120.0f) {
        return 0.0f; // Collapsed / animating panel: nothing sensible fits
    }

    const GraphDocument* doc = fr.doc;
    bool drawn = false;
    if (doc != nullptr && fr.inspectorMode == InspectorMode::Node && !fr.selectedNodes.empty()) {
        if (fr.selectedNodes.size() > 1) {
            insp::RenderMultiNodeMode(f, fr.selectedNodes.size());
            drawn = true;
        } else if (const GraphNode* n = doc->FindNode(fr.selectedNodes.front())) {
            insp::RenderNodeMode(f, *doc, *n);
            drawn = true;
        }
    } else if (doc != nullptr && fr.inspectorMode == InspectorMode::Link) {
        if (const GraphLink* l = doc->FindLink(fr.selectedLink)) {
            insp::RenderLinkMode(f, *doc, *l);
            drawn = true;
        }
    }
    if (!drawn) {
        insp::RenderProfileMode(f, doc);
    }
    f.Space(insp::kSidePad);
    return f.y - top;
}

bool HandleInspectorCmd(EditorServices& svc, const Cmd& cmd, const std::wstring* text) {
    switch (cmd.kind) {
    case CmdKind::NodeParamSet:
    case CmdKind::NodeParamCapture:
    case CmdKind::NodePickColor:
    case CmdKind::NodeLockCenter:
    case CmdKind::NodeToggleDisabled:
    case CmdKind::NodeToggleCollapsed:
    case CmdKind::NodeRename:
    case CmdKind::NodeDelete:
    case CmdKind::NodeDuplicate:
    case CmdKind::NodeTrustCommand:
    case CmdKind::NodeBrowsePath:
        return insp::HandleNodeCmd(svc, cmd, text);
    case CmdKind::LinkSetFlow:
    case CmdKind::LinkSetDelay:
    case CmdKind::LinkSetJitter:
    case CmdKind::LinkSetCondition:
    case CmdKind::LinkSetConditionArg:
    case CmdKind::LinkCaptureKey:
    case CmdKind::LinkSetLabel:
    case CmdKind::LinkToggleMute:
    case CmdKind::LinkDelete:
        return insp::HandleLinkCmd(svc, cmd, text);
    case CmdKind::BankRename:
    case CmdKind::BankSetLayerName:
    case CmdKind::BankSetStartLayer:
    case CmdKind::BankSetReleasePolicy:
    case CmdKind::BankSetConcurrency:
    case CmdKind::BankSetPriority:
    case CmdKind::BankToggleAutoSwitch:
    case CmdKind::BankSetAutoSwitchExe:
    case CmdKind::BankClearGraph:
    case CmdKind::BankResetStarter:
        return insp::HandleBankCmd(svc, cmd, text);
    default:
        return false;
    }
}

} // namespace mask::ui
