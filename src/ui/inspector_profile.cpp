// Inspector: profile / bank mode (nothing selected) and the Bank* command handler.

#include "inspector_internal.hpp"

#include "graph/graph_templates.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <unordered_map>

namespace mask::ui::insp {

using namespace mask::graph;

void RenderProfileMode(Flow& f, const GraphDocument* doc) {
    ViewCtx& ctx = f.ctx;
    const MonoPalette& pal = ctx.pal;
    static const BankSettings kEmptyBank{};
    const BankSettings& bank = doc != nullptr ? doc->Data().bank : kEmptyBank;

    // ---- Profile ----
    Section(f, L"Profile");
    {
        const RowArea a = Row(f, L"Name");
        if (a.visible) {
            TextField(ctx, a.ctl, Widen(bank.name), L"Profile name", Cmd{CmdKind::BankRename, -1, -1, 0.0});
        }
    }
    ToggleRow(f, L"Switch to it when an app is in front", bank.autoSwitch, Cmd{CmdKind::BankToggleAutoSwitch, -1, -1, 0.0});
    if (bank.autoSwitch) {
        const RowArea a = Row(f, L"App");
        if (a.visible) {
            TextField(ctx, a.ctl, Widen(bank.autoSwitchExe), L"game.exe", Cmd{CmdKind::BankSetAutoSwitchExe, -1, -1, 0.0});
        }
    }

    // ---- Ready-made flows ----
    Section(f, L"Add a ready-made flow");
    {
        const auto templates = FlowTemplates();
        for (size_t i = 0; i < templates.size(); i += 2) {
            const D2D1_RECT_F r = f.Take(32.0f, 6.0f);
            if (!f.Visible(r)) {
                continue;
            }
            const float half = std::floor((r.right - r.left - 6.0f) * 0.5f);
            for (size_t k = i; k < std::min(i + 2, templates.size()); ++k) {
                const float x = k == i ? r.left : r.right - half;
                Button(ctx, D2D1::RectF(x, r.top, x + half, r.bottom), templates[k].name,
                       Cmd{CmdKind::LoadTemplate, static_cast<int32_t>(k)}, ButtonStyle::Outline, false, Icon::None,
                       templates[k].blurb);
            }
        }
    }

    // ---- Behavior ----
    Section(f, L"When a flow runs");
    {
        static const wchar_t* const kFull[] = {L"Finish the run", L"Stop right away"};
        static const wchar_t* const kShort[] = {L"Finish", L"Stop"};
        static const DropdownOption kOpts[] = {{L"Finish the run", 0.0}, {L"Stop right away", 1.0}};
        ChoiceSpec s{};
        s.labels = kFull;
        s.shortLabels = kShort;
        s.count = 2;
        s.current = static_cast<double>(bank.releasePolicy);
        s.options = kOpts;
        s.optionCount = 2;
        // The plain-English question is too long for the label column: give it its own line.
        LabelLine(f, L"When you let go of the trigger");
        const RowArea a = FullRow(f);
        if (a.visible) {
            const bool full = SegmentsFit(ctx.canvas, kFull, 2, f.Width());
            Segmented(ctx, a.ctl, full ? kFull : kShort, nullptr, 2, s.current, Cmd{CmdKind::BankSetReleasePolicy, -1, -1, 0.0});
        }
    }
    {
        static const wchar_t* const kL[] = {L"Ignore", L"Restart", L"Queue", L"Overlap"};
        static const DropdownOption kOpts[] = {
            {L"Ignore new triggers", 0.0}, {L"Restart the flow", 1.0}, {L"Queue another run", 2.0}, {L"Run in parallel", 3.0}};
        ChoiceSpec s{};
        s.labels = kL;
        s.count = 4;
        s.current = static_cast<double>(bank.concurrency);
        s.options = kOpts;
        s.optionCount = 4;
        ChoiceRow(f, L"Triggered again", s, Cmd{CmdKind::BankSetConcurrency, -1, -1, 0.0});
    }
    {
        static const wchar_t* const kL[] = {L"Low", L"Normal", L"High", L"Highest"};
        static const DropdownOption kOpts[] = {{L"Low", 0.0}, {L"Normal", 1.0}, {L"High", 2.0}, {L"Highest", 3.0}};
        ChoiceSpec s{};
        s.labels = kL;
        s.count = 4;
        s.current = static_cast<double>(bank.priority);
        s.options = kOpts;
        s.optionCount = 4;
        ChoiceRow(f, L"Priority", s, Cmd{CmdKind::BankSetPriority, -1, -1, 0.0});
    }

    // ---- Layers (most people never need them: closed by default) ----
    f.Space(10.0f);
    {
        const D2D1_RECT_F r = f.Take(30.0f, 2.0f);
        if (f.Visible(r)) {
            Divider(ctx, D2D1::RectF(f.left - kSidePad, r.top, f.right + kSidePad, r.top + 1.0f));
            const D2D1_RECT_F head = D2D1::RectF(r.left, r.top + 4.0f, r.right, r.bottom);
            const Cmd cmd{CmdKind::InspectorSectionToggle};
            const uint32_t ink = ctx.frame.IsHovered(cmd) ? pal.inkPrimary : pal.inkSecondary;
            ctx.canvas.TextEx(L"Layers", GpuCanvas::UiFont::Header, head, pal.inkPrimary);
            const float cy = (head.top + head.bottom) * 0.5f;
            DrawIcon(ctx.canvas, Shared().layersOpen ? Icon::ChevronDown : Icon::ChevronRight,
                     D2D1::RectF(head.right - 12.0f, cy - 5.0f, head.right - 2.0f, cy + 5.0f), ink);
            ctx.hits.PushClick(head, cmd, HitCursor::Hand, L"Layers let the same trigger do different things.\nSwitch between them with a Switch layer node.");
        }
    }
    if (Shared().layersOpen) {
        for (int i = 0; i < static_cast<int>(kLayerCount); ++i) {
            wchar_t label[16];
            std::swprintf(label, 16, L"Layer %d", i);
            const RowArea a = Row(f, label);
            if (a.visible) {
                TextField(ctx, a.ctl, Widen(bank.layerNames[static_cast<size_t>(i)]), L"Layer name",
                          Cmd{CmdKind::BankSetLayerName, i, -1, 0.0});
            }
        }
        {
            static const wchar_t* const kL[] = {L"0", L"1", L"2", L"3"};
            static const double kV[] = {0.0, 1.0, 2.0, 3.0};
            const RowArea a = Row(f, L"Start on layer");
            if (a.visible) {
                Segmented(ctx, a.ctl, kL, kV, 4, static_cast<double>(bank.startLayer), Cmd{CmdKind::BankSetStartLayer, -1, -1, 0.0});
            }
        }
    }

    f.Space(14.0f);
    {
        const D2D1_RECT_F d = f.Take(1.0f, 10.0f);
        if (f.Visible(d)) {
            Divider(ctx, d);
        }
    }
    {
        const D2D1_RECT_F b = f.Take(kRowH);
        if (f.Visible(b)) {
            Button(ctx, CenterCtl(b), L"Start over with the example", Cmd{CmdKind::BankResetStarter, -1, -1, 0.0}, ButtonStyle::Outline,
                   false, Icon::Undo);
        }
    }
    {
        const D2D1_RECT_F b = f.Take(kRowH);
        if (f.Visible(b)) {
            Button(ctx, CenterCtl(b), L"Remove all nodes", Cmd{CmdKind::BankClearGraph, -1, -1, 0.0}, ButtonStyle::Hazard, false,
                   Icon::Trash);
        }
    }
    const D2D1_RECT_F hint = f.Take(16.0f, 0.0f);
    if (f.Visible(hint)) {
        ctx.canvas.TextEx(L"You can undo both with Ctrl + Z.", GpuCanvas::UiFont::Small, hint, pal.inkMuted);
    }
}

// =====================================================================================
//  Commands
// =====================================================================================

namespace {

std::string Clean(const std::wstring& w, size_t maxChars) {
    std::wstring s = w;
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t')) {
        s.pop_back();
    }
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t')) {
        s.erase(0, 1);
    }
    if (s.size() > maxChars) {
        s.resize(maxChars);
    }
    return Narrow(s);
}

/// Adds every node and link of `starter` as one undo step; `replace` removes the current ones first.
void AddGraph(GraphDocument& doc, const GraphData& starter, bool replace) {
    doc.BeginGroup();
    float dx = 0.0f;
    float dy = 0.0f;
    std::vector<NodeId> all;
    all.reserve(doc.Data().nodes.size());
    for (const GraphNode& n : doc.Data().nodes) {
        all.push_back(n.id);
    }
    if (replace) {
        if (!all.empty()) {
            doc.DeleteNodes(all);
        }
    } else if (!all.empty()) {
        // Below everything that is already there, aligned with its left edge.
        dx = doc.Data().nodes.front().x;
        dy = doc.Data().nodes.front().y;
        for (const GraphNode& n : doc.Data().nodes) {
            dx = std::min(dx, n.x);
            dy = std::max(dy, n.y + NodeCardHeight(n));
        }
        dy += 60.0f;
    }
    std::unordered_map<NodeId, NodeId> remap;
    for (const GraphNode& src : starter.nodes) {
        const NodeId nid = doc.AddNode(src.kind, src.x + dx, src.y + dy);
        if (nid == kInvalidNode) {
            continue;
        }
        remap[src.id] = nid;
        for (uint16_t i = 0; i < static_cast<uint16_t>(src.params.size()); ++i) {
            const GraphNode* cur = doc.FindNode(nid);
            if (cur != nullptr && (i >= cur->params.size() || !(cur->params[i] == src.params[i]))) {
                doc.SetParam(nid, i, src.params[i], false);
            }
        }
        if (!src.name.empty()) {
            doc.RenameNode(nid, src.name);
        }
        if (src.disabled) {
            doc.SetNodeDisabled(nid, true);
        }
        if (src.collapsed) {
            doc.SetNodeCollapsed(nid, true);
        }
    }
    for (const GraphLink& l : starter.links) {
        const auto f = remap.find(l.fromNode);
        const auto t = remap.find(l.toNode);
        if (f == remap.end() || t == remap.end()) {
            continue;
        }
        const LinkId nl = doc.Connect(f->second, l.fromPort, t->second, l.toPort);
        if (nl == kInvalidLink) {
            continue;
        }
        GraphLink copy = l;
        copy.id = nl;
        copy.fromNode = f->second;
        copy.toNode = t->second;
        if (const GraphLink* made = doc.FindLink(nl); made != nullptr && !(*made == copy)) {
            doc.UpdateLink(copy, false);
        }
    }
    doc.EndGroup();
}

} // namespace

bool HandleBankCmd(EditorServices& svc, const Cmd& cmd, const std::wstring* text) {
    GraphDocument& doc = svc.Doc();
    BankSettings b = doc.Data().bank;
    switch (cmd.kind) {
    case CmdKind::BankRename: {
        if (text == nullptr) {
            return true;
        }
        std::string name = Clean(*text, 32);
        if (name.empty()) {
            svc.Toast(L"The profile needs a name");
            return true;
        }
        b.name = std::move(name);
        break;
    }
    case CmdKind::BankSetLayerName:
        if (text == nullptr || cmd.a < 0 || cmd.a >= static_cast<int32_t>(kLayerCount)) {
            return true;
        }
        b.layerNames[static_cast<size_t>(cmd.a)] = Clean(*text, 16);
        break;
    case CmdKind::BankSetStartLayer:
        b.startLayer = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(cmd.value)), 0,
                                                       static_cast<int>(kLayerCount) - 1));
        break;
    case CmdKind::BankSetReleasePolicy:
        b.releasePolicy = static_cast<ReleasePolicy>(std::clamp(static_cast<int>(std::lround(cmd.value)), 0, 1));
        break;
    case CmdKind::BankSetConcurrency:
        b.concurrency = static_cast<FlowConcurrency>(std::clamp(static_cast<int>(std::lround(cmd.value)), 0, 3));
        break;
    case CmdKind::BankSetPriority:
        b.priority = static_cast<FlowPriority>(std::clamp(static_cast<int>(std::lround(cmd.value)), 0, 3));
        break;
    case CmdKind::BankToggleAutoSwitch:
        b.autoSwitch = !b.autoSwitch;
        break;
    case CmdKind::BankSetAutoSwitchExe:
        if (text == nullptr) {
            return true;
        }
        b.autoSwitchExe = Clean(*text, 260);
        break;
    case CmdKind::BankClearGraph: {
        if (doc.Data().nodes.empty()) {
            return true;
        }
        std::vector<NodeId> all;
        for (const GraphNode& n : doc.Data().nodes) {
            all.push_back(n.id);
        }
        doc.BeginGroup();
        doc.DeleteNodes(all);
        if (!doc.Data().links.empty()) {
            std::vector<LinkId> links;
            for (const GraphLink& l : doc.Data().links) {
                links.push_back(l.id);
            }
            doc.DeleteLinks(links);
        }
        doc.EndGroup();
        svc.SelectNone();
        svc.Toast(L"All nodes removed. Ctrl + Z brings them back.");
        return true;
    }
    case CmdKind::InspectorSectionToggle:
        Shared().layersOpen = !Shared().layersOpen;
        return true;
    case CmdKind::LoadTemplate: {
        AddGraph(doc, MakeTemplateGraph(static_cast<size_t>(std::max(0, cmd.a))), false);
        svc.SelectNone();
        svc.Toast(L"Flow added. Press Run to try it.");
        return true;
    }
    case CmdKind::BankResetStarter: {
        const int bank = std::clamp(Shared().bankIndex, 0, static_cast<int>(kBankCount) - 1);
        AddGraph(doc, MakeStarterGraph(static_cast<size_t>(bank)), true);
        svc.SelectNone();
        svc.Toast(L"Back to the example. Ctrl + Z undoes it.");
        return true;
    }
    default:
        return false;
    }
    if (!(b == doc.Data().bank)) {
        doc.SetBankSettings(b, false);
    }
    return true;
}

} // namespace mask::ui::insp
