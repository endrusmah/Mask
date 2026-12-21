// RunGraphStoreSelfTest: JSON v3 round trip, binary bank save/load with .bak fallback, import
// trust gate, malformed-input rejection and legacy rule-profile migration.

#include "graph/graph_store.hpp"

#include "graph/graph_document.hpp"
#include "graph/node_catalog.hpp"

#include <windows.h>

#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mask::graph {
namespace {

#define GS_CHECK(cond)                                                              \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::printf("  [GraphStore] check failed (line %d): %s\n", __LINE__, #cond); \
            return false;                                                           \
        }                                                                           \
    } while (0)

GraphData MakeRichGraph() {
    GraphDocument doc;
    std::vector<NodeId> ids;
    float x = 0.0f;
    for (const NodeDesc& d : AllNodeDescs()) {
        ids.push_back(doc.AddNode(d.kind, x, 37.5f));
        x += 280.0f;
    }
    // Non-default values of every parameter type.
    const GraphNode* click = nullptr;
    for (const NodeId id : ids) {
        const GraphNode* n = doc.FindNode(id);
        if (n->kind == NodeKind::MouseClick) {
            click = n;
            doc.SetParam(id, p::MouseClick::HoldMs, ParamValue{0.125, {}}, false);
            doc.SetParam(id, p::MouseClick::Button, ParamValue{5.0, {}}, false);
            doc.SetParam(id, p::MouseClick::DeltaX, ParamValue{-12.0, {}}, false);
        } else if (n->kind == NodeKind::KeyTrigger) {
            doc.SetParam(id, p::KeyTrigger::Key, ParamValue{0x77, "VK_F8"}, false);
            doc.SetParam(id, p::KeyTrigger::Suppress, ParamValue{1.0, {}}, false);
            doc.SetParam(id, p::KeyTrigger::Device, ParamValue{0.0, "HID\\VID_046D&PID_C08B"}, false);
            doc.RenameNode(id, "Burst \xE2\x9C\x93 \"quoted\"\n\ttab");
        } else if (n->kind == NodeKind::ColorMatch) {
            doc.SetParam(id, p::ColorMatch::TargetColor, ParamValue{static_cast<double>(0x12AB9F), {}}, false);
            doc.SetParam(id, p::ColorMatch::Monitor, ParamValue{3.0, {}}, false);
            doc.SetNodeCollapsed(id, true);
        } else if (n->kind == NodeKind::RunCommand) {
            doc.SetParam(id, p::RunCommand::Command, ParamValue{0.0, "cmd /c echo \"hi\""}, false);
        } else if (n->kind == NodeKind::LaunchApp) {
            doc.SetParam(id, p::LaunchApp::Path, ParamValue{0.0, "C:\\Program Files\\App\\app.exe"}, false);
        } else if (n->kind == NodeKind::Delay) {
            doc.SetNodeDisabled(id, true);
            doc.SetParam(id, p::Delay::Ms, ParamValue{0.0375, {}}, false);
        } else if (n->kind == NodeKind::StateGate) {
            doc.SetParam(id, p::StateGate::Name, ParamValue{0.0, "\xE6\x97\xA5\xE6\x9C\xAC"}, false);
        }
    }
    (void)click;
    // Links with every setting.
    NodeId trig = kInvalidNode, br = kInvalidNode, clickId = kInvalidNode, loop = kInvalidNode;
    for (const NodeId id : ids) {
        const NodeKind k = doc.FindNode(id)->kind;
        if (k == NodeKind::MouseTrigger) { trig = id; }
        if (k == NodeKind::IfElse) { br = id; }
        if (k == NodeKind::MouseClick) { clickId = id; }
        if (k == NodeKind::LoopCount) { loop = id; }
    }
    const LinkId a = doc.Connect(trig, 0, br, 0);
    const LinkId b = doc.Connect(br, port::kIfFalse, clickId, 0);
    (void)doc.Connect(clickId, 0, loop, port::kLoopInReset);
    GraphLink la = *doc.FindLink(a);
    la.flow = FlowMode::CancelPrevious;
    la.delayMs = 2.25;
    la.delayJitterPct = 20;
    la.condition = EdgeCondition::KeyHeld;
    la.condArg = 0xA0;
    la.condText = "VK_LSHIFT";
    la.label = "SHIFT";
    doc.UpdateLink(la, false);
    GraphLink lb = *doc.FindLink(b);
    lb.muted = true;
    lb.condition = EdgeCondition::LayerIs;
    lb.condArg = 2;
    doc.UpdateLink(lb, false);
    // Leave an id gap: nextNodeId must survive save/load.
    const NodeId gone[] = {doc.AddNode(NodeKind::Delay, 0, 0)};
    doc.DeleteNodes(gone);

    GraphData d = doc.Data();
    d.bank.name = "Bank 02 \xC3\xA9";
    d.bank.layerNames = {"Base", "Aim", "Build", "Menu"};
    d.bank.startLayer = 1;
    d.bank.releasePolicy = ReleasePolicy::StopOnRelease;
    d.bank.concurrency = FlowConcurrency::Queue;
    d.bank.priority = FlowPriority::High;
    d.bank.autoSwitch = true;
    d.bank.autoSwitchExe = "game.exe";
    d.view.camX = -125.5f;
    d.view.camY = 300.25f;
    d.view.zoom = 0.75f;
    d.view.gridSnap = false;
    d.view.leftCollapsed = true;
    d.view.rightWidth = 400.0f;
    return d;
}

bool TestJsonRoundTrip() {
    const GraphData d = MakeRichGraph();
    for (const bool pretty : {true, false}) {
        const std::string text = SerializeGraphJson(d, pretty);
        GS_CHECK(text.find("\"schema\"") != std::string::npos);
        GS_CHECK(text.rfind("\xEF\xBB\xBF", 0) == std::string::npos);
        GraphData back{};
        std::string err;
        GS_CHECK(ParseGraphJson(text, back, &err));
        GS_CHECK(back == d);
        // Stable: serialize(parse(x)) == x.
        GS_CHECK(SerializeGraphJson(back, pretty) == text);
    }
    // Spec shapes.
    const std::string text = SerializeGraphJson(d, false);
    GS_CHECK(text.find("\"type\":\"mouse_click\"") != std::string::npos);
    GS_CHECK(text.find("\"color\":\"#12AB9F\"") != std::string::npos);
    GS_CHECK(text.find("\"key\":{\"vk\":119,\"code\":\"VK_F8\"}") != std::string::npos);
    GS_CHECK(text.find("\"flow\":\"cancel_previous\"") != std::string::npos);
    GS_CHECK(text.find("\"from\":[") != std::string::npos);

    // Unknown keys ignored, missing keys default, alternative value spellings accepted.
    const char* loose = R"({"schema":"mask.graph","version":3,"future":{"x":1},
        "nodes":[{"id":4,"type":"key_trigger","params":{"key":"VK_F9","bogus":3}},
                 {"id":9,"type":"color_match","params":{"color":16711935}},
                 {"id":10,"type":"not_a_node"}],
        "links":[{"id":2,"from":[4,0],"to":[9,0]},{"id":3,"from":[4,0],"to":[10,0]}]})";
    GraphData g{};
    GS_CHECK(ParseGraphJson(loose, g, nullptr));
    GS_CHECK(g.nodes.size() == 2U && g.links.empty()); // color_match has no input; node 10 dropped
    GS_CHECK(g.nodes[0].params[p::KeyTrigger::Key].num == 0x78);
    GS_CHECK(g.nodes[0].params[p::KeyTrigger::Mode].num == 0.0);
    GS_CHECK(g.nodes[1].params[p::ColorMatch::TargetColor].num == 16711935.0);
    GS_CHECK(g.nextNodeId == 10U && g.bank == BankSettings{} && g.view == GraphViewState{});
    return true;
}

bool TestMalformed() {
    GraphData sentinel = MakeStarterGraph(0);
    const GraphData orig = sentinel;
    std::string big(8U * 1024U * 1024U + 1U, ' ');
    std::string deep = "{\"schema\":\"mask.graph\",\"nodes\":[],\"x\":";
    deep += std::string(100, '[');
    deep += std::string(100, ']');
    deep += "}";
    const std::string cases[] = {
        "", "null", "[]", "{", "{}", "garbage", "{\"schema\":\"mask.graph\"}",
        "{\"schema\":\"other\",\"nodes\":[]}", "{\"schema\":\"mask.graph\",\"version\":99,\"nodes\":[]}",
        "{\"schema\":\"mask.graph\",\"nodes\":{}}", "{\"schema\":\"mask.graph\",\"nodes\":[],}",
        "{\"schema\":\"mask.graph\",\"nodes\":[{\"id\":1,\"type\":\"delay\",\"x\":1e400}]}",
        "{\"schema\":\"mask.graph\",\"nodes\":[\"\x80\xFF\"]", "{\"schema\":\"mask.graph\",\"nodes\":[01]}",
        "{\"schema\":\"mask.graph\",\"nodes\":[]}trailing", std::string("{\"schema\":\"mask.graph\",\"nodes\":[]\0}", 35),
        big, deep,
    };
    for (const std::string& c : cases) {
        std::string err;
        GS_CHECK(!ParseGraphJson(c, sentinel, &err));
        GS_CHECK(!err.empty());
        GS_CHECK(sentinel == orig);
    }
    // Invalid UTF-8 inside strings is repaired, not fatal.
    GraphData g{};
    GS_CHECK(ParseGraphJson("{\"schema\":\"mask.graph\",\"nodes\":[{\"id\":1,\"type\":\"delay\",\"name\":\"a\xFF\\ud800z\"}]}", g, nullptr));
    GS_CHECK(g.nodes.size() == 1U && g.nodes[0].name == "a\xEF\xBF\xBD\xEF\xBF\xBDz");

    // Node cap.
    std::string many = "{\"schema\":\"mask.graph\",\"version\":3,\"nodes\":[";
    for (int i = 1; i <= 1200; ++i) {
        many += (i > 1 ? "," : "");
        many += "{\"id\":" + std::to_string(i) + ",\"type\":\"delay\"}";
    }
    many += "]}";
    GS_CHECK(ParseGraphJson(many, g, nullptr));
    GS_CHECK(g.nodes.size() == kMaxNodesPerGraph);
    return true;
}

std::wstring TempDir() {
    wchar_t buf[MAX_PATH];
    const DWORD n = GetTempPathW(MAX_PATH, buf);
    std::wstring dir(buf, n);
    dir += L"mask_graph_selftest_" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

bool OverwriteBytes(const std::wstring& path, const std::string& bytes) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD wrote = 0;
    const bool ok = WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &wrote, nullptr) != FALSE;
    CloseHandle(h);
    return ok;
}

bool FlipByte(const std::wstring& path, long offset) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    char c = 0;
    DWORD io = 0;
    SetFilePointer(h, offset, nullptr, FILE_BEGIN);
    bool ok = ReadFile(h, &c, 1, &io, nullptr) != FALSE && io == 1;
    c = static_cast<char>(c ^ 0x5A);
    SetFilePointer(h, offset, nullptr, FILE_BEGIN);
    ok = ok && WriteFile(h, &c, 1, &io, nullptr) != FALSE;
    CloseHandle(h);
    return ok;
}

bool Exists(const std::wstring& p) {
    return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool TestBinaryBanks(const std::wstring& dir) {
    const std::wstring path = dir + L"\\bank_01.bin";
    const std::wstring bak = path + L".bak";
    GraphData a = MakeRichGraph();
    GraphData b = a;
    b.bank.name = "Second save";
    b.nodes.pop_back();
    SanitizeGraph(b);

    GraphData out{};
    GS_CHECK(!LoadBankBinary(path.c_str(), out));            // Nothing yet
    GS_CHECK(SaveBankBinary(path.c_str(), a));
    GS_CHECK(!Exists(path + L".tmp"));
    GS_CHECK(LoadBankBinary(path.c_str(), out) && out == a);
    GS_CHECK(SaveBankBinary(path.c_str(), b));               // Previous version kept as .bak
    GS_CHECK(Exists(bak));
    GS_CHECK(LoadBankBinary(path.c_str(), out) && out == b);
    GS_CHECK(LoadBankBinary(bak.c_str(), out) && out == a);

    // Corrupt payload byte: CRC mismatch -> .bak.
    GS_CHECK(FlipByte(path, 40));
    out = GraphData{};
    GS_CHECK(LoadBankBinary(path.c_str(), out) && out == a);
    // Truncated / garbage primary -> .bak.
    GS_CHECK(OverwriteBytes(path, "MGB3"));
    GS_CHECK(LoadBankBinary(path.c_str(), out) && out == a);
    GS_CHECK(OverwriteBytes(path, std::string(64, '\0')));
    GS_CHECK(LoadBankBinary(path.c_str(), out) && out == a);
    // Missing primary -> .bak.
    GS_CHECK(DeleteFileW(path.c_str()) != FALSE);
    GS_CHECK(LoadBankBinary(path.c_str(), out) && out == a);
    // Both corrupt -> failure, `out` untouched.
    GS_CHECK(OverwriteBytes(bak, "junk"));
    const GraphData before = out;
    GS_CHECK(!LoadBankBinary(path.c_str(), out) && out == before);

    // Local saves keep the untrusted flag exactly as it is.
    GraphData t = a;
    for (GraphNode& n : t.nodes) {
        if (n.kind == NodeKind::RunCommand) { n.untrusted = true; }
        if (n.kind == NodeKind::LaunchApp) { n.untrusted = false; }
    }
    GS_CHECK(SaveBankBinary(path.c_str(), t));
    GS_CHECK(LoadBankBinary(path.c_str(), out) && out == t);
    DeleteFileW(path.c_str());
    DeleteFileW(bak.c_str());
    return true;
}

bool TestTrustGate(const std::wstring& dir) {
    const std::wstring path = dir + L"\\export.json";
    GraphData d = MakeRichGraph();
    for (GraphNode& n : d.nodes) {
        n.untrusted = false; // Trusted locally
    }
    GS_CHECK(ExportGraphJsonFile(path.c_str(), d));
    GS_CHECK(!Exists(path + L".bak") && !Exists(path + L".tmp"));
    GraphData in{};
    bool hasCommands = false;
    GS_CHECK(ImportGraphJsonFile(path.c_str(), in, hasCommands));
    GS_CHECK(hasCommands);
    size_t commands = 0;
    for (const GraphNode& n : in.nodes) {
        const bool isCmd = (Describe(n.kind).flags & kNodeRunsCommand) != 0U;
        GS_CHECK(n.untrusted == isCmd);
        commands += isCmd ? 1U : 0U;
    }
    GS_CHECK(commands == 2U && in.nodes.size() == d.nodes.size());

    // Without command nodes nothing is flagged.
    GraphData plain = MakeStarterGraph(0);
    GS_CHECK(ExportGraphJsonFile(path.c_str(), plain));
    GS_CHECK(ImportGraphJsonFile(path.c_str(), in, hasCommands));
    GS_CHECK(!hasCommands && in == plain);

    // Garbage file is rejected.
    GS_CHECK(OverwriteBytes(path, "{\"schema\":\"mask.graph\",\"nodes\":[{"));
    GS_CHECK(!ImportGraphJsonFile(path.c_str(), in, hasCommands));
    GS_CHECK(!ImportGraphJsonFile((dir + L"\\missing.json").c_str(), in, hasCommands));
    DeleteFileW(path.c_str());
    return true;
}

bool ReachableFromTriggers(const GraphData& g) {
    std::unordered_map<NodeId, std::vector<NodeId>> out;
    for (const GraphLink& l : g.links) {
        out[l.fromNode].push_back(l.toNode);
    }
    std::unordered_set<NodeId> seen;
    std::vector<NodeId> todo;
    for (const GraphNode& n : g.nodes) {
        if ((Describe(n.kind).flags & kNodeIsTrigger) != 0U) {
            todo.push_back(n.id);
            seen.insert(n.id);
        }
    }
    while (!todo.empty()) {
        const NodeId u = todo.back();
        todo.pop_back();
        for (const NodeId v : out[u]) {
            if (seen.insert(v).second) {
                todo.push_back(v);
            }
        }
    }
    return seen.size() == g.nodes.size();
}

const GraphNode* FindKind(const GraphData& g, NodeKind k) {
    for (const GraphNode& n : g.nodes) {
        if (n.kind == k) {
            return &n;
        }
    }
    return nullptr;
}

bool HasLink(const GraphData& g, NodeId from, uint8_t port, NodeId to) {
    for (const GraphLink& l : g.links) {
        if (l.fromNode == from && l.fromPort == port && l.toNode == to) {
            return true;
        }
    }
    return false;
}

bool TestLegacyImport() {
    using namespace mask::rules;
    RuleProfile prof{};
    prof.name = "Old Profile";
    prof.EnsureBaseLayer();
    for (const TemplateKind k : {TemplateKind::BlankChain, TemplateKind::SimpleRemap, TemplateKind::RapidFireRepeat,
                                 TemplateKind::ScreenTriggerBot, TemplateKind::MultiStepSequence}) {
        prof.rules.push_back(CreateRuleFromTemplate(k));
    }
    prof.rules[2].enabled = true; // Rapid fire enabled, others disabled

    // A structured rule: loop { tap Q ; if key held { click } else { delay } } ; command ; gamepad (unsupported)
    RuleChain s{};
    s.name = "Structured";
    s.enabled = true;
    s.trigger.type = TriggerType::Key;
    s.trigger.vkCode = 0x75;
    s.trigger.mode = TriggerMode::Tap;
    ActionNode ls{}; ls.kind = ActionNodeKind::LoopStart; ls.loopStart.count = 5;
    ActionNode q{}; q.kind = ActionNodeKind::KeyAction; q.keyAction.vkCode = 'Q'; q.keyAction.mode = KeyActionMode::Tap;
    ActionNode ic{}; ic.kind = ActionNodeKind::IfCheck; ic.ifCheck.condition.kind = ConditionKind::StateCheck;
    ic.ifCheck.condition.stateCheck.kind = StateCheckKind::KeyHeld; ic.ifCheck.condition.stateCheck.vkCode = 0xA0;
    ActionNode cl{}; cl.kind = ActionNodeKind::RepeatOutput; cl.repeatOutput.repeats = 3;
    ActionNode el{}; el.kind = ActionNodeKind::ElseBranch;
    ActionNode wt{}; wt.kind = ActionNodeKind::Wait; wt.wait.waitMs = 12.5;
    ActionNode ei{}; ei.kind = ActionNodeKind::EndIf;
    ActionNode le{}; le.kind = ActionNodeKind::LoopEnd;
    ActionNode rc{}; rc.kind = ActionNodeKind::RunCommand; rc.command.commandText = "echo hi"; rc.command.untrustedImport = true;
    ActionNode gp{}; gp.kind = ActionNodeKind::GamepadOutput;
    s.actions = {ls, q, ic, cl, el, wt, ei, le, rc, gp};
    prof.rules.push_back(s);

    const GraphData g = ImportLegacyProfile(prof);
    GS_CHECK(g.bank.name == "Old Profile");
    size_t triggers = 0;
    for (const GraphNode& n : g.nodes) {
        if ((Describe(n.kind).flags & kNodeIsTrigger) != 0U) {
            ++triggers;
        }
    }
    GS_CHECK(triggers == prof.rules.size());
    GS_CHECK(ReachableFromTriggers(g));
    GraphData copy = g;
    SanitizeGraph(copy);
    GS_CHECK(copy == g);
    for (const GraphNode& n : g.nodes) {
        GS_CHECK(std::fmod(n.x, 20.0f) == 0.0f && std::fmod(n.y, 20.0f) == 0.0f);
    }

    // Rapid fire: Mouse X1 while held -> click LMB until released, enabled.
    const GraphNode* mt = FindKind(g, NodeKind::MouseTrigger);
    GS_CHECK(mt != nullptr && !mt->disabled && mt->name == "Rapid Fire");
    GS_CHECK(ParamNum(*mt, p::MouseTrigger::Button) == 5.0 &&
             ParamNum(*mt, p::MouseTrigger::Mode) == static_cast<double>(TriggerModeOpt::WhileHeld));
    bool rapidClick = false;
    for (const GraphLink& l : g.links) {
        const GraphNode* to = nullptr;
        for (const GraphNode& n : g.nodes) { if (n.id == l.toNode) { to = &n; } }
        if (l.fromNode == mt->id && to != nullptr && to->kind == NodeKind::MouseClick) {
            rapidClick = ParamNum(*to, p::MouseClick::Times) == 0.0 && ParamNum(*to, p::MouseClick::Button) == 1.0 &&
                         ParamNum(*to, p::MouseClick::Cps) == 20.0;
        }
    }
    GS_CHECK(rapidClick);

    // Screen trigger: Color Match trigger (disabled) -> cooldown -> click LMB.
    const GraphNode* cm = FindKind(g, NodeKind::ColorMatch);
    GS_CHECK(cm != nullptr && cm->disabled && ParamNum(*cm, p::ColorMatch::TargetColor) == static_cast<double>(0xFF3232));
    const GraphNode* cd = FindKind(g, NodeKind::Cooldown);
    GS_CHECK(cd != nullptr && HasLink(g, cm->id, 0, cd->id) && ParamNum(*cd, p::Cooldown::DurationMs) == 20.0);

    // Structured rule: loop body/done, if true/false, untrusted command, skipped note.
    const GraphNode* st = nullptr;
    for (const GraphNode& n : g.nodes) {
        if (n.name.rfind("Structured", 0) == 0) { st = &n; }
    }
    GS_CHECK(st != nullptr && st->kind == NodeKind::KeyTrigger);
    GS_CHECK(st->name == "Structured (some steps not imported)");
    const GraphNode* loop = FindKind(g, NodeKind::LoopCount);
    const GraphNode* br = FindKind(g, NodeKind::IfElse);
    const GraphNode* cmd = FindKind(g, NodeKind::RunCommand);
    GS_CHECK(loop != nullptr && br != nullptr && cmd != nullptr);
    GS_CHECK(ParamNum(*loop, p::LoopCount::Times) == 5.0 && HasLink(g, st->id, 0, loop->id));
    GS_CHECK(HasLink(g, loop->id, port::kLoopDone, cmd->id));
    GS_CHECK(cmd->untrusted && ParamText(*cmd, p::RunCommand::Command) == "echo hi");
    bool trueToClick = false;
    bool falseToDelay = false;
    for (const GraphLink& l : g.links) {
        for (const GraphNode& n : g.nodes) {
            if (n.id != l.toNode || l.fromNode != br->id) { continue; }
            if (l.fromPort == port::kIfTrue && n.kind == NodeKind::MouseClick) {
                trueToClick = ParamNum(n, p::MouseClick::Times) == 3.0;
            }
            if (l.fromPort == port::kIfFalse && n.kind == NodeKind::Delay) {
                falseToDelay = ParamNum(n, p::Delay::Ms) == 12.5;
            }
        }
    }
    GS_CHECK(trueToClick && falseToDelay);
    // Multi-step sequence: key trigger -> keystroke 1 -> delay 100 -> keystroke 2.
    bool seq = false;
    for (const GraphNode& n : g.nodes) {
        if (n.kind == NodeKind::Delay && ParamNum(n, p::Delay::Ms) == 100.0) {
            bool in = false, out = false;
            for (const GraphLink& l : g.links) {
                for (const GraphNode& m : g.nodes) {
                    if (m.kind != NodeKind::Keystroke) { continue; }
                    if (l.toNode == n.id && l.fromNode == m.id && ParamNum(m, p::Keystroke::Key) == '1') { in = true; }
                    if (l.fromNode == n.id && l.toNode == m.id && ParamNum(m, p::Keystroke::Key) == '2') { out = true; }
                }
            }
            seq = in && out;
        }
    }
    GS_CHECK(seq);
    return true;
}

#undef GS_CHECK

} // namespace

bool RunGraphStoreSelfTest() noexcept {
    try {
        const std::wstring dir = TempDir();
        const bool ok = TestJsonRoundTrip() && TestMalformed() && TestBinaryBanks(dir) && TestTrustGate(dir) &&
                        TestLegacyImport();
        RemoveDirectoryW(dir.c_str());
        return ok;
    } catch (...) {
        std::printf("  [GraphStore] exception\n");
        return false;
    }
}

} // namespace mask::graph
