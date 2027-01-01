// RemapEngine offline self-tests (layer suppression/transitions, remaps.bin migration).
// Split from remap_engine.cpp: test-only code, kept out of the runtime parts.

#include "remap_internal.hpp"

namespace mask::remap {

using namespace remap_internal;

namespace {

void CleanupTempFileTriplet(const wchar_t* path) noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return;
    }
    DeleteFileW(path);
    wchar_t aux[1040]{};
    if (std::swprintf(aux, std::size(aux), L"%ls.bak", path) >= 0) {
        DeleteFileW(aux);
    }
    if (std::swprintf(aux, std::size(aux), L"%ls.tmp", path) >= 0) {
        DeleteFileW(aux);
    }
}

[[nodiscard]] bool BuildUniqueTempFilePath(const wchar_t* tag, wchar_t* outPath, size_t outCap) noexcept {
    static std::atomic<uint32_t> s_seq{0};
    wchar_t tempDir[MAX_PATH]{};
    const DWORD len = GetTempPathW(static_cast<DWORD>(std::size(tempDir)), tempDir);
    if (len == 0U || len >= static_cast<DWORD>(std::size(tempDir))) {
        return false;
    }
    const uint32_t seq = s_seq.fetch_add(1U, std::memory_order_relaxed);
    return std::swprintf(
        outPath,
        outCap,
        L"%ls%ls_%lu_%u.bin",
        tempDir,
        tag,
        static_cast<unsigned long>(GetCurrentProcessId()),
        static_cast<unsigned>(seq)) > 0;
}

} // namespace

bool RemapEngine::RunRemapSelfTest() noexcept {
    if (!mask::input::RunReadingSelfTest()) {
        return false;
    }
    std::unique_ptr<mask::core::EngineSharedState> state(new (std::nothrow) mask::core::EngineSharedState{});
    if (!state) {
        return false;
    }
    std::unique_ptr<RemapEngine> engine(new (std::nothrow) RemapEngine(*state));
    if (!engine) {
        return false;
    }

    const uint64_t freqHz  = 3'000'000'000ULL;
    const uint64_t win50Ms = freqHz / 20ULL;
    engine->echoWindowTsc_.store(win50Ms, std::memory_order_release);
    engine->started_.store(true, std::memory_order_release);

    {
        AcquireSRWLockExclusive(&engine->monitorLock_);
        engine->monitorCount_ = 2;
        engine->monitors_[0]  = MonitorRectInfo{ 0, 0, 1920, 1080, 96, true, L"Monitor 1 (Primary)" };
        engine->monitors_[1]  = MonitorRectInfo{ 1920, 0, 3840, 1080, 96, false, L"Monitor 2" };
        ReleaseSRWLockExclusive(&engine->monitorLock_);
    }

    auto drainAux = [&](std::array<mask::core::AuxOutputCommand, 16>& cmds) noexcept -> size_t {
        size_t count = 0U;
        mask::core::AuxOutputCommand cmd{};
        while (state->auxOutputQueue.try_pop(cmd)) {
            if (count < cmds.size()) {
                cmds[count++] = cmd;
            }
        }
        return count;
    };

    auto makeRule = [](uint8_t slot, uint16_t src, uint16_t dst, bool suppress,
                       mask::core::RemapLayerAction act = mask::core::RemapLayerAction::RemapKey,
                       uint8_t layer = 0, uint8_t targetLayer = 0,
                       mask::core::RemapUnlockPolicy pol = mask::core::RemapUnlockPolicy::Always,
                       int8_t monIdx = -1) noexcept {
        mask::core::RemapRuleConfig r{};
        r.slotIndex        = slot;
        r.enabled          = true;
        r.inUse            = true;
        r.suppressOriginal = suppress;
        r.anyDevice        = true;
        r.deviceKind       = 0U;
        r.layerIndex       = layer;
        r.unlockPolicy     = static_cast<uint8_t>(pol);
        r.actionKind       = static_cast<uint8_t>(act);
        r.targetLayer      = targetLayer;
        r.monitorIndex     = monIdx;
        r.sourceVk         = src;
        r.targetVk         = dst;
        return r;
    };

    auto resetRulesAndState = [&]() noexcept {
        std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> blank{};
        for (size_t i = 0; i < blank.size(); ++i) {
            blank[i].slotIndex = static_cast<uint8_t>(i);
        }
        {
            AcquireSRWLockExclusive(&engine->ruleLock_);
            engine->rules_ = blank;
            ReleaseSRWLockExclusive(&engine->ruleLock_);
        }
        {
            AcquireSRWLockExclusive(&engine->holdLock_);
            engine->activeHolds_.fill(ActiveRemapHold{});
            ReleaseSRWLockExclusive(&engine->holdLock_);
        }
        state->activeRemapLayer.store(0U, std::memory_order_release);
        state->remapUnlocked.store(true, std::memory_order_release);
        mask::input::InputDispatcher::ClearVirtualEchoTokens(*state);
        std::array<mask::core::AuxOutputCommand, 16> trash{};
        (void)drainAux(trash);
    };

    auto setRulesOnly = [&](const std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules>& rules) noexcept {
        AcquireSRWLockExclusive(&engine->ruleLock_);
        for (size_t i = 0; i < mask::core::kMaxRemapRules; ++i) {
            engine->rules_[i] = rules[i];
            SanitizeRemapRule(engine->rules_[i], i);
        }
        ReleaseSRWLockExclusive(&engine->ruleLock_);
    };

    std::array<mask::core::AuxOutputCommand, 16> cmds{};
    uint64_t t = 1'000'000'000ULL;

    // 1. KeyDown / AutoRepeat / KeyUp release (both suppressed and non-suppressed)
    {
        resetRulesAndState();
        std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
        rules[0] = makeRule(0, 'Q', 'W', true);
        rules[1] = makeRule(1, 'T', 'U', false);
        setRulesOnly(rules);

        if (!engine->ProcessHookKeyEvent('Q', 0, 0, true, t)) return false;
        if (drainAux(cmds) != 1U || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown) || cmds[0].vk != 'W') return false;

        if (!engine->ProcessHookKeyEvent('Q', 0, 0, true, t + 10'000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;

        if (!engine->ProcessHookKeyEvent('Q', 0, 0, false, t + 20'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp) || cmds[0].vk != 'W') return false;

        if (engine->ProcessHookKeyEvent('T', 0, 0, true, t + 30'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'U') return false;
        if (engine->ProcessHookKeyEvent('T', 0, 0, true, t + 40'000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;
        if (engine->ProcessHookKeyEvent('T', 0, 0, false, t + 50'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp) || cmds[0].vk != 'U') return false;
    }

    // 2. A <-> B bidirectional swap via virtual echo token consumption
    {
        resetRulesAndState();
        std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
        rules[0] = makeRule(0, 'A', 'B', true);
        rules[1] = makeRule(1, 'B', 'A', true);
        setRulesOnly(rules);

        if (!engine->ProcessHookKeyEvent('A', 0, 0, true, t)) return false;
        if (drainAux(cmds) != 1U || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown) || cmds[0].vk != 'B') return false;

        unsigned int auxCpu  = 0;
        const uint64_t realNow = __rdtscp(&auxCpu);
        mask::input::InputDispatcher::StampVirtualEchoToken(*state, 'B', true);
        if (engine->ProcessHookKeyEvent('B', 0, 0, true, realNow)) return false;
        if (drainAux(cmds) != 0U) return false;

        if (!engine->ProcessHookKeyEvent('B', 0, 0, true, realNow + 1000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown) || cmds[0].vk != 'A') return false;

        mask::input::InputDispatcher::StampVirtualEchoToken(*state, 'A', true);
        if (engine->ProcessHookKeyEvent('A', 0, 0, true, realNow + 2000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;

        if (!engine->ProcessHookKeyEvent('A', 0, 0, false, realNow + 3000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp) || cmds[0].vk != 'B') return false;
        mask::input::InputDispatcher::StampVirtualEchoToken(*state, 'B', false);
        if (engine->ProcessHookKeyEvent('B', 0, 0, false, realNow + 4000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;

        if (!engine->ProcessHookKeyEvent('B', 0, 0, false, realNow + 5000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp) || cmds[0].vk != 'A') return false;
        mask::input::InputDispatcher::StampVirtualEchoToken(*state, 'A', false);
        if (engine->ProcessHookKeyEvent('A', 0, 0, false, realNow + 6000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;

        state->virtualEchoDownTsc['B'].store(realNow, std::memory_order_release);
        state->virtualEchoDownCount['B'].store(1U, std::memory_order_release);
        if (!engine->ProcessHookKeyEvent('B', 0, 0, true, realNow + win50Ms + 50'000ULL)) return false;
        if (state->virtualEchoDownCount['B'].load(std::memory_order_acquire) != 0U) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'A') return false;
        if (!engine->ProcessHookKeyEvent('B', 0, 0, false, realNow + win50Ms + 60'000ULL)) return false;
        (void)drainAux(cmds);
    }

    // 3. BlockKey
    {
        resetRulesAndState();
        std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
        rules[0] = makeRule(0, 'X', 0, false, mask::core::RemapLayerAction::BlockKey);
        setRulesOnly(rules);

        if (!engine->ProcessHookKeyEvent('X', 0, 0, true, t)) return false;
        if (!engine->ProcessHookKeyEvent('X', 0, 0, true, t + 1000ULL)) return false;
        if (!engine->ProcessHookKeyEvent('X', 0, 0, false, t + 2000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;
    }

    // 4. ShiftLayerHold + layer 1 remap + base fallback
    {
        resetRulesAndState();
        std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
        rules[0] = makeRule(0, VK_CAPITAL, 0, true, mask::core::RemapLayerAction::ShiftLayerHold, 0, 1);
        rules[1] = makeRule(1, 'E', 'R', true, mask::core::RemapLayerAction::RemapKey, 1, 0);
        setRulesOnly(rules);

        if (engine->ProcessHookKeyEvent('E', 0, 0, true, t)) return false;
        if (engine->ProcessHookKeyEvent('E', 0, 0, false, t + 500ULL)) return false;
        if (drainAux(cmds) != 0U) return false;

        if (!engine->ProcessHookKeyEvent(VK_CAPITAL, 0, 0, true, t + 1000ULL)) return false;
        if (state->activeRemapLayer.load(std::memory_order_acquire) != 1U) return false;

        if (!engine->ProcessHookKeyEvent('E', 0, 0, true, t + 2000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'R' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown)) return false;
        if (!engine->ProcessHookKeyEvent('E', 0, 0, false, t + 3000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'R' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp)) return false;

        if (!engine->ProcessHookKeyEvent(VK_CAPITAL, 0, 0, false, t + 4000ULL)) return false;
        if (state->activeRemapLayer.load(std::memory_order_acquire) != 0U) return false;
    }

    // 5. ToggleLayer
    {
        resetRulesAndState();
        std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
        rules[0] = makeRule(0, VK_F1, 0, true, mask::core::RemapLayerAction::ToggleLayer, 0, 2);
        setRulesOnly(rules);

        if (!engine->ProcessHookKeyEvent(VK_F1, 0, 0, true, t)) return false;
        if (state->activeRemapLayer.load(std::memory_order_acquire) != 2U) return false;
        if (!engine->ProcessHookKeyEvent(VK_F1, 0, 0, true, t + 1000ULL)) return false;
        if (state->activeRemapLayer.load(std::memory_order_acquire) != 2U) return false;
        if (!engine->ProcessHookKeyEvent(VK_F1, 0, 0, false, t + 2000ULL)) return false;
        if (state->activeRemapLayer.load(std::memory_order_acquire) != 2U) return false;

        if (!engine->ProcessHookKeyEvent(VK_F1, 0, 0, true, t + 3000ULL)) return false;
        if (state->activeRemapLayer.load(std::memory_order_acquire) != 0U) return false;
        if (!engine->ProcessHookKeyEvent(VK_F1, 0, 0, false, t + 4000ULL)) return false;
    }

    // 6. ToggleUnlockState + UnlockPolicy
    {
        resetRulesAndState();
        std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
        rules[0] = makeRule(0, VK_F2, 0, true, mask::core::RemapLayerAction::ToggleUnlockState);
        rules[1] = makeRule(1, 'K', 'L', true, mask::core::RemapLayerAction::RemapKey, 0, 0, mask::core::RemapUnlockPolicy::WhenUnlocked);
        rules[2] = makeRule(2, 'K', 'M', true, mask::core::RemapLayerAction::RemapKey, 0, 0, mask::core::RemapUnlockPolicy::WhenLocked);
        setRulesOnly(rules);

        if (!engine->ProcessHookKeyEvent('K', 0, 0, true, t)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'L') return false;
        if (!engine->ProcessHookKeyEvent('K', 0, 0, false, t + 500ULL)) return false;
        (void)drainAux(cmds);

        if (!engine->ProcessHookKeyEvent(VK_F2, 0, 0, true, t + 1000ULL)) return false;
        if (state->remapUnlocked.load(std::memory_order_acquire)) return false;
        if (!engine->ProcessHookKeyEvent(VK_F2, 0, 0, false, t + 1500ULL)) return false;

        if (!engine->ProcessHookKeyEvent('K', 0, 0, true, t + 2000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'M') return false;
        if (!engine->ProcessHookKeyEvent('K', 0, 0, false, t + 2500ULL)) return false;
        (void)drainAux(cmds);
    }

    // 7. WarpToMonitor
    {
        resetRulesAndState();
        std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
        rules[0] = makeRule(0, 'G', 0, true, mask::core::RemapLayerAction::WarpToMonitor, 0, 0,
                            mask::core::RemapUnlockPolicy::Always, 1);
        setRulesOnly(rules);

        if (!engine->ProcessHookKeyEvent('G', 0, 0, true, t)) return false;
        if (drainAux(cmds) != 1U ||
            cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::MouseMoveAbs) ||
            cmds[0].argX != 2880 || cmds[0].argY != 540) {
            return false;
        }
        if (!engine->ProcessHookKeyEvent('G', 0, 0, false, t + 1000ULL)) return false;
    }

    // 8. Safety VK + Generic Modifier Normalization + Mouse Hook Path
    {
        resetRulesAndState();
        std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
        rules[0] = makeRule(0, VK_ESCAPE, 0, true, mask::core::RemapLayerAction::BlockKey);
        rules[1] = makeRule(1, VK_SHIFT, 'Z', true);
        rules[2] = makeRule(2, VK_XBUTTON1, 'V', true);
        setRulesOnly(rules);

        if (engine->ProcessHookKeyEvent(VK_ESCAPE, 0, 0, true, t)) return false;
        if (drainAux(cmds) != 0U) return false;

        if (!engine->ProcessHookKeyEvent(VK_LSHIFT, 0x2A, 0, true, t + 1000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'Z' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown)) return false;
        if (!engine->ProcessHookKeyEvent(VK_LSHIFT, 0x2A, 0, false, t + 2000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'Z' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp)) return false;

        unsigned int auxCpu  = 0;
        const uint64_t realNow = __rdtscp(&auxCpu);
        mask::input::InputDispatcher::StampVirtualEchoToken(*state, VK_SHIFT, true);
        if (engine->ProcessHookKeyEvent(VK_LSHIFT, 0x2A, 0, true, realNow)) return false;
        if (drainAux(cmds) != 0U) return false;

        if (!engine->ProcessHookMouseButtonEvent(VK_XBUTTON1, true, 0, realNow + 1000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'V' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown)) return false;
        if (!engine->ProcessHookMouseButtonEvent(VK_XBUTTON1, false, 0, realNow + 2000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'V' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp)) return false;
    }

    // ---- Test 9: Schema v3 dynamic 40+ rules across 16 layers (0..15) + momentary/toggle layers ----
    {
        cmds = {};
        mask::runtime::CompiledSnapshotHolder holder;
        mask::rules::RuleProfile prof{};
        prof.profileId = "selftest_v3";
        prof.name      = "SelfTest v3";
        for (uint8_t l = 0U; l < 16U; ++l) {
            mask::rules::LayerDef ld{};
            ld.id   = l;
            ld.name = "L" + std::to_string(l);
            if (l == 14U) {
                ld.mouseCurve.enabled        = true;
                ld.mouseCurve.sensMultiplier = 1.0f;
                ld.mouseCurve.accelStrength  = 0.5f;
                ld.mouseCurve.xScale         = 1.0f;
                ld.mouseCurve.yScale         = 1.0f;
            } else if (l == 15U) {
                ld.mouseCurve.enabled        = true;
                ld.mouseCurve.sensMultiplier = 0.5f;
                ld.mouseCurve.accelStrength  = 0.0f;
                ld.mouseCurve.xScale         = 1.0f;
                ld.mouseCurve.yScale         = 1.0f;
            }
            prof.layers.push_back(ld);
        }

        auto addKeyRemap = [&](uint8_t layer, uint16_t srcVk, uint16_t dstVk, std::string dev = "any", bool sup = true) {
            mask::rules::RuleChain rc{};
            rc.enabled                  = true;
            rc.category                 = mask::rules::CategoryHint::Remap;
            rc.settings.suppressTrigger = sup;
            rc.settings.layerGateMask   = (1U << layer);
            rc.settings.deviceId        = std::move(dev);
            rc.trigger.type             = (srcVk == VK_XBUTTON1 || srcVk == VK_XBUTTON2)
                                            ? mask::rules::TriggerType::MouseButton
                                            : mask::rules::TriggerType::Key;
            rc.trigger.vkCode           = srcVk;
            rc.trigger.mode             = mask::rules::TriggerMode::Hold;

            mask::rules::ActionNode an{};
            an.kind               = mask::rules::ActionNodeKind::KeyAction;
            an.keyAction.mode     = mask::rules::KeyActionMode::HoldWhileHeld;
            an.keyAction.vkCode   = dstVk;
            rc.actions.push_back(std::move(an));
            prof.rules.push_back(std::move(rc));
        };

        // 42 dynamic rules spread across all 16 layers (0..15)
        for (uint32_t i = 0U; i < 42U; ++i) {
            const uint8_t layer  = static_cast<uint8_t>(i % 16U);
            const uint16_t srcVk = static_cast<uint16_t>('A' + (i % 20U));
            const uint16_t dstVk = static_cast<uint16_t>('F' + ((i + layer) % 18U));
            addKeyRemap(layer, srcVk, dstVk);
        }

        // Override specific test mappings on layers 0, 7, 15 (higher priority so deterministic over loop above)
        auto addPrioRemap = [&](uint8_t layer, uint16_t srcVk, uint16_t dstVk, std::string dev = "any") {
            addKeyRemap(layer, srcVk, dstVk, std::move(dev), true);
            prof.rules.back().settings.priority = mask::rules::ChainPriority::Realtime;
        };
        addPrioRemap(0U, 'Q', 'W');
        addPrioRemap(7U, 'E', 'R');
        addPrioRemap(15U, 'Q', 'P');
        addPrioRemap(0U, VK_XBUTTON1, 'V');

        // Momentary shift to Layer 15 on VK_TAB
        {
            mask::rules::RuleChain rc{};
            rc.enabled                   = true;
            rc.category                  = mask::rules::CategoryHint::Remap;
            rc.settings.suppressTrigger  = true;
            rc.settings.layerGateMask    = 1U;
            rc.settings.priority         = mask::rules::ChainPriority::Realtime;
            rc.trigger.type              = mask::rules::TriggerType::Key;
            rc.trigger.vkCode            = VK_TAB;
            rc.trigger.mode              = mask::rules::TriggerMode::Hold;
            mask::rules::ActionNode an{};
            an.kind                    = mask::rules::ActionNodeKind::LayerAction;
            an.layerAction.mode        = mask::rules::LayerActionMode::Momentary;
            an.layerAction.targetLayer = 15U;
            rc.actions.push_back(std::move(an));
            prof.rules.push_back(std::move(rc));
        }

        // Safety-key reject test rules (must NEVER suppress or emit)
        {
            auto addSafetyAttempt = [&](uint16_t vk) {
                mask::rules::RuleChain rc{};
                rc.enabled                   = true;
                rc.category                  = mask::rules::CategoryHint::Remap;
                rc.settings.suppressTrigger  = true;
                rc.settings.layerGateMask    = 0xFFFFFFFFU;
                rc.settings.priority         = mask::rules::ChainPriority::Realtime;
                rc.trigger.type              = mask::rules::TriggerType::Key;
                rc.trigger.vkCode            = vk;
                rc.trigger.mode              = mask::rules::TriggerMode::Hold;
                prof.rules.push_back(std::move(rc));
            };
            addSafetyAttempt(VK_ESCAPE);
            addSafetyAttempt(VK_LCONTROL);
            addSafetyAttempt(VK_PAUSE);
        }

        // Device-scoped rule for devA on Layer 0 ('Z' -> 'M')
        uint8_t devA[32]{};
        uint8_t devB[32]{};
        for (size_t i = 0; i < 32U; ++i) {
            devA[i] = static_cast<uint8_t>(0x10U + i);
            devB[i] = static_cast<uint8_t>(0x80U + i);
        }
        char devAHex[65]{};
        mask::input::FormatDeviceIdHex(devA, devAHex);
        addPrioRemap(0U, 'Z', 'M', std::string(devAHex));

        auto snap = mask::runtime::RuleCompiler::Compile(prof, 1ULL);
        if (!snap || snap->rules.size() < 42U) return false;

        engine->ResetStateAndSuppression();
        engine->SetSnapshotHolder(&holder);
        state->globalPauseVk.store(VK_PAUSE, std::memory_order_release);
        state->activeLayerMask.store(1U, std::memory_order_release);
        state->activeRemapLayer.store(0U, std::memory_order_release);
        holder.PublishSnapshot(snap, state.get());
        engine->SyncSnapshotIfChanged();

        // Layer 0 hook should want keyboard & mouse (VK_XBUTTON1 is a mouse rule)
        if (!engine->ShouldInstallKeyboardHook() || !engine->ShouldInstallMouseHook()) return false;
        if (engine->MouseMovesAreUntouched()) return false; // layer 15 has a mouse curve

        // Safety keys must never have suppression bits or be intercepted
        auto isSuppressed = [&](uint16_t vk) noexcept -> bool {
            const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
            return ((state->suppressedVkBits[b >> 6U].load(std::memory_order_acquire) >> (b & 63U)) & 1ULL) != 0ULL;
        };
        if (isSuppressed(VK_ESCAPE) || isSuppressed(VK_LCONTROL) || isSuppressed(VK_PAUSE)) {
            return false;
        }
        if (engine->ProcessHookKeyEvent(VK_ESCAPE, 0, 0, true, 10'000'000ULL)) return false;
        if (engine->ProcessHookKeyEvent(VK_LCONTROL, 0, 0, true, 11'000'000ULL)) return false;
        if (engine->ProcessHookKeyEvent(VK_PAUSE, 0, 0, true, 12'000'000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;

        // Layer 0: 'Q' -> 'W'
        if (!engine->ProcessHookKeyEvent('Q', 0, 0, true, 20'000'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'W' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown)) return false;
        if (!engine->ProcessHookKeyEvent('Q', 0, 0, false, 21'000'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'W' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp)) return false;

        // Hold VK_TAB -> momentary layer 15: highest layer becomes 15, 'Q' now -> 'P'
        if (!engine->ProcessHookKeyEvent(VK_TAB, 0, 0, true, 30'000'000ULL)) return false;
        if (engine->GetHighestActiveLayer() != 15U) return false;
        if (!engine->ProcessHookKeyEvent('Q', 0, 0, true, 31'000'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'P' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown)) return false;
        if (!engine->ProcessHookKeyEvent('Q', 0, 0, false, 32'000'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'P' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp)) return false;

        // ---- Test 10: Layer 15 MouseCurve sub-pixel accumulation + rapid toggle reset + accel + echo ----
        if (!engine->ProcessHookMouseMoveDelta(1, 0, 0, 33'000'000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;
        if (!engine->ProcessHookMouseMoveDelta(1, 0, 0, 34'000'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::MouseMoveRel) ||
            cmds[0].argX != 1 || cmds[0].argY != 0) return false;
        if (!engine->ProcessHookMouseMoveDelta(0, -3, 0, 35'000'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].argX != 0 || cmds[0].argY != -1) return false;
        if (!engine->ProcessHookMouseMoveDelta(0, -1, 0, 36'000'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].argX != 0 || cmds[0].argY != -1) return false;

        // Accumulate 0.5px on X then rapidly release VK_TAB (toggle off Layer 15 -> Layer 0 identity curve)
        if (!engine->ProcessHookMouseMoveDelta(1, 0, 0, 37'000'000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;
        if (!engine->ProcessHookKeyEvent(VK_TAB, 0, 0, false, 38'000'000ULL)) return false;
        if (engine->GetHighestActiveLayer() != 0U) return false;
        // Identity layer 0 returns false and emits no delta
        if (engine->ProcessHookMouseMoveDelta(5, 5, 0, 39'000'000ULL)) return false;
        // Re-entering Layer 15 must NOT carry stale 0.5px residual (zero jump on rapid toggle!)
        if (!engine->ProcessHookKeyEvent(VK_TAB, 0, 0, true, 40'000'000ULL)) return false;
        if (!engine->ProcessHookMouseMoveDelta(1, 0, 0, 41'000'000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;
        if (!engine->ProcessHookKeyEvent(VK_TAB, 0, 0, false, 42'000'000ULL)) return false;

        // Layer 14 accelStrength test (sens=1.0, accel=0.5 -> rapid burst produces argX > 20)
        state->SetLayerActive(14U, true);
        engine->RecomputeSuppressedMask();
        if (!engine->ShouldInstallMouseHook() || engine->GetHighestActiveLayer() != 14U) return false;
        if (!engine->ProcessHookMouseMoveDelta(1, 0, 0, 42'100'000ULL)) return false;
        (void)drainAux(cmds);
        if (!engine->ProcessHookMouseMoveDelta(20, 0, 0, 45'100'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].argX <= 20) return false;
        state->SetLayerActive(14U, false);
        engine->RecomputeSuppressedMask();

        // Layer 7 check ('E' -> 'R')
        state->SetLayerActive(7U, true);
        engine->RecomputeSuppressedMask();
        if (engine->GetHighestActiveLayer() != 7U) return false;
        if (!engine->ProcessHookKeyEvent('E', 0, 0, true, 46'000'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'R') return false;
        if (!engine->ProcessHookKeyEvent('E', 0, 0, false, 47'000'000ULL)) return false;
        (void)drainAux(cmds);
        state->SetLayerActive(7U, false);
        engine->RecomputeSuppressedMask();

        // ---- Test 11: Per-device ID scoping match vs mismatch + DeviceNickname lookup ----
        engine->RecordGameInputCorrelation(devA, 1U, 'Z', true, 50'000'000ULL);
        if (!engine->ProcessHookKeyEvent('Z', 0, 0, true, 50'001'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'M') return false;
        if (!engine->ProcessHookKeyEvent('Z', 0, 0, false, 50'002'000ULL)) return false;
        (void)drainAux(cmds);

        engine->RecordGameInputCorrelation(devB, 1U, 'Z', true, 55'000'000ULL);
        if (engine->ProcessHookKeyEvent('Z', 0, 0, true, 55'001'000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;

        {
            mask::rules::DeviceNickname nn{};
            nn.deviceId = devAHex;
            nn.nickname = "Custom KB";
            engine->ApplyDeviceNicknames(&nn, 1U);
        }

        // ---- Test 12: Compiled rule virtual echo passthrough + mouse echo passthrough ----
        unsigned int auxCpu2  = 0;
        const uint64_t realNow2 = __rdtscp(&auxCpu2);
        mask::input::InputDispatcher::StampVirtualEchoToken(*state, 'Q', true);
        if (engine->ProcessHookKeyEvent('Q', 0, 0, true, realNow2)) return false;
        if (drainAux(cmds) != 0U) return false;

        mask::input::InputDispatcher::StampVirtualEchoToken(*state, VK_XBUTTON1, true);
        if (engine->ProcessHookMouseButtonEvent(VK_XBUTTON1, true, 0, realNow2)) return false;
        if (drainAux(cmds) != 0U) return false;

        engine->StampVirtualMouseMoveEcho(realNow2);
        if (!engine->ConsumeVirtualMouseMoveEcho(realNow2 + 1000ULL)) return false;
        if (engine->ConsumeVirtualMouseMoveEcho(realNow2 + 2000ULL)) return false;

        // ---- Test 13: Hook necessity check (mouse curve off + no mouse rules -> no mouse hook) ----
        mask::rules::RuleProfile kbOnly{};
        kbOnly.profileId = "kb_only";
        kbOnly.name      = "KB Only";
        {
            mask::rules::RuleChain rc{};
            rc.enabled                  = true;
            rc.category                 = mask::rules::CategoryHint::Remap;
            rc.settings.suppressTrigger = true;
            rc.trigger.vkCode           = 'A';
            mask::rules::ActionNode an{};
            an.kind             = mask::rules::ActionNodeKind::KeyAction;
            an.keyAction.mode   = mask::rules::KeyActionMode::HoldWhileHeld;
            an.keyAction.vkCode = 'B';
            rc.actions.push_back(std::move(an));
            kbOnly.rules.push_back(std::move(rc));
        }
        auto kbSnap = mask::runtime::RuleCompiler::Compile(kbOnly, 2ULL);
        holder.PublishSnapshot(kbSnap, state.get());
        if (engine->MouseMovesAreUntouched()) return false; // not before this snapshot has been taken in
        engine->SyncSnapshotIfChanged();
        if (!engine->MouseMovesAreUntouched()) return false;
        if (!engine->ShouldInstallKeyboardHook() || engine->ShouldInstallMouseHook()) return false;

        // Identity mouse curve + non-suppressing macro only -> neither hook needed
        mask::rules::RuleProfile macroOnly{};
        macroOnly.profileId = "macro_only";
        macroOnly.name      = "Macro Only";
        {
            mask::rules::RuleChain rc{};
            rc.enabled                  = true;
            rc.category                 = mask::rules::CategoryHint::Macro;
            rc.settings.suppressTrigger = false;
            rc.trigger.vkCode           = 'G';
            mask::rules::ActionNode an{};
            an.kind             = mask::rules::ActionNodeKind::KeyAction;
            an.keyAction.mode   = mask::rules::KeyActionMode::Tap;
            an.keyAction.vkCode = 'H';
            rc.actions.push_back(std::move(an));
            macroOnly.rules.push_back(std::move(rc));
        }
        auto macroSnap = mask::runtime::RuleCompiler::Compile(macroOnly, 3ULL);
        holder.PublishSnapshot(macroSnap, state.get());
        engine->SyncSnapshotIfChanged();
        if (engine->ShouldInstallKeyboardHook() || engine->ShouldInstallMouseHook()) return false;

        engine->SetSnapshotHolder(nullptr);
    }

    return true;
}

bool RemapEngine::RunSaveMigrationSelfTest() noexcept {
    wchar_t path[1040]{};
    if (!BuildUniqueTempFilePath(L"mask_remap_v1", path, std::size(path))) {
        return false;
    }

    struct CleanupGuard {
        const wchar_t* p;
        ~CleanupGuard() noexcept { CleanupTempFileTriplet(p); }
    } cleanup{path};

    std::unique_ptr<RemapsFilePayloadV1> v1(new (std::nothrow) RemapsFilePayloadV1{});
    if (!v1) {
        return false;
    }
    v1->magic    = kRemapRulesMagic;
    v1->version  = kRemapRulesVersionV1;
    v1->count    = static_cast<uint32_t>(mask::core::kMaxRemapRules);
    v1->reserved = 0U;

    {
        auto& r            = v1->rules[0];
        r.slotIndex        = 0U;
        r.enabled          = true;
        r.inUse            = true;
        r.suppressOriginal = true;
        r.anyDevice        = false;
        r.deviceKind       = 1U;
        r.layerIndex       = 2U;
        r.unlockPolicy     = static_cast<uint8_t>(mask::core::RemapUnlockPolicy::WhenUnlocked);
        r.actionKind       = static_cast<uint8_t>(mask::core::RemapLayerAction::RemapKey);
        r.targetLayer      = 0U;
        r.monitorIndex     = 1;
        r.reserved         = 0x7FU; // cleared by SanitizeRemapRule
        r.sourceVk         = 'Q';
        r.targetVk         = 'E';
        r.deviceIdBytes[0] = 0xAAU;
        r.deviceIdBytes[21] = 'M';
        r.deviceIdBytes[22] = 'R';
        r.deviceIdBytes[23] = 'W';
        wcscpy_s(r.deviceLabel, L"Keychron Q6");
        wcscpy_s(r.name, L"Q to E Gaming");
    }

    {
        auto& r            = v1->rules[1];
        r.slotIndex        = 1U;
        r.enabled          = true;
        r.inUse            = true;
        r.suppressOriginal = true;
        r.anyDevice        = true;
        r.actionKind       = static_cast<uint8_t>(mask::core::RemapLayerAction::WarpToMonitor);
        r.monitorIndex     = 2;
        r.sourceVk         = VK_XBUTTON2;
        wcscpy_s(r.name, L"Warp Mon 3");
    }

    if (!WriteFileAtomic(path, v1.get(), sizeof(RemapsFilePayloadV1))) {
        return false;
    }

    std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> loaded{};
    if (!LoadRemaps(path, loaded)) {
        return false;
    }

    const auto& r0 = loaded[0];
    if (!r0.enabled || !r0.inUse || !r0.suppressOriginal || r0.anyDevice ||
        r0.deviceKind != 1U || r0.layerIndex != 2U ||
        r0.unlockPolicy != static_cast<uint8_t>(mask::core::RemapUnlockPolicy::WhenUnlocked) ||
        r0.actionKind != static_cast<uint8_t>(mask::core::RemapLayerAction::RemapKey) ||
        r0.monitorIndex != 1 || r0.reserved != 0U ||
        r0.sourceVk != 'Q' || r0.targetVk != 'E' ||
        r0.deviceIdBytes[0] != 0xAAU ||
        std::wcscmp(r0.deviceLabel, L"Keychron Q6") != 0 ||
        std::wcscmp(r0.name, L"Q to E Gaming") != 0) {
        return false;
    }

    const auto& r1 = loaded[1];
    if (r1.actionKind != static_cast<uint8_t>(mask::core::RemapLayerAction::WarpToMonitor) ||
        r1.monitorIndex != 2 || r1.sourceVk != VK_XBUTTON2) {
        return false;
    }

    if (!SaveRemaps(path, loaded)) {
        return false;
    }
    std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> v2Reloaded{};
    if (!LoadRemaps(path, v2Reloaded) ||
        v2Reloaded[0].sourceVk != 'Q' || v2Reloaded[0].targetVk != 'E' ||
        std::wcscmp(v2Reloaded[0].name, L"Q to E Gaming") != 0 ||
        v2Reloaded[1].monitorIndex != 2) {
        return false;
    }

    return true;
}

} // namespace mask::remap
