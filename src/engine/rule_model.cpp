// Rule v3 data model methods, templates, sanitization, and string/ID/VK helpers.

#include "rule_model_internal.hpp"

namespace mask::rules {

namespace {

[[nodiscard]] bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0U; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        if (std::toupper(ca) != std::toupper(cb)) return false;
    }
    return true;
}

} // namespace

// =====================================================================================
//  TriggerNode & RepeatOutputData Helpers
// =====================================================================================

void TriggerNode::AddSecondaryCode(uint16_t vk, std::string_view code) {
    SecondaryCode sc{};
    sc.vkCode = vk;
    sc.codeStr = code.empty() ? VkToCodeString(vk) : std::string(code);
    secondaryCodes.push_back(std::move(sc));
}

double RepeatOutputData::EffectiveDownMs() const noexcept {
    if (timingMode == RepeatTimingMode::DownUpMs) {
        return (std::isfinite(downMs) && downMs >= 0.0) ? downMs : 0.0;
    }
    if (!std::isfinite(cps) || !(cps > 0.0)) {
        return 0.0;
    }
    const double periodMs = 1000.0 / cps;
    const double frac = std::isfinite(dutyPct) ? std::clamp(dutyPct, 0.0, 100.0) / 100.0 : 0.5;
    return periodMs * frac;
}

double RepeatOutputData::EffectiveUpMs() const noexcept {
    if (timingMode == RepeatTimingMode::DownUpMs) {
        return (std::isfinite(upMs) && upMs >= 0.0) ? upMs : 0.0;
    }
    if (!std::isfinite(cps) || !(cps > 0.0)) {
        return 0.0;
    }
    const double periodMs = 1000.0 / cps;
    return std::max(0.0, periodMs - EffectiveDownMs());
}

double RepeatOutputData::EffectiveCps() const noexcept {
    if (timingMode == RepeatTimingMode::CpsDuty) {
        return (std::isfinite(cps) && cps > 0.0) ? cps : 0.0;
    }
    const double period = EffectiveDownMs() + EffectiveUpMs();
    if (!std::isfinite(period) || !(period > 0.0)) {
        return 0.0;
    }
    return 1000.0 / period;
}

bool RepeatOutputData::IsUnstableTiming() const noexcept {
    const double d = EffectiveDownMs();
    const double u = EffectiveUpMs();
    const double rate = EffectiveCps();
    return (d < 0.05) || (u < 0.05) || (rate > 1000.0) || ((d + u) <= 0.0);
}

void RepeatOutputData::SyncDownUpFromCpsDuty() noexcept {
    downMs = EffectiveDownMs();
    upMs   = EffectiveUpMs();
}

void RepeatOutputData::SyncCpsDutyFromDownUp() noexcept {
    const double d = (std::isfinite(downMs) && downMs >= 0.0) ? downMs : 0.0;
    const double u = (std::isfinite(upMs) && upMs >= 0.0) ? upMs : 0.0;
    const double period = d + u;
    if (period > 0.0 && std::isfinite(period)) {
        cps = 1000.0 / period;
        dutyPct = std::clamp(100.0 * d / period, 0.0, 100.0);
    } else {
        cps = 0.0;
        dutyPct = 50.0;
    }
}

// =====================================================================================
//  RuleChain, RuleProfile, RuleWorkspace Methods
// =====================================================================================

CategoryHint RuleChain::EffectiveCategory() const noexcept {
    if (category != CategoryHint::Auto) {
        return category;
    }
    for (const auto& c : conditions.nodes) {
        if (c.kind == ConditionKind::ScreenRoi || c.kind == ConditionKind::AudioPeak) {
            return CategoryHint::Trigger;
        }
    }
    if (trigger.mode == TriggerMode::Socd) {
        return CategoryHint::Remap;
    }
    bool hasRepeat = false;
    bool hasFlowOrMulti = actions.size() > 1U;
    for (const auto& a : actions) {
        if (a.kind == ActionNodeKind::RepeatOutput) {
            hasRepeat = true;
        } else if (a.kind == ActionNodeKind::LoopStart || a.kind == ActionNodeKind::IfCheck ||
                   a.kind == ActionNodeKind::Wait || a.kind == ActionNodeKind::PointerDelta ||
                   a.kind == ActionNodeKind::LaunchProgram || a.kind == ActionNodeKind::RunCommand) {
            hasFlowOrMulti = true;
        }
    }
    if (hasRepeat && !hasFlowOrMulti) {
        return CategoryHint::Macro;
    }
    if (hasFlowOrMulti) {
        return CategoryHint::Sequence;
    }
    if (actions.size() <= 1U) {
        return CategoryHint::Remap;
    }
    return CategoryHint::Sequence;
}

bool RuleChain::HasUntrustedCommands() const noexcept {
    for (const auto& a : actions) {
        if ((a.kind == ActionNodeKind::LaunchProgram || a.kind == ActionNodeKind::RunCommand) &&
            a.command.untrustedImport) {
            return true;
        }
    }
    return false;
}

void RuleChain::MarkAllCommandsUntrusted(bool untrusted) noexcept {
    for (auto& a : actions) {
        if (a.kind == ActionNodeKind::LaunchProgram || a.kind == ActionNodeKind::RunCommand) {
            a.command.untrustedImport = untrusted;
        }
    }
}

void RuleProfile::EnsureBaseLayer() {
    for (const auto& l : layers) {
        if (l.id == 0U) {
            return;
        }
    }
    LayerDef base{};
    base.id = 0U;
    base.name = "Base";
    base.colorRgb = 0x38BDF8U;
    layers.insert(layers.begin(), std::move(base));
}

const LayerDef* RuleProfile::FindLayer(uint8_t layerId) const noexcept {
    for (const auto& l : layers) {
        if (l.id == layerId) return &l;
    }
    return nullptr;
}

LayerDef* RuleProfile::FindLayer(uint8_t layerId) noexcept {
    for (auto& l : layers) {
        if (l.id == layerId) return &l;
    }
    return nullptr;
}

RuleWorkspace::RuleWorkspace() {
    EnsureValidDefaults();
}

void RuleWorkspace::EnsureValidDefaults() {
    globalBase.schemaVersion = kRuleSchemaVersion;
    globalBase.profileId = "global-base";
    if (globalBase.name.empty()) {
        globalBase.name = "Global Base";
    }
    globalBase.inheritsGlobal = false;
    globalBase.EnsureBaseLayer();

    if (profiles.empty()) {
        RuleProfile def{};
        def.schemaVersion = kRuleSchemaVersion;
        def.profileId = "default";
        def.name = "Default";
        def.inheritsGlobal = true;
        def.EnsureBaseLayer();
        profiles.push_back(std::move(def));
    } else {
        for (auto& p : profiles) {
            p.schemaVersion = kRuleSchemaVersion;
            if (p.profileId.empty()) {
                p.profileId = GenerateUniqueId("prof");
            }
            if (p.name.empty()) {
                p.name = "Profile";
            }
            p.EnsureBaseLayer();
        }
    }
    if (activeProfileIdx >= profiles.size()) {
        activeProfileIdx = 0U;
    }
}

RuleProfile RuleWorkspace::ResolveEffectiveProfile(size_t profIdx) const {
    if (profIdx >= profiles.size()) {
        return globalBase;
    }
    const RuleProfile& prof = profiles[profIdx];
    RuleProfile effective = prof;
    effective.schemaVersion = kRuleSchemaVersion;
    effective.EnsureBaseLayer();

    if (!prof.inheritsGlobal) {
        return effective;
    }

    // Merge Global Base layers (profile layer definitions override by id)
    for (const auto& gl : globalBase.layers) {
        if (effective.FindLayer(gl.id) == nullptr) {
            effective.layers.push_back(gl);
        }
    }
    std::sort(effective.layers.begin(), effective.layers.end(),
              [](const LayerDef& a, const LayerDef& b) noexcept { return a.id < b.id; });

    // Merge rules: Global Base rules in order, overridden by matching profile rule id,
    // then remaining profile rules appended in order.
    std::unordered_map<std::string_view, const RuleChain*> overrides;
    overrides.reserve(prof.rules.size());
    for (const auto& pr : prof.rules) {
        if (!pr.id.empty()) {
            overrides[pr.id] = &pr;
        }
    }

    std::vector<RuleChain> merged;
    merged.reserve(globalBase.rules.size() + prof.rules.size());
    std::unordered_map<std::string_view, bool> consumedOverrides;
    consumedOverrides.reserve(prof.rules.size());

    for (const auto& gr : globalBase.rules) {
        if (!gr.id.empty()) {
            const auto it = overrides.find(gr.id);
            if (it != overrides.end()) {
                merged.push_back(*it->second);
                consumedOverrides[gr.id] = true;
                continue;
            }
        }
        merged.push_back(gr);
    }

    for (const auto& pr : prof.rules) {
        if (!pr.id.empty() && consumedOverrides.find(pr.id) != consumedOverrides.end()) {
            continue;
        }
        merged.push_back(pr);
    }

    effective.rules = std::move(merged);
    return effective;
}

bool RuleWorkspace::DeleteProfile(size_t profIdx) noexcept {
    if (profiles.size() <= 1U || profIdx >= profiles.size()) {
        return false;
    }
    profiles.erase(profiles.begin() + static_cast<ptrdiff_t>(profIdx));
    if (activeProfileIdx >= profiles.size()) {
        activeProfileIdx = profiles.size() - 1U;
    }
    return true;
}

std::string RuleWorkspace::ResolveDeviceDisplayName(
    std::string_view deviceId,
    uint16_t vid,
    uint16_t pid
) const {
    if (deviceId.empty() || deviceId == "any") {
        return "Any device";
    }
    for (const auto& n : deviceNicknames) {
        if (!n.deviceId.empty() && n.deviceId == deviceId && !n.nickname.empty()) {
            return n.nickname;
        }
    }
    if (vid != 0U || pid != 0U) {
        for (const auto& n : deviceNicknames) {
            if (n.vid == vid && n.pid == pid && !n.nickname.empty()) {
                return n.nickname;
            }
        }
    }
    return std::string(deviceId);
}

void RuleWorkspace::SetDeviceNickname(const DeviceNickname& nick) {
    if (nick.deviceId.empty()) return;
    for (auto& existing : deviceNicknames) {
        if (existing.deviceId == nick.deviceId) {
            existing = nick;
            return;
        }
    }
    deviceNicknames.push_back(nick);
}

// =====================================================================================
//  Templates
// =====================================================================================

RuleChain CreateRuleFromTemplate(TemplateKind kind) {
    RuleChain r{};
    r.id = GenerateUniqueId("rule");
    r.settings.concurrency = ConcurrencyPolicy::Restart;
    r.settings.maxParallelInstances = 4U;
    r.settings.exclusiveMouseLock = false;
    r.settings.jitter = JitterConfig{JitterMode::Exact, 0U};

    switch (kind) {
        case TemplateKind::BlankChain:
            r.name = "Blank Rule";
            r.category = CategoryHint::Auto;
            r.enabled = false;
            r.expanded = true;
            r.trigger.type = TriggerType::Key;
            r.trigger.mode = TriggerMode::Hold;
            break;

        case TemplateKind::SimpleRemap: {
            r.name = "Simple Remap";
            r.category = CategoryHint::Remap;
            r.enabled = false;
            r.expanded = true;
            r.settings.suppressTrigger = true;
            r.trigger.type = TriggerType::Key;
            r.trigger.mode = TriggerMode::Hold;
            ActionNode a{};
            a.kind = ActionNodeKind::KeyAction;
            a.keyAction.mode = KeyActionMode::HoldWhileHeld;
            a.keyAction.downMs = 0.0;
            a.keyAction.upMs = 0.0;
            r.actions.push_back(std::move(a));
            break;
        }

        case TemplateKind::RapidFireRepeat: {
            r.name = "Rapid Fire";
            r.category = CategoryHint::Macro;
            r.enabled = false;
            r.expanded = true;
            r.trigger.type = TriggerType::MouseButton;
            r.trigger.vkCode = VK_XBUTTON1;
            r.trigger.codeStr = VkToCodeString(VK_XBUTTON1);
            r.trigger.mode = TriggerMode::Hold;
            ActionNode a{};
            a.kind = ActionNodeKind::RepeatOutput;
            a.repeatOutput.vkCode = VK_LBUTTON;
            a.repeatOutput.codeStr = VkToCodeString(VK_LBUTTON);
            a.repeatOutput.timingMode = RepeatTimingMode::CpsDuty;
            a.repeatOutput.cps = 20.0;
            a.repeatOutput.dutyPct = 50.0;
            a.repeatOutput.SyncDownUpFromCpsDuty();
            a.repeatOutput.repeats = 0U;
            r.actions.push_back(std::move(a));
            break;
        }

        case TemplateKind::ScreenTriggerBot: {
            r.name = "Screen Trigger";
            r.category = CategoryHint::Trigger;
            r.enabled = false;
            r.expanded = true;
            r.settings.cooldownMs = 20U;
            r.trigger.type = TriggerType::AlwaysActive;
            r.trigger.mode = TriggerMode::AlwaysActive;

            ConditionNode cond{};
            cond.kind = ConditionKind::ScreenRoi;
            cond.screenRoi.colorSpace = ColorSpaceMode::Rgb;
            cond.screenRoi.matchMode = RoiMatchMode::ColorMatch;
            cond.screenRoi.matchRule = mask::core::ColorTriggerMatchRule::AnyPixel;
            cond.screenRoi.anchor = RoiAnchor::ScreenCenter;
            cond.screenRoi.radiusPx = 0U;
            cond.screenRoi.reactionDelayMs = 0.0;
            cond.screenRoi.reactionJitterMs = 0.0;
            r.conditions.op = ConditionGroupOp::And;
            r.conditions.nodes.push_back(std::move(cond));

            ActionNode a{};
            a.kind = ActionNodeKind::KeyAction;
            a.keyAction.mode = KeyActionMode::Tap;
            a.keyAction.vkCode = VK_LBUTTON;
            a.keyAction.codeStr = VkToCodeString(VK_LBUTTON);
            a.keyAction.downMs = 15.0;
            a.keyAction.upMs = 0.0;
            r.actions.push_back(std::move(a));
            break;
        }

        case TemplateKind::MultiStepSequence: {
            r.name = "Multi-Step Sequence";
            r.category = CategoryHint::Sequence;
            r.enabled = false;
            r.expanded = true;
            r.trigger.type = TriggerType::Key;
            r.trigger.mode = TriggerMode::Tap;

            ActionNode s1{};
            s1.kind = ActionNodeKind::KeyAction;
            s1.keyAction.mode = KeyActionMode::Tap;
            s1.keyAction.vkCode = '1';
            s1.keyAction.codeStr = "1";
            s1.keyAction.downMs = 25.0;
            s1.keyAction.upMs = 0.0;

            ActionNode w{};
            w.kind = ActionNodeKind::Wait;
            w.wait.waitMs = 100.0;

            ActionNode s2{};
            s2.kind = ActionNodeKind::KeyAction;
            s2.keyAction.mode = KeyActionMode::Tap;
            s2.keyAction.vkCode = '2';
            s2.keyAction.codeStr = "2";
            s2.keyAction.downMs = 25.0;
            s2.keyAction.upMs = 0.0;

            r.actions.push_back(std::move(s1));
            r.actions.push_back(std::move(w));
            r.actions.push_back(std::move(s2));
            break;
        }
    }

    return r;
}

// =====================================================================================
//  Sanitization
// =====================================================================================

void SanitizeConditionNode(ConditionNode& node) {
    if (static_cast<uint8_t>(node.kind) > static_cast<uint8_t>(ConditionKind::StateCheck)) {
        node.kind = ConditionKind::ScreenRoi;
    }
    if (static_cast<uint8_t>(node.onFail) > static_cast<uint8_t>(ConditionFailPolicy::SkipNextNode)) {
        node.onFail = ConditionFailPolicy::BlockChain;
    }

    auto& roi = node.screenRoi;
    if (static_cast<uint8_t>(roi.colorSpace) > static_cast<uint8_t>(ColorSpaceMode::Rgb)) {
        roi.colorSpace = ColorSpaceMode::Rgb;
    }
    if (static_cast<uint8_t>(roi.matchMode) > static_cast<uint8_t>(RoiMatchMode::TemplateSad)) {
        roi.matchMode = RoiMatchMode::ColorMatch;
    }
    if (static_cast<uint8_t>(roi.matchRule) > static_cast<uint8_t>(mask::core::ColorTriggerMatchRule::ZoneAverage)) {
        roi.matchRule = mask::core::ColorTriggerMatchRule::AnyPixel;
    }
    if (static_cast<uint8_t>(roi.anchor) > static_cast<uint8_t>(RoiAnchor::CursorRelative)) {
        roi.anchor = RoiAnchor::ScreenCenter;
    }
    roi.radiusPx = std::min<uint8_t>(roi.radiusPx, 16U);
    roi.monitorIndex = std::min<uint8_t>(roi.monitorIndex, 7U);
    roi.persistenceFrames = std::max<uint32_t>(roi.persistenceFrames, 1U);
    if (!std::isfinite(roi.reactionDelayMs) || roi.reactionDelayMs < 0.0) {
        roi.reactionDelayMs = 0.0;
    }
    if (!std::isfinite(roi.reactionJitterMs) || roi.reactionJitterMs < 0.0) {
        roi.reactionJitterMs = 0.0;
    }
    if (roi.templateSize != 16U && roi.templateSize != 32U) {
        roi.templateSize = 16U;
    }
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(roi.targetColor[i])) roi.targetColor[i] = 0.0f;
        if (!std::isfinite(roi.tolerance[i]) || roi.tolerance[i] < 0.0f) roi.tolerance[i] = 0.0f;
    }

    auto& ap = node.audioPeak;
    if (static_cast<uint8_t>(ap.band) > static_cast<uint8_t>(AudioBand::High)) {
        ap.band = AudioBand::Full;
    }
    if (!std::isfinite(ap.thresholdDb)) ap.thresholdDb = -20.0f;
    ap.thresholdDb = std::clamp(ap.thresholdDb, -120.0f, 6.0f);

    auto& sc = node.stateCheck;
    if (static_cast<uint8_t>(sc.kind) > static_cast<uint8_t>(StateCheckKind::RandomChance)) {
        sc.kind = StateCheckKind::KeyHeld;
    }
    if (static_cast<uint8_t>(sc.compareOp) > static_cast<uint8_t>(CompareOp::Le)) {
        sc.compareOp = CompareOp::Eq;
    }
    sc.layerId = std::min<uint8_t>(sc.layerId, kMaxLayerId);
    if (sc.vkCode != 0U && sc.codeStr.empty()) {
        sc.codeStr = VkToCodeString(sc.vkCode);
    } else if (sc.vkCode == 0U && !sc.codeStr.empty()) {
        sc.vkCode = CodeStringToVk(sc.codeStr);
    }
    if (!std::isfinite(sc.compareVal)) {
        sc.compareVal = 0.0;
    }
}

void SanitizeActionNode(ActionNode& node) {
    if (static_cast<uint8_t>(node.kind) > static_cast<uint8_t>(ActionNodeKind::StopFlow)) {
        node.kind = ActionNodeKind::Wait;
    }

    auto sanitizeOptJitter = [](std::optional<JitterConfig>& j) noexcept {
        if (!j.has_value()) return;
        if (static_cast<uint8_t>(j->mode) > static_cast<uint8_t>(JitterMode::Gaussian)) {
            j->mode = JitterMode::Exact;
        }
        j->percent = std::min<uint8_t>(j->percent, 50U);
    };

    switch (node.kind) {
        case ActionNodeKind::KeyAction: {
            auto& ka = node.keyAction;
            if (static_cast<uint8_t>(ka.mode) > static_cast<uint8_t>(KeyActionMode::UpOnly)) {
                ka.mode = KeyActionMode::Tap;
            }
            if (ka.vkCode != 0U && ka.codeStr.empty()) ka.codeStr = VkToCodeString(ka.vkCode);
            else if (ka.vkCode == 0U && !ka.codeStr.empty()) ka.vkCode = CodeStringToVk(ka.codeStr);
            if (!std::isfinite(ka.downMs) || ka.downMs < 0.0) ka.downMs = 0.0;
            if (!std::isfinite(ka.upMs) || ka.upMs < 0.0) ka.upMs = 0.0;
            sanitizeOptJitter(ka.jitterOverride);
            break;
        }
        case ActionNodeKind::RepeatOutput: {
            auto& ro = node.repeatOutput;
            if (static_cast<uint8_t>(ro.timingMode) > static_cast<uint8_t>(RepeatTimingMode::DownUpMs)) {
                ro.timingMode = RepeatTimingMode::CpsDuty;
            }
            if (ro.vkCode != 0U && ro.codeStr.empty()) ro.codeStr = VkToCodeString(ro.vkCode);
            else if (ro.vkCode == 0U && !ro.codeStr.empty()) ro.vkCode = CodeStringToVk(ro.codeStr);
            if (!std::isfinite(ro.cps) || ro.cps < 0.0) ro.cps = 0.0;
            if (!std::isfinite(ro.dutyPct)) ro.dutyPct = 50.0;
            ro.dutyPct = std::clamp(ro.dutyPct, 0.0, 100.0);
            if (!std::isfinite(ro.downMs) || ro.downMs < 0.0) ro.downMs = 0.0;
            if (!std::isfinite(ro.upMs) || ro.upMs < 0.0) ro.upMs = 0.0;
            ro.mouseDeltaX = std::clamp<int32_t>(ro.mouseDeltaX, -5000, 5000);
            ro.mouseDeltaY = std::clamp<int32_t>(ro.mouseDeltaY, -5000, 5000);
            sanitizeOptJitter(ro.jitterOverride);
            break;
        }
        case ActionNodeKind::PointerDelta: {
            auto& pd = node.pointerDelta;
            if (static_cast<uint8_t>(pd.mode) > static_cast<uint8_t>(PointerDeltaMode::Scroll)) {
                pd.mode = PointerDeltaMode::RelativeBezier;
            }
            if (pd.curve.size() < 3U && pd.mode == PointerDeltaMode::RelativeBezier) {
                pd.curve = {{0.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}};
            }
            if (!std::isfinite(pd.durationMs) || pd.durationMs < 0.0) pd.durationMs = 0.0;
            if (!std::isfinite(pd.smoothing)) pd.smoothing = 0.5f;
            pd.smoothing = std::clamp(pd.smoothing, 0.0f, 1.0f);
            if (!std::isfinite(pd.variancePx[0]) || pd.variancePx[0] < 0.0f) pd.variancePx[0] = 0.0f;
            if (!std::isfinite(pd.variancePx[1]) || pd.variancePx[1] < 0.0f) pd.variancePx[1] = 0.0f;
            break;
        }
        case ActionNodeKind::Wait:
            if (!std::isfinite(node.wait.waitMs) || node.wait.waitMs < 0.0) node.wait.waitMs = 0.0;
            SanitizeConditionNode(node.wait.condition);
            sanitizeOptJitter(node.wait.jitterOverride);
            break;
        case ActionNodeKind::LoopStart:
            SanitizeConditionNode(node.loopStart.whileCondition);
            break;
        case ActionNodeKind::IfCheck:
            SanitizeConditionNode(node.ifCheck.condition);
            break;
        case ActionNodeKind::LayerAction:
            if (static_cast<uint8_t>(node.layerAction.mode) > static_cast<uint8_t>(LayerActionMode::Set)) {
                node.layerAction.mode = LayerActionMode::Momentary;
            }
            node.layerAction.targetLayer = std::min<uint8_t>(node.layerAction.targetLayer, kMaxLayerId);
            break;
        case ActionNodeKind::SetVar:
            if (static_cast<uint8_t>(node.setVar.op) > static_cast<uint8_t>(SetVarOp::Toggle)) {
                node.setVar.op = SetVarOp::Set;
            }
            if (!std::isfinite(node.setVar.value)) node.setVar.value = 0.0;
            break;
        case ActionNodeKind::GamepadOutput:
            if (static_cast<uint8_t>(node.gamepadOutput.target) > static_cast<uint8_t>(GamepadOutputTarget::RightTrigger)) {
                node.gamepadOutput.target = GamepadOutputTarget::Button;
            }
            if (!std::isfinite(node.gamepadOutput.value)) node.gamepadOutput.value = 0.0f;
            if (!std::isfinite(node.gamepadOutput.durationMs) || node.gamepadOutput.durationMs < 0.0) {
                node.gamepadOutput.durationMs = 0.0;
            }
            break;
        case ActionNodeKind::WarpToMonitor:
            node.warpToMonitor.monitorIdx = std::clamp<int32_t>(node.warpToMonitor.monitorIdx, 0, 7);
            break;
        case ActionNodeKind::StopFlow:
            if (static_cast<uint8_t>(node.stopFlow.scope) > static_cast<uint8_t>(StopScope::AllFlows)) {
                node.stopFlow.scope = StopScope::ThisRun;
            }
            break;
        default:
            break;
    }
}

void SanitizeRuleChain(RuleChain& rule) {
    if (rule.id.empty()) {
        rule.id = GenerateUniqueId("rule");
    }
    if (rule.name.empty()) {
        rule.name = "Rule";
    }
    if (static_cast<uint8_t>(rule.category) > static_cast<uint8_t>(CategoryHint::Sequence)) {
        rule.category = CategoryHint::Auto;
    }

    auto& s = rule.settings;
    if (static_cast<uint8_t>(s.priority) > static_cast<uint8_t>(ChainPriority::Realtime)) {
        s.priority = ChainPriority::Normal;
    }
    if (static_cast<uint8_t>(s.concurrency) > static_cast<uint8_t>(ConcurrencyPolicy::Parallel)) {
        s.concurrency = ConcurrencyPolicy::Restart;
    }
    s.maxParallelInstances = std::clamp<uint8_t>(s.maxParallelInstances, 1U, 8U);
    if (s.deviceId.empty()) {
        s.deviceId = "any";
    }
    if (!std::isfinite(s.speedScale)) s.speedScale = 1.0f;
    s.speedScale = std::clamp(s.speedScale, 0.25f, 4.0f);
    s.jitter = JitterConfig{JitterMode::Exact, 0U};
    if (static_cast<uint8_t>(s.feedback) > static_cast<uint8_t>(FeedbackMode::Toast)) {
        s.feedback = FeedbackMode::None;
    }

    auto& tr = rule.trigger;
    if (static_cast<uint8_t>(tr.type) > static_cast<uint8_t>(TriggerType::AlwaysActive)) {
        tr.type = TriggerType::Key;
    }
    if (static_cast<uint8_t>(tr.mode) > static_cast<uint8_t>(TriggerMode::Release)) {
        tr.mode = TriggerMode::Hold;
    }
    if (static_cast<uint8_t>(tr.socdMode) > static_cast<uint8_t>(SocdMode::AbsolutePrimary)) {
        tr.socdMode = SocdMode::LastInput;
    }
    if (tr.vkCode != 0U && tr.codeStr.empty()) tr.codeStr = VkToCodeString(tr.vkCode);
    else if (tr.vkCode == 0U && !tr.codeStr.empty()) tr.vkCode = CodeStringToVk(tr.codeStr);
    for (auto& sc : tr.secondaryCodes) {
        if (sc.vkCode != 0U && sc.codeStr.empty()) sc.codeStr = VkToCodeString(sc.vkCode);
        else if (sc.vkCode == 0U && !sc.codeStr.empty()) sc.vkCode = CodeStringToVk(sc.codeStr);
    }

    if (static_cast<uint8_t>(rule.conditions.op) > static_cast<uint8_t>(ConditionGroupOp::Or)) {
        rule.conditions.op = ConditionGroupOp::And;
    }
    if (rule.conditions.nodes.size() > kMaxConditionNodesPerGroup) {
        rule.conditions.nodes.resize(kMaxConditionNodesPerGroup);
    }
    for (auto& c : rule.conditions.nodes) {
        SanitizeConditionNode(c);
    }
    for (auto& a : rule.actions) {
        SanitizeActionNode(a);
    }
}

void SanitizeRuleProfile(RuleProfile& profile) {
    profile.schemaVersion = kRuleSchemaVersion;
    if (profile.profileId.empty()) {
        profile.profileId = GenerateUniqueId("prof");
    }
    if (profile.name.empty()) {
        profile.name = "Profile";
    }
    for (auto& l : profile.layers) {
        l.id = std::min<uint8_t>(l.id, kMaxLayerId);
        if (l.name.empty()) {
            l.name = (l.id == 0U) ? "Base" : ("Layer " + std::to_string(l.id));
        }
        if (!std::isfinite(l.mouseCurve.sensMultiplier)) l.mouseCurve.sensMultiplier = 1.0f;
        l.mouseCurve.sensMultiplier = std::clamp(l.mouseCurve.sensMultiplier, 0.05f, 20.0f);
        if (!std::isfinite(l.mouseCurve.accelStrength)) l.mouseCurve.accelStrength = 0.0f;
        l.mouseCurve.accelStrength = std::clamp(l.mouseCurve.accelStrength, 0.0f, 10.0f);
        if (!std::isfinite(l.mouseCurve.xScale)) l.mouseCurve.xScale = 1.0f;
        if (!std::isfinite(l.mouseCurve.yScale)) l.mouseCurve.yScale = 1.0f;

        auto& gp = l.gamepadProfile;
        if (!std::isfinite(gp.innerDeadzone)) gp.innerDeadzone = 0.08f;
        if (!std::isfinite(gp.outerDeadzone)) gp.outerDeadzone = 0.95f;
        gp.innerDeadzone = std::clamp(gp.innerDeadzone, 0.0f, 0.5f);
        gp.outerDeadzone = std::clamp(gp.outerDeadzone, gp.innerDeadzone + 0.05f, 1.0f);
        if (!std::isfinite(gp.outerSprintThreshold)) gp.outerSprintThreshold = 0.85f;
        gp.outerSprintThreshold = std::clamp(gp.outerSprintThreshold, 0.1f, 1.0f);
        if (!std::isfinite(gp.responseGamma)) gp.responseGamma = 1.0f;
        gp.responseGamma = std::clamp(gp.responseGamma, 0.25f, 4.0f);
    }
    profile.EnsureBaseLayer();
    for (auto& r : profile.rules) {
        SanitizeRuleChain(r);
    }
}

void SanitizeRuleWorkspace(RuleWorkspace& workspace) {
    SanitizeRuleProfile(workspace.globalBase);
    workspace.globalBase.profileId = "global-base";
    if (workspace.globalBase.name.empty()) {
        workspace.globalBase.name = "Global Base";
    }
    workspace.globalBase.inheritsGlobal = false;

    for (auto& p : workspace.profiles) {
        SanitizeRuleProfile(p);
    }
    workspace.EnsureValidDefaults();
}

// =====================================================================================
//  String, Unique ID, and VK <-> CodeString Helpers
// =====================================================================================

std::string GenerateUniqueId(std::string_view prefix) {
    static std::atomic<uint64_t> s_counter{1ULL};
    const uint64_t seq = s_counter.fetch_add(1ULL, std::memory_order_relaxed);
    const uint64_t tick = static_cast<uint64_t>(GetTickCount64());
    char buf[64]{};
    const std::string_view pfx = prefix.empty() ? std::string_view("id") : prefix;
    std::snprintf(buf, sizeof(buf), "%.*s_%llx_%llu",
                  static_cast<int>(std::min<size_t>(pfx.size(), 16U)), pfx.data(),
                  static_cast<unsigned long long>(tick & 0xFFFFFFFFULL),
                  static_cast<unsigned long long>(seq));
    return std::string(buf);
}

std::string WideToUtf8(std::wstring_view ws) {
    if (ws.empty()) {
        return {};
    }
    if (ws.size() > static_cast<size_t>((std::numeric_limits<int>::max)())) {
        return {};
    }
    int needed = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    DWORD flags = WC_ERR_INVALID_CHARS;
    if (needed <= 0) {
        flags = 0U;
        needed = WideCharToMultiByte(
            CP_UTF8, 0U, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
        if (needed <= 0) {
            return {};
        }
    }
    std::string out(static_cast<size_t>(needed), '\0');
    if (WideCharToMultiByte(
            CP_UTF8, flags, ws.data(), static_cast<int>(ws.size()), out.data(), needed, nullptr, nullptr) != needed) {
        return {};
    }
    return out;
}

std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    if (utf8.size() > static_cast<size_t>((std::numeric_limits<int>::max)())) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed) != needed) {
        return {};
    }
    return out;
}

std::string VkToCodeString(uint16_t vk) {
    const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
    if (b == 0U) return {};
    switch (b) {
        case VK_LBUTTON:             return "VK_LBUTTON";
        case VK_RBUTTON:             return "VK_RBUTTON";
        case VK_MBUTTON:             return "VK_MBUTTON";
        case VK_XBUTTON1:            return "VK_XBUTTON1";
        case VK_XBUTTON2:            return "VK_XBUTTON2";
        case mask::core::kVkWheelUp: return "VK_WHEEL_UP";
        case mask::core::kVkWheelDown: return "VK_WHEEL_DOWN";
        case VK_BACK:                return "VK_BACK";
        case VK_TAB:                 return "VK_TAB";
        case VK_RETURN:              return "VK_RETURN";
        case VK_SHIFT:               return "VK_SHIFT";
        case VK_CONTROL:             return "VK_CONTROL";
        case VK_MENU:                return "VK_MENU";
        case VK_PAUSE:               return "VK_PAUSE";
        case VK_CAPITAL:             return "VK_CAPITAL";
        case VK_ESCAPE:              return "VK_ESCAPE";
        case VK_SPACE:               return "VK_SPACE";
        case VK_PRIOR:               return "VK_PRIOR";
        case VK_NEXT:                return "VK_NEXT";
        case VK_END:                 return "VK_END";
        case VK_HOME:                return "VK_HOME";
        case VK_LEFT:                return "VK_LEFT";
        case VK_UP:                  return "VK_UP";
        case VK_RIGHT:               return "VK_RIGHT";
        case VK_DOWN:                return "VK_DOWN";
        case VK_SNAPSHOT:            return "VK_SNAPSHOT";
        case VK_INSERT:              return "VK_INSERT";
        case VK_DELETE:              return "VK_DELETE";
        case VK_LWIN:                return "VK_LWIN";
        case VK_RWIN:                return "VK_RWIN";
        case VK_APPS:                return "VK_APPS";
        case VK_LSHIFT:              return "VK_LSHIFT";
        case VK_RSHIFT:              return "VK_RSHIFT";
        case VK_LCONTROL:            return "VK_LCONTROL";
        case VK_RCONTROL:            return "VK_RCONTROL";
        case VK_LMENU:               return "VK_LMENU";
        case VK_RMENU:               return "VK_RMENU";
        case VK_NUMLOCK:             return "VK_NUMLOCK";
        case VK_SCROLL:              return "VK_SCROLL";
        default: break;
    }
    if ((b >= '0' && b <= '9') || (b >= 'A' && b <= 'Z')) {
        return std::string(1U, static_cast<char>(b));
    }
    if (b >= VK_F1 && b <= VK_F24) {
        return "VK_F" + std::to_string(b - VK_F1 + 1U);
    }
    if (b >= VK_NUMPAD0 && b <= VK_NUMPAD9) {
        return "VK_NUMPAD" + std::to_string(b - VK_NUMPAD0);
    }
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "VK_0x%02X", static_cast<unsigned>(b));
    return std::string(buf);
}

uint16_t CodeStringToVk(std::string_view codeStr) noexcept {
    if (codeStr.empty()) return 0U;
    if (codeStr.size() == 1U) {
        const auto c = static_cast<unsigned char>(std::toupper(static_cast<unsigned char>(codeStr[0])));
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z')) {
            return static_cast<uint16_t>(c);
        }
    }
    struct NamedVk { const char* name; uint16_t vk; };
    static constexpr NamedVk kTable[] = {
        {"VK_LBUTTON", VK_LBUTTON}, {"VK_RBUTTON", VK_RBUTTON}, {"VK_MBUTTON", VK_MBUTTON},
        {"VK_XBUTTON1", VK_XBUTTON1}, {"VK_XBUTTON2", VK_XBUTTON2},
        {"VK_WHEEL_UP", mask::core::kVkWheelUp}, {"VK_WHEEL_DOWN", mask::core::kVkWheelDown},
        {"VK_BACK", VK_BACK}, {"VK_TAB", VK_TAB}, {"VK_RETURN", VK_RETURN},
        {"VK_SHIFT", VK_SHIFT}, {"VK_CONTROL", VK_CONTROL}, {"VK_MENU", VK_MENU},
        {"VK_PAUSE", VK_PAUSE}, {"VK_CAPITAL", VK_CAPITAL}, {"VK_ESCAPE", VK_ESCAPE},
        {"VK_SPACE", VK_SPACE}, {"VK_PRIOR", VK_PRIOR}, {"VK_NEXT", VK_NEXT},
        {"VK_END", VK_END}, {"VK_HOME", VK_HOME},
        {"VK_LEFT", VK_LEFT}, {"VK_UP", VK_UP}, {"VK_RIGHT", VK_RIGHT}, {"VK_DOWN", VK_DOWN},
        {"VK_SNAPSHOT", VK_SNAPSHOT}, {"VK_INSERT", VK_INSERT}, {"VK_DELETE", VK_DELETE},
        {"VK_LWIN", VK_LWIN}, {"VK_RWIN", VK_RWIN}, {"VK_APPS", VK_APPS},
        {"VK_LSHIFT", VK_LSHIFT}, {"VK_RSHIFT", VK_RSHIFT},
        {"VK_LCONTROL", VK_LCONTROL}, {"VK_RCONTROL", VK_RCONTROL},
        {"VK_LMENU", VK_LMENU}, {"VK_RMENU", VK_RMENU},
        {"VK_NUMLOCK", VK_NUMLOCK}, {"VK_SCROLL", VK_SCROLL},
    };
    for (const auto& e : kTable) {
        if (EqualsIgnoreCaseAscii(codeStr, e.name)) {
            return e.vk;
        }
    }
    if (codeStr.size() >= 4U && EqualsIgnoreCaseAscii(codeStr.substr(0U, 4U), "VK_F")) {
        int fn = 0;
        for (size_t i = 4U; i < codeStr.size(); ++i) {
            if (codeStr[i] < '0' || codeStr[i] > '9') { fn = 0; break; }
            fn = fn * 10 + (codeStr[i] - '0');
        }
        if (fn >= 1 && fn <= 24) {
            return static_cast<uint16_t>(VK_F1 + (fn - 1));
        }
    }
    if (codeStr.size() == 10U && EqualsIgnoreCaseAscii(codeStr.substr(0U, 9U), "VK_NUMPAD")) {
        if (codeStr[9] >= '0' && codeStr[9] <= '9') {
            return static_cast<uint16_t>(VK_NUMPAD0 + (codeStr[9] - '0'));
        }
    }
    if (codeStr.size() > 5U && EqualsIgnoreCaseAscii(codeStr.substr(0U, 5U), "VK_0x")) {
        const std::string_view hex = codeStr.substr(5U);
        unsigned val = 0U;
        const auto res = std::from_chars(hex.data(), hex.data() + hex.size(), val, 16);
        if (res.ec == std::errc{} && res.ptr == hex.data() + hex.size() && val <= 255U) {
            return static_cast<uint16_t>(val);
        }
    }
    return 0U;
}


} // namespace mask::rules
