// Inspector: profile / bank mode (nothing selected) and the Bank* command handler.

#include "inspector_internal.hpp"

#include "graph/graph_compiler.hpp"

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
    Section(f, L"PROFILE");
    {
        const RowArea a = Row(f, L"Profile name");
        if (a.visible) {
            TextField(ctx, a.ctl, Widen(bank.name), L"Bank name", Cmd{CmdKind::BankRename, -1, -1, 0.0});
        }
    }

    // ---- Layers ----
    Section(f, L"LAYERS");
    for (int i = 0; i < static_cast<int>(kLayerCount); ++i) {
        wchar_t label[16];
        std::swprintf(label, 16, L"Layer L%d", i);
        const RowArea a = Row(f, label);
        if (a.visible) {
            TextField(ctx, a.ctl, Widen(bank.layerNames[static_cast<size_t>(i)]), L"Layer name",
                      Cmd{CmdKind::BankSetLayerName, i, -1, 0.0});
        }
    }
    {
        static const wchar_t* const kL[] = {L"L0", L"L1", L"L2", L"L3"};
        static const double kV[] = {0.0, 1.0, 2.0, 3.0};
        const RowArea a = Row(f, L"Start on layer");
        if (a.visible) {
            Segmented(ctx, a.ctl, kL, kV, 4, static_cast<double>(bank.startLayer), Cmd{CmdKind::BankSetStartLayer, -1, -1, 0.0});
        }
    }

    // ---- Behavior ----
    Section(f, L"BEHAVIOR");
    {
        static const wchar_t* const kFull[] = {L"FINISH RUN", L"STOP IMMEDIATELY"};
        static const wchar_t* const kShort[] = {L"FINISH RUN", L"STOP NOW"};
        static const DropdownOption kOpts[] = {{L"Finish run", 0.0}, {L"Stop immediately", 1.0}};
        ChoiceSpec s{};
        s.labels = kFull;
        s.shortLabels = kShort;
        s.count = 2;
        s.current = static_cast<double>(bank.releasePolicy);
        s.options = kOpts;
        s.optionCount = 2;
        // The plain-English question is too long for the label column: give it its own line.
        LabelLine(f, L"When the trigger is released");
        const RowArea a = FullRow(f);
        if (a.visible) {
            const bool full = SegmentsFit(ctx.canvas, kFull, 2, f.Width());
            Segmented(ctx, a.ctl, full ? kFull : kShort, nullptr, 2, s.current, Cmd{CmdKind::BankSetReleasePolicy, -1, -1, 0.0});
        }
    }
    {
        static const wchar_t* const kL[] = {L"IGNORE", L"RESTART", L"QUEUE", L"PARALLEL"};
        static const DropdownOption kOpts[] = {
            {L"Ignore new triggers", 0.0}, {L"Restart the flow", 1.0}, {L"Queue another run", 2.0}, {L"Run in parallel", 3.0}};
        ChoiceSpec s{};
        s.labels = kL;
        s.count = 4;
        s.current = static_cast<double>(bank.concurrency);
        s.options = kOpts;
        s.optionCount = 4;
        ChoiceRow(f, L"If re-triggered", s, Cmd{CmdKind::BankSetConcurrency, -1, -1, 0.0});
    }
    {
        static const wchar_t* const kL[] = {L"LOW", L"NORMAL", L"HIGH", L"REALTIME"};
        static const DropdownOption kOpts[] = {{L"Low", 0.0}, {L"Normal", 1.0}, {L"High", 2.0}, {L"Realtime", 3.0}};
        ChoiceSpec s{};
        s.labels = kL;
        s.count = 4;
        s.current = static_cast<double>(bank.priority);
        s.options = kOpts;
        s.optionCount = 4;
        ChoiceRow(f, L"Priority", s, Cmd{CmdKind::BankSetPriority, -1, -1, 0.0});
    }

    // ---- Auto-activate ----
    Section(f, L"AUTO-ACTIVATE");
    ToggleRow(f, L"Activate when an app is focused", bank.autoSwitch, Cmd{CmdKind::BankToggleAutoSwitch, -1, -1, 0.0});
    if (bank.autoSwitch) {
        const RowArea a = Row(f, L"App");
        if (a.visible) {
            TextField(ctx, a.ctl, Widen(bank.autoSwitchExe), L"game.exe", Cmd{CmdKind::BankSetAutoSwitchExe, -1, -1, 0.0});
        }
    }

    // ---- Graph stats ----
    Section(f, L"GRAPH");
    size_t nodes = 0;
    size_t links = 0;
    size_t triggers = 0;
    size_t untrusted = 0;
    if (doc != nullptr) {
        nodes = doc->Data().nodes.size();
        links = doc->Data().links.size();
        for (const GraphNode& n : doc->Data().nodes) {
            if ((Describe(n.kind).flags & kNodeIsTrigger) != 0U) {
                ++triggers;
            }
            if (n.untrusted) {
                ++untrusted;
            }
        }
    }
    const GraphCompileResult* cr = ctx.frame.compile;
    const size_t flows = cr != nullptr ? static_cast<size_t>(cr->flowCount) : triggers;
    ValueRow(f, L"Nodes", Thousands(static_cast<double>(nodes), 0));
    ValueRow(f, L"Links", Thousands(static_cast<double>(links), 0));
    ValueRow(f, L"Flows", Thousands(static_cast<double>(flows), 0));
    if (cr != nullptr && !cr->diagnostics.empty()) {
        size_t warn = 0;
        for (const GraphDiagnostic& d : cr->diagnostics) {
            warn += d.severity != DiagSeverity::Info ? 1U : 0U;
        }
        if (warn > 0) {
            ValueRow(f, L"Warnings", Thousands(static_cast<double>(warn), 0));
        }
    }
    if (untrusted > 0) {
        ValueRow(f, L"Untrusted", Thousands(static_cast<double>(untrusted), 0));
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
            Button(ctx, CenterCtl(b), L"RESET TO STARTER", Cmd{CmdKind::BankResetStarter, -1, -1, 0.0}, ButtonStyle::Outline,
                   false, Icon::Undo);
        }
    }
    {
        const D2D1_RECT_F b = f.Take(kRowH);
        if (f.Visible(b)) {
            Button(ctx, CenterCtl(b), L"CLEAR GRAPH", Cmd{CmdKind::BankClearGraph, -1, -1, 0.0}, ButtonStyle::Hazard, false,
                   Icon::Trash);
        }
    }
    const D2D1_RECT_F hint = f.Take(16.0f, 0.0f);
    if (f.Visible(hint)) {
        ctx.canvas.TextEx(L"Both can be undone with Ctrl+Z.", GpuCanvas::UiFont::MonoSmall, hint, pal.inkMuted);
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

void ReplaceWithStarter(GraphDocument& doc, size_t bankIndex) {
    const GraphData starter = MakeStarterGraph(bankIndex);
    doc.BeginGroup();
    std::vector<NodeId> all;
    all.reserve(doc.Data().nodes.size());
    for (const GraphNode& n : doc.Data().nodes) {
        all.push_back(n.id);
    }
    if (!all.empty()) {
        doc.DeleteNodes(all);
    }
    std::unordered_map<NodeId, NodeId> remap;
    for (const GraphNode& src : starter.nodes) {
        const NodeId nid = doc.AddNode(src.kind, src.x, src.y);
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
        svc.Toast(L"Graph cleared. Press Ctrl+Z to undo.");
        return true;
    }
    case CmdKind::BankResetStarter: {
        const int bank = std::clamp(Shared().bankIndex, 0, static_cast<int>(kBankCount) - 1);
        ReplaceWithStarter(doc, static_cast<size_t>(bank));
        svc.SelectNone();
        svc.Toast(L"Starter graph restored. Press Ctrl+Z to undo.");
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
