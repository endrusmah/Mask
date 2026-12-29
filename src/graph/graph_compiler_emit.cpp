// Graph compiler, body emission: walks a flow from its trigger and linearises the node graph into
// RuleChain actions. Branches become IfCheck / ElseBranch / EndIf with the shared continuation
// (join node) emitted once after EndIf; Loop Count / While Held become LoopStart / LoopEnd; link
// delays and conditions wrap the target; bypassed nodes pass the signal through.

#include "graph_compiler_internal.hpp"
#include "sensing/pixel_trigger_engine.hpp"

#include <algorithm>
#include <cmath>
#include <deque>

namespace mask::graph::compiler_detail {

using namespace mask::rules;

// =====================================================================================
//  GraphIndex
// =====================================================================================

namespace {

[[nodiscard]] uint64_t PortKey(NodeId id, uint8_t port) noexcept {
    return (static_cast<uint64_t>(id) << 8U) | port;
}

[[nodiscard]] int ParamInt(const GraphNode& n, uint16_t idx) noexcept {
    return static_cast<int>(std::lround(ParamNum(n, idx)));
}

[[nodiscard]] uint8_t JitterPct(const GraphNode& n, uint16_t idx) noexcept {
    return static_cast<uint8_t>(std::clamp(ParamInt(n, idx), 0, 50));
}

[[nodiscard]] std::optional<JitterConfig> Jitter(uint8_t pct) noexcept {
    if (pct == 0U) {
        return std::nullopt;
    }
    return JitterConfig{JitterMode::Uniform, pct};
}

[[nodiscard]] ActionNode Kind(ActionNodeKind k) {
    ActionNode a{};
    a.kind = k;
    return a;
}

[[nodiscard]] ActionNode MakeWait(double ms, uint8_t jitterPct) {
    ActionNode a = Kind(ActionNodeKind::Wait);
    a.wait.waitMs = (std::max)(0.0, ms);
    a.wait.jitterOverride = Jitter(jitterPct);
    return a;
}

[[nodiscard]] ActionNode MakeIf(ConditionNode c) {
    ActionNode a = Kind(ActionNodeKind::IfCheck);
    a.ifCheck.condition = std::move(c);
    return a;
}

[[nodiscard]] ActionNode MakeKey(KeyActionMode mode, uint16_t vk, double downMs, double upMs, uint8_t jitterPct) {
    ActionNode a = Kind(ActionNodeKind::KeyAction);
    a.keyAction.mode = mode;
    a.keyAction.vkCode = vk;
    a.keyAction.codeStr = VkToCodeString(vk);
    a.keyAction.downMs = (std::max)(0.0, downMs);
    a.keyAction.upMs = (std::max)(0.0, upMs);
    a.keyAction.jitterOverride = Jitter(jitterPct);
    return a;
}

[[nodiscard]] RoiParams RoiFrom(const GraphNode& n, uint16_t monitor, uint16_t anchor, uint16_t x, uint16_t y,
                                uint16_t color, uint16_t tolerance, uint16_t radius) noexcept {
    RoiParams p{};
    p.monitor = ParamInt(n, monitor);
    p.anchor = ParamInt(n, anchor);
    p.x = ParamInt(n, x);
    p.y = ParamInt(n, y);
    p.rgb = static_cast<uint32_t>(ParamNum(n, color)) & 0xFFFFFFU;
    p.tolerance = ParamNum(n, tolerance);
    p.radius = ParamInt(n, radius);
    return p;
}

} // namespace

GraphIndex::GraphIndex(const GraphData& data) : data_(data) {
    nodeIdx_.reserve(data.nodes.size());
    for (size_t i = 0; i < data.nodes.size(); ++i) {
        nodeIdx_.emplace(data.nodes[i].id, i);
    }
    for (const GraphLink& l : data.links) {
        if (l.muted) {
            continue;
        }
        const GraphNode* from = Node(l.fromNode);
        const GraphNode* to = Node(l.toNode);
        if (from == nullptr || to == nullptr) {
            continue;
        }
        if (l.fromPort >= Describe(from->kind).outputCount || l.toPort >= Describe(to->kind).inputCount) {
            continue;
        }
        outs_[PortKey(l.fromNode, l.fromPort)].push_back(&l);
    }
    for (auto& [key, list] : outs_) {
        std::stable_sort(list.begin(), list.end(), [this](const GraphLink* a, const GraphLink* b) {
            const float ya = Node(a->toNode)->y;
            const float yb = Node(b->toNode)->y;
            if (ya != yb) {
                return ya < yb;
            }
            return a->id < b->id;
        });
    }
}

const GraphNode* GraphIndex::Node(NodeId id) const noexcept {
    const auto it = nodeIdx_.find(id);
    return it != nodeIdx_.end() ? &data_.nodes[it->second] : nullptr;
}

const std::vector<const GraphLink*>& GraphIndex::Outs(NodeId id, uint8_t port) const noexcept {
    const auto it = outs_.find(PortKey(id, port));
    return it != outs_.end() ? it->second : empty_;
}

void GraphIndex::Successors(NodeId id, std::vector<NodeId>& out) const {
    const GraphNode* n = Node(id);
    if (n == nullptr) {
        return;
    }
    const uint8_t ports = Describe(n->kind).outputCount;
    for (uint8_t p = 0; p < ports; ++p) {
        for (const GraphLink* l : Outs(id, p)) {
            out.push_back(l->toNode);
        }
    }
}

// =====================================================================================
//  Condition builders
// =====================================================================================

bool IsMouseButtonVk(uint16_t vk) noexcept {
    return vk == 0x01U || vk == 0x02U || vk == 0x04U || vk == 0x05U || vk == 0x06U;
}

ConditionNode MakeRoiCondition(const RoiParams& p) {
    ConditionNode c{};
    c.kind = ConditionKind::ScreenRoi;
    auto& r = c.screenRoi;
    r.monitorIndex = static_cast<uint8_t>(std::clamp(p.monitor, 0, 7));
    switch (static_cast<AnchorOpt>(p.anchor)) {
    case AnchorOpt::FixedSpot:  r.anchor = RoiAnchor::Fixed; break;
    case AnchorOpt::NearCursor: r.anchor = RoiAnchor::CursorRelative; break;
    case AnchorOpt::ScreenCenter:
    default:                    r.anchor = RoiAnchor::ScreenCenter; break;
    }
    if (r.anchor != RoiAnchor::ScreenCenter) {
        r.offsetX = p.x;
        r.offsetY = p.y;
    }
    r.radiusPx = static_cast<uint8_t>(std::clamp(p.radius, 0, 15));
    r.matchMode = (p.detect == static_cast<int>(DetectOpt::ColorChanged)) ? RoiMatchMode::ColorChange
                                                                         : RoiMatchMode::ColorMatch;
    r.matchRule = (p.sampling == static_cast<int>(SamplingOpt::ZoneAverage))
        ? mask::core::ColorTriggerMatchRule::ZoneAverage
        : mask::core::ColorTriggerMatchRule::AnyPixel;
    r.persistenceFrames = (std::max)(p.confirmFrames, 1U);
    r.reactionDelayMs = (std::max)(0.0, p.reactionMs);

    const auto cr = static_cast<uint8_t>((p.rgb >> 16U) & 0xFFU);
    const auto cg = static_cast<uint8_t>((p.rgb >> 8U) & 0xFFU);
    const auto cb = static_cast<uint8_t>(p.rgb & 0xFFU);
    const float leeway = static_cast<float>(std::clamp(p.tolerance, 0.0, 255.0));
    // "Color leeway" is 0..255 in every model; it is rescaled to each model's native units.
    switch (static_cast<ColorModelOpt>(p.model)) {
    case ColorModelOpt::Hsv: {
        r.colorSpace = ColorSpaceMode::Hsv;
        float h = 0.0f, s = 0.0f, v = 0.0f;
        mask::triggers::PixelTriggerEngine::RgbToHsv(cr, cg, cb, h, s, v);
        r.targetColor[0] = h;
        r.targetColor[1] = s;
        r.targetColor[2] = v;
        r.tolerance[0] = leeway * (180.0f / 255.0f);
        r.tolerance[1] = leeway * (100.0f / 255.0f);
        r.tolerance[2] = leeway * (100.0f / 255.0f);
        break;
    }
    case ColorModelOpt::Perceptual: {
        r.colorSpace = ColorSpaceMode::CieLab;
        float l = 0.0f, a = 0.0f, b = 0.0f;
        mask::triggers::PixelTriggerEngine::RgbToLab(cr, cg, cb, l, a, b);
        r.targetColor[0] = l;
        r.targetColor[1] = a;
        r.targetColor[2] = b;
        const float t = leeway * (100.0f / 255.0f);
        r.tolerance[0] = t;
        r.tolerance[1] = t;
        r.tolerance[2] = t;
        break;
    }
    case ColorModelOpt::Rgb:
    default:
        r.colorSpace = ColorSpaceMode::Rgb;
        r.targetColor[0] = static_cast<float>(cr);
        r.targetColor[1] = static_cast<float>(cg);
        r.targetColor[2] = static_cast<float>(cb);
        r.tolerance[0] = leeway;
        r.tolerance[1] = leeway;
        r.tolerance[2] = leeway;
        break;
    }
    return c;
}

ConditionNode MakeStateCondition(StateCheckKind kind) {
    ConditionNode c{};
    c.kind = ConditionKind::StateCheck;
    c.stateCheck.kind = kind;
    return c;
}

ConditionNode MakeVarCondition(const std::string& var, CompareOp op, double v) {
    ConditionNode c = MakeStateCondition(StateCheckKind::VarCompare);
    c.stateCheck.varName = var;
    c.stateCheck.compareOp = op;
    c.stateCheck.compareVal = v;
    return c;
}

std::string FlowOffVar(NodeId triggerId) {
    return "__flow_off_" + std::to_string(triggerId);
}

std::string GateVar(const std::string& gateName) {
    return "gate:" + (gateName.empty() ? std::string("gate") : gateName);
}

// =====================================================================================
//  FlowEmitter
// =====================================================================================

FlowEmitter::FlowEmitter(const GraphIndex& index, GraphCompileResult& result, const FlowTraits& traits, bool& flowError)
    : index_(index), result_(result), traits_(traits), flowError_(flowError) {}

void FlowEmitter::Diag(DiagSeverity sev, NodeId node, LinkId link, const wchar_t* msg) {
    for (const GraphDiagnostic& d : result_.diagnostics) {
        if (d.node == node && d.link == link && d.message == msg) {
            return; // Same message already reported (node emitted twice, or by a sibling chain)
        }
    }
    result_.diagnostics.push_back(GraphDiagnostic{sev, node, link, msg});
}

void FlowEmitter::Fail(NodeId node, LinkId link, const wchar_t* msg) {
    Diag(DiagSeverity::Error, node, link, msg);
    flowError_ = true;
}

void FlowEmitter::Push(ActionNode a, NodeId owner) {
    actions.push_back(std::move(a));
    owners.push_back(owner);
}

bool FlowEmitter::OnPath(NodeId id) const noexcept {
    return Contains(path_, id);
}

NodeId FlowEmitter::FindJoin(const std::vector<std::vector<NodeId>>& groups, const std::vector<NodeId>& stop) const {
    if (groups.size() < 2U) {
        return kInvalidNode;
    }
    std::vector<std::vector<NodeId>> orders(groups.size());
    std::vector<std::unordered_set<NodeId>> sets(groups.size());
    std::vector<NodeId> succ;
    for (size_t g = 0; g < groups.size(); ++g) {
        std::deque<NodeId> q(groups[g].begin(), groups[g].end());
        while (!q.empty()) {
            const NodeId n = q.front();
            q.pop_front();
            if (Contains(stop, n) || !sets[g].insert(n).second) {
                continue;
            }
            orders[g].push_back(n);
            succ.clear();
            index_.Successors(n, succ);
            q.insert(q.end(), succ.begin(), succ.end());
        }
    }
    for (NodeId n : orders[0]) {
        bool all = true;
        for (size_t g = 1; g < sets.size() && all; ++g) {
            all = sets[g].contains(n);
        }
        if (all) {
            return n;
        }
    }
    return kInvalidNode;
}

void FlowEmitter::EmitTargets(const std::vector<const GraphLink*>& links, const std::vector<NodeId>& stop) {
    if (links.empty() || flowError_) {
        return;
    }
    if (links.size() == 1U) {
        EmitLink(*links[0], stop);
        return;
    }
    // Several wires from one port run in order (top to bottom); where they meet again, the shared
    // node runs once after all of them.
    std::vector<std::vector<NodeId>> groups;
    groups.reserve(links.size());
    for (const GraphLink* l : links) {
        groups.push_back({l->toNode});
    }
    const NodeId join = FindJoin(groups, stop);
    std::vector<NodeId> inner = stop;
    if (join != kInvalidNode) {
        inner.push_back(join);
    }
    for (const GraphLink* l : links) {
        EmitLink(*l, inner);
    }
    if (join != kInvalidNode) {
        EmitNode(join, nullptr, stop);
    }
}

ConditionNode FlowEmitter::LinkCondition(const GraphLink& l) const {
    switch (l.condition) {
    case EdgeCondition::LayerIs: {
        ConditionNode c = MakeStateCondition(StateCheckKind::LayerIs);
        c.stateCheck.layerId = static_cast<uint8_t>(std::clamp(l.condArg, 0, static_cast<int32_t>(kLayerCount) - 1));
        return c;
    }
    case EdgeCondition::KeyHeld: {
        ConditionNode c = MakeStateCondition(StateCheckKind::KeyHeld);
        c.stateCheck.vkCode = static_cast<uint16_t>(std::clamp(l.condArg, 0, 255));
        c.stateCheck.codeStr = l.condText;
        return c;
    }
    case EdgeCondition::Probability: {
        ConditionNode c = MakeStateCondition(StateCheckKind::RandomChance);
        c.stateCheck.compareVal = std::clamp(static_cast<double>(l.condArg), 0.0, 100.0);
        return c;
    }
    case EdgeCondition::Unconditional:
    default:
        return ConditionNode{};
    }
}

void FlowEmitter::EmitLink(const GraphLink& l, const std::vector<NodeId>& stop) {
    if (flowError_) {
        return;
    }
    if (l.flow == FlowMode::CancelPrevious) {
        restart = true;
    } else if (l.flow == FlowMode::Parallel) {
        Diag(DiagSeverity::Info, kInvalidNode, l.id,
             L"Runs in order here: parallel wires only split a flow right after its trigger");
    }
    const bool hasDelay = std::isfinite(l.delayMs) && l.delayMs > 0.0;
    const bool hasCond = l.condition != EdgeCondition::Unconditional;
    const uint8_t jitter = static_cast<uint8_t>((std::min)(l.delayJitterPct, uint8_t{50}));

    if (Contains(stop, l.toNode)) {
        // The wire ends at a shared node (branch join or loop step): only its delay can apply here.
        if (hasDelay) {
            Push(MakeWait(l.delayMs, jitter), kInvalidNode);
        }
        if (hasCond) {
            Diag(DiagSeverity::Warning, kInvalidNode, l.id,
                 L"This wire's condition is ignored because its target is shared with other wires");
        }
        return;
    }
    if (hasCond) {
        if (ifDepth >= kMaxNesting) {
            Fail(kInvalidNode, l.id, L"Too many nested conditions (8 at most)");
            return;
        }
        Push(MakeIf(LinkCondition(l)), kInvalidNode);
        ++ifDepth;
    }
    if (hasDelay) {
        Push(MakeWait(l.delayMs, jitter), kInvalidNode);
    }
    EmitNode(l.toNode, &l, stop);
    if (hasCond) {
        --ifDepth;
        Push(Kind(ActionNodeKind::EndIf), kInvalidNode);
    }
}

void FlowEmitter::Continue(NodeId id, uint8_t port, const std::vector<NodeId>& stop) {
    EmitTargets(index_.Outs(id, port), stop);
}

bool FlowEmitter::RangeWaits(size_t from, size_t to) const noexcept {
    for (size_t i = from; i < to && i < actions.size(); ++i) {
        const ActionNode& a = actions[i];
        switch (a.kind) {
        case ActionNodeKind::Wait:
            if (a.wait.waitMs > 0.0 || a.wait.waitUntilCondition) return true;
            break;
        case ActionNodeKind::RepeatOutput:
            if (a.repeatOutput.EffectiveDownMs() + a.repeatOutput.EffectiveUpMs() > 0.0) return true;
            break;
        case ActionNodeKind::KeyAction:
            if (a.keyAction.mode == KeyActionMode::Tap && a.keyAction.downMs + a.keyAction.upMs > 0.0) return true;
            break;
        case ActionNodeKind::PointerDelta:
            if (a.pointerDelta.durationMs > 0.0) return true;
            break;
        case ActionNodeKind::StopFlow:
            return true; // The loop ends the run
        default:
            break;
        }
    }
    return false;
}

// True when a pass may send output every time. A pass that only checks something, or holds and lets go of
// a key depending on a check, changes nothing most of the time and the engine paces it.
bool FlowEmitter::RangeFloods(size_t from, size_t to) const noexcept {
    uint16_t pressed = 0U;
    uint16_t released = 0U;
    for (size_t i = from; i < to && i < actions.size(); ++i) {
        const ActionNode& a = actions[i];
        switch (a.kind) {
        case ActionNodeKind::IfCheck:
        case ActionNodeKind::ElseBranch:
        case ActionNodeKind::EndIf:
            pressed = released = 0U;
            break;
        case ActionNodeKind::LoopStart:
        case ActionNodeKind::LoopEnd:
        case ActionNodeKind::SetVar:
        case ActionNodeKind::LayerAction:
            break;
        case ActionNodeKind::KeyAction:
            if (a.keyAction.mode == KeyActionMode::DownOnly) {
                pressed = a.keyAction.vkCode;
            } else if (a.keyAction.mode == KeyActionMode::UpOnly) {
                released = a.keyAction.vkCode;
            } else {
                return true;
            }
            if (pressed != 0U && pressed == released) return true;
            break;
        default:
            return true;
        }
    }
    return false;
}

void FlowEmitter::EmitBranches(NodeId owner, ConditionNode cond, uint8_t truePort, uint8_t falsePort,
                               const std::vector<NodeId>& stop) {
    const auto& tl = index_.Outs(owner, truePort);
    const auto& fl = index_.Outs(owner, falsePort);
    if (tl.empty() && fl.empty()) {
        return;
    }
    if (ifDepth >= kMaxNesting) {
        Fail(owner, kInvalidLink, L"Too many nested branches (8 at most)");
        return;
    }
    NodeId join = kInvalidNode;
    if (!tl.empty() && !fl.empty()) {
        std::vector<std::vector<NodeId>> groups(2);
        for (const GraphLink* l : tl) groups[0].push_back(l->toNode);
        for (const GraphLink* l : fl) groups[1].push_back(l->toNode);
        join = FindJoin(groups, stop);
    }
    std::vector<NodeId> inner = stop;
    if (join != kInvalidNode) {
        inner.push_back(join);
    }
    ++ifDepth;
    if (!tl.empty()) {
        Push(MakeIf(std::move(cond)), owner);
        EmitTargets(tl, inner);
        if (!fl.empty()) {
            Push(Kind(ActionNodeKind::ElseBranch), kInvalidNode);
            EmitTargets(fl, inner);
        }
    } else {
        cond.invert = !cond.invert;
        Push(MakeIf(std::move(cond)), owner);
        EmitTargets(fl, inner);
    }
    Push(Kind(ActionNodeKind::EndIf), kInvalidNode);
    --ifDepth;
    if (join != kInvalidNode) {
        EmitNode(join, nullptr, stop);
    }
}

void FlowEmitter::EmitGuarded(NodeId owner, ConditionNode cond, std::vector<ActionNode> pre,
                              const std::vector<NodeId>& stop) {
    if (ifDepth >= kMaxNesting) {
        Fail(owner, kInvalidLink, L"Too many nested branches (8 at most)");
        return;
    }
    Push(MakeIf(std::move(cond)), owner);
    for (ActionNode& a : pre) {
        Push(std::move(a), owner);
    }
    ++ifDepth;
    Continue(owner, 0, stop);
    --ifDepth;
    Push(Kind(ActionNodeKind::EndIf), kInvalidNode);
}

void FlowEmitter::EmitLoop(const GraphNode& n, LoopStartData data, const std::vector<NodeId>& stop) {
    if (loopDepth >= kMaxNesting) {
        Fail(n.id, kInvalidLink, L"Too many nested loops (8 at most)");
        return;
    }
    ActionNode ls = Kind(ActionNodeKind::LoopStart);
    const bool unbounded = data.count == 0U || data.whileHeld || data.hasWhileCondition;
    ls.loopStart = std::move(data);
    Push(std::move(ls), n.id);
    const size_t bodyStart = actions.size();
    std::vector<NodeId> inner = stop;
    inner.push_back(n.id); // A wire back into this node is the loop step
    ++loopDepth;
    Continue(n.id, port::kLoopBody, inner);
    --loopDepth;
    if (unbounded && RangeFloods(bodyStart, actions.size()) && !RangeWaits(bodyStart, actions.size())) {
        Diag(DiagSeverity::Warning, n.id, kInvalidLink, L"This loop never waits; it will run as fast as possible");
    }
    Push(Kind(ActionNodeKind::LoopEnd), kInvalidNode);
    Continue(n.id, port::kLoopDone, stop);
}

ConditionNode FlowEmitter::IfElseCondition(const GraphNode& n) {
    namespace P = p::IfElse;
    ConditionNode c{};
    switch (static_cast<IfCheckOpt>(ParamInt(n, P::Check))) {
    case IfCheckOpt::KeyHeld:
        c = MakeStateCondition(StateCheckKind::KeyHeld);
        c.stateCheck.vkCode = static_cast<uint16_t>(ParamInt(n, P::Key));
        c.stateCheck.codeStr = ParamText(n, P::Key);
        if (c.stateCheck.vkCode == 0U) {
            Diag(DiagSeverity::Warning, n.id, kInvalidLink, L"Pick a key to check");
        }
        break;
    case IfCheckOpt::ColorMatches:
        c = MakeRoiCondition(RoiFrom(n, P::Monitor, P::Anchor, P::X, P::Y, P::TargetColor, P::Tolerance, P::Radius));
        break;
    case IfCheckOpt::LayerIs:
        c = MakeStateCondition(StateCheckKind::LayerIs);
        c.stateCheck.layerId = static_cast<uint8_t>(std::clamp(ParamInt(n, P::Layer), 0, 3));
        break;
    case IfCheckOpt::StateGateIs:
        c = MakeVarCondition(GateVar(ParamText(n, P::GateName)), CompareOp::Ne, 0.0);
        break;
    case IfCheckOpt::FlowActive: {
        const auto ref = static_cast<NodeId>(ParamInt(n, P::FlowRef));
        const GraphNode* t = index_.Node(ref);
        if (t == nullptr || !IsTriggerKind(t->kind)) {
            Diag(DiagSeverity::Warning, n.id, kInvalidLink, L"Pick a flow to check");
        }
        c = MakeVarCondition(FlowOffVar(ref), CompareOp::Eq, 0.0);
        break;
    }
    case IfCheckOpt::RandomChance:
    default:
        c = MakeStateCondition(StateCheckKind::RandomChance);
        c.stateCheck.compareVal = std::clamp(ParamNum(n, P::Chance), 0.0, 100.0);
        break;
    }
    c.invert = ParamNum(n, P::Negate) != 0.0;
    return c;
}

void FlowEmitter::EmitNode(NodeId id, const GraphLink* via, const std::vector<NodeId>& stop) {
    if (flowError_) {
        return;
    }
    if (actions.size() > kMaxFlowActions) {
        if (!tooLarge_) {
            tooLarge_ = true;
            Fail(traits_.trigger, kInvalidLink, L"This flow is too large to run; split it into smaller flows");
        }
        return;
    }
    if (OnPath(id)) {
        Fail(via != nullptr ? via->toNode : id, via != nullptr ? via->id : kInvalidLink,
             L"This wire makes a loop. Loops must go through a Loop Count or While Held node");
        return;
    }
    const GraphNode* np = index_.Node(id);
    if (np == nullptr) {
        return;
    }
    const GraphNode& n = *np;
    touched.insert(id);
    path_.push_back(id);

    if (IsTriggerKind(n.kind)) {
        // Triggers have no inputs; nothing can lead here.
    } else if (n.disabled) {
        // Bypassed: the signal passes straight through (first output for multi-output nodes).
        if (n.kind == NodeKind::LoopCount || n.kind == NodeKind::WhileHeld) {
            std::vector<NodeId> inner = stop;
            inner.push_back(id);
            Continue(id, port::kLoopBody, inner);
            Continue(id, port::kLoopDone, stop);
        } else if (Describe(n.kind).outputCount > 0U) {
            Continue(id, 0, stop);
        }
    } else {
        switch (n.kind) {
        case NodeKind::IfElse:
            EmitBranches(id, IfElseCondition(n), port::kIfTrue, port::kIfFalse, stop);
            break;
        case NodeKind::RandomChance: {
            ConditionNode c = MakeStateCondition(StateCheckKind::RandomChance);
            c.stateCheck.compareVal = std::clamp(ParamNum(n, p::RandomChance::Percent), 0.0, 100.0);
            EmitBranches(id, std::move(c), port::kChancePass, port::kChanceFail, stop);
            break;
        }
        case NodeKind::LoopCount: {
            LoopStartData d{};
            const bool infinite = ParamNum(n, p::LoopCount::Infinite) != 0.0;
            d.count = infinite ? 0U : static_cast<uint32_t>(std::clamp(ParamInt(n, p::LoopCount::Times), 1, 100000));
            EmitLoop(n, std::move(d), stop);
            break;
        }
        case NodeKind::WhileHeld: {
            LoopStartData d{};
            const auto vk = static_cast<uint16_t>(ParamInt(n, p::WhileHeld::Key));
            if (vk == 0U) {
                d.whileHeld = true; // The flow's own trigger key
                if (!traits_.hasKey) {
                    Diag(DiagSeverity::Warning, n.id, kInvalidLink,
                         L"This flow's trigger has no key, so this loop never ends; pick a key");
                }
            } else {
                d.hasWhileCondition = true;
                d.whileCondition = MakeStateCondition(StateCheckKind::KeyHeld);
                d.whileCondition.stateCheck.vkCode = vk;
                d.whileCondition.stateCheck.codeStr = ParamText(n, p::WhileHeld::Key);
            }
            EmitLoop(n, std::move(d), stop);
            break;
        }
        case NodeKind::StateGate: {
            const std::string var = GateVar(ParamText(n, p::StateGate::Name));
            const auto op = static_cast<GateOpOpt>(ParamInt(n, p::StateGate::Op));
            if (op == GateOpOpt::PassIfOn || op == GateOpOpt::PassIfOff) {
                EmitGuarded(id, MakeVarCondition(var, op == GateOpOpt::PassIfOn ? CompareOp::Ne : CompareOp::Eq, 0.0),
                            {}, stop);
            } else {
                ActionNode a = Kind(ActionNodeKind::SetVar);
                a.setVar.name = var;
                a.setVar.op = (op == GateOpOpt::Toggle) ? SetVarOp::Toggle : SetVarOp::Set;
                a.setVar.value = (op == GateOpOpt::SetOn) ? 1.0 : 0.0;
                Push(std::move(a), id);
                Continue(id, 0, stop);
            }
            break;
        }
        case NodeKind::Cooldown: {
            const std::string name = "__cd_" + std::to_string(id);
            ConditionNode c = MakeStateCondition(StateCheckKind::CooldownReady);
            c.stateCheck.varName = name;
            ActionNode start = Kind(ActionNodeKind::StartCooldown);
            start.startCooldown.name = name;
            start.startCooldown.durationMs = static_cast<uint32_t>(std::clamp(ParamNum(n, p::Cooldown::DurationMs), 0.0, 600000.0));
            std::vector<ActionNode> pre;
            pre.push_back(std::move(start));
            EmitGuarded(id, std::move(c), std::move(pre), stop);
            break;
        }
        case NodeKind::WaitForColor: {
            namespace P = p::WaitForColor;
            RoiParams rp = RoiFrom(n, P::Monitor, P::Anchor, P::X, P::Y, P::TargetColor, P::Tolerance, P::Radius);
            rp.detect = ParamInt(n, P::Detect);
            rp.sampling = ParamInt(n, P::Sampling);
            rp.model = ParamInt(n, P::ColorModel);
            const ConditionNode cond = MakeRoiCondition(rp);
            ActionNode w = Kind(ActionNodeKind::Wait);
            w.wait.waitMs = 0.0;
            w.wait.waitUntilCondition = true;
            w.wait.condition = cond;
            w.wait.timeoutMs = static_cast<uint32_t>(std::clamp(ParamNum(n, P::TimeoutMs), 0.0, 600000.0));
            Push(std::move(w), id);
            EmitBranches(id, cond, port::kWaitMatched, port::kWaitTimeout, stop);
            break;
        }
        case NodeKind::StopHalt: {
            ActionNode a = Kind(ActionNodeKind::StopFlow);
            switch (static_cast<StopScopeOpt>(ParamInt(n, p::StopHalt::Scope))) {
            case StopScopeOpt::EntireFlow: a.stopFlow.scope = StopScope::EntireFlow; break;
            case StopScopeOpt::AllFlows:   a.stopFlow.scope = StopScope::AllFlows; break;
            case StopScopeOpt::ThisBranch:
            default:                       a.stopFlow.scope = StopScope::ThisRun; break;
            }
            Push(std::move(a), id);
            break;
        }
        default:
            EmitAction(n);
            Continue(id, 0, stop);
            break;
        }
    }
    path_.pop_back();
}

void FlowEmitter::EmitMouseClick(const GraphNode& n) {
    namespace P = p::MouseClick;
    const auto vk = static_cast<uint16_t>(ParamInt(n, P::Button));
    const auto action = static_cast<ClickActionOpt>(ParamInt(n, P::Action));
    if (action == ClickActionOpt::Press || action == ClickActionOpt::Release) {
        Push(MakeKey(action == ClickActionOpt::Press ? KeyActionMode::DownOnly : KeyActionMode::UpOnly, vk, 0.0, 0.0, 0U),
             n.id);
        return;
    }
    ActionNode a = Kind(ActionNodeKind::RepeatOutput);
    auto& ro = a.repeatOutput;
    ro.vkCode = vk;
    ro.codeStr = VkToCodeString(vk);
    if (static_cast<ClickTimingOpt>(ParamInt(n, P::Timing)) == ClickTimingOpt::CpsDuty) {
        ro.timingMode = RepeatTimingMode::CpsDuty;
        ro.cps = (std::max)(0.1, ParamNum(n, P::Cps));
        ro.dutyPct = std::clamp(ParamNum(n, P::Duty), 1.0, 99.0);
        ro.SyncDownUpFromCpsDuty();
    } else {
        ro.timingMode = RepeatTimingMode::DownUpMs;
        ro.downMs = (std::max)(0.0, ParamNum(n, P::HoldMs));
        ro.upMs = (std::max)(0.0, ParamNum(n, P::ReleaseMs));
        ro.SyncCpsDutyFromDownUp();
    }
    ro.mouseDeltaX = ParamInt(n, P::DeltaX);
    ro.mouseDeltaY = ParamInt(n, P::DeltaY);
    ro.jitterOverride = Jitter(JitterPct(n, P::Jitter));
    const auto times = static_cast<uint32_t>((std::max)(0, ParamInt(n, P::Times)));

    if (action == ClickActionOpt::Double) {
        ro.repeats = 2U * (std::max)(times, 1U);
        Push(std::move(a), n.id);
        return;
    }
    if (times > 0U) {
        ro.repeats = times;
        Push(std::move(a), n.id);
        return;
    }
    // Times = 0: click until the trigger is released.
    using TM = TriggerMode;
    if (traits_.hasCondition) {
        releaseToAbort = true; // Screen/audio (or key + condition) flows stop when the condition ends
    } else if (traits_.hasKey && traits_.mode != TM::Hold && traits_.mode != TM::Toggle) {
        // Press / release triggers: repeat single clicks while the trigger key stays held.
        ActionNode loop = Kind(ActionNodeKind::LoopStart);
        loop.loopStart.whileHeld = true;
        Push(std::move(loop), n.id);
        ro.repeats = 1U;
        Push(std::move(a), n.id);
        Push(Kind(ActionNodeKind::LoopEnd), kInvalidNode);
        return;
    } else if (!traits_.hasKey) {
        Diag(DiagSeverity::Warning, n.id, kInvalidLink, L"Clicks until stopped: nothing in this flow releases it");
    }
    ro.repeats = 0U;
    Push(std::move(a), n.id);
}

void FlowEmitter::EmitKeystroke(const GraphNode& n) {
    namespace P = p::Keystroke;
    using mask::core::KeySend;
    KeySend send = KeySend::Settings;
    switch (static_cast<KeySendOpt>(ParamInt(n, P::Send))) {
    case KeySendOpt::VirtualKeyboard: send = KeySend::Device; break;
    case KeySendOpt::Windows: send = ParamInt(n, P::Batch) != 0 ? KeySend::Windows : KeySend::WindowsSingle; break;
    case KeySendOpt::Settings:
    default: break;
    }
    const auto makeKey = [send](KeyActionMode mode, uint16_t key, double downMs, double upMs, uint8_t jitterPct) {
        ActionNode a = MakeKey(mode, key, downMs, upMs, jitterPct);
        a.keyAction.send = send;
        return a;
    };
    const auto vk = static_cast<uint16_t>(ParamInt(n, P::Key));
    if (vk == 0U) {
        Diag(DiagSeverity::Warning, n.id, kInvalidLink, L"Pick a key to press");
        return;
    }
    const double hold = ParamNum(n, P::HoldMs);
    const uint8_t jitter = JitterPct(n, P::Jitter);
    switch (static_cast<KeyModeOpt>(ParamInt(n, P::Mode))) {
    case KeyModeOpt::Tap: {
        const auto times = static_cast<uint32_t>(std::clamp(ParamInt(n, P::Times), 1, 100000));
        if (times <= 1U) {
            Push(makeKey(KeyActionMode::Tap, vk, hold, 0.0, jitter), n.id);
            return;
        }
        ActionNode loop = Kind(ActionNodeKind::LoopStart);
        loop.loopStart.count = times;
        Push(std::move(loop), n.id);
        Push(makeKey(KeyActionMode::Tap, vk, hold, ParamNum(n, P::GapMs), jitter), n.id);
        Push(Kind(ActionNodeKind::LoopEnd), kInvalidNode);
        return;
    }
    case KeyModeOpt::HoldFor:
        Push(makeKey(KeyActionMode::Tap, vk, hold, 0.0, jitter), n.id);
        return;
    case KeyModeOpt::Press:
        Push(makeKey(KeyActionMode::DownOnly, vk, 0.0, 0.0, 0U), n.id);
        return;
    case KeyModeOpt::Release:
        Push(makeKey(KeyActionMode::UpOnly, vk, 0.0, 0.0, 0U), n.id);
        return;
    case KeyModeOpt::FollowTrigger:
    default:
        if (!traits_.hasKey || traits_.mode != TriggerMode::Hold) {
            Diag(DiagSeverity::Warning, n.id, kInvalidLink,
                 L"Follow trigger works when the trigger fires While held");
        }
        Push(makeKey(KeyActionMode::HoldWhileHeld, vk, 0.0, 0.0, 0U), n.id);
        return;
    }
}

void FlowEmitter::EmitAction(const GraphNode& n) {
    switch (n.kind) {
    case NodeKind::MouseClick:
        EmitMouseClick(n);
        break;
    case NodeKind::Keystroke:
        EmitKeystroke(n);
        break;
    case NodeKind::MouseMove: {
        namespace P = p::MouseMove;
        ActionNode a = Kind(ActionNodeKind::PointerDelta);
        auto& pd = a.pointerDelta;
        pd.durationMs = (std::max)(0.0, ParamNum(n, P::DurationMs));
        if (static_cast<MoveModeOpt>(ParamInt(n, P::Mode)) == MoveModeOpt::Absolute) {
            pd.mode = PointerDeltaMode::AbsoluteMove;
            pd.absX = ParamInt(n, P::AbsX);
            pd.absY = ParamInt(n, P::AbsY);
        } else {
            const auto dx = static_cast<float>(ParamInt(n, P::Dx));
            const auto dy = static_cast<float>(ParamInt(n, P::Dy));
            pd.mode = PointerDeltaMode::RelativeBezier;
            pd.curve = {{0.0f, 0.0f}, {dx * 0.5f, dy * 0.5f}, {dx, dy}};
        }
        Push(std::move(a), n.id);
        break;
    }
    case NodeKind::MouseScroll: {
        ActionNode a = Kind(ActionNodeKind::PointerDelta);
        auto& pd = a.pointerDelta;
        pd.mode = PointerDeltaMode::Scroll;
        pd.durationMs = 0.0;
        const int ticks = std::clamp(ParamInt(n, p::MouseScroll::Ticks), 1, 100);
        switch (static_cast<ScrollDirOpt>(ParamInt(n, p::MouseScroll::Direction))) {
        case ScrollDirOpt::Up:    pd.scrollWheel = ticks; break;
        case ScrollDirOpt::Down:  pd.scrollWheel = -ticks; break;
        case ScrollDirOpt::Left:  pd.scrollPan = -ticks; break;
        case ScrollDirOpt::Right: pd.scrollPan = ticks; break;
        }
        Push(std::move(a), n.id);
        break;
    }
    case NodeKind::Delay:
        Push(MakeWait(ParamNum(n, p::Delay::Ms), JitterPct(n, p::Delay::Jitter)), n.id);
        break;
    case NodeKind::WarpToMonitor: {
        ActionNode a = Kind(ActionNodeKind::WarpToMonitor);
        a.warpToMonitor.monitorIdx = std::clamp(ParamInt(n, p::WarpToMonitor::Monitor), 0, 7);
        if (static_cast<WarpPlaceOpt>(ParamInt(n, p::WarpToMonitor::Placement)) == WarpPlaceOpt::KeepRelative) {
            Diag(DiagSeverity::Warning, n.id, kInvalidLink,
                 L"Keep relative is not supported yet; the pointer goes to the screen center");
        }
        Push(std::move(a), n.id);
        break;
    }
    case NodeKind::LaunchApp:
    case NodeKind::RunCommand: {
        std::string text;
        ActionNodeKind kind = ActionNodeKind::RunCommand;
        if (n.kind == NodeKind::LaunchApp) {
            const std::string& path = ParamText(n, p::LaunchApp::Path);
            const std::string& args = ParamText(n, p::LaunchApp::Args);
            if (path.empty()) {
                Diag(DiagSeverity::Warning, n.id, kInvalidLink, L"Choose a program to launch");
                return;
            }
            if (args.empty()) {
                kind = ActionNodeKind::LaunchProgram;
                text = path;
            } else {
                // The program launcher takes no arguments: start it through the shell instead.
                text = "start \"\" \"" + path + "\" " + args;
            }
        } else {
            text = ParamText(n, p::RunCommand::Command);
            if (text.empty()) {
                Diag(DiagSeverity::Warning, n.id, kInvalidLink, L"Type a command to run");
                return;
            }
        }
        ActionNode a = Kind(kind);
        a.command.commandText = std::move(text);
        a.command.untrustedImport = n.untrusted;
        if (n.untrusted) {
            result_.hasUntrustedCommands = true;
            Diag(DiagSeverity::Warning, n.id, kInvalidLink, L"Imported command: confirm it in the inspector before it can run");
        }
        Push(std::move(a), n.id);
        break;
    }
    case NodeKind::SwitchLayer: {
        ActionNode a = Kind(ActionNodeKind::LayerAction);
        a.layerAction.targetLayer = static_cast<uint8_t>(std::clamp(ParamInt(n, p::SwitchLayer::Layer), 0, 3));
        switch (static_cast<LayerModeOpt>(ParamInt(n, p::SwitchLayer::Mode))) {
        case LayerModeOpt::HoldWhileTriggerHeld: a.layerAction.mode = LayerActionMode::Momentary; break;
        case LayerModeOpt::Toggle:               a.layerAction.mode = LayerActionMode::Toggle; break;
        case LayerModeOpt::OneShot:              a.layerAction.mode = LayerActionMode::OneShot; break;
        case LayerModeOpt::Set:
        default:                                 a.layerAction.mode = LayerActionMode::Set; break;
        }
        Push(std::move(a), n.id);
        break;
    }
    case NodeKind::ToggleFlow: {
        const auto target = static_cast<NodeId>(ParamInt(n, p::ToggleFlow::Target));
        const GraphNode* t = index_.Node(target);
        if (t == nullptr || !IsTriggerKind(t->kind)) {
            Diag(DiagSeverity::Warning, n.id, kInvalidLink, L"Pick a flow to turn on or off");
            return;
        }
        ActionNode a = Kind(ActionNodeKind::SetVar);
        a.setVar.name = FlowOffVar(target);
        switch (static_cast<FlowOpOpt>(ParamInt(n, p::ToggleFlow::Op))) {
        case FlowOpOpt::Enable:  a.setVar.op = SetVarOp::Set; a.setVar.value = 0.0; break;
        case FlowOpOpt::Disable: a.setVar.op = SetVarOp::Set; a.setVar.value = 1.0; break;
        case FlowOpOpt::Toggle:
        default:                 a.setVar.op = SetVarOp::Toggle; break;
        }
        toggledFlows.insert(target);
        Push(std::move(a), n.id);
        break;
    }
    default:
        Diag(DiagSeverity::Warning, n.id, kInvalidLink, L"This node cannot run here");
        break;
    }
}

} // namespace mask::graph::compiler_detail
