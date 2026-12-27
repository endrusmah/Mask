// RunGraphDocumentSelfTest: edits, connect rules, cascading deletes, undo/redo, merge
// collapsing, groups, view-state isolation, clipboard round trip + trust, auto-layout and
// sanitization of garbage input.

#include "graph/graph_document.hpp"

#include <cmath>
#include <cstdio>
#include <string>

namespace mask::graph {
namespace {

#define GD_CHECK(cond)                                                              \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::printf("  [GraphDocument] check failed (line %d): %s\n", __LINE__, #cond); \
            return false;                                                           \
        }                                                                           \
    } while (0)

size_t UndoDepth(GraphDocument& doc) {
    size_t n = 0;
    while (doc.Undo()) {
        ++n;
    }
    for (size_t i = 0; i < n; ++i) {
        (void)doc.Redo();
    }
    return n;
}

bool OnGrid(float v) {
    return std::fmod(std::fabs(v), 20.0f) == 0.0f;
}

bool TestEditsAndUndo() {
    GraphDocument doc;
    GD_CHECK(!doc.CanUndo() && !doc.CanRedo());
    GD_CHECK(doc.AddNode(static_cast<NodeKind>(999), 0, 0) == kInvalidNode);
    GD_CHECK(!doc.CanUndo());

    const NodeId trig = doc.AddNode(NodeKind::MouseTrigger, 0, 0);
    const NodeId click = doc.AddNode(NodeKind::MouseClick, 300, 0);
    const NodeId loop = doc.AddNode(NodeKind::LoopCount, 600, 0);
    GD_CHECK(trig != kInvalidNode && click != kInvalidNode && loop != kInvalidNode);
    GD_CHECK(trig != click && click != loop);
    GD_CHECK(doc.FindNode(click)->params.size() == Describe(NodeKind::MouseClick).paramCount);

    // Connect rules.
    const LinkId l1 = doc.Connect(trig, 0, click, 0);
    GD_CHECK(l1 != kInvalidLink);
    GD_CHECK(doc.Connect(trig, 0, click, 0) == kInvalidLink);   // duplicate
    GD_CHECK(doc.Connect(click, 0, click, 0) == kInvalidLink);  // self link
    GD_CHECK(doc.Connect(click, 0, trig, 0) == kInvalidLink);   // triggers have no inputs
    GD_CHECK(doc.Connect(click, 1, loop, 0) == kInvalidLink);   // bad output port
    GD_CHECK(doc.Connect(click, 0, loop, 2) == kInvalidLink);   // bad input port
    GD_CHECK(doc.Connect(click, 0, 12345, 0) == kInvalidLink);  // missing node
    const LinkId l2 = doc.Connect(click, 0, loop, port::kLoopInReset);
    GD_CHECK(l2 != kInvalidLink && l2 != l1);
    GD_CHECK(doc.LinksOf(click).size() == 2U);

    // Undo / redo round trip.
    const GraphData full = doc.Data();
    const uint64_t rev = doc.Revision();
    GD_CHECK(UndoDepth(doc) == 5U);
    GD_CHECK(doc.Data() == full);
    while (doc.Undo()) {}
    GD_CHECK(doc.Data().nodes.empty() && doc.Data().links.empty());
    GD_CHECK(doc.Revision() > rev);
    while (doc.Redo()) {}
    GD_CHECK(doc.Data() == full);

    // Delete cascades links; undo restores them.
    const NodeId del[] = {click};
    doc.DeleteNodes(del);
    GD_CHECK(doc.FindNode(click) == nullptr && doc.Data().links.empty());
    GD_CHECK(doc.Undo());
    GD_CHECK(doc.Data() == full);
    GD_CHECK(doc.Redo() && doc.Data().links.empty());
    GD_CHECK(doc.Undo());

    // Deleting nothing leaves no history entry.
    const NodeId none[] = {9999};
    const size_t depth = UndoDepth(doc);
    doc.DeleteNodes(none);
    doc.SetNodeDisabled(trig, false); // already false: no-op
    GD_CHECK(UndoDepth(doc) == depth);

    // Ids are never reused.
    const NodeId again = doc.AddNode(NodeKind::Delay, 0, 0);
    GD_CHECK(again > loop);
    return true;
}

bool TestMergeAndGroups() {
    GraphDocument doc;
    const NodeId click = doc.AddNode(NodeKind::MouseClick, 0, 0);
    const NodeId delay = doc.AddNode(NodeKind::Delay, 300, 0);
    const size_t base = UndoDepth(doc);
    const double orig = doc.FindNode(click)->params[p::MouseClick::HoldMs].num;

    // A slider drag: many merged edits = one undo step.
    for (int i = 1; i <= 20; ++i) {
        doc.SetParam(click, p::MouseClick::HoldMs, ParamValue{static_cast<double>(i), {}}, true);
    }
    GD_CHECK(doc.FindNode(click)->params[p::MouseClick::HoldMs].num == 20.0);
    GD_CHECK(UndoDepth(doc) == base + 1U);
    // A merge on a different target starts a new step.
    doc.SetParam(delay, p::Delay::Ms, ParamValue{7.0, {}}, true);
    doc.SetParam(delay, p::Delay::Ms, ParamValue{8.0, {}}, true);
    GD_CHECK(UndoDepth(doc) == base + 2U);
    GD_CHECK(doc.Undo());
    GD_CHECK(doc.FindNode(delay)->params[p::Delay::Ms].num == 50.0);
    GD_CHECK(doc.Undo());
    GD_CHECK(doc.FindNode(click)->params[p::MouseClick::HoldMs].num == orig);
    GD_CHECK(doc.Redo() && doc.Redo());

    // Out-of-range values are clamped by the catalog.
    doc.SetParam(click, p::MouseClick::HoldMs, ParamValue{1.0e9, {}}, false);
    GD_CHECK(doc.FindNode(click)->params[p::MouseClick::HoldMs].num == 1000.0);
    doc.SetParam(click, 999, ParamValue{1.0, {}}, false); // bad index ignored

    // Node drag merge: many moves = one step.
    const size_t before = UndoDepth(doc);
    const NodeId sel[] = {click, delay};
    for (int i = 0; i < 10; ++i) {
        doc.MoveNodes(sel, 2.0f, 1.0f, true);
    }
    GD_CHECK(UndoDepth(doc) == before + 1U);
    GD_CHECK(doc.FindNode(click)->x == 20.0f && doc.FindNode(delay)->y == 10.0f);

    // Nested groups collapse into one step.
    const GraphData pre = doc.Data();
    doc.BeginGroup();
    const NodeId a = doc.AddNode(NodeKind::Keystroke, 0, 200);
    doc.BeginGroup();
    const NodeId b = doc.AddNode(NodeKind::Delay, 300, 200);
    doc.EndGroup();
    GD_CHECK(!doc.CanUndo()); // Undo is blocked while a group is open
    (void)doc.Connect(a, 0, b, 0);
    doc.RenameNode(a, "Combo");
    doc.EndGroup();
    GD_CHECK(UndoDepth(doc) == before + 2U);
    GD_CHECK(doc.Undo());
    GD_CHECK(doc.Data() == pre);
    GD_CHECK(doc.Redo());
    GD_CHECK(doc.FindNode(a) != nullptr && doc.FindNode(a)->name == "Combo" && doc.Data().links.size() == 1U);
    // A merge right after a group never folds into the group.
    doc.SetNodePosition(a, 40.0f, 40.0f, true);
    GD_CHECK(UndoDepth(doc) == before + 3U);

    // History cap.
    GraphDocument capped;
    const NodeId n = capped.AddNode(NodeKind::Delay, 0, 0);
    for (int i = 0; i < 400; ++i) {
        capped.SetNodePosition(n, static_cast<float>(i + 1), 0.0f, false);
    }
    const size_t capDepth = UndoDepth(capped);
    GD_CHECK(capDepth > 0U && capDepth <= 256U);
    return true;
}

bool TestViewIsolation() {
    GraphDocument doc;
    const NodeId n = doc.AddNode(NodeKind::Delay, 0, 0);
    const uint64_t rev = doc.Revision();
    const uint64_t vrev = doc.ViewRevision();
    doc.MutableView().camX = 123.0f;
    doc.MutableView().gridSnap = false;
    GD_CHECK(doc.Revision() == rev && doc.ViewRevision() > vrev);
    doc.SetNodePosition(n, 100.0f, 100.0f, false);
    doc.MutableView().zoom = 2.0f;
    GD_CHECK(doc.Undo());
    GD_CHECK(doc.Data().view.camX == 123.0f && doc.Data().view.zoom == 2.0f && !doc.Data().view.gridSnap);
    GD_CHECK(doc.Undo());
    GD_CHECK(doc.Data().nodes.empty() && doc.Data().view.camX == 123.0f);
    GD_CHECK(doc.Redo() && doc.Redo());
    GD_CHECK(doc.Data().view.zoom == 2.0f && doc.FindNode(n)->x == 100.0f);
    return true;
}

bool TestClipboard() {
    GraphDocument doc;
    const NodeId trig = doc.AddNode(NodeKind::KeyTrigger, 100, 100);
    const NodeId click = doc.AddNode(NodeKind::MouseClick, 400, 160);
    const NodeId cmd = doc.AddNode(NodeKind::RunCommand, 700, 100);
    const NodeId flowToggle = doc.AddNode(NodeKind::ToggleFlow, 700, 300);
    const NodeId outside = doc.AddNode(NodeKind::Delay, 1000, 100);
    const LinkId l = doc.Connect(trig, 0, click, 0);
    (void)doc.Connect(click, 0, cmd, 0);
    (void)doc.Connect(cmd, 0, outside, 0); // Crosses the selection boundary: not copied
    GraphLink edited = *doc.FindLink(l);
    edited.delayMs = 5.5;
    edited.label = "Go";
    edited.flow = FlowMode::Parallel;
    edited.condition = EdgeCondition::Probability;
    edited.condArg = 40;
    doc.UpdateLink(edited, false);
    doc.SetParam(click, p::MouseClick::Cps, ParamValue{42.0, {}}, false);
    doc.SetParam(cmd, p::RunCommand::Command, ParamValue{0.0, "echo hi"}, false);
    doc.SetParam(flowToggle, p::ToggleFlow::Target, ParamValue{static_cast<double>(trig), {}}, false);
    doc.RenameNode(trig, "Fl\xC3\xB6w \"A\"");

    const NodeId sel[] = {trig, click, cmd, flowToggle};
    const std::string text = doc.CopyToClipboardText(sel);
    GD_CHECK(!text.empty());
    const size_t nodesBefore = doc.Data().nodes.size();
    const size_t linksBefore = doc.Data().links.size();
    const size_t depth = UndoDepth(doc);

    const std::vector<NodeId> pasted = doc.PasteFromClipboardText(text, 2000.0f, 900.0f);
    GD_CHECK(pasted.size() == 4U);
    GD_CHECK(doc.Data().nodes.size() == nodesBefore + 4U);
    GD_CHECK(doc.Data().links.size() == linksBefore + 2U); // Only internal links
    GD_CHECK(UndoDepth(doc) == depth + 1U);
    const GraphNode* pt = doc.FindNode(pasted[0]);
    const GraphNode* pc = doc.FindNode(pasted[1]);
    const GraphNode* pcmd = doc.FindNode(pasted[2]);
    const GraphNode* pflow = doc.FindNode(pasted[3]);
    GD_CHECK(pt != nullptr && pc != nullptr && pcmd != nullptr && pflow != nullptr);
    for (const NodeId id : pasted) {
        GD_CHECK(id > outside); // Fresh ids
    }
    // Bounding box top-left lands at (x, y); relative offsets preserved.
    GD_CHECK(pt->x == 2000.0f && pt->y == 900.0f);
    GD_CHECK(pc->x == 2300.0f && pc->y == 960.0f);
    GD_CHECK(pt->name == "Fl\xC3\xB6w \"A\"" && pt->kind == NodeKind::KeyTrigger);
    GD_CHECK(pc->params == doc.FindNode(click)->params);
    GD_CHECK(ParamText(*pcmd, p::RunCommand::Command) == "echo hi");
    GD_CHECK(!pcmd->untrusted); // Internal copy keeps the trust flag
    GD_CHECK(static_cast<NodeId>(ParamNum(*pflow, p::ToggleFlow::Target)) == pasted[0]); // NodeRef remapped
    bool foundLink = false;
    for (const GraphLink& pl : doc.Data().links) {
        if (pl.fromNode == pasted[0] && pl.toNode == pasted[1]) {
            foundLink = pl.delayMs == 5.5 && pl.label == "Go" && pl.flow == FlowMode::Parallel &&
                        pl.condition == EdgeCondition::Probability && pl.condArg == 40;
        }
    }
    GD_CHECK(foundLink);
    GD_CHECK(doc.Undo());
    GD_CHECK(doc.Data().nodes.size() == nodesBefore);

    // Text from elsewhere: command nodes arrive untrusted.
    const std::string external =
        R"({"schema":"mask.graph.fragment","version":3,"nodes":[{"id":7,"type":"run_command","x":0,"y":0,)"
        R"("untrusted":false,"params":{"command":"calc"}},{"id":8,"type":"no_such_kind"}],"links":[]})";
    const std::vector<NodeId> ext = doc.PasteFromClipboardText(external, 0.0f, 0.0f);
    GD_CHECK(ext.size() == 1U && doc.FindNode(ext[0])->untrusted);
    GD_CHECK(doc.Undo());

    // Garbage never changes the document.
    const uint64_t rev = doc.Revision();
    const char* garbage[] = {
        "", "{", "nope", "[1,2,3]", "{\"nodes\":5}", "{\"nodes\":[1,\"x\",null]}",
        "{\"schema\":\"other\",\"nodes\":[{\"type\":\"delay\"}]}",
        "{\"nodes\":[{\"type\":\"delay\",\"x\":1e999}]}", "\xFF\xFE\x00garbage",
        "{\"nodes\":[{\"type\":\"delay\"}],}", "{\"a\":\"\\uD800\"",
    };
    for (const char* g : garbage) {
        GD_CHECK(doc.PasteFromClipboardText(g, 0.0f, 0.0f).empty());
    }
    std::string deep(200, '[');
    deep += std::string(200, ']');
    GD_CHECK(doc.PasteFromClipboardText(deep, 0.0f, 0.0f).empty());
    GD_CHECK(doc.Revision() == rev);

    // Missing params / weird values are repaired.
    const std::vector<NodeId> rep = doc.PasteFromClipboardText(
        R"({"nodes":[{"id":1,"type":"mouse_click","x":"bad","params":{"hold_ms":-5,"button":77,"unknown":1}}]})", 10.0f, 10.0f);
    GD_CHECK(rep.size() == 1U);
    const GraphNode* rn = doc.FindNode(rep[0]);
    GD_CHECK(rn->params.size() == Describe(NodeKind::MouseClick).paramCount);
    GD_CHECK(rn->params[p::MouseClick::HoldMs].num == 0.0 && rn->params[p::MouseClick::Button].num == 1.0);
    GD_CHECK(rn->x == 10.0f && rn->y == 10.0f);

    // Duplicate keeps internal links.
    GraphDocument dup;
    const NodeId da = dup.AddNode(NodeKind::MouseTrigger, 0, 0);
    const NodeId db = dup.AddNode(NodeKind::MouseClick, 300, 0);
    (void)dup.Connect(da, 0, db, 0);
    const NodeId both[] = {da, db};
    const std::vector<NodeId> copies = dup.Duplicate(both, 20.0f, 20.0f);
    GD_CHECK(copies.size() == 2U && dup.Data().links.size() == 2U);
    GD_CHECK(dup.FindNode(copies[1])->x == 320.0f);
    GD_CHECK(dup.Undo() && dup.Data().nodes.size() == 2U);
    return true;
}

bool TestAutoLayout() {
    GraphDocument doc;
    // Flow 1: trigger -> if/else -> (true) click, (false) key ; click -> loop body -> delay
    const NodeId t1 = doc.AddNode(NodeKind::KeyTrigger, 913, 777);
    const NodeId br = doc.AddNode(NodeKind::IfElse, 13, 7);
    const NodeId c1 = doc.AddNode(NodeKind::MouseClick, 513, 207);
    const NodeId k1 = doc.AddNode(NodeKind::Keystroke, 33, 507);
    const NodeId lp = doc.AddNode(NodeKind::LoopCount, 1500, 1500);
    const NodeId dl = doc.AddNode(NodeKind::Delay, -40, 2000);
    (void)doc.Connect(t1, 0, br, 0);
    (void)doc.Connect(br, port::kIfTrue, c1, 0);
    (void)doc.Connect(br, port::kIfFalse, k1, 0);
    (void)doc.Connect(c1, 0, lp, 0);
    (void)doc.Connect(lp, port::kLoopBody, dl, 0);
    (void)doc.Connect(dl, 0, lp, port::kLoopInReset); // back edge
    // Flow 2 + an unattached node.
    const NodeId t2 = doc.AddNode(NodeKind::MouseTrigger, 2000, 3000);
    const NodeId c2 = doc.AddNode(NodeKind::MouseClick, 0, 3000);
    (void)doc.Connect(t2, 0, c2, 0);
    const NodeId lone = doc.AddNode(NodeKind::StopHalt, 5, 5);
    const GraphData before = doc.Data();
    const size_t depth = UndoDepth(doc);

    doc.AutoLayout();
    GD_CHECK(UndoDepth(doc) == depth + 1U);
    for (const GraphNode& n : doc.Data().nodes) {
        GD_CHECK(OnGrid(n.x) && OnGrid(n.y));
    }
    const auto* T1 = doc.FindNode(t1);
    const auto* BR = doc.FindNode(br);
    const auto* C1 = doc.FindNode(c1);
    const auto* K1 = doc.FindNode(k1);
    const auto* LP = doc.FindNode(lp);
    const auto* DL = doc.FindNode(dl);
    const auto* T2 = doc.FindNode(t2);
    const auto* C2 = doc.FindNode(c2);
    const auto* LN = doc.FindNode(lone);
    GD_CHECK(BR->x - T1->x == 320.0f && C1->x == K1->x && C1->x - BR->x == 320.0f);
    GD_CHECK(LP->x > C1->x && DL->x > LP->x);     // Back edge ignored for depth
    GD_CHECK(T1->y == BR->y && C1->y < K1->y);    // true above false
    GD_CHECK(K1->y - C1->y >= NodeCardHeight(*C1) + 40.0f - 0.5f);
    GD_CHECK(T2->y > K1->y && T2->x == T1->x && C2->x == BR->x); // Second flow stacked below
    GD_CHECK(LN->y > T2->y);                      // Unattached nodes last
    // No overlaps among all nodes.
    const auto& ns = doc.Data().nodes;
    for (size_t i = 0; i < ns.size(); ++i) {
        for (size_t j = i + 1; j < ns.size(); ++j) {
            const bool sep = ns[i].x + NodeCardWidth(ns[i]) <= ns[j].x || ns[j].x + NodeCardWidth(ns[j]) <= ns[i].x ||
                             ns[i].y + NodeCardHeight(ns[i]) <= ns[j].y || ns[j].y + NodeCardHeight(ns[j]) <= ns[i].y;
            GD_CHECK(sep);
        }
    }
    GD_CHECK(doc.Undo());
    GD_CHECK(doc.Data() == before);
    GD_CHECK(doc.Redo());
    // Layout of an already laid-out graph is a no-op (no extra history).
    doc.AutoLayout();
    GD_CHECK(UndoDepth(doc) == depth + 1U);
    return true;
}

bool TestSanitize() {
    GraphData d{};
    GraphNode a{};
    a.id = 5;
    a.kind = NodeKind::MouseClick;
    a.x = std::nanf("");
    a.params = {ParamValue{99.0, {}}}; // too short, bad enum
    GraphNode b{};
    b.id = 5; // duplicate id
    b.kind = NodeKind::Delay;
    GraphNode c{};
    c.id = 9;
    c.kind = static_cast<NodeKind>(4242); // unknown kind
    GraphNode e{};
    e.id = 11;
    e.kind = NodeKind::Delay;
    e.untrusted = true; // Not a command node: flag cleared
    d.nodes = {a, b, c, e};
    GraphLink ok{};
    ok.id = 3; ok.fromNode = 5; ok.toNode = 11; ok.delayMs = -4.0;
    ok.flow = static_cast<FlowMode>(77);
    GraphLink dupId = ok;
    dupId.toPort = 0;
    GraphLink dangling{};
    dangling.id = 4; dangling.fromNode = 5; dangling.toNode = 9;
    GraphLink badPort{};
    badPort.id = 6; badPort.fromNode = 5; badPort.fromPort = 3; badPort.toNode = 11;
    GraphLink sameEnds = ok;
    sameEnds.id = 8;
    d.links = {ok, dupId, dangling, badPort, sameEnds};
    d.view.zoom = std::nanf("");
    d.view.leftWidth = 9999.0f;
    d.bank.startLayer = 200;
    d.nextNodeId = 0;

    SanitizeGraph(d);
    GD_CHECK(d.nodes.size() == 2U);
    GD_CHECK(d.nodes[0].x == 0.0f && d.nodes[0].params.size() == Describe(NodeKind::MouseClick).paramCount);
    GD_CHECK(d.nodes[0].params[p::MouseClick::Action].num == 0.0);
    GD_CHECK(!d.nodes[1].untrusted);
    GD_CHECK(d.links.size() == 1U && d.links[0].id == 3 && d.links[0].delayMs == 0.0 &&
             d.links[0].flow == FlowMode::Sequential);
    GD_CHECK(d.view.zoom == 1.0f && d.view.leftWidth == 320.0f && d.bank.startLayer == 3U);
    GD_CHECK(d.nextNodeId == 12U && d.nextLinkId == 4U);

    GraphDocument doc;
    doc.Reset(d);
    GD_CHECK(!doc.CanUndo());
    GD_CHECK(doc.AddNode(NodeKind::Delay, 0, 0) == 12U);

    // Starter graph is valid and stable under sanitization.
    GraphData s = MakeStarterGraph(0);
    const GraphData s0 = s;
    SanitizeGraph(s);
    GD_CHECK(s == s0 && s.nodes.size() == 2U && s.links.size() == 1U);
    return true;
}

bool TestFormatting() {
    GraphNode mt{};
    mt.kind = NodeKind::MouseTrigger;
    mt.params = DefaultParams(mt.kind);
    GD_CHECK(NodeTitle(mt) == L"Mouse X1");
    GraphNode br{};
    br.kind = NodeKind::IfElse;
    br.params = DefaultParams(br.kind);
    GD_CHECK(NodeTitle(br) == L"If key held");
    GD_CHECK(NodeSummary(br) == L"Left Shift");
    GraphNode click{};
    click.kind = NodeKind::MouseClick;
    click.params = DefaultParams(click.kind);
    GD_CHECK(NodeTitle(click) == L"Left click");
    click.params[p::MouseClick::Times].num = 128.0;
    GD_CHECK(NodeSummary(click) == L"128 times");
    GD_CHECK(FormatParamValue(Describe(click.kind), p::MouseClick::HoldMs, click.params[p::MouseClick::HoldMs]) == L"18.0 ms");
    GraphNode chance{};
    chance.kind = NodeKind::RandomChance;
    chance.params = DefaultParams(chance.kind);
    GD_CHECK(NodeSummary(chance) == L"50%");
    GD_CHECK(KeyDisplayName(0xBA) == L";" && KeyDisplayName(0x77) == L"F8" && NodeDisplayId(1) == L"01");
    // Every kind produces a non-empty title without a category prefix.
    for (const NodeDesc& d : AllNodeDescs()) {
        GraphNode n{};
        n.kind = d.kind;
        n.params = DefaultParams(d.kind);
        const std::wstring t = NodeTitle(n);
        GD_CHECK(!t.empty() && t.find(L'?') == std::wstring::npos && t.find(L"TRIGGER") == std::wstring::npos);
        (void)NodeSummary(n);
    }
    return true;
}

#undef GD_CHECK

} // namespace

bool RunGraphDocumentSelfTest() noexcept {
    try {
        return TestEditsAndUndo() && TestMergeAndGroups() && TestViewIsolation() && TestClipboard() &&
               TestAutoLayout() && TestSanitize() && TestFormatting();
    } catch (...) {
        std::printf("  [GraphDocument] exception\n");
        return false;
    }
}

} // namespace mask::graph
