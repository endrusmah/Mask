// Legacy migration: converts a rule-chain RuleProfile (workspace.v3.json era) into a node graph.
//
// Each RuleChain becomes one flow: trigger -> (cooldown) -> (layer gate) -> condition checks ->
// action nodes chained through their ports. Block steps map to graph structure:
//   LoopStart..LoopEnd       -> Loop Count (or While Held) with the steps on `body`, continuing
//                               from `done`
//   IfCheck / Else / EndIf   -> If / Else with the branches on `true` / `false`, both rejoining
//                               the next step
// A ScreenRoi (or AudioPeak) condition on an always-active rule becomes the trigger itself
// (Color Match / Audio Level). Legacy features without a node (chords, SOCD, gamepad output,
// radial menus, variables, profile switching...) are skipped and the trigger name gets
// " (some steps not imported)" so nothing disappears silently. Flows are laid out top to bottom.

#include "graph/graph_store.hpp"

#include "graph/graph_document.hpp"
#include "graph/graph_layout.hpp"
#include "graph/node_catalog.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace mask::graph {
namespace {

using namespace mask::rules;

constexpr const char* kSkippedSuffix = " (some steps not imported)";
constexpr int kMaxBlockDepth = 16;

using Ports = std::vector<std::pair<NodeId, uint8_t>>;

bool IsMouseVk(uint16_t vk) noexcept {
    return vk == 1 || vk == 2 || vk == 4 || vk == 5 || vk == 6;
}

std::string CodeFor(uint16_t vk, const std::string& code) {
    if (!code.empty()) {
        return code;
    }
    return vk != 0 ? VkToCodeString(vk) : std::string{};
}

double JitterOption(const std::optional<JitterConfig>& j) noexcept {
    if (!j.has_value() || j->mode == JitterMode::Exact || j->percent == 0) {
        return 0.0;
    }
    static constexpr int kOpts[] = {5, 10, 20, 35};
    int best = 5;
    for (const int o : kOpts) {
        if (std::abs(o - static_cast<int>(j->percent)) < std::abs(best - static_cast<int>(j->percent))) {
            best = o;
        }
    }
    return static_cast<double>(best);
}

double RgbOf(const float c[3]) noexcept {
    const auto ch = [](float v) {
        return static_cast<uint32_t>(std::clamp(std::lround(std::isfinite(v) ? v : 0.0f), 0L, 255L));
    };
    return static_cast<double>((ch(c[0]) << 16) | (ch(c[1]) << 8) | ch(c[2]));
}

double MaxTol(const float t[3]) noexcept {
    float m = 0.0f;
    for (int i = 0; i < 3; ++i) {
        if (std::isfinite(t[i])) {
            m = std::max(m, t[i]);
        }
    }
    return std::round(static_cast<double>(m));
}

double MapAnchor(RoiAnchor a) noexcept {
    switch (a) {
    case RoiAnchor::Fixed:          return static_cast<double>(AnchorOpt::FixedSpot);
    case RoiAnchor::CursorRelative: return static_cast<double>(AnchorOpt::NearCursor);
    case RoiAnchor::ScreenCenter:   break;
    }
    return static_cast<double>(AnchorOpt::ScreenCenter);
}

double ModelOpt(ColorSpaceMode m) noexcept {
    switch (m) {
    case ColorSpaceMode::Hsv:    return static_cast<double>(ColorModelOpt::Hsv);
    case ColorSpaceMode::CieLab: return static_cast<double>(ColorModelOpt::Perceptual);
    case ColorSpaceMode::Rgb:    break;
    }
    return static_cast<double>(ColorModelOpt::Rgb);
}

/// Splits `"C:\Program Files\x.exe" -a` / `C:\x.exe -a` into program + arguments.
void SplitCommandLine(const std::string& cmd, std::string& path, std::string& args) {
    size_t i = 0;
    while (i < cmd.size() && cmd[i] == ' ') { ++i; }
    if (i < cmd.size() && cmd[i] == '"') {
        const size_t end = cmd.find('"', i + 1U);
        if (end != std::string::npos) {
            path = cmd.substr(i + 1U, end - i - 1U);
            args = cmd.substr(end + 1U);
        } else {
            path = cmd.substr(i + 1U);
            args.clear();
        }
    } else {
        std::string lower = cmd;
        for (char& c : lower) {
            if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); }
        }
        size_t cut = lower.find(".exe ", i);
        if (cut != std::string::npos) {
            cut += 4U;
        } else {
            cut = cmd.size();
        }
        path = cmd.substr(i, cut - i);
        args = cut < cmd.size() ? cmd.substr(cut) : std::string{};
    }
    const size_t a = args.find_first_not_of(' ');
    args = a == std::string::npos ? std::string{} : args.substr(a);
}

class FlowBuilder {
public:
    explicit FlowBuilder(GraphData& g) : g_(g) {}

    void ImportRule(const RuleChain& r);

private:
    NodeId Add(NodeKind kind) {
        if (g_.nodes.size() >= kMaxNodesPerGraph) {
            skipped_ = true;
            return kInvalidNode;
        }
        GraphNode n{};
        n.id = g_.nextNodeId++;
        n.kind = kind;
        n.params = DefaultParams(kind);
        g_.nodes.push_back(std::move(n));
        return g_.nodes.back().id;
    }

    GraphNode* Node(NodeId id) noexcept {
        for (GraphNode& n : g_.nodes) {
            if (n.id == id) {
                return &n;
            }
        }
        return nullptr;
    }

    void Set(NodeId id, uint16_t idx, double v) {
        if (GraphNode* n = Node(id); n != nullptr && idx < n->params.size()) {
            n->params[idx].num = v;
        }
    }

    void SetText(NodeId id, uint16_t idx, std::string text) {
        if (GraphNode* n = Node(id); n != nullptr && idx < n->params.size()) {
            n->params[idx].text = std::move(text);
        }
    }

    void SetKey(NodeId id, uint16_t idx, uint16_t vk, const std::string& code) {
        Set(id, idx, static_cast<double>(vk));
        SetText(id, idx, CodeFor(vk, code));
    }

    void Link(NodeId from, uint8_t fromPort, NodeId to) {
        if (from == kInvalidNode || to == kInvalidNode || from == to) {
            return;
        }
        for (const GraphLink& l : g_.links) {
            if (l.fromNode == from && l.fromPort == fromPort && l.toNode == to && l.toPort == 0) {
                return;
            }
        }
        GraphLink l{};
        l.id = g_.nextLinkId++;
        l.fromNode = from;
        l.fromPort = fromPort;
        l.toNode = to;
        g_.links.push_back(l);
    }

    /// Connects every open port to `n` and returns `n`'s `outPort` as the new open port.
    Ports Append(const Ports& in, NodeId n, uint8_t outPort = 0) {
        if (n == kInvalidNode) {
            return in;
        }
        for (const auto& [from, port] : in) {
            Link(from, port, n);
        }
        return {{n, outPort}};
    }

    void FillColorSpot(NodeId id, const ScreenRoiCondition& roi, uint16_t monitor, uint16_t anchor, uint16_t x, uint16_t y,
                       uint16_t color, uint16_t tolerance, uint16_t radius) {
        Set(id, monitor, std::min<double>(roi.monitorIndex, 7.0));
        Set(id, anchor, MapAnchor(roi.anchor));
        Set(id, x, static_cast<double>(roi.offsetX));
        Set(id, y, static_cast<double>(roi.offsetY));
        Set(id, color, RgbOf(roi.targetColor));
        Set(id, tolerance, MaxTol(roi.tolerance));
        Set(id, radius, static_cast<double>(roi.radiusPx));
    }

    NodeId MakeColorTrigger(const ScreenRoiCondition& roi) {
        namespace P = p::ColorMatch;
        const NodeId id = Add(NodeKind::ColorMatch);
        FillColorSpot(id, roi, P::Monitor, P::Anchor, P::X, P::Y, P::TargetColor, P::Tolerance, P::Radius);
        if (roi.matchMode == RoiMatchMode::TemplateSad) {
            skipped_ = true;
        }
        Set(id, P::Detect, roi.matchMode == RoiMatchMode::ColorChange ? static_cast<double>(DetectOpt::ColorChanged)
                                                                     : static_cast<double>(DetectOpt::MatchColor));
        Set(id, P::Sampling, roi.matchRule == mask::core::ColorTriggerMatchRule::ZoneAverage
                                 ? static_cast<double>(SamplingOpt::ZoneAverage) : static_cast<double>(SamplingOpt::AnyPixel));
        Set(id, P::ColorModel, ModelOpt(roi.colorSpace));
        Set(id, P::ConfirmFrames, static_cast<double>(roi.persistenceFrames));
        Set(id, P::ReactionMs, roi.reactionDelayMs);
        Set(id, P::Arming, static_cast<double>(ArmingOpt::Always));
        return id;
    }

    /// If / Else for a legacy condition, or kInvalidNode (skipped) when it has no equivalent.
    NodeId MakeCheck(const ConditionNode& c) {
        namespace P = p::IfElse;
        IfCheckOpt check = IfCheckOpt::KeyHeld;
        switch (c.kind) {
        case ConditionKind::ScreenRoi:
            check = IfCheckOpt::ColorMatches;
            break;
        case ConditionKind::StateCheck:
            switch (c.stateCheck.kind) {
            case StateCheckKind::KeyHeld:      check = IfCheckOpt::KeyHeld; break;
            case StateCheckKind::LayerIs:
                if (c.stateCheck.layerId >= kLayerCount) {
                    skipped_ = true;
                    return kInvalidNode;
                }
                check = IfCheckOpt::LayerIs;
                break;
            case StateCheckKind::RandomChance: check = IfCheckOpt::RandomChance; break;
            case StateCheckKind::VarCompare:
            case StateCheckKind::CooldownReady:
                skipped_ = true;
                return kInvalidNode;
            }
            break;
        case ConditionKind::AudioPeak:
            skipped_ = true;
            return kInvalidNode;
        }
        const NodeId id = Add(NodeKind::IfElse);
        Set(id, P::Check, static_cast<double>(check));
        Set(id, P::Negate, c.invert ? 1.0 : 0.0);
        switch (check) {
        case IfCheckOpt::ColorMatches:
            FillColorSpot(id, c.screenRoi, P::Monitor, P::Anchor, P::X, P::Y, P::TargetColor, P::Tolerance, P::Radius);
            break;
        case IfCheckOpt::KeyHeld:
            SetKey(id, P::Key, c.stateCheck.vkCode, c.stateCheck.codeStr);
            break;
        case IfCheckOpt::LayerIs:
            Set(id, P::Layer, static_cast<double>(c.stateCheck.layerId));
            break;
        case IfCheckOpt::RandomChance:
            Set(id, P::Chance, std::clamp(c.stateCheck.compareVal, 0.0, 100.0));
            break;
        case IfCheckOpt::StateGateIs:
        case IfCheckOpt::FlowActive:
            break;
        }
        return id;
    }

    Ports Block(const std::vector<ActionNode>& a, size_t& i, Ports cur, int depth, bool inLoop, bool inIf);
    Ports Simple(const ActionNode& act, Ports cur);

    GraphData& g_;
    bool       skipped_{false};
};

Ports FlowBuilder::Simple(const ActionNode& act, Ports cur) {
    switch (act.kind) {
    case ActionNodeKind::KeyAction: {
        const KeyActionData& k = act.keyAction;
        if (IsMouseVk(k.vkCode) && k.mode != KeyActionMode::HoldWhileHeld) {
            namespace P = p::MouseClick;
            const NodeId n = Add(NodeKind::MouseClick);
            const ClickActionOpt op = k.mode == KeyActionMode::DownOnly ? ClickActionOpt::Press
                                    : k.mode == KeyActionMode::UpOnly   ? ClickActionOpt::Release
                                                                        : ClickActionOpt::Click;
            Set(n, P::Action, static_cast<double>(op));
            Set(n, P::Button, static_cast<double>(k.vkCode));
            Set(n, P::Times, 1.0);
            Set(n, P::Timing, static_cast<double>(ClickTimingOpt::HoldRelease));
            Set(n, P::HoldMs, k.downMs);
            Set(n, P::ReleaseMs, k.upMs);
            Set(n, P::Jitter, JitterOption(k.jitterOverride));
            return Append(cur, n);
        }
        namespace P = p::Keystroke;
        const NodeId n = Add(NodeKind::Keystroke);
        SetKey(n, P::Key, k.vkCode, k.codeStr);
        KeyModeOpt mode = KeyModeOpt::Tap;
        switch (k.mode) {
        case KeyActionMode::Tap:           mode = KeyModeOpt::Tap; break;
        case KeyActionMode::HoldWhileHeld: mode = KeyModeOpt::FollowTrigger; break;
        case KeyActionMode::DownOnly:      mode = KeyModeOpt::Press; break;
        case KeyActionMode::UpOnly:        mode = KeyModeOpt::Release; break;
        }
        Set(n, P::Mode, static_cast<double>(mode));
        Set(n, P::HoldMs, k.downMs);
        Set(n, P::Times, 1.0);
        Set(n, P::Jitter, JitterOption(k.jitterOverride));
        cur = Append(cur, n);
        if (mode == KeyModeOpt::Tap && k.upMs > 0.0) {
            const NodeId d = Add(NodeKind::Delay);
            Set(d, p::Delay::Ms, k.upMs);
            cur = Append(cur, d);
        }
        return cur;
    }
    case ActionNodeKind::RepeatOutput: {
        const RepeatOutputData& r = act.repeatOutput;
        if (IsMouseVk(r.vkCode)) {
            namespace P = p::MouseClick;
            const NodeId n = Add(NodeKind::MouseClick);
            Set(n, P::Action, static_cast<double>(ClickActionOpt::Click));
            Set(n, P::Button, static_cast<double>(r.vkCode));
            Set(n, P::Times, static_cast<double>(r.repeats)); // 0 = until released
            if (r.timingMode == RepeatTimingMode::CpsDuty) {
                Set(n, P::Timing, static_cast<double>(ClickTimingOpt::CpsDuty));
                Set(n, P::Cps, r.cps);
                Set(n, P::Duty, r.dutyPct);
            } else {
                Set(n, P::Timing, static_cast<double>(ClickTimingOpt::HoldRelease));
            }
            Set(n, P::HoldMs, r.EffectiveDownMs());
            Set(n, P::ReleaseMs, r.EffectiveUpMs());
            Set(n, P::Jitter, JitterOption(r.jitterOverride));
            Set(n, P::DeltaX, static_cast<double>(r.mouseDeltaX));
            Set(n, P::DeltaY, static_cast<double>(r.mouseDeltaY));
            return Append(cur, n);
        }
        namespace P = p::Keystroke;
        const auto makeTap = [&](double times) {
            const NodeId n = Add(NodeKind::Keystroke);
            SetKey(n, P::Key, r.vkCode, r.codeStr);
            Set(n, P::Mode, static_cast<double>(KeyModeOpt::Tap));
            Set(n, P::HoldMs, r.EffectiveDownMs());
            Set(n, P::GapMs, r.EffectiveUpMs());
            Set(n, P::Times, times);
            Set(n, P::Jitter, JitterOption(r.jitterOverride));
            return n;
        };
        if (r.mouseDeltaX != 0 || r.mouseDeltaY != 0) {
            skipped_ = true; // Pointer delta per key repeat has no node equivalent
        }
        if (r.repeats > 0U) {
            return Append(cur, makeTap(static_cast<double>(r.repeats)));
        }
        // Repeat until released: While Held loop around a single tap.
        const NodeId loop = Add(NodeKind::WhileHeld);
        const Ports body = Append(cur, loop, port::kLoopBody);
        (void)Append(body, makeTap(1.0));
        return loop != kInvalidNode ? Ports{{loop, port::kLoopDone}} : cur;
    }
    case ActionNodeKind::PointerDelta: {
        const PointerDeltaData& pd = act.pointerDelta;
        if (pd.mode == PointerDeltaMode::Scroll) {
            const auto scroll = [&](int32_t amount, ScrollDirOpt pos, ScrollDirOpt neg) {
                const NodeId n = Add(NodeKind::MouseScroll);
                const int32_t mag = std::abs(amount);
                Set(n, p::MouseScroll::Direction, static_cast<double>(amount > 0 ? pos : neg));
                Set(n, p::MouseScroll::Ticks, static_cast<double>(mag >= 120 ? mag / 120 : mag));
                cur = Append(cur, n);
            };
            if (pd.scrollWheel != 0) { scroll(pd.scrollWheel, ScrollDirOpt::Up, ScrollDirOpt::Down); }
            if (pd.scrollPan != 0) { scroll(pd.scrollPan, ScrollDirOpt::Right, ScrollDirOpt::Left); }
            return cur;
        }
        namespace P = p::MouseMove;
        const NodeId n = Add(NodeKind::MouseMove);
        if (pd.mode == PointerDeltaMode::AbsoluteMove) {
            Set(n, P::Mode, static_cast<double>(MoveModeOpt::Absolute));
            Set(n, P::AbsX, static_cast<double>(pd.absX));
            Set(n, P::AbsY, static_cast<double>(pd.absY));
        } else {
            // A Bezier path collapses to its net delta (end point relative to the start).
            float dx = 0.0f;
            float dy = 0.0f;
            if (pd.curve.size() >= 2U) {
                dx = pd.curve.back().x - pd.curve.front().x;
                dy = pd.curve.back().y - pd.curve.front().y;
            }
            if (pd.curve.size() > 2U) {
                skipped_ = true; // Curve shape is approximated by a straight glide
            }
            Set(n, P::Mode, static_cast<double>(MoveModeOpt::Relative));
            Set(n, P::Dx, std::round(static_cast<double>(dx)));
            Set(n, P::Dy, std::round(static_cast<double>(dy)));
        }
        Set(n, P::DurationMs, pd.durationMs);
        return Append(cur, n);
    }
    case ActionNodeKind::Wait: {
        const WaitActionData& w = act.wait;
        if (w.waitUntilCondition && w.condition.kind == ConditionKind::ScreenRoi) {
            namespace P = p::WaitForColor;
            const ScreenRoiCondition& roi = w.condition.screenRoi;
            const NodeId n = Add(NodeKind::WaitForColor);
            FillColorSpot(n, roi, P::Monitor, P::Anchor, P::X, P::Y, P::TargetColor, P::Tolerance, P::Radius);
            Set(n, P::Detect, roi.matchMode == RoiMatchMode::ColorChange ? static_cast<double>(DetectOpt::ColorChanged)
                                                                        : static_cast<double>(DetectOpt::MatchColor));
            Set(n, P::Sampling, roi.matchRule == mask::core::ColorTriggerMatchRule::ZoneAverage
                                    ? static_cast<double>(SamplingOpt::ZoneAverage) : static_cast<double>(SamplingOpt::AnyPixel));
            Set(n, P::ColorModel, ModelOpt(roi.colorSpace));
            Set(n, P::TimeoutMs, static_cast<double>(w.timeoutMs));
            // Legacy waits continue either way: matched and timeout both lead on.
            if (n == kInvalidNode) {
                return cur;
            }
            (void)Append(cur, n);
            return {{n, port::kWaitMatched}, {n, port::kWaitTimeout}};
        }
        if (w.waitUntilCondition) {
            skipped_ = true; // Waiting on non-screen conditions: kept as a plain delay
        }
        const NodeId n = Add(NodeKind::Delay);
        Set(n, p::Delay::Ms, w.waitMs);
        Set(n, p::Delay::Jitter, JitterOption(w.jitterOverride));
        return Append(cur, n);
    }
    case ActionNodeKind::LayerAction: {
        const LayerActionData& la = act.layerAction;
        if (la.targetLayer >= kLayerCount) {
            skipped_ = true;
            return cur;
        }
        LayerModeOpt mode = LayerModeOpt::Set;
        switch (la.mode) {
        case LayerActionMode::Momentary: mode = LayerModeOpt::HoldWhileTriggerHeld; break;
        case LayerActionMode::Toggle:    mode = LayerModeOpt::Toggle; break;
        case LayerActionMode::OneShot:   mode = LayerModeOpt::OneShot; break;
        case LayerActionMode::Set:       mode = LayerModeOpt::Set; break;
        }
        const NodeId n = Add(NodeKind::SwitchLayer);
        Set(n, p::SwitchLayer::Layer, static_cast<double>(la.targetLayer));
        Set(n, p::SwitchLayer::Mode, static_cast<double>(mode));
        return Append(cur, n);
    }
    case ActionNodeKind::WarpToMonitor: {
        const NodeId n = Add(NodeKind::WarpToMonitor);
        Set(n, p::WarpToMonitor::Monitor, static_cast<double>(std::clamp(act.warpToMonitor.monitorIdx, 0, 7)));
        return Append(cur, n);
    }
    case ActionNodeKind::LaunchProgram: {
        const NodeId n = Add(NodeKind::LaunchApp);
        std::string path;
        std::string args;
        SplitCommandLine(act.command.commandText, path, args);
        SetText(n, p::LaunchApp::Path, std::move(path));
        SetText(n, p::LaunchApp::Args, std::move(args));
        if (GraphNode* gn = Node(n)) {
            gn->untrusted = act.command.untrustedImport;
        }
        return Append(cur, n);
    }
    case ActionNodeKind::RunCommand: {
        const NodeId n = Add(NodeKind::RunCommand);
        SetText(n, p::RunCommand::Command, act.command.commandText);
        if (GraphNode* gn = Node(n)) {
            gn->untrusted = act.command.untrustedImport;
        }
        return Append(cur, n);
    }
    case ActionNodeKind::SetVar:
    case ActionNodeKind::StartCooldown:
    case ActionNodeKind::GamepadOutput:
    case ActionNodeKind::RadialMenu:
    case ActionNodeKind::SwitchProfile:
    case ActionNodeKind::LoopStart:
    case ActionNodeKind::LoopEnd:
    case ActionNodeKind::IfCheck:
    case ActionNodeKind::ElseBranch:
    case ActionNodeKind::EndIf:
        break;
    }
    skipped_ = true;
    return cur;
}

Ports FlowBuilder::Block(const std::vector<ActionNode>& a, size_t& i, Ports cur, int depth, bool inLoop, bool inIf) {
    while (i < a.size()) {
        const ActionNode& act = a[i];
        switch (act.kind) {
        case ActionNodeKind::LoopEnd:
            if (inLoop) {
                return cur; // Caller consumes the terminator
            }
            ++i; // Stray terminator
            continue;
        case ActionNodeKind::ElseBranch:
        case ActionNodeKind::EndIf:
            if (inIf) {
                return cur;
            }
            ++i;
            continue;
        case ActionNodeKind::LoopStart: {
            ++i;
            const LoopStartData& ls = act.loopStart;
            if (depth >= kMaxBlockDepth) {
                skipped_ = true;
                cur = Block(a, i, cur, depth + 1, true, false); // Flatten the body
            } else {
                NodeId loop = kInvalidNode;
                if (ls.whileHeld) {
                    loop = Add(NodeKind::WhileHeld); // key 0 = the flow's trigger key
                } else {
                    loop = Add(NodeKind::LoopCount);
                    Set(loop, p::LoopCount::Times, static_cast<double>(std::max<uint32_t>(ls.count, 1U)));
                    Set(loop, p::LoopCount::Infinite, ls.count == 0U ? 1.0 : 0.0);
                }
                if (ls.hasWhileCondition) {
                    skipped_ = true;
                }
                const Ports body = Append(cur, loop, port::kLoopBody);
                (void)Block(a, i, body, depth + 1, true, false); // Body ends return to the loop
                cur = loop != kInvalidNode ? Ports{{loop, port::kLoopDone}} : body;
            }
            if (i < a.size() && a[i].kind == ActionNodeKind::LoopEnd) {
                ++i;
            }
            continue;
        }
        case ActionNodeKind::IfCheck: {
            ++i;
            const NodeId check = depth < kMaxBlockDepth ? MakeCheck(act.ifCheck.condition) : kInvalidNode;
            if (check == kInvalidNode) {
                skipped_ = true;
            }
            const Ports thenIn = check != kInvalidNode ? Append(cur, check, port::kIfTrue) : cur;
            Ports out = Block(a, i, thenIn, depth + 1, false, true);
            if (i < a.size() && a[i].kind == ActionNodeKind::ElseBranch) {
                ++i;
                if (check != kInvalidNode) {
                    const Ports els = Block(a, i, Ports{{check, port::kIfFalse}}, depth + 1, false, true);
                    out.insert(out.end(), els.begin(), els.end());
                } else {
                    (void)Block(a, i, Ports{}, depth + 1, false, true); // Dropped with its check
                }
            } else if (check != kInvalidNode) {
                out.emplace_back(check, port::kIfFalse);
            }
            if (i < a.size() && a[i].kind == ActionNodeKind::EndIf) {
                ++i;
            }
            cur = std::move(out);
            continue;
        }
        default:
            cur = Simple(act, std::move(cur));
            ++i;
            continue;
        }
    }
    return cur;
}

void FlowBuilder::ImportRule(const RuleChain& r) {
    skipped_ = false;
    const TriggerNode& t = r.trigger;
    const ChainSettings& s = r.settings;

    // Conditions consumed by an always-active trigger.
    size_t consumed = static_cast<size_t>(-1);
    NodeId trig = kInvalidNode;
    bool cooldownInTrigger = false;

    const auto triggerMode = [&]() {
        switch (t.mode) {
        case TriggerMode::Hold:   return TriggerModeOpt::WhileHeld;
        case TriggerMode::Toggle: return TriggerModeOpt::Toggle;
        case TriggerMode::Tap:
        case TriggerMode::AlwaysActive:
            return TriggerModeOpt::OnPress;
        case TriggerMode::DoubleTap:
        case TriggerMode::TripleTap:
        case TriggerMode::TapHold:
        case TriggerMode::TapThenHold:
        case TriggerMode::Chord:
        case TriggerMode::Socd:
            break;
        }
        skipped_ = true;
        return TriggerModeOpt::OnPress;
    };

    switch (t.type) {
    case TriggerType::MouseButton: {
        trig = Add(NodeKind::MouseTrigger);
        if (IsMouseVk(t.vkCode)) {
            Set(trig, p::MouseTrigger::Button, static_cast<double>(t.vkCode));
        } else {
            skipped_ = true;
        }
        Set(trig, p::MouseTrigger::Mode, static_cast<double>(triggerMode()));
        SetText(trig, p::MouseTrigger::Device, s.deviceId.empty() ? std::string("any") : s.deviceId);
        Set(trig, p::MouseTrigger::Suppress, s.suppressTrigger ? 1.0 : 0.0);
        break;
    }
    case TriggerType::AlwaysActive: {
        for (size_t c = 0; c < r.conditions.nodes.size(); ++c) {
            const ConditionNode& cn = r.conditions.nodes[c];
            if (cn.kind == ConditionKind::ScreenRoi && !cn.invert) {
                trig = MakeColorTrigger(cn.screenRoi);
                consumed = c;
                break;
            }
            if (cn.kind == ConditionKind::AudioPeak && !cn.invert) {
                trig = Add(NodeKind::AudioLevel);
                Set(trig, p::AudioLevel::Band, static_cast<double>(static_cast<uint8_t>(cn.audioPeak.band)));
                Set(trig, p::AudioLevel::ThresholdDb, static_cast<double>(cn.audioPeak.thresholdDb));
                Set(trig, p::AudioLevel::HoldMs, static_cast<double>(cn.audioPeak.persistenceMs));
                consumed = c;
                break;
            }
        }
        if (trig == kInvalidNode) {
            // Always-on rule without a sensing condition: approximate with a timer.
            trig = Add(NodeKind::TimerInterval);
            Set(trig, p::TimerInterval::IntervalMs, s.cooldownMs > 0U ? static_cast<double>(s.cooldownMs) : 1000.0);
            cooldownInTrigger = true;
            skipped_ = true;
        }
        break;
    }
    case TriggerType::Key:
    case TriggerType::MouseWheel:
    case TriggerType::GamepadButton:
    case TriggerType::GamepadAxis:
    case TriggerType::MonitorWarp:
    default: {
        trig = Add(NodeKind::KeyTrigger);
        if (t.type != TriggerType::Key) {
            skipped_ = true; // No node for wheel / gamepad / monitor-warp triggers
            SetKey(trig, p::KeyTrigger::Key, 0, {});
        } else {
            SetKey(trig, p::KeyTrigger::Key, t.vkCode, t.codeStr);
        }
        Set(trig, p::KeyTrigger::Mode, static_cast<double>(triggerMode()));
        SetText(trig, p::KeyTrigger::Device, s.deviceId.empty() ? std::string("any") : s.deviceId);
        Set(trig, p::KeyTrigger::Suppress, s.suppressTrigger ? 1.0 : 0.0);
        break;
    }
    }
    if (trig == kInvalidNode) {
        return; // Node cap reached
    }
    if (!t.secondaryCodes.empty()) {
        skipped_ = true;
    }

    Ports cur{{trig, static_cast<uint8_t>(0)}};

    if (s.cooldownMs > 0U && !cooldownInTrigger) {
        const NodeId cd = Add(NodeKind::Cooldown);
        Set(cd, p::Cooldown::DurationMs, static_cast<double>(s.cooldownMs));
        cur = Append(cur, cd);
    }

    // Layer gate: a single layer in L0..L3 becomes an "Active layer is" branch.
    if (s.layerGateMask != 0xFFFFFFFFU) {
        if (std::popcount(s.layerGateMask) == 1 && (s.layerGateMask & 0x0FU) != 0U) {
            const NodeId gate = Add(NodeKind::IfElse);
            Set(gate, p::IfElse::Check, static_cast<double>(IfCheckOpt::LayerIs));
            Set(gate, p::IfElse::Layer, static_cast<double>(std::countr_zero(s.layerGateMask)));
            cur = Append(cur, gate, port::kIfTrue);
        } else {
            skipped_ = true;
        }
    }

    // Remaining conditions: AND chains through `true`; OR tries each check in turn on `false`.
    const ConditionGroup& g = r.conditions;
    if (g.op == ConditionGroupOp::Or) {
        Ports trues;
        Ports next = cur;
        for (size_t c = 0; c < g.nodes.size(); ++c) {
            if (c == consumed) {
                continue;
            }
            const NodeId chk = MakeCheck(g.nodes[c]);
            if (chk == kInvalidNode) {
                continue;
            }
            (void)Append(next, chk);
            trues.emplace_back(chk, port::kIfTrue);
            next = {{chk, port::kIfFalse}};
        }
        if (!trues.empty()) {
            cur = std::move(trues);
        }
    } else {
        for (size_t c = 0; c < g.nodes.size(); ++c) {
            if (c == consumed) {
                continue;
            }
            cur = Append(cur, MakeCheck(g.nodes[c]), port::kIfTrue);
        }
    }

    size_t i = 0;
    (void)Block(r.actions, i, std::move(cur), 0, false, false);

    if (GraphNode* tn = Node(trig)) {
        tn->disabled = !r.enabled;
        tn->name = r.name;
        if (skipped_) {
            tn->name += kSkippedSuffix;
        }
    }
}

} // namespace

GraphData ImportLegacyProfile(const mask::rules::RuleProfile& profile) {
    GraphData g{};
    g.bank.name = profile.name.empty() ? std::string("Imported") : profile.name;
    for (uint8_t layer = 0; layer < kLayerCount; ++layer) {
        if (const LayerDef* def = profile.FindLayer(layer); def != nullptr && !def->name.empty()) {
            g.bank.layerNames[layer] = def->name;
        }
    }
    g.bank.autoSwitch = profile.autoSwitch.enabled;
    g.bank.autoSwitchExe = profile.autoSwitch.matchExe;
    if (!profile.rules.empty()) {
        const ChainSettings& s = profile.rules.front().settings;
        switch (s.concurrency) {
        case ConcurrencyPolicy::Ignore:   g.bank.concurrency = FlowConcurrency::Ignore; break;
        case ConcurrencyPolicy::Queue:    g.bank.concurrency = FlowConcurrency::Queue; break;
        case ConcurrencyPolicy::Parallel: g.bank.concurrency = FlowConcurrency::Parallel; break;
        case ConcurrencyPolicy::Restart:
        case ConcurrencyPolicy::Cancel:   g.bank.concurrency = FlowConcurrency::Restart; break;
        }
        g.bank.priority = static_cast<FlowPriority>(std::min<uint8_t>(static_cast<uint8_t>(s.priority), 3U));
        g.bank.releasePolicy = s.releaseToAbort ? ReleasePolicy::StopOnRelease : ReleasePolicy::FinishRun;
    }

    FlowBuilder b(g);
    for (const RuleChain& r : profile.rules) {
        if (g.nodes.size() >= kMaxNodesPerGraph) {
            break;
        }
        b.ImportRule(r);
    }
    ComputeAutoLayout(g, 80.0f, 80.0f);
    SanitizeGraph(g);
    return g;
}

} // namespace mask::graph
