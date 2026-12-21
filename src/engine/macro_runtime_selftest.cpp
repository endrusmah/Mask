// MacroRuntime self-tests (--self-test): SIMD equivalence (AVX2 == SSE2) and the Schema v3
// rule runtime (tap-hold, multi-tap, chords, SOCD, layers, vars, Bezier, if/loop). Cold path.

#include "macro_runtime_internal.hpp"

namespace mask::runtime {

// =====================================================================================
//  Self-Tests: SIMD Equivalence + Comprehensive Schema v3 Rule Runtime Verification
// =====================================================================================

bool MacroRuntime::RunSimdEquivalenceSelfTest() noexcept {
    const bool hasAvx2 = DetectAvx2Bmi2Support();

    auto scalarEval = [](const uint64_t* deadlines, uint64_t activeMask, uint64_t currentTsc) noexcept -> uint64_t {
        uint64_t expected = 0ULL;
        for (size_t i = 0; i < mask::core::kMaxMacroSlots; ++i) {
            if (((activeMask >> i) & 1ULL) != 0ULL && currentTsc >= deadlines[i]) {
                expected |= (1ULL << i);
            }
        }
        return expected;
    };

    auto verifyCase = [&](const uint64_t* deadlines, uint64_t activeMask, uint64_t currentTsc) noexcept -> bool {
        const uint64_t expected = scalarEval(deadlines, activeMask, currentTsc);
        const uint64_t sse2Res  = EvaluateExpiredMaskSse2Impl(deadlines, activeMask, currentTsc);
        if (sse2Res != expected) {
            return false;
        }
        if (hasAvx2) {
            const uint64_t avx2Res = EvaluateExpiredMaskAvx2Bmi2Impl(deadlines, activeMask, currentTsc);
            if (avx2Res != expected || avx2Res != sse2Res) {
                return false;
            }
        }
        return true;
    };

    alignas(64) std::array<uint64_t, mask::core::kMaxMacroSlots> deadlines{};
    constexpr uint64_t kEdgeValues[] = {
        0ULL, 1ULL, 2ULL, 0x7FFFFFFFULL, 0x80000000ULL, 0x80000001ULL,
        0xFFFFFFFFULL, 0x100000000ULL, 0x180000000ULL,
        0x7FFFFFFF7FFFFFFFULL, 0x7FFFFFFF80000000ULL, 0x7FFFFFFFFFFFFFFFULL,
        0x8000000000000000ULL, 0x8000000000000001ULL, 0x8000000080000000ULL,
        0xFFFFFFFFFFFFFFFEULL, 0xFFFFFFFFFFFFFFFFULL
    };
    constexpr uint64_t kEdgeMasks[] = {
        0ULL, 1ULL, 0x3ULL, 0xFULL, 0x10ULL, 0x8000000000000000ULL,
        0x5555555555555555ULL, 0xAAAAAAAAAAAAAAAAULL, 0xFFFFFFFFFFFFFFFFULL
    };

    for (const uint64_t now : kEdgeValues) {
        for (size_t i = 0; i < mask::core::kMaxMacroSlots; ++i) {
            deadlines[i] = kEdgeValues[i % std::size(kEdgeValues)];
        }
        for (const uint64_t activeMask : kEdgeMasks) {
            if (!verifyCase(deadlines.data(), activeMask, now)) {
                return false;
            }
        }
        for (size_t bit = 0; bit < mask::core::kMaxMacroSlots; ++bit) {
            if (!verifyCase(deadlines.data(), 1ULL << bit, now)) {
                return false;
            }
        }
    }

    for (size_t i = 0; i < mask::core::kMaxMacroSlots; ++i) {
        const uint64_t hi = 0x1234567800000000ULL;
        const uint64_t lo = (i & 1U) ? 0x80000005ULL : 0x7FFFFFFFULL;
        deadlines[i] = hi | lo;
    }
    if (!verifyCase(deadlines.data(), 0xFFFFFFFFFFFFFFFFULL, 0x1234567880000000ULL) ||
        !verifyCase(deadlines.data(), 0xFFFFFFFFFFFFFFFFULL, 0x123456787FFFFFFFULL)) {
        return false;
    }

    uint64_t rng = 0xD1B54A32D192ED03ULL;
    auto nextRng = [&rng]() noexcept -> uint64_t {
        rng ^= rng >> 12;
        rng ^= rng << 25;
        rng ^= rng >> 27;
        return rng * 0x2545F4914F6CDD1DULL;
    };

    for (int trial = 0; trial < 256; ++trial) {
        const uint64_t activeMask = nextRng();
        const uint64_t baseTsc = (trial & 1) ? (nextRng() & 0x0000FFFFFFFFFFFFULL) : nextRng();
        for (size_t i = 0; i < mask::core::kMaxMacroSlots; ++i) {
            const uint64_t r = nextRng();
            switch (r & 3ULL) {
                case 0ULL: deadlines[i] = baseTsc - (r % 1024ULL); break;
                case 1ULL: deadlines[i] = baseTsc + (r % 1024ULL); break;
                case 2ULL: deadlines[i] = kNoDeadline; break;
                default:   deadlines[i] = r; break;
            }
        }
        if (!verifyCase(deadlines.data(), activeMask, baseTsc)) {
            return false;
        }
    }

    // Template SAD 16x16 & 32x32 AVX2 == SSE2 == Scalar exact equivalence
    alignas(32) std::array<uint8_t, 1024> tplA{};
    alignas(32) std::array<uint8_t, 1024> tplB{};
    for (int trial = 0; trial < 32; ++trial) {
        uint32_t expected16 = 0U;
        uint32_t expected32 = 0U;
        for (size_t i = 0U; i < 1024U; ++i) {
            const uint8_t va = static_cast<uint8_t>(nextRng() & 0xFFU);
            const uint8_t vb = static_cast<uint8_t>(nextRng() & 0xFFU);
            tplA[i] = va;
            tplB[i] = vb;
            const uint32_t diff = (va > vb) ? static_cast<uint32_t>(va - vb) : static_cast<uint32_t>(vb - va);
            if (i < 256U) expected16 += diff;
            expected32 += diff;
        }
        const uint32_t sse16  = ComputeTemplateSad16x16Sse2(tplA.data(), tplB.data());
        const uint32_t sse32  = ComputeTemplateSad32x32Sse2(tplA.data(), tplB.data());
        const uint32_t disp16 = ComputeTemplateSad16x16(tplA.data(), tplB.data());
        const uint32_t disp32 = ComputeTemplateSad32x32(tplA.data(), tplB.data());
        if (sse16 != expected16 || sse32 != expected32 || disp16 != expected16 || disp32 != expected32) {
            return false;
        }
        if (DetectAvx2Support()) {
            if (ComputeTemplateSad16x16Avx2(tplA.data(), tplB.data()) != expected16 ||
                ComputeTemplateSad32x32Avx2(tplA.data(), tplB.data()) != expected32) {
                return false;
            }
        }
    }

    return true;
}

bool MacroRuntime::RunRuleRuntimeSelfTest() noexcept {
    using namespace mask::rules;
    using namespace mask::core;

    auto makeSharedAndRuntime = [](
        std::unique_ptr<EngineSharedState>& outState,
        std::unique_ptr<mask::timing::TimingEngine>& outTiming,
        std::unique_ptr<mask::input::InputDispatcher>& outDisp,
        std::unique_ptr<MacroRuntime>& outRt
    ) {
        outState  = std::make_unique<EngineSharedState>();
        outTiming = std::make_unique<mask::timing::TimingEngine>();
        outState->benchDryRunOutput.store(true, std::memory_order_release);
        outState->inspectorEnabled.store(true, std::memory_order_release);
        outDisp   = std::make_unique<mask::input::InputDispatcher>(*outState, true);
        outRt     = std::make_unique<MacroRuntime>(*outState, *outTiming, *outDisp);
    };

    auto pushKey = [](EngineSharedState& s, uint16_t vk, bool down, uint64_t tsc) {
        s.physicalKeyState[vk & 0xFFU].store(down ? 1U : 0U, std::memory_order_release);
        (void)s.inputEventQueue.try_push(InputTriggerEvent{tsc, vk, down, {}});
    };

    auto drainBatch = [](EngineSharedState& s, std::vector<OutputBatchItem>& out) {
        OutputBatchItem item{};
        while (s.outputBatchQueue.try_pop(item)) {
            out.push_back(item);
        }
    };

    auto hasHidKey = [](const std::vector<OutputBatchItem>& items, uint8_t hidCode, uint8_t modBit = 0U) -> bool {
        for (const auto& it : items) {
            if (!it.IsKeyboard()) continue;
            if (modBit != 0U && (it.modifiersMask & modBit) != 0U) return true;
            for (uint8_t i = 0U; i < it.keyCount; ++i) {
                if (it.hidKeyCodes[i] == hidCode) return true;
            }
        }
        return false;
    };

    auto fail = [](const char* msg) noexcept -> bool {
        std::printf("  [RunRuleRuntimeSelfTest FAIL] %s\n", msg);
        return false;
    };

    // ---- 1. RuleCompiler Global Base inheritance + override + layers + ScreenRoi ----
    {
        RuleWorkspace ws{};
        ws.globalBase.layers.push_back(LayerDef{1U, "Nav", 0xA855F7U, MouseCurveConfig{true, 2.0f, 0.2f, 1.0f, 1.0f}, GamepadProfileConfig{}});
        RuleChain g1 = CreateRuleFromTemplate(TemplateKind::SimpleRemap);
        g1.id = "global_override";
        g1.enabled = true;
        g1.trigger.vkCode = 'Q';
        g1.actions[0].keyAction.vkCode = '1';

        RuleChain g2 = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
        g2.id = "global_trig";
        g2.enabled = true;
        g2.conditions.nodes[0].screenRoi.templateSize = 16U;
        g2.conditions.nodes[0].screenRoi.templatePixels.assign(256U, 0x5AU);
        ws.globalBase.rules = {g1, g2};

        auto& prof = ws.profiles[0];
        prof.inheritsGlobal = true;
        RuleChain ov = g1;
        ov.actions[0].keyAction.vkCode = '2'; // override global_override
        prof.rules = {ov};

        const auto snap = RuleCompiler::CompileWorkspace(ws);
        if (!snap || snap->rules.size() != 2U || snap->rules[0].remapPrimaryTargetVk != '2' ||
            !snap->HasAnyScreenRois() || snap->templates16x16.size() != 1U ||
            snap->layerMouseCurves[1].sensMultiplier != 2.0f ||
            !snap->IsVkWatched('Q') || !snap->IsVkSuppressed('Q')) {
            return fail("1. compile workspace");
        }
    }

    // ---- 2. Tap-Hold (Permissive Hold & Tap) + Multi-Tap (1x/2x/3x/TapThenHold) ----
    {
        std::unique_ptr<EngineSharedState> st;
        std::unique_ptr<mask::timing::TimingEngine> te;
        std::unique_ptr<mask::input::InputDispatcher> disp;
        std::unique_ptr<MacroRuntime> rt;
        makeSharedAndRuntime(st, te, disp, rt);

        RuleProfile prof{};
        prof.EnsureBaseLayer();

        // VK_CAPITAL: Tap -> Esc, TapHold -> LCtrl (permissiveHold = true, tappingTerm = 200ms)
        RuleChain rTap{};
        rTap.enabled = true;
        rTap.trigger.vkCode = VK_CAPITAL;
        rTap.trigger.mode = TriggerMode::Tap;
        ActionNode aEsc{}; aEsc.kind = ActionNodeKind::KeyAction;
        aEsc.keyAction.mode = KeyActionMode::Tap; aEsc.keyAction.vkCode = VK_ESCAPE; aEsc.keyAction.downMs = 5.0;
        rTap.actions.push_back(aEsc);

        RuleChain rHold{};
        rHold.enabled = true;
        rHold.settings.suppressTrigger = true;
        rHold.trigger.vkCode = VK_CAPITAL;
        rHold.trigger.mode = TriggerMode::TapHold;
        rHold.trigger.tappingTermMs = 200U;
        rHold.trigger.permissiveHold = true;
        ActionNode aCtrl{}; aCtrl.kind = ActionNodeKind::KeyAction;
        aCtrl.keyAction.mode = KeyActionMode::HoldWhileHeld; aCtrl.keyAction.vkCode = VK_LCONTROL;
        rHold.actions.push_back(aCtrl);

        // 'G': 1x -> '1', 2x -> '2', 3x -> '3', TapThenHold -> LShift
        auto makeMulti = [](TriggerMode m, uint16_t outVk, KeyActionMode km) {
            RuleChain rc{};
            rc.enabled = true;
            rc.trigger.vkCode = 'G';
            rc.trigger.mode = m;
            rc.trigger.tappingTermMs = 200U;
            ActionNode an{}; an.kind = ActionNodeKind::KeyAction;
            an.keyAction.mode = km; an.keyAction.vkCode = outVk; an.keyAction.downMs = 5.0;
            rc.actions.push_back(an);
            return rc;
        };
        prof.rules = {
            rTap, rHold,
            makeMulti(TriggerMode::Tap, '1', KeyActionMode::Tap),
            makeMulti(TriggerMode::DoubleTap, '2', KeyActionMode::Tap),
            makeMulti(TriggerMode::TripleTap, '3', KeyActionMode::Tap),
            makeMulti(TriggerMode::TapThenHold, VK_LSHIFT, KeyActionMode::HoldWhileHeld)
        };

        CompiledSnapshotHolder holder;
        holder.PublishSnapshot(RuleCompiler::Compile(prof), st.get());
        rt->SetSnapshotHolder(&holder);

        const uint64_t ms = te->NanosecondsToTsc(1'000'000ULL);
        uint64_t t = 10'000'000'000ULL;
        std::vector<OutputBatchItem> out;

        // 2a. Quick Tap of CapsLock (<200ms) -> Esc
        pushKey(*st, VK_CAPITAL, true, t);
        rt->ProcessPendingQueues(t);
        t += 40ULL * ms;
        pushKey(*st, VK_CAPITAL, false, t);
        rt->ProcessPendingQueues(t);
        rt->EvaluateAndExecute(t);
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey(VK_ESCAPE))) return fail("2a. tap Esc");
        out.clear();

        // 2b. Permissive Hold: CapsLock Down, 'J' Down, 'J' Up before 200ms -> LCtrl fires!
        t += 300ULL * ms;
        pushKey(*st, VK_CAPITAL, true, t);
        rt->ProcessPendingQueues(t);
        t += 20ULL * ms;
        pushKey(*st, 'J', true, t);
        rt->ProcessPendingQueues(t);
        t += 20ULL * ms;
        pushKey(*st, 'J', false, t);
        rt->ProcessPendingQueues(t);
        drainBatch(*st, out);
        if (!hasHidKey(out, 0U, mask::bridge::hm::Mod_LeftControl)) return fail("2b. permissiveHold LCtrl");
        out.clear();
        t += 20ULL * ms;
        pushKey(*st, VK_CAPITAL, false, t);
        rt->ProcessPendingQueues(t);
        drainBatch(*st, out);
        out.clear();

        // 2c. Multi-Tap 1x -> '1' after tappingTerm expires
        t += 300ULL * ms;
        pushKey(*st, 'G', true, t); rt->ProcessPendingQueues(t);
        t += 20ULL * ms;
        pushKey(*st, 'G', false, t); rt->ProcessPendingQueues(t);
        t += 210ULL * ms;
        rt->EvaluateAndExecute(t);
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey('1'))) return fail("2c. multiTap 1x");
        out.clear();

        // 2d. Multi-Tap 2x -> '2' after tappingTerm expires
        t += 100ULL * ms;
        pushKey(*st, 'G', true, t); rt->ProcessPendingQueues(t);
        t += 20ULL * ms;
        pushKey(*st, 'G', false, t); rt->ProcessPendingQueues(t);
        t += 40ULL * ms;
        pushKey(*st, 'G', true, t); rt->ProcessPendingQueues(t);
        t += 20ULL * ms;
        pushKey(*st, 'G', false, t); rt->ProcessPendingQueues(t);
        t += 210ULL * ms;
        rt->EvaluateAndExecute(t);
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey('2'))) return fail("2d. multiTap 2x");
        out.clear();

        // 2e. Multi-Tap 3x -> '3' immediately on 3rd tap
        t += 100ULL * ms;
        for (int k = 0; k < 3; ++k) {
            pushKey(*st, 'G', true, t); rt->ProcessPendingQueues(t); t += 20ULL * ms;
            pushKey(*st, 'G', false, t); rt->ProcessPendingQueues(t); t += 30ULL * ms;
        }
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey('3'))) return fail("2e. multiTap 3x");
        out.clear();

        // 2f. Tap-Then-Hold -> LShift after 2nd press held past 200ms
        t += 300ULL * ms;
        pushKey(*st, 'G', true, t); rt->ProcessPendingQueues(t); t += 20ULL * ms;
        pushKey(*st, 'G', false, t); rt->ProcessPendingQueues(t); t += 30ULL * ms;
        pushKey(*st, 'G', true, t); rt->ProcessPendingQueues(t);
        t += 210ULL * ms;
        rt->EvaluateAndExecute(t);
        drainBatch(*st, out);
        if (!hasHidKey(out, 0U, mask::bridge::hm::Mod_LeftShift)) return fail("2f. tapThenHold LShift");
        out.clear();
        pushKey(*st, 'G', false, t + 10ULL * ms);
        rt->ProcessPendingQueues(t + 10ULL * ms);
    }

    // ---- 3. Chord (suppress individual + fire combo) & SOCD (all 4 modes) ----
    {
        std::unique_ptr<EngineSharedState> st;
        std::unique_ptr<mask::timing::TimingEngine> te;
        std::unique_ptr<mask::input::InputDispatcher> disp;
        std::unique_ptr<MacroRuntime> rt;
        makeSharedAndRuntime(st, te, disp, rt);

        RuleProfile prof{};
        prof.EnsureBaseLayer();

        RuleChain chord{};
        chord.enabled = true;
        chord.settings.suppressTrigger = true;
        chord.trigger.vkCode = 'J';
        chord.trigger.AddSecondaryCode('K');
        chord.trigger.mode = TriggerMode::Chord;
        chord.trigger.chordWindowMs = 25U;
        ActionNode aSpace{}; aSpace.kind = ActionNodeKind::KeyAction;
        aSpace.keyAction.mode = KeyActionMode::Tap; aSpace.keyAction.vkCode = VK_SPACE; aSpace.keyAction.downMs = 5.0;
        chord.actions.push_back(aSpace);

        auto makeSocd = [](uint16_t a, uint16_t b, SocdMode sm) {
            RuleChain s{};
            s.enabled = true;
            s.settings.suppressTrigger = true;
            s.trigger.vkCode = a;
            s.trigger.AddSecondaryCode(b);
            s.trigger.mode = TriggerMode::Socd;
            s.trigger.socdMode = sm;
            return s;
        };

        prof.rules = {
            chord,
            makeSocd('A', 'D', SocdMode::LastInput),
            makeSocd('Q', 'E', SocdMode::FirstInput),
            makeSocd('Z', 'X', SocdMode::Neutral),
            makeSocd('U', 'O', SocdMode::AbsolutePrimary)
        };
        rt->SetCompiledSnapshot(RuleCompiler::Compile(prof));

        const uint64_t ms = te->NanosecondsToTsc(1'000'000ULL);
        uint64_t t = 20'000'000'000ULL;
        std::vector<OutputBatchItem> out;

        // Chord within 25ms -> Space fires, J & K suppressed!
        pushKey(*st, 'J', true, t); rt->ProcessPendingQueues(t);
        t += 10ULL * ms;
        pushKey(*st, 'K', true, t); rt->ProcessPendingQueues(t);
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey(VK_SPACE)) ||
            hasHidKey(out, mask::bridge::hm::VkToHMKey('J')) ||
            hasHidKey(out, mask::bridge::hm::VkToHMKey('K'))) {
            return fail("3a. chord fire+suppress");
        }
        out.clear();
        pushKey(*st, 'J', false, t + 5ULL * ms);
        pushKey(*st, 'K', false, t + 5ULL * ms);
        rt->ProcessPendingQueues(t + 5ULL * ms);
        rt->EvaluateAndExecute(t + 10ULL * ms);
        rt->EvaluateAndExecute(t + 10ULL * ms);
        drainBatch(*st, out);
        out.clear();

        // Single J without K -> flushes individual 'J' after release/window
        t += 100ULL * ms;
        pushKey(*st, 'J', true, t); rt->ProcessPendingQueues(t);
        t += 30ULL * ms;
        rt->EvaluateAndExecute(t);
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey('J')) ||
            hasHidKey(out, mask::bridge::hm::VkToHMKey(VK_SPACE))) {
            return fail("3b. chord single flush");
        }
        pushKey(*st, 'J', false, t + 5ULL * ms);
        rt->ProcessPendingQueues(t + 5ULL * ms);
        out.clear();

        // SOCD LastInput ('A' + 'D') -> 'D' wins when both held; releasing 'D' swaps back to 'A'
        t += 100ULL * ms;
        pushKey(*st, 'A', true, t); rt->ProcessPendingQueues(t);
        pushKey(*st, 'D', true, t + ms); rt->ProcessPendingQueues(t + ms);
        drainBatch(*st, out);
        if (out.empty() || !out.back().IsKeyboard() || out.back().keyCount != 1U ||
            out.back().hidKeyCodes[0] != mask::bridge::hm::VkToHMKey('D')) {
            return fail("3c. socd lastInput");
        }
        out.clear();
        pushKey(*st, 'D', false, t + 2ULL * ms); rt->ProcessPendingQueues(t + 2ULL * ms);
        drainBatch(*st, out);
        if (out.empty() || out.back().keyCount != 1U ||
            out.back().hidKeyCodes[0] != mask::bridge::hm::VkToHMKey('A')) {
            return fail("3c. socd lastInput release swap");
        }
        pushKey(*st, 'A', false, t + 3ULL * ms); rt->ProcessPendingQueues(t + 3ULL * ms);
        drainBatch(*st, out);
        out.clear();

        // SOCD FirstInput ('Q' + 'E') -> 'Q' stays asserted when 'E' pressed
        pushKey(*st, 'Q', true, t); rt->ProcessPendingQueues(t);
        pushKey(*st, 'E', true, t + ms); rt->ProcessPendingQueues(t + ms);
        drainBatch(*st, out);
        if (out.empty() || out.back().keyCount != 1U ||
            out.back().hidKeyCodes[0] != mask::bridge::hm::VkToHMKey('Q')) {
            return fail("3d. socd firstInput");
        }
        pushKey(*st, 'Q', false, t + 2ULL * ms);
        pushKey(*st, 'E', false, t + 3ULL * ms);
        rt->ProcessPendingQueues(t + 3ULL * ms);
        drainBatch(*st, out);
        out.clear();

        // SOCD Neutral ('Z' + 'X') -> 0 keys asserted when both held
        pushKey(*st, 'Z', true, t); rt->ProcessPendingQueues(t);
        pushKey(*st, 'X', true, t + ms); rt->ProcessPendingQueues(t + ms);
        drainBatch(*st, out);
        if (out.empty() || out.back().keyCount != 0U) {
            return fail("3e. socd neutral");
        }
        pushKey(*st, 'Z', false, t + 2ULL * ms);
        pushKey(*st, 'X', false, t + 3ULL * ms);
        rt->ProcessPendingQueues(t + 3ULL * ms);
        drainBatch(*st, out);
        out.clear();

        // SOCD AbsolutePrimary ('U' + 'O') -> 'U' wins even if 'O' pressed first
        pushKey(*st, 'O', true, t); rt->ProcessPendingQueues(t);
        pushKey(*st, 'U', true, t + ms); rt->ProcessPendingQueues(t + ms);
        drainBatch(*st, out);
        if (out.empty() || out.back().keyCount != 1U ||
            out.back().hidKeyCodes[0] != mask::bridge::hm::VkToHMKey('U')) {
            return fail("3f. socd absPrimary");
        }
        pushKey(*st, 'U', false, t + 2ULL * ms);
        pushKey(*st, 'O', false, t + 3ULL * ms);
        rt->ProcessPendingQueues(t + 3ULL * ms);
        rt->AbortAllActiveSlots();
    }

    // ---- 4. 16-Layer Stack (MO / TG / OSL + Stacked Fallback) + Priority + Concurrency ----
    {
        std::unique_ptr<EngineSharedState> st;
        std::unique_ptr<mask::timing::TimingEngine> te;
        std::unique_ptr<mask::input::InputDispatcher> disp;
        std::unique_ptr<MacroRuntime> rt;
        makeSharedAndRuntime(st, te, disp, rt);

        RuleProfile prof{};
        for (uint8_t l = 0U; l < 16U; ++l) {
            prof.layers.push_back(LayerDef{l, "L" + std::to_string(l), 0x38BDF8U, {}, {}});
        }

        // Layer actions: F1 = MO(5), F2 = TG(10), F3 = OSL(15)
        auto makeLayerRule = [](uint16_t vk, TriggerMode tm, LayerActionMode lm, uint8_t target) {
            RuleChain rc{};
            rc.enabled = true;
            rc.trigger.vkCode = vk;
            rc.trigger.mode = tm;
            ActionNode an{}; an.kind = ActionNodeKind::LayerAction;
            an.layerAction.mode = lm; an.layerAction.targetLayer = target;
            rc.actions.push_back(an);
            return rc;
        };

        auto makeKeyOnLayer = [](uint16_t srcVk, uint16_t outVk, uint32_t gateMask, ChainPriority prio, ConcurrencyPolicy cp) {
            RuleChain rc{};
            rc.enabled = true;
            rc.settings.layerGateMask = gateMask;
            rc.settings.priority = prio;
            rc.settings.concurrency = cp;
            rc.trigger.vkCode = srcVk;
            rc.trigger.mode = TriggerMode::Tap;
            ActionNode an{}; an.kind = ActionNodeKind::KeyAction;
            an.keyAction.mode = KeyActionMode::Tap; an.keyAction.vkCode = outVk; an.keyAction.downMs = 20.0;
            rc.actions.push_back(an);
            return rc;
        };

        prof.rules = {
            makeLayerRule(VK_F1, TriggerMode::Hold, LayerActionMode::Momentary, 5U),
            makeLayerRule(VK_F2, TriggerMode::Tap,  LayerActionMode::Toggle, 10U),
            makeLayerRule(VK_F3, TriggerMode::Tap,  LayerActionMode::OneShot, 15U),
            makeKeyOnLayer('B', '1', 0xFFFFFFFFU, ChainPriority::Low, ConcurrencyPolicy::Ignore),
            makeKeyOnLayer('B', '2', 1U << 5U,    ChainPriority::Normal, ConcurrencyPolicy::Ignore),
            makeKeyOnLayer('B', '3', 1U << 10U,   ChainPriority::Normal, ConcurrencyPolicy::Ignore),
            makeKeyOnLayer('B', '4', 1U << 15U,   ChainPriority::Normal, ConcurrencyPolicy::Ignore),
            // Priority tie-breaking + Concurrency Parallel on 'P'
            makeKeyOnLayer('P', '5', 0xFFFFFFFFU, ChainPriority::Low, ConcurrencyPolicy::Ignore),
            makeKeyOnLayer('P', '6', 0xFFFFFFFFU, ChainPriority::Realtime, ConcurrencyPolicy::Parallel)
        };

        rt->SetCompiledSnapshot(RuleCompiler::Compile(prof));
        const uint64_t ms = te->NanosecondsToTsc(1'000'000ULL);
        uint64_t t = 30'000'000'000ULL;
        std::vector<OutputBatchItem> out;

        // Base layer -> 'B' outputs '1'
        pushKey(*st, 'B', true, t); rt->ProcessPendingQueues(t);
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey('1'))) return fail("4a. base layer");
        pushKey(*st, 'B', false, t + ms); rt->ProcessPendingQueues(t + ms);
        rt->AbortAllActiveSlots();
        out.clear();

        // Hold MO(5) -> 'B' outputs '2' (layer 5 overrides base)
        t += 50ULL * ms;
        pushKey(*st, VK_F1, true, t); rt->ProcessPendingQueues(t);
        if ((rt->GetLayerStackMask() & (1U << 5U)) == 0U) return fail("4b. MO5 mask");
        pushKey(*st, 'B', true, t + ms); rt->ProcessPendingQueues(t + ms);
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey('2'))) return fail("4b. MO5 key");
        out.clear();

        // Toggle TG(10) while MO(5) held -> Layer 10 > Layer 5 -> outputs '3'
        pushKey(*st, VK_F2, true, t + 2ULL * ms); rt->ProcessPendingQueues(t + 2ULL * ms);
        pushKey(*st, VK_F2, false, t + 3ULL * ms); rt->ProcessPendingQueues(t + 3ULL * ms);
        if ((rt->GetLayerStackMask() & (1U << 10U)) == 0U) return fail("4c. TG10 mask");
        pushKey(*st, 'B', true, t + 4ULL * ms); rt->ProcessPendingQueues(t + 4ULL * ms);
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey('3'))) return fail("4c. TG10 key");
        out.clear();

        // Arm OSL(15) -> Layer 15 > Layer 10 -> next 'B' outputs '4', then OSL auto-clears!
        pushKey(*st, VK_F3, true, t + 5ULL * ms); rt->ProcessPendingQueues(t + 5ULL * ms);
        pushKey(*st, VK_F3, false, t + 6ULL * ms); rt->ProcessPendingQueues(t + 6ULL * ms);
        if ((rt->GetLayerStackMask() & (1U << 15U)) == 0U) return fail("4d. OSL15 mask");
        pushKey(*st, 'B', true, t + 7ULL * ms); rt->ProcessPendingQueues(t + 7ULL * ms);
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey('4'))) return fail("4d. OSL15 key");
        if ((rt->GetLayerStackMask() & (1U << 15U)) != 0U) return fail("4d. OSL15 clear"); // One-shot consumed!
        out.clear();

        // Release MO(5) and toggle off TG(10)
        pushKey(*st, VK_F1, false, t + 8ULL * ms);
        pushKey(*st, VK_F2, true, t + 9ULL * ms);
        rt->ProcessPendingQueues(t + 9ULL * ms);
        if (rt->GetLayerStackMask() != 1U) return fail("4e. layer cleanup");

        // Priority tie-breaking ('6' Realtime beats '5' Low) & Concurrency Parallel (3 instances)
        rt->AbortAllActiveSlots();
        out.clear();
        for (int p = 0; p < 3; ++p) {
            pushKey(*st, 'P', true, t + (10ULL + p) * ms);
            rt->ProcessPendingQueues(t + (10ULL + p) * ms);
            pushKey(*st, 'P', false, t + (10ULL + p) * ms + 100ULL);
            rt->ProcessPendingQueues(t + (10ULL + p) * ms + 100ULL);
        }
        if (rt->GetActiveChainCount() != 3U) return fail("4f. parallel count");
        drainBatch(*st, out);
        if (!hasHidKey(out, mask::bridge::hm::VkToHMKey('6')) ||
            hasHidKey(out, mask::bridge::hm::VkToHMKey('5'))) {
            return fail("4f. priority winner");
        }
    }

    // ---- 5. Concurrency (Ignore/Restart/Queue/Cancel) + Vars + Cooldowns + Loops + If/Else ----
    {
        std::unique_ptr<EngineSharedState> st;
        std::unique_ptr<mask::timing::TimingEngine> te;
        std::unique_ptr<mask::input::InputDispatcher> disp;
        std::unique_ptr<MacroRuntime> rt;
        makeSharedAndRuntime(st, te, disp, rt);

        RuleProfile prof{};
        prof.EnsureBaseLayer();

        // Rule 0: Loop(2) { Loop(3) { Inc var "cnt" by 1 } }, If (cnt == 6) { StartCooldown("cd", 100ms); SetVar("ok", 1) } Else { SetVar("ok", 99) }
        RuleChain flow{};
        flow.enabled = true;
        flow.trigger.vkCode = 'V';
        flow.trigger.mode = TriggerMode::Tap;

        ActionNode l1{}; l1.kind = ActionNodeKind::LoopStart; l1.loopStart.count = 2U;
        ActionNode l2{}; l2.kind = ActionNodeKind::LoopStart; l2.loopStart.count = 3U;
        ActionNode inc{}; inc.kind = ActionNodeKind::SetVar; inc.setVar.name = "cnt"; inc.setVar.op = SetVarOp::Inc; inc.setVar.value = 1.0;
        ActionNode le{}; le.kind = ActionNodeKind::LoopEnd;

        ActionNode ifc{}; ifc.kind = ActionNodeKind::IfCheck;
        ifc.ifCheck.condition.kind = ConditionKind::StateCheck;
        ifc.ifCheck.condition.stateCheck.kind = StateCheckKind::VarCompare;
        ifc.ifCheck.condition.stateCheck.varName = "cnt";
        ifc.ifCheck.condition.stateCheck.compareOp = CompareOp::Eq;
        ifc.ifCheck.condition.stateCheck.compareVal = 6.0;

        ActionNode scd{}; scd.kind = ActionNodeKind::StartCooldown; scd.startCooldown.name = "cd"; scd.startCooldown.durationMs = 100U;
        ActionNode ok1{}; ok1.kind = ActionNodeKind::SetVar; ok1.setVar.name = "ok"; ok1.setVar.op = SetVarOp::Set; ok1.setVar.value = 1.0;
        ActionNode els{}; els.kind = ActionNodeKind::ElseBranch;
        ActionNode ok99{}; ok99.kind = ActionNodeKind::SetVar; ok99.setVar.name = "ok"; ok99.setVar.op = SetVarOp::Set; ok99.setVar.value = 99.0;
        ActionNode eif{}; eif.kind = ActionNodeKind::EndIf;

        // Plus LaunchProgram bridge emission test
        ActionNode lp{}; lp.kind = ActionNodeKind::LaunchProgram; lp.command.commandText = "calc.exe"; lp.command.untrustedImport = true;

        flow.actions = {l1, l2, inc, le, le, ifc, scd, ok1, els, ok99, eif, lp};

        auto makeConcRule = [](uint16_t vk, ConcurrencyPolicy cp) {
            RuleChain rc{};
            rc.enabled = true;
            rc.settings.concurrency = cp;
            rc.trigger.vkCode = vk;
            rc.trigger.mode = TriggerMode::Tap;
            ActionNode ka{}; ka.kind = ActionNodeKind::KeyAction;
            ka.keyAction.mode = KeyActionMode::Tap; ka.keyAction.vkCode = 'X'; ka.keyAction.downMs = 20.0;
            ActionNode incQ{}; incQ.kind = ActionNodeKind::SetVar;
            incQ.setVar.name = "qruns"; incQ.setVar.op = SetVarOp::Inc; incQ.setVar.value = 1.0;
            rc.actions = {incQ, ka};
            return rc;
        };

        prof.rules = {
            flow,
            makeConcRule('C', ConcurrencyPolicy::Cancel),
            makeConcRule('R', ConcurrencyPolicy::Restart),
            makeConcRule('W', ConcurrencyPolicy::Queue),
            makeConcRule('I', ConcurrencyPolicy::Ignore)
        };
        const auto snap = RuleCompiler::Compile(prof);
        rt->SetCompiledSnapshot(snap);

        const uint64_t ms = te->NanosecondsToTsc(1'000'000ULL);
        uint64_t t = 40'000'000'000ULL;

        pushKey(*st, 'V', true, t); rt->ProcessPendingQueues(t);
        const uint16_t cntSlot = snap->FindVarSlot("cnt");
        const uint16_t okSlot  = snap->FindVarSlot("ok");
        const uint16_t cdSlot  = snap->FindCooldownSlot("cd");
        const uint16_t qSlot   = snap->FindVarSlot("qruns");
        if (cntSlot == kInvalidSlot || okSlot == kInvalidSlot || cdSlot == kInvalidSlot || qSlot == kInvalidSlot) {
            return fail("5a. var/cd slots");
        }
        if (rt->GetVarValue(cntSlot) != 6LL || rt->GetVarValue(okSlot) != 1LL ||
            rt->IsCooldownReady(cdSlot, t + 50ULL * ms) || !rt->IsCooldownReady(cdSlot, t + 110ULL * ms)) {
            return fail("5b. loop/if/cooldown");
        }
        RuntimeBridgeCommand bcmd{};
        if (!rt->PopBridgeCommand(bcmd) || bcmd.kind != RuntimeBridgeKind::LaunchProgram || !bcmd.untrustedImport) {
            return fail("5c. bridge cmd");
        }

        // Concurrency: Cancel stops active instance; Queue queues 2nd run and fires it on completion
        pushKey(*st, 'C', true, t); rt->ProcessPendingQueues(t);
        if (rt->GetActiveChainCount() != 1U) return fail("5d. cancel start");
        pushKey(*st, 'C', true, t + ms); rt->ProcessPendingQueues(t + ms);
        if (rt->GetActiveChainCount() != 0U) return fail("5d. cancel stop"); // Cancelled!

        const int64_t qBefore = rt->GetVarValue(qSlot);
        pushKey(*st, 'W', true, t); rt->ProcessPendingQueues(t);
        pushKey(*st, 'W', true, t + ms); rt->ProcessPendingQueues(t + ms);
        if (rt->GetVarValue(qSlot) != qBefore + 1LL) return fail("5e. queue 1");
        rt->EvaluateAndExecute(t + 25ULL * ms); // ActionDwell -> ActionRecovery
        rt->EvaluateAndExecute(t + 25ULL * ms); // ActionRecovery -> finishes & launches queued 2nd run
        if (rt->GetVarValue(qSlot) != qBefore + 2LL) return fail("5e. queue 2");

        // Ignore & Restart smoke
        pushKey(*st, 'I', true, t); rt->ProcessPendingQueues(t);
        pushKey(*st, 'I', true, t + ms); rt->ProcessPendingQueues(t + ms);
        if (rt->GetVarValue(qSlot) != qBefore + 3LL) return fail("5f. ignore");
        rt->AbortAllActiveSlots();
        pushKey(*st, 'R', true, t); rt->ProcessPendingQueues(t);
        pushKey(*st, 'R', true, t + ms); rt->ProcessPendingQueues(t + ms);
        if (rt->GetVarValue(qSlot) != qBefore + 5LL || rt->GetActiveChainCount() != 1U) return fail("5g. restart");
    }

    // ---- 6. Gaussian vs Uniform Jitter Variance + Bezier Delta Accuracy ----
    {
        std::unique_ptr<EngineSharedState> st;
        std::unique_ptr<mask::timing::TimingEngine> te;
        std::unique_ptr<mask::input::InputDispatcher> disp;
        std::unique_ptr<MacroRuntime> rt;
        makeSharedAndRuntime(st, te, disp, rt);

        const uint64_t baseNs = 10'000'000ULL; // 10 ms
        const uint64_t baseTsc = te->NanosecondsToTsc(baseNs);
        double sumSqUniform = 0.0;
        double sumSqGauss   = 0.0;
        constexpr int kSamples = 1024;
        for (int i = 0; i < kSamples; ++i) {
            const uint64_t u = rt->ApplyJitterAndSpeedTsc(baseNs, 1.0f, JitterMode::Uniform, 30U);
            const uint64_t g = rt->ApplyJitterAndSpeedTsc(baseNs, 1.0f, JitterMode::Gaussian, 30U);
            const double du = static_cast<double>(u) - static_cast<double>(baseTsc);
            const double dg = static_cast<double>(g) - static_cast<double>(baseTsc);
            sumSqUniform += du * du;
            sumSqGauss   += dg * dg;
        }
        // Uniform variance = (0.3^2)/3 = 0.03 * base^2; Gaussian (3-sigma = 0.3 -> sigma=0.1) = 0.01 * base^2
        if (!(sumSqGauss < sumSqUniform * 0.6)) {
            return fail("6a. gaussian variance");
        }

        // Bezier multi-point de Casteljau total displacement exactness
        RuleProfile prof{};
        prof.EnsureBaseLayer();
        RuleChain bez{};
        bez.enabled = true;
        bez.trigger.vkCode = 'M';
        bez.trigger.mode = TriggerMode::Tap;
        ActionNode pd{};
        pd.kind = ActionNodeKind::PointerDelta;
        pd.pointerDelta.mode = PointerDeltaMode::RelativeBezier;
        pd.pointerDelta.curve = {{0.0f, 0.0f}, {33.0f, -19.0f}, {71.0f, 42.0f}, {127.0f, -63.0f}};
        pd.pointerDelta.durationMs = 16.0;
        pd.pointerDelta.smoothing  = 0.5f;
        pd.pointerDelta.variancePx[0] = 0.0f;
        pd.pointerDelta.variancePx[1] = 0.0f;
        bez.actions.push_back(pd);
        prof.rules.push_back(bez);

        rt->SetCompiledSnapshot(RuleCompiler::Compile(prof));
        const uint64_t ms = te->NanosecondsToTsc(1'000'000ULL);
        uint64_t t = 50'000'000'000ULL;
        pushKey(*st, 'M', true, t); rt->ProcessPendingQueues(t);
        for (int step = 1; step <= 20; ++step) {
            t += ms;
            rt->EvaluateAndExecute(t);
        }

        std::vector<OutputBatchItem> out;
        drainBatch(*st, out);
        int64_t sumDx = 0;
        int64_t sumDy = 0;
        for (const auto& it : out) {
            if (it.IsMouse()) {
                sumDx += it.dx;
                sumDy += it.dy;
            }
        }
        if (sumDx != 127LL || sumDy != -63LL) {
            return fail("6b. bezier accuracy");
        }

        // Verify Live Inspector Ring received telemetry events when enabled
        std::array<InspectorEvent, 16> insp{};
        const size_t inspCnt = st->inspectorRing.CopyRecent(insp.data(), insp.size());
        if (inspCnt == 0U) {
            return fail("6c. inspector ring");
        }

        // Verify chain-level jitter is ignored and only node-local jitterOverride takes effect
        RuleProfile jProf{};
        jProf.EnsureBaseLayer();
        RuleChain jRule{};
        jRule.enabled = true;
        jRule.trigger.vkCode = 'J';
        jRule.trigger.mode = TriggerMode::Tap;
        jRule.settings.jitter = JitterConfig{JitterMode::Uniform, 40U}; // deprecated chain-level jitter

        ActionNode aLocal{};
        aLocal.kind = ActionNodeKind::KeyAction;
        aLocal.keyAction.mode = KeyActionMode::Tap;
        aLocal.keyAction.vkCode = '1';
        aLocal.keyAction.downMs = 10.0;
        aLocal.keyAction.jitterOverride = JitterConfig{JitterMode::Gaussian, 25U};

        ActionNode aPlain{};
        aPlain.kind = ActionNodeKind::KeyAction;
        aPlain.keyAction.mode = KeyActionMode::Tap;
        aPlain.keyAction.vkCode = '2';
        aPlain.keyAction.downMs = 10.0;

        jRule.actions = {aLocal, aPlain};
        jProf.rules.push_back(jRule);

        const auto jSnap = RuleCompiler::Compile(jProf);
        if (!jSnap || jSnap->rules.size() != 1U || jSnap->actions.size() != 2U) {
            return fail("6d. local-only jitter compile");
        }
        const auto& cr = jSnap->rules[0];
        const auto& ca0 = jSnap->actions[0];
        const auto& ca1 = jSnap->actions[1];
        if (cr.jitterMode != JitterMode::Exact || cr.jitterPct != 0U ||
            !ca0.hasJitterOverride ||
            ca0.effectiveJitterMode != static_cast<uint8_t>(JitterMode::Gaussian) ||
            ca0.effectiveJitterPct != 25U ||
            ca1.hasJitterOverride ||
            ca1.effectiveJitterMode != static_cast<uint8_t>(JitterMode::Exact) ||
            ca1.effectiveJitterPct != 0U) {
            return fail("6d. local-only jitter override");
        }
    }

    return true;
}

} // namespace mask::runtime
