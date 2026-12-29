// Graph compiler self-test (--self-test): builds representative graphs in memory and checks the
// produced RuleChains, diagnostics and telemetry slots, then feeds a profile through RuleCompiler.
// Cold path only.

#include "graph/graph_compiler.hpp"
#include "graph/node_catalog.hpp"
#include "engine/rule_compiler.hpp"

#include <cstdio>
#include <exception>
#include <vector>

namespace mask::graph {
namespace {

using namespace mask::rules;
using AK = ActionNodeKind;

struct Builder {
    GraphData g{};

    NodeId Add(NodeKind k, float y = 0.0f) {
        GraphNode n{};
        n.id = g.nextNodeId++;
        n.kind = k;
        n.x = static_cast<float>(n.id) * 200.0f;
        n.y = y;
        n.params = DefaultParams(k);
        g.nodes.push_back(std::move(n));
        return g.nodes.back().id;
    }
    GraphNode& N(NodeId id) {
        for (GraphNode& n : g.nodes) {
            if (n.id == id) return n;
        }
        return g.nodes.front();
    }
    void Set(NodeId id, uint16_t idx, double v) { N(id).params[idx].num = v; }
    GraphLink& Link(NodeId from, uint8_t fromPort, NodeId to, uint8_t toPort = 0) {
        GraphLink l{};
        l.id = g.nextLinkId++;
        l.fromNode = from;
        l.fromPort = fromPort;
        l.toNode = to;
        l.toPort = toPort;
        g.links.push_back(l);
        return g.links.back();
    }
};

bool Kinds(const RuleChain& c, std::initializer_list<AK> want) {
    if (c.actions.size() != want.size()) return false;
    size_t i = 0;
    for (AK k : want) {
        if (c.actions[i++].kind != k) return false;
    }
    return true;
}

bool HasDiag(const GraphCompileResult& r, DiagSeverity sev, NodeId node, LinkId link = kInvalidLink) {
    for (const GraphDiagnostic& d : r.diagnostics) {
        if (d.severity == sev && (node == kInvalidNode || d.node == node) && (link == kInvalidLink || d.link == link)) {
            return true;
        }
    }
    return false;
}

#define GC_CHECK(cond)                                                              \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::printf("    GraphCompiler check failed (line %d): %s\n", __LINE__, #cond); \
            return false;                                                           \
        }                                                                           \
    } while (0)

bool TestAutoclicker() {
    Builder b;
    const NodeId t = b.Add(NodeKind::MouseTrigger);   // X1, while held
    const NodeId c = b.Add(NodeKind::MouseClick);
    b.Set(c, p::MouseClick::Times, 0);
    b.Set(c, p::MouseClick::Timing, static_cast<double>(ClickTimingOpt::CpsDuty));
    b.Set(c, p::MouseClick::Cps, 25);
    b.Link(t, 0, c);
    const GraphCompileResult r = CompileGraph(b.g, "bank_01");
    GC_CHECK(r.ok && r.flowCount == 1U && r.profile.rules.size() == 1U);
    const RuleChain& rc = r.profile.rules[0];
    GC_CHECK(rc.enabled && rc.id == "n1");
    GC_CHECK(rc.trigger.type == TriggerType::MouseButton && rc.trigger.vkCode == 5U);
    GC_CHECK(rc.trigger.mode == TriggerMode::Hold);
    GC_CHECK(Kinds(rc, {AK::RepeatOutput}));
    GC_CHECK(rc.actions[0].repeatOutput.repeats == 0U && rc.actions[0].repeatOutput.vkCode == 1U);
    GC_CHECK(rc.actions[0].repeatOutput.timingMode == RepeatTimingMode::CpsDuty);
    // Slots: trigger 1, click 2, sorted by node id.
    GC_CHECK(r.nodeSlots.size() == 2U && r.nodeSlots[0].node == t && r.nodeSlots[1].node == c);
    GC_CHECK(r.SlotFor(t) == 1U && r.SlotFor(c) == 2U);
    GC_CHECK(rc.trigger.telemetrySlot == 1U && rc.actions[0].telemetrySlot == 2U);
    return true;
}

bool TestColorTrigger() {
    Builder b;
    const NodeId t = b.Add(NodeKind::ColorMatch);
    b.Set(t, p::ColorMatch::Tolerance, 40);
    b.Set(t, p::ColorMatch::ConfirmFrames, 3);
    const NodeId k = b.Add(NodeKind::Keystroke);
    b.Link(t, 0, k);
    const GraphCompileResult r = CompileGraph(b.g, "b");
    GC_CHECK(r.ok && r.profile.rules.size() == 1U);
    const RuleChain& rc = r.profile.rules[0];
    GC_CHECK(rc.trigger.type == TriggerType::AlwaysActive && rc.trigger.mode == TriggerMode::AlwaysActive);
    GC_CHECK(rc.conditions.nodes.size() == 1U && rc.conditions.nodes[0].kind == ConditionKind::ScreenRoi);
    const ScreenRoiCondition& roi = rc.conditions.nodes[0].screenRoi;
    GC_CHECK(roi.colorSpace == ColorSpaceMode::Rgb && roi.anchor == RoiAnchor::ScreenCenter);
    GC_CHECK(roi.targetColor[0] == 255.0f && roi.targetColor[1] == 50.0f && roi.targetColor[2] == 50.0f);
    GC_CHECK(roi.tolerance[0] == 40.0f && roi.persistenceFrames == 3U);
    GC_CHECK(Kinds(rc, {AK::KeyAction}) && rc.actions[0].keyAction.vkCode == 0x45U);
    // Arming key "while held" turns it into a key-held composite.
    b.Set(t, p::ColorMatch::Arming, static_cast<double>(ArmingOpt::WhileKeyHeld));
    const GraphCompileResult r2 = CompileGraph(b.g, "b");
    GC_CHECK(r2.profile.rules[0].trigger.mode == TriggerMode::Hold && r2.profile.rules[0].trigger.vkCode == 0x06U);
    return true;
}

bool TestRemapIntercept() {
    Builder b;
    const NodeId t = b.Add(NodeKind::InputIntercept); // Caps Lock, block, layer 0
    const NodeId k = b.Add(NodeKind::Keystroke);
    b.Set(k, p::Keystroke::Mode, static_cast<double>(KeyModeOpt::FollowTrigger));
    b.Set(k, p::Keystroke::Key, 0xA2); // L-Ctrl
    b.Link(t, 0, k);
    const GraphCompileResult r = CompileGraph(b.g, "b");
    GC_CHECK(r.ok && r.profile.rules.size() == 1U);
    const RuleChain& rc = r.profile.rules[0];
    GC_CHECK(rc.settings.suppressTrigger && rc.settings.layerGateMask == 1U);
    GC_CHECK(rc.trigger.vkCode == 0x14U && rc.trigger.mode == TriggerMode::Hold);
    GC_CHECK(Kinds(rc, {AK::KeyAction}) && rc.actions[0].keyAction.mode == KeyActionMode::HoldWhileHeld);
    const auto snap = mask::runtime::RuleCompiler::Compile(r.profile, 7ULL);
    GC_CHECK(snap != nullptr && snap->rules.size() == 1U);
    GC_CHECK(snap->rules[0].isPureKeyRemap && snap->rules[0].remapPrimaryTargetVk == 0xA2U);
    GC_CHECK(snap->IsVkSuppressed(0x14U));
    return true;
}

bool TestLoopsAndBranches() {
    // Key -> Loop(3) body -> Loop(2) body -> If (true: click, false: key) -> join Delay -> inner loop step
    // inner done -> outer loop step; outer done -> final Delay.
    Builder b;
    const NodeId t = b.Add(NodeKind::KeyTrigger);
    const NodeId outer = b.Add(NodeKind::LoopCount);
    b.Set(outer, p::LoopCount::Times, 3);
    const NodeId inner = b.Add(NodeKind::LoopCount);
    b.Set(inner, p::LoopCount::Times, 2);
    const NodeId iff = b.Add(NodeKind::IfElse);
    const NodeId click = b.Add(NodeKind::MouseClick, 0.0f);
    const NodeId key = b.Add(NodeKind::Keystroke, 100.0f);
    const NodeId join = b.Add(NodeKind::Delay);
    const NodeId fin = b.Add(NodeKind::Delay, 200.0f);
    b.Link(t, 0, outer);
    b.Link(outer, port::kLoopBody, inner);
    b.Link(inner, port::kLoopBody, iff);
    b.Link(iff, port::kIfTrue, click);
    b.Link(iff, port::kIfFalse, key);
    b.Link(click, 0, join);
    b.Link(key, 0, join);
    b.Link(join, 0, inner, port::kLoopInReset);
    b.Link(inner, port::kLoopDone, outer, port::kLoopInReset);
    b.Link(outer, port::kLoopDone, fin);
    const GraphCompileResult r = CompileGraph(b.g, "b");
    GC_CHECK(r.ok && r.profile.rules.size() == 1U);
    const RuleChain& rc = r.profile.rules[0];
    GC_CHECK(Kinds(rc, {AK::LoopStart, AK::LoopStart, AK::IfCheck, AK::RepeatOutput, AK::ElseBranch, AK::KeyAction,
                        AK::EndIf, AK::Wait, AK::LoopEnd, AK::LoopEnd, AK::Wait}));
    GC_CHECK(rc.actions[0].loopStart.count == 3U && rc.actions[1].loopStart.count == 2U);
    GC_CHECK(rc.actions[2].ifCheck.condition.stateCheck.kind == StateCheckKind::KeyHeld);
    GC_CHECK(r.SlotFor(join) != 0U && rc.actions[7].telemetrySlot == r.SlotFor(join));
    const auto snap = mask::runtime::RuleCompiler::Compile(r.profile, 8ULL);
    GC_CHECK(snap != nullptr && snap->actions.size() == rc.actions.size());
    GC_CHECK(snap->actions[0].jumpTargetA == 9U && snap->actions[2].jumpTargetA == 4U);
    // Nine nested loops are too deep.
    Builder d;
    NodeId prev = d.Add(NodeKind::KeyTrigger);
    for (int i = 0; i < 9; ++i) {
        const NodeId l = d.Add(NodeKind::LoopCount);
        d.Link(prev, i == 0 ? 0 : port::kLoopBody, l);
        prev = l;
    }
    const GraphCompileResult deep = CompileGraph(d.g, "b");
    GC_CHECK(!deep.ok && deep.profile.rules.empty() && HasDiag(deep, DiagSeverity::Error, prev));
    return true;
}

bool TestLinkSettingsAndBypass() {
    Builder b;
    const NodeId t = b.Add(NodeKind::KeyTrigger);
    const NodeId delay = b.Add(NodeKind::Delay);
    b.N(delay).disabled = true;
    const NodeId c = b.Add(NodeKind::MouseClick);
    GraphLink& l1 = b.Link(t, 0, delay);
    l1.delayMs = 5.0;
    l1.condition = EdgeCondition::KeyHeld;
    l1.condArg = 0xA0;
    b.Link(delay, 0, c);
    const GraphCompileResult r = CompileGraph(b.g, "b");
    GC_CHECK(r.ok && r.profile.rules.size() == 1U);
    const RuleChain& rc = r.profile.rules[0];
    GC_CHECK(Kinds(rc, {AK::IfCheck, AK::Wait, AK::RepeatOutput, AK::EndIf}));
    GC_CHECK(rc.actions[0].ifCheck.condition.stateCheck.vkCode == 0xA0U && rc.actions[1].wait.waitMs == 5.0);
    GC_CHECK(r.SlotFor(delay) == 0U && rc.actions[1].telemetrySlot == 0U); // Bypassed: no work, no slot
    GC_CHECK(!HasDiag(r, DiagSeverity::Info, delay));
    // Muted wire carries nothing; the click becomes unconnected.
    b.g.links[1].muted = true;
    const GraphCompileResult r2 = CompileGraph(b.g, "b");
    GC_CHECK(Kinds(r2.profile.rules[0], {AK::IfCheck, AK::Wait, AK::EndIf}));
    GC_CHECK(HasDiag(r2, DiagSeverity::Info, c));
    // Cancel previous -> restart concurrency.
    b.g.bank.concurrency = FlowConcurrency::Ignore;
    b.g.links[0].flow = FlowMode::CancelPrevious;
    GC_CHECK(CompileGraph(b.g, "b").profile.rules[0].settings.concurrency == ConcurrencyPolicy::Restart);
    return true;
}

bool TestCycleUntrustedAndDiagnostics() {
    Builder b;
    const NodeId t = b.Add(NodeKind::KeyTrigger);
    const NodeId c = b.Add(NodeKind::MouseClick);
    const NodeId d = b.Add(NodeKind::Delay);
    b.Link(t, 0, c);
    b.Link(c, 0, d);
    const LinkId back = b.Link(d, 0, c).id;
    const NodeId lonely = b.Add(NodeKind::Delay);
    const NodeId bare = b.Add(NodeKind::KeyTrigger);
    const GraphCompileResult r = CompileGraph(b.g, "b");
    GC_CHECK(!r.ok && HasDiag(r, DiagSeverity::Error, kInvalidNode, back));
    GC_CHECK(r.profile.rules.size() == 1U && r.profile.rules[0].id == "n" + std::to_string(bare));
    GC_CHECK(HasDiag(r, DiagSeverity::Info, lonely) && HasDiag(r, DiagSeverity::Info, bare));
    GC_CHECK(r.SlotFor(c) == 0U); // Not compiled -> no slot

    Builder u;
    const NodeId ut = u.Add(NodeKind::KeyTrigger);
    const NodeId cmd = u.Add(NodeKind::RunCommand);
    u.N(cmd).params[p::RunCommand::Command].text = "echo hi";
    u.N(cmd).untrusted = true;
    const NodeId loop = u.Add(NodeKind::LoopCount);
    u.Set(loop, p::LoopCount::Infinite, 1);
    const NodeId tap = u.Add(NodeKind::Keystroke);
    u.Set(tap, p::Keystroke::HoldMs, 0);
    const NodeId stop = u.Add(NodeKind::StopHalt);
    u.Set(stop, p::StopHalt::Scope, static_cast<double>(StopScopeOpt::EntireFlow));
    u.Link(ut, 0, cmd);
    u.Link(cmd, 0, loop);
    u.Link(loop, port::kLoopBody, tap);
    u.Link(loop, port::kLoopDone, stop);
    const GraphCompileResult ur = CompileGraph(u.g, "b");
    GC_CHECK(ur.ok && ur.hasUntrustedCommands && HasDiag(ur, DiagSeverity::Warning, cmd));
    GC_CHECK(HasDiag(ur, DiagSeverity::Warning, loop)); // Never waits
    const RuleChain& rc = ur.profile.rules[0];
    GC_CHECK(Kinds(rc, {AK::RunCommand, AK::LoopStart, AK::KeyAction, AK::LoopEnd, AK::StopFlow}));
    GC_CHECK(rc.actions[0].command.untrustedImport && rc.actions[0].command.commandText == "echo hi");
    GC_CHECK(rc.actions[4].stopFlow.scope == StopScope::EntireFlow);
    const auto snap = mask::runtime::RuleCompiler::Compile(ur.profile, 9ULL);
    GC_CHECK(snap != nullptr && snap->commands.size() == 1U && snap->commands[0].untrustedImport);
    GC_CHECK(snap->rules[0].telemetrySlot == ur.SlotFor(ut) && snap->rules[0].flowGroupId == ut);
    GC_CHECK(snap->actions[0].telemetrySlot == ur.SlotFor(cmd) && snap->actions[4].subMode == 1U);
    return true;
}

bool TestFanOutAndToggleFlow() {
    Builder b;
    const NodeId t = b.Add(NodeKind::KeyTrigger);
    b.Set(t, p::KeyTrigger::Mode, static_cast<double>(TriggerModeOpt::OnRelease));
    const NodeId a = b.Add(NodeKind::MouseClick, 0.0f);
    const NodeId c = b.Add(NodeKind::Keystroke, 50.0f);
    const NodeId later = b.Add(NodeKind::Delay, 100.0f);
    b.Link(t, 0, a);
    b.Link(t, 0, c).flow = FlowMode::Parallel;
    const LinkId latePar = b.Link(a, 0, later).id;
    b.g.links.back().flow = FlowMode::Parallel;
    // Second flow toggles the first.
    const NodeId t2 = b.Add(NodeKind::KeyTrigger);
    b.Set(t2, p::KeyTrigger::Key, 0x71);
    const NodeId tf = b.Add(NodeKind::ToggleFlow);
    b.Set(tf, p::ToggleFlow::Target, t);
    b.Link(t2, 0, tf);
    const GraphCompileResult r = CompileGraph(b.g, "b");
    GC_CHECK(r.ok && r.flowCount == 3U);
    const RuleChain& main = r.profile.rules[0];
    const RuleChain& par = r.profile.rules[1];
    GC_CHECK(main.trigger.mode == TriggerMode::Release && par.trigger.mode == TriggerMode::Release);
    GC_CHECK(Kinds(main, {AK::RepeatOutput, AK::Wait}) && Kinds(par, {AK::KeyAction}));
    GC_CHECK(main.settings.flowGroupId == t && par.settings.flowGroupId == t && main.id != par.id);
    GC_CHECK(main.trigger.telemetrySlot != 0U && par.trigger.telemetrySlot == 0U);
    GC_CHECK(HasDiag(r, DiagSeverity::Info, kInvalidNode, latePar));
    GC_CHECK(main.conditions.nodes.size() == 1U && par.conditions.nodes.size() == 1U);
    GC_CHECK(main.conditions.nodes[0].stateCheck.kind == StateCheckKind::VarCompare);
    const RuleChain& toggler = r.profile.rules[2];
    GC_CHECK(toggler.conditions.nodes.empty() && Kinds(toggler, {AK::SetVar}));
    GC_CHECK(toggler.actions[0].setVar.name == main.conditions.nodes[0].stateCheck.varName);
    const auto snap = mask::runtime::RuleCompiler::Compile(r.profile, 10ULL);
    GC_CHECK(snap != nullptr && snap->rules.size() == 3U && snap->rules[0].triggerMode == TriggerMode::Release);
    return true;
}

// A toggle with a tapping loop and, side by side, a loop that only checks a color and holds or lets go of
// a key: two chains, and no "never waits" warning, because the engine paces a pass that changes nothing.
bool TestToggleWithWatcher() {
    Builder b;
    const NodeId t = b.Add(NodeKind::KeyTrigger);
    b.Set(t, p::KeyTrigger::Mode, static_cast<double>(TriggerModeOpt::Toggle));
    const NodeId l1 = b.Add(NodeKind::LoopCount);
    b.Set(l1, p::LoopCount::Infinite, 1);
    const NodeId tap = b.Add(NodeKind::Keystroke);
    const NodeId l2 = b.Add(NodeKind::LoopCount, 200.0f);
    b.Set(l2, p::LoopCount::Infinite, 1);
    const NodeId check = b.Add(NodeKind::IfElse, 200.0f);
    b.Set(check, p::IfElse::Check, static_cast<double>(IfCheckOpt::ColorMatches));
    const NodeId down = b.Add(NodeKind::Keystroke, 200.0f);
    b.Set(down, p::Keystroke::Mode, static_cast<double>(KeyModeOpt::Press));
    const NodeId up = b.Add(NodeKind::Keystroke, 300.0f);
    b.Set(up, p::Keystroke::Mode, static_cast<double>(KeyModeOpt::Release));
    b.Link(t, 0, l1);
    b.Link(l1, 0, tap);
    b.Link(t, 0, l2).flow = FlowMode::Parallel;
    b.Link(l2, 0, check);
    b.Link(check, 0, down);
    b.Link(check, 1, up);
    const GraphCompileResult r = CompileGraph(b.g, "b");
    GC_CHECK(r.ok && r.profile.rules.size() == 2U);
    GC_CHECK(Kinds(r.profile.rules[1], {AK::LoopStart, AK::IfCheck, AK::KeyAction, AK::ElseBranch, AK::KeyAction, AK::EndIf, AK::LoopEnd}));
    GC_CHECK(!HasDiag(r, DiagSeverity::Warning, l2));
    // Pressing and letting go on every pass does flood, and still warns.
    b.g.links.back().fromNode = down;
    b.g.links.back().fromPort = 0;
    GC_CHECK(HasDiag(CompileGraph(b.g, "b"), DiagSeverity::Warning, l2));
    return true;
}

// "Send with" and its batch switch reach the engine from every press, and the inspector only offers what applies.
bool TestSendWith() {
    using mask::core::KeySend;
    namespace P = p::Keystroke;
    for (const KeyModeOpt mode : {KeyModeOpt::Tap, KeyModeOpt::HoldFor, KeyModeOpt::Press, KeyModeOpt::FollowTrigger}) {
        for (const KeySend want : {KeySend::Settings, KeySend::Device, KeySend::Windows, KeySend::WindowsSingle}) {
            Builder b;
            const NodeId t = b.Add(NodeKind::KeyTrigger);
            b.Set(t, p::KeyTrigger::Mode, static_cast<double>(TriggerModeOpt::WhileHeld));
            const NodeId k = b.Add(NodeKind::Keystroke);
            b.Set(k, P::Mode, static_cast<double>(mode));
            if (want != KeySend::Settings) {
                b.Set(k, P::Send, static_cast<double>(want == KeySend::Device ? KeySendOpt::VirtualKeyboard : KeySendOpt::Windows));
            }
            if (want == KeySend::WindowsSingle) b.Set(k, P::Batch, 0);
            b.Link(t, 0, k);
            const GraphCompileResult r = CompileGraph(b.g, "b");
            GC_CHECK(r.ok && r.profile.rules.size() == 1U && r.profile.rules[0].actions[0].keyAction.send == want);
            const auto snap = mask::runtime::RuleCompiler::Compile(r.profile);
            GC_CHECK(snap != nullptr && !snap->actions.empty() && snap->actions[0].send == want);
            GC_CHECK(!snap->rules[0].isAtomicSingleTap || snap->rules[0].atomicTapSend == want);
            GC_CHECK(!snap->rules[0].isPureKeyRemap || snap->rules[0].remapSend == want);
        }
    }
    Builder b;
    const NodeId t = b.Add(NodeKind::KeyTrigger);
    const NodeId one = b.Add(NodeKind::Keystroke);
    const NodeId two = b.Add(NodeKind::Keystroke, 100.0f);
    b.Link(t, 0, one);
    b.Link(one, 0, two);
    GC_CHECK(!HasDiag(CompileGraph(b.g, "b"), DiagSeverity::Warning, two));
    b.Set(two, P::Send, static_cast<double>(KeySendOpt::Windows));
    GC_CHECK(HasDiag(CompileGraph(b.g, "b"), DiagSeverity::Warning, two));

    const NodeDesc& d = Describe(NodeKind::Keystroke);
    auto params = DefaultParams(NodeKind::Keystroke);
    GC_CHECK(IsParamVisible(d, params, P::Send) && !IsParamVisible(d, params, P::Batch));
    params[P::Send].num = static_cast<double>(KeySendOpt::Windows);
    GC_CHECK(IsParamVisible(d, params, P::Batch));
    params[P::Mode].num = static_cast<double>(KeyModeOpt::Release);
    GC_CHECK(!IsParamVisible(d, params, P::Send) && !IsParamVisible(d, params, P::Batch));
    // A flow saved before these settings existed keeps working as it did.
    params.resize(P::Send);
    NormalizeParams(NodeKind::Keystroke, params);
    GC_CHECK(params.size() == P::Count && params[P::Send].num == 0.0 && params[P::Batch].num == 1.0);
    return true;
}

} // namespace

bool RunGraphCompilerSelfTest() noexcept {
    try {
        return TestAutoclicker() && TestColorTrigger() && TestRemapIntercept() && TestLoopsAndBranches() &&
               TestLinkSettingsAndBypass() && TestCycleUntrustedAndDiagnostics() && TestFanOutAndToggleFlow() &&
               TestToggleWithWatcher() && TestSendWith();
    } catch (const std::exception&) {
        return false;
    }
}

} // namespace mask::graph
