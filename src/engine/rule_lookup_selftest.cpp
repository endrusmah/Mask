// Self-test (--self-test) for the rule lookup tables: every table entry against the plain scan it replaced, on
// many made-up profiles, then the firing order with layers, app limits, release rules, chords and rules that
// are off. Cold path only.

#include "parallel_rule_scheduler_internal.hpp"

#include <string>
#include <vector>

namespace mask::runtime {

namespace {

using namespace mask::rules;

[[nodiscard]] bool TablesMatchScan(const CompiledRuleSnapshot& snap) {
    std::vector<uint32_t> scan;
    for (uint32_t vk = 0U; vk <= 0x140U; ++vk) {
        scan.clear();
        for (const auto& r : snap.rules) {
            if (vk != 0U && r.enabled && r.triggerVk == vk) scan.push_back(r.ruleIndex);
        }
        std::vector<uint32_t> table;
        for (const uint32_t i : snap.RulesForKey(static_cast<uint16_t>(vk))) {
            if (snap.rules[i].triggerVk == vk) table.push_back(i);
            else if (vk < 256U) return false;
        }
        if (table != scan) return false;

        bool dance = false;
        for (const auto& r : snap.rules) {
            dance |= r.triggerVk == vk && (r.triggerMode == TriggerMode::TapHold || r.triggerMode == TriggerMode::DoubleTap ||
                                           r.triggerMode == TriggerMode::TripleTap || r.triggerMode == TriggerMode::TapThenHold);
        }
        if (vk != 0U && dance && !CompiledRuleSnapshot::IsBitSet256(snap.tapDanceVkMask, static_cast<uint16_t>(vk))) return false;
        if (dance && !snap.hasTapDance) return false;
    }

    scan.clear();
    bool app = false;
    bool device = false;
    for (const auto& r : snap.rules) {
        const bool live = r.conditionCount != 0U;
        if (r.hasLiveCondition != live) return false;
        if (r.triggerMode == TriggerMode::AlwaysActive ||
            (live && (r.triggerMode == TriggerMode::Hold || r.triggerMode == TriggerMode::Toggle))) scan.push_back(r.ruleIndex);
        app |= !snap.GetString(r.appOverrideExeRef).empty();
        device |= !r.anyDevice;
    }
    return snap.polledRules == scan && snap.readsForegroundApp == app && snap.namesDevices == device;
}

[[nodiscard]] RuleChain TapRule(uint16_t vk, TriggerMode mode) {
    RuleChain rc{};
    rc.enabled        = true;
    rc.trigger.vkCode = vk;
    rc.trigger.mode   = mode;
    ActionNode a{};
    a.kind             = ActionNodeKind::KeyAction;
    a.keyAction.mode   = KeyActionMode::Tap;
    a.keyAction.vkCode = VK_F20;
    a.keyAction.downMs = 0.0;
    a.keyAction.upMs   = 0.0;
    rc.actions.push_back(a);
    return rc;
}

} // namespace

const char* ParallelRuleScheduler::RunRuleLookupSelfTest() {
    uint32_t seed = 0x9E3779B9U;
    const auto pick = [&seed](uint32_t n) noexcept {
        seed ^= seed << 13U;
        seed ^= seed >> 17U;
        seed ^= seed << 5U;
        return seed % n;
    };

    constexpr uint16_t kKeys[]{'Q', 'W', VK_LBUTTON, VK_XBUTTON2, VK_SHIFT, VK_LSHIFT, 0xFE, 0xFF};
    for (uint32_t n = 0U; n < 60U; ++n) {
        RuleProfile prof{};
        prof.EnsureBaseLayer();
        const uint32_t count = (n == 0U) ? 0U : pick(n < 50U ? 24U : 400U);
        for (uint32_t i = 0U; i < count; ++i) {
            RuleChain rc = TapRule(kKeys[pick(static_cast<uint32_t>(std::size(kKeys)))], static_cast<TriggerMode>(pick(12U)));
            rc.enabled                = pick(5U) != 0U;
            rc.settings.layerGateMask = pick(2U) ? 0xFFFFFFFFU : (1U << pick(32U));
            if (pick(6U) == 0U) rc.settings.appOverrideExe = "game.exe";
            if (pick(20U) == 0U) rc.settings.deviceId = "046D:C08B";
            if (pick(3U) == 0U) {
                ConditionNode c{};
                c.kind = static_cast<ConditionKind>(pick(3U));
                rc.conditions.nodes.push_back(c);
            }
            if (rc.trigger.mode == TriggerMode::Chord || rc.trigger.mode == TriggerMode::Socd) rc.trigger.AddSecondaryCode('E');
            prof.rules.push_back(std::move(rc));
        }
        if (!TablesMatchScan(*RuleCompiler::Compile(prof))) return "8a. lookup tables differ from a scan of the rules";
    }

    RuleProfile prof{};
    prof.EnsureBaseLayer();
    const auto add = [&prof](uint16_t vk, TriggerMode mode, uint32_t layers = 0xFFFFFFFFU, const char* app = "", bool on = true) {
        RuleChain rc = TapRule(vk, mode);
        rc.enabled                 = on;
        rc.settings.layerGateMask  = layers;
        rc.settings.appOverrideExe = app;
        prof.rules.push_back(std::move(rc));
    };
    add('Q', TriggerMode::Press);                               // 0
    add('Q', TriggerMode::Press, 0xFFFFFFFFU, "", false);       // 1, off
    add('Q', TriggerMode::Press, 1U << 3U);                     // 2, layer 3 only
    add('Q', TriggerMode::Press, 0xFFFFFFFFU, "Game.exe");      // 3, one app only
    add('Q', TriggerMode::Release);                             // 4
    add('W', TriggerMode::Press);                               // 5
    add('Q', TriggerMode::Tap);                                 // 6
    add('Q', TriggerMode::Release, 1U << 3U);                   // 7
    add('E', TriggerMode::Chord);                               // 8, E + R
    prof.rules.back().trigger.AddSecondaryCode('R');
    add('Q', TriggerMode::Release, 0xFFFFFFFFU, "Game.exe");    // 9
    add('W', TriggerMode::Release, 0xFFFFFFFFU, "", false);     // 10, off
    const auto snap = RuleCompiler::Compile(prof);
    SetCompiledSnapshot(snap);

    const auto fired = [&](uint16_t vk, bool down) {
        uint64_t from = sharedState_.inspectorRing.WriteSeq();
        const uint64_t now  = mask::timing::TimingEngine::ReadTsc();
        sharedState_.physicalKeyState[vk].store(down ? 1U : 0U, std::memory_order_release);
        (void)sharedState_.inputEventQueue.try_push(mask::core::InputTriggerEvent{now, vk, down, {}});
        CoordinatorTick(now);
        std::array<mask::core::InspectorEvent, 64> evs{};
        const size_t n = sharedState_.inspectorRing.DrainSince(from, evs.data(), evs.size());
        std::vector<uint32_t> out;
        for (size_t i = 0U; i < n; ++i) {
            if (evs[i].rawVk == vk && evs[i].matchedRuleIdx >= 0) {
                out.push_back(snap->rules[static_cast<size_t>(evs[i].matchedRuleIdx)].sourceRuleIndex);
            }
        }
        return out;
    };
    const auto setLayer = [&](uint32_t mask) noexcept {
        while (layerLock_.test_and_set(std::memory_order_acquire)) _mm_pause();
        setLayerMask_ = mask;
        RecomputeLayerStackMaskLocked();
        layerLock_.clear(std::memory_order_release);
    };
    using List = std::vector<uint32_t>;

    sharedState_.inspectorEnabled.store(true, std::memory_order_release);
    const char* what = nullptr;
    sharedState_.SetForegroundExeLower("other.exe");
    if (fired('Q', true) != List{0, 6} || fired('Q', false) != List{4}) what = "8b. press and release order";
    else if (fired('W', true) != List{5} || !fired('W', false).empty()) what = "8c. a rule that is off";
    if (what == nullptr) {
        setLayer(1U | (1U << 3U));
        if (fired('Q', true) != List{0, 2, 6} || fired('Q', false) != List{4, 7}) what = "8d. layer rules";
        setLayer(1U);
    }
    if (what == nullptr) {
        sharedState_.SetForegroundExeLower("game.exe");
        if (fired('Q', true) != List{0, 3, 6} || fired('Q', false) != List{4, 9}) what = "8e. app rules";
    }
    if (what == nullptr) {
        if (!fired('E', true).empty() || fired('R', true) != List{8} || !fired('R', false).empty() ||
            !fired('E', false).empty()) what = "8f. chord";
    }
    sharedState_.SetForegroundExeLower("");
    sharedState_.inspectorEnabled.store(false, std::memory_order_release);
    if (what == nullptr && !outputHub_.FlushAndDrainForTest(500U)) what = "8g. output drain";
    return what;
}

} // namespace mask::runtime
