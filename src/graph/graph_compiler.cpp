// Graph compiler entry point: GraphData -> RuleProfile. One flow per enabled trigger node; each
// flow becomes one RuleChain (plus one per Parallel wire leaving the trigger). Maps trigger nodes
// onto TriggerNode/ConditionGroup/ChainSettings, gates toggleable flows, reports unconnected nodes
// and assigns telemetry slots. Body emission lives in graph_compiler_emit.cpp.

#include "graph_compiler_internal.hpp"

#include <algorithm>
#include <cmath>

namespace mask::graph {

using namespace mask::rules;
using namespace compiler_detail;

uint16_t GraphCompileResult::SlotFor(NodeId id) const noexcept {
    const auto it = std::lower_bound(nodeSlots.begin(), nodeSlots.end(), id,
                                     [](const NodeSlot& s, NodeId v) { return s.node < v; });
    return (it != nodeSlots.end() && it->node == id) ? it->slot : mask::core::kNoTelemetrySlot;
}

const GraphDiagnostic* GraphCompileResult::FirstDiagnosticFor(NodeId id) const noexcept {
    const GraphDiagnostic* best = nullptr;
    for (const GraphDiagnostic& d : diagnostics) {
        if (d.node == id && (best == nullptr || d.severity > best->severity)) {
            best = &d; // Most severe first, ties keep the earliest
        }
    }
    return best;
}

namespace {

[[nodiscard]] int Int(const GraphNode& n, uint16_t idx) noexcept {
    return static_cast<int>(std::lround(ParamNum(n, idx)));
}

struct TriggerSpec {
    RuleChain  chain{};
    FlowTraits traits{};
    bool       valid{true};
    bool       isTimer{false};
    double     timerMs{0.0};
};

void SetKeyTrigger(TriggerNode& t, uint16_t vk, const std::string& code) {
    t.vkCode = vk;
    t.codeStr = code.empty() ? VkToCodeString(vk) : code;
    t.type = IsMouseButtonVk(vk) ? TriggerType::MouseButton : TriggerType::Key;
}

[[nodiscard]] TriggerMode MapMode(int opt) noexcept {
    switch (static_cast<TriggerModeOpt>(opt)) {
    case TriggerModeOpt::OnPress:   return TriggerMode::Press;
    case TriggerModeOpt::OnRelease: return TriggerMode::Release;
    case TriggerModeOpt::Toggle:    return TriggerMode::Toggle;
    case TriggerModeOpt::WhileHeld:
    default:                        return TriggerMode::Hold;
    }
}

void ApplyArming(TriggerSpec& s, const GraphNode& n, uint16_t armingIdx, uint16_t armKeyIdx,
                 std::vector<GraphDiagnostic>& diags) {
    TriggerNode& t = s.chain.trigger;
    const auto arming = static_cast<ArmingOpt>(Int(n, armingIdx));
    const auto vk = static_cast<uint16_t>(Int(n, armKeyIdx));
    if (arming != ArmingOpt::Always && vk == 0U) {
        diags.push_back({DiagSeverity::Warning, n.id, kInvalidLink, L"Pick an arming key; the flow is always armed until then"});
    }
    if (arming == ArmingOpt::Always || vk == 0U) {
        t.type = TriggerType::AlwaysActive;
        t.mode = TriggerMode::AlwaysActive;
        return;
    }
    SetKeyTrigger(t, vk, ParamText(n, armKeyIdx));
    t.mode = (arming == ArmingOpt::ToggleKey) ? TriggerMode::Toggle : TriggerMode::Hold;
    s.traits.hasKey = true;
}

[[nodiscard]] TriggerSpec BuildTrigger(const GraphNode& n, const BankSettings& bank, std::vector<GraphDiagnostic>& diags) {
    TriggerSpec s{};
    RuleChain& c = s.chain;
    c.id = "n" + std::to_string(n.id);
    c.name = !n.name.empty() ? n.name : WideToUtf8(NodeTitle(n));
    c.enabled = true;
    c.settings.priority = static_cast<ChainPriority>(std::min<uint8_t>(static_cast<uint8_t>(bank.priority), 3U));
    switch (bank.concurrency) {
    case FlowConcurrency::Ignore:   c.settings.concurrency = ConcurrencyPolicy::Ignore; break;
    case FlowConcurrency::Queue:    c.settings.concurrency = ConcurrencyPolicy::Queue; break;
    case FlowConcurrency::Parallel: c.settings.concurrency = ConcurrencyPolicy::Parallel; break;
    case FlowConcurrency::Restart:
    default:                        c.settings.concurrency = ConcurrencyPolicy::Restart; break;
    }
    c.settings.releaseToAbort = bank.releasePolicy == ReleasePolicy::StopOnRelease;
    c.settings.flowGroupId = n.id;
    s.traits.trigger = n.id;

    auto deviceOf = [](const std::string& d) { return d.empty() ? std::string("any") : d; };

    switch (n.kind) {
    case NodeKind::MouseTrigger: {
        namespace P = p::MouseTrigger;
        const auto vk = static_cast<uint16_t>(Int(n, P::Button));
        SetKeyTrigger(c.trigger, vk, {});
        c.trigger.type = TriggerType::MouseButton;
        c.trigger.mode = MapMode(Int(n, P::Mode));
        c.settings.deviceId = deviceOf(ParamText(n, P::Device));
        c.settings.suppressTrigger = ParamNum(n, P::Suppress) != 0.0;
        s.traits.hasKey = true;
        break;
    }
    case NodeKind::KeyTrigger: {
        namespace P = p::KeyTrigger;
        const auto vk = static_cast<uint16_t>(Int(n, P::Key));
        if (vk == 0U) {
            diags.push_back({DiagSeverity::Warning, n.id, kInvalidLink, L"Pick a key for this trigger"});
            s.valid = false;
        }
        SetKeyTrigger(c.trigger, vk, ParamText(n, P::Key));
        c.trigger.mode = MapMode(Int(n, P::Mode));
        c.settings.deviceId = deviceOf(ParamText(n, P::Device));
        c.settings.suppressTrigger = ParamNum(n, P::Suppress) != 0.0;
        s.traits.hasKey = true;
        break;
    }
    case NodeKind::InputIntercept: {
        namespace P = p::InputIntercept;
        const auto vk = static_cast<uint16_t>(Int(n, P::Key));
        if (vk == 0U) {
            diags.push_back({DiagSeverity::Warning, n.id, kInvalidLink, L"Pick a key or button to intercept"});
            s.valid = false;
        }
        SetKeyTrigger(c.trigger, vk, ParamText(n, P::Key));
        c.trigger.mode = TriggerMode::Hold;
        c.category = CategoryHint::Remap;
        c.settings.deviceId = deviceOf(ParamText(n, P::Device));
        c.settings.suppressTrigger = ParamNum(n, P::Suppress) != 0.0;
        c.settings.layerGateMask = 1U << static_cast<uint32_t>(std::clamp(Int(n, P::Layer), 0, 3));
        s.traits.hasKey = true;
        break;
    }
    case NodeKind::ColorMatch: {
        namespace P = p::ColorMatch;
        RoiParams rp{};
        rp.monitor = Int(n, P::Monitor);
        rp.anchor = Int(n, P::Anchor);
        rp.x = Int(n, P::X);
        rp.y = Int(n, P::Y);
        rp.rgb = static_cast<uint32_t>(ParamNum(n, P::TargetColor)) & 0xFFFFFFU;
        rp.detect = Int(n, P::Detect);
        rp.sampling = Int(n, P::Sampling);
        rp.model = Int(n, P::ColorModel);
        rp.tolerance = ParamNum(n, P::Tolerance);
        rp.radius = Int(n, P::Radius);
        rp.confirmFrames = static_cast<uint32_t>(std::max(1, Int(n, P::ConfirmFrames)));
        rp.reactionMs = ParamNum(n, P::ReactionMs);
        c.category = CategoryHint::Trigger;
        c.conditions.nodes.push_back(MakeRoiCondition(rp));
        s.traits.hasCondition = true;
        ApplyArming(s, n, P::Arming, P::ArmKey, diags);
        break;
    }
    case NodeKind::TimerInterval: {
        namespace P = p::TimerInterval;
        s.isTimer = true;
        s.timerMs = std::max(1.0, ParamNum(n, P::IntervalMs));
        ApplyArming(s, n, P::Arming, P::ArmKey, diags);
        break;
    }
    case NodeKind::AudioLevel: {
        namespace P = p::AudioLevel;
        ConditionNode cond{};
        cond.kind = ConditionKind::AudioPeak;
        cond.audioPeak.band = static_cast<AudioBand>(std::clamp(Int(n, P::Band), 0, 3));
        cond.audioPeak.thresholdDb = static_cast<float>(ParamNum(n, P::ThresholdDb));
        cond.audioPeak.persistenceMs = static_cast<uint32_t>(std::max(0.0, ParamNum(n, P::HoldMs)));
        c.conditions.nodes.push_back(cond);
        c.trigger.type = TriggerType::AlwaysActive;
        c.trigger.mode = TriggerMode::AlwaysActive;
        s.traits.hasCondition = true;
        break;
    }
    default:
        s.valid = false;
        break;
    }
    s.traits.mode = c.trigger.mode;
    return s;
}

struct CompiledChain {
    RuleChain           chain;
    std::vector<NodeId> owners;
    NodeId              triggerOwner{kInvalidNode}; // Stamped on fire (primary chain only)
};

} // namespace

GraphCompileResult CompileGraph(const GraphData& data, const std::string& profileId) {
    GraphCompileResult r{};
    r.profile.profileId = profileId;
    r.profile.name = data.bank.name;
    r.profile.inheritsGlobal = false;
    r.profile.autoSwitch.enabled = data.bank.autoSwitch && !data.bank.autoSwitchExe.empty();
    r.profile.autoSwitch.matchExe = data.bank.autoSwitchExe;
    for (uint8_t i = 0; i < kLayerCount; ++i) {
        LayerDef l{};
        l.id = i;
        l.name = data.bank.layerNames[i].empty() ? ("Layer " + std::to_string(i)) : data.bank.layerNames[i];
        r.profile.layers.push_back(std::move(l));
    }
    r.profile.EnsureBaseLayer();

    const GraphIndex index(data);
    std::vector<CompiledChain> chains;
    std::unordered_set<NodeId> touched;
    std::unordered_set<NodeId> toggled;

    std::vector<const GraphNode*> triggers;
    for (const GraphNode& n : data.nodes) {
        if (IsTriggerKind(n.kind)) {
            triggers.push_back(&n);
        }
    }
    std::sort(triggers.begin(), triggers.end(), [](const GraphNode* a, const GraphNode* b) { return a->id < b->id; });

    for (const GraphNode* tp : triggers) {
        const GraphNode& t = *tp;
        if (t.disabled) {
            continue;
        }
        TriggerSpec spec = BuildTrigger(t, data.bank, r.diagnostics);
        if (!spec.valid) {
            touched.insert(t.id);
            continue;
        }

        const auto& outs = index.Outs(t.id, 0);
        std::vector<const GraphLink*> seq;
        std::vector<const GraphLink*> par;
        for (const GraphLink* l : outs) {
            (l->flow == FlowMode::Parallel ? par : seq).push_back(l);
        }
        if (outs.empty()) {
            r.diagnostics.push_back({DiagSeverity::Info, t.id, kInvalidLink, L"Nothing is connected to this trigger"});
        }

        // One chain for the sequential wires (always, so a bare trigger still blocks/claims its key)
        // and one per Parallel wire leaving the trigger.
        struct Part {
            std::vector<const GraphLink*> links;
            std::string                   suffix;
        };
        std::vector<Part> parts;
        if (!seq.empty() || par.empty()) {
            parts.push_back({seq, {}});
        }
        for (const GraphLink* l : par) {
            parts.push_back({{l}, ".p" + std::to_string(l->id)});
        }

        bool flowError = false;
        std::vector<CompiledChain> flowChains;
        std::unordered_set<NodeId> flowTouched;
        flowTouched.insert(t.id);
        for (size_t pi = 0; pi < parts.size(); ++pi) {
            FlowEmitter em(index, r, spec.traits, flowError);
            if (spec.isTimer) {
                ActionNode ls{};
                ls.kind = ActionNodeKind::LoopStart;
                ls.loopStart.count = 0U;
                em.Push(std::move(ls), kInvalidNode);
                ActionNode w{};
                w.kind = ActionNodeKind::Wait;
                w.wait.waitMs = spec.timerMs;
                em.Push(std::move(w), kInvalidNode);
                em.loopDepth = 1U;
            }
            em.EmitTargets(parts[pi].links, {});
            if (spec.isTimer) {
                ActionNode le{};
                le.kind = ActionNodeKind::LoopEnd;
                em.Push(std::move(le), kInvalidNode);
            }
            CompiledChain cc{};
            cc.chain = spec.chain;
            cc.chain.id += parts[pi].suffix;
            if (pi > 0U) {
                cc.chain.name += " (parallel)";
            }
            if (em.restart) {
                cc.chain.settings.concurrency = ConcurrencyPolicy::Restart;
            }
            if (em.releaseToAbort) {
                cc.chain.settings.releaseToAbort = true;
            }
            cc.chain.actions = std::move(em.actions);
            cc.owners = std::move(em.owners);
            cc.triggerOwner = (pi == 0U) ? t.id : kInvalidNode;
            flowChains.push_back(std::move(cc));
            flowTouched.insert(em.touched.begin(), em.touched.end());
            if (!flowError) {
                toggled.insert(em.toggledFlows.begin(), em.toggledFlows.end());
            }
        }
        touched.insert(flowTouched.begin(), flowTouched.end());
        if (flowError) {
            continue; // Error diagnostics already attached; the flow is not compiled
        }
        for (CompiledChain& cc : flowChains) {
            chains.push_back(std::move(cc));
        }
    }

    // Flows that a Toggle Flow node can switch off only run while their "__flow_off_<id>" var is 0.
    for (CompiledChain& cc : chains) {
        const NodeId group = cc.chain.settings.flowGroupId;
        if (!toggled.contains(group)) {
            continue;
        }
        if (cc.chain.conditions.nodes.size() >= kMaxConditionNodesPerGroup) {
            r.diagnostics.push_back({DiagSeverity::Warning, group, kInvalidLink, L"This flow cannot be turned off by Toggle Flow"});
            continue;
        }
        cc.chain.conditions.op = ConditionGroupOp::And;
        cc.chain.conditions.nodes.push_back(MakeVarCondition(FlowOffVar(group), CompareOp::Eq, 0.0));
    }

    // A key pressed two ways at once: the ways do not wait for each other, so its presses could mix.
    std::unordered_map<int, int> sendOfKey;
    for (const GraphNode& n : data.nodes) {
        namespace P = p::Keystroke;
        if (n.kind != NodeKind::Keystroke || n.disabled || !touched.contains(n.id) ||
            static_cast<KeyModeOpt>(static_cast<int>(ParamNum(n, P::Mode))) == KeyModeOpt::Release) {
            continue;
        }
        const int send = static_cast<int>(ParamNum(n, P::Send));
        const auto [it, first] = sendOfKey.try_emplace(static_cast<int>(ParamNum(n, P::Key)), send);
        if (!first && it->second != send) {
            r.diagnostics.push_back({DiagSeverity::Warning, n.id, kInvalidLink,
                                     L"Another node presses this key with a different Send with; pick the same in both"});
        }
    }

    // Diagnostics for nodes no enabled trigger reaches.
    for (const GraphNode& n : data.nodes) {
        if (!IsTriggerKind(n.kind) && !touched.contains(n.id)) {
            r.diagnostics.push_back({DiagSeverity::Info, n.id, kInvalidLink, L"Not connected to a trigger"});
        }
    }

    // Telemetry slots 1..N for every node that produced runtime work, in node id order.
    std::vector<NodeId> worked;
    for (const CompiledChain& cc : chains) {
        if (cc.triggerOwner != kInvalidNode) {
            worked.push_back(cc.triggerOwner);
        }
        for (NodeId o : cc.owners) {
            if (o != kInvalidNode) {
                worked.push_back(o);
            }
        }
    }
    std::sort(worked.begin(), worked.end());
    worked.erase(std::unique(worked.begin(), worked.end()), worked.end());
    const size_t maxSlots = mask::core::kGraphTelemetrySlots - 1U;
    for (size_t i = 0; i < worked.size() && i < maxSlots; ++i) {
        r.nodeSlots.push_back(NodeSlot{worked[i], static_cast<uint16_t>(i + 1U)});
    }
    for (CompiledChain& cc : chains) {
        cc.chain.trigger.telemetrySlot = r.SlotFor(cc.triggerOwner);
        for (size_t i = 0; i < cc.chain.actions.size(); ++i) {
            cc.chain.actions[i].telemetrySlot = r.SlotFor(cc.owners[i]);
        }
        r.profile.rules.push_back(std::move(cc.chain));
    }

    r.flowCount = static_cast<uint32_t>(r.profile.rules.size());
    r.ok = std::none_of(r.diagnostics.begin(), r.diagnostics.end(),
                        [](const GraphDiagnostic& d) { return d.severity == DiagSeverity::Error; });
    return r;
}

} // namespace mask::graph
