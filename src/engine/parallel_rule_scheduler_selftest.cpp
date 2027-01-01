// ParallelRuleScheduler self-test (--self-test): worker pool, composite Hold+ROI, re-trigger
// and jitter invariants. Cold path only.

#include "parallel_rule_scheduler_internal.hpp"

namespace mask::runtime {

// =====================================================================================
//  Self-Test (6 Core Parallel Scheduler Invariants)
// =====================================================================================

bool ParallelRuleScheduler::RunParallelSchedulerSelfTest() noexcept {
    using namespace mask::rules;
    using namespace mask::core;

    auto& transport = mask::hid::NativeHidTransport::Instance();
    if (!transport.InitializeLoopbackBench(false)) {
        std::printf("  [RunParallelSchedulerSelfTest FAIL] loopback init\n");
        return false;
    }

    auto st     = std::make_unique<EngineSharedState>();
    auto te     = std::make_unique<mask::timing::TimingEngine>();
    auto hub    = std::make_unique<mask::hid::ParallelOutputHub>(*st, *te);
    auto sched  = std::make_unique<ParallelRuleScheduler>(*st, *te, *hub);

    st->benchDryRunOutput.store(false, std::memory_order_release);
    st->simulateOnly.store(false, std::memory_order_release);
    hub->Start();
    sched->Start();

    auto fail = [&](const char* msg) noexcept -> bool {
        std::printf("  [RunParallelSchedulerSelfTest FAIL] %s\n", msg);
        sched->Shutdown();
        hub->Shutdown();
        transport.Shutdown(false);
        return false;
    };

    auto pushKey = [&](uint16_t vk, bool down, uint64_t tsc) {
        st->physicalKeyState[vk & 0xFFU].store(down ? 1U : 0U, std::memory_order_release);
        (void)st->inputEventQueue.try_push(InputTriggerEvent{tsc, vk, down, {}});
    };

    auto waitUntilIdle = [&](uint32_t timeoutMs) -> bool {
        const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
        while (sched->GetActiveWorkerCount() > 0U) {
            if (GetTickCount64() >= deadline) {
                return false;
            }
            Sleep(1U);
        }
        return true;
    };

    // ---- 1. 4 Parallel Rules on 1 Trigger VK -----------------------------------------
    {
        RuleProfile prof{};
        prof.EnsureBaseLayer();
        const uint16_t outKeys[4]{'1', '2', '3', '4'};
        for (int i = 0; i < 4; ++i) {
            RuleChain rc{};
            rc.enabled = true;
            rc.trigger.vkCode = 'Q';
            rc.trigger.mode = TriggerMode::Tap;
            ActionNode ka{};
            ka.kind = ActionNodeKind::KeyAction;
            ka.keyAction.mode = KeyActionMode::Tap;
            ka.keyAction.vkCode = outKeys[i];
            ka.keyAction.downMs = 30.0;
            ka.keyAction.upMs   = 1.0; // non-zero upMs ensures worker-thread path for 4-worker concurrency test
            rc.actions.push_back(ka);
            prof.rules.push_back(rc);
        }

        sched->SetCompiledSnapshot(RuleCompiler::Compile(prof));
        const uint64_t t0 = te->ReadTsc();
        pushKey('Q', true, t0);
        sched->CoordinatorTick(t0);

        if (sched->GetActiveWorkerCount() != 4U || (sched->GetActiveRuleMask() & 0xFULL) != 0xFULL) {
            return fail("1a. 4 parallel rules launch");
        }
        Sleep(8U);
        if (!hub->FlushAndDrainForTest(500U)) {
            return fail("1b. hub drain during hold");
        }
        for (uint16_t k : outKeys) {
            if (st->syntheticHeldState[k].load(std::memory_order_acquire) != 1U) {
                return fail("1c. all 4 outputs active simultaneously");
            }
        }
        pushKey('Q', false, te->ReadTsc());
        sched->CoordinatorTick(te->ReadTsc());
        if (!waitUntilIdle(500U) || !hub->FlushAndDrainForTest(500U)) {
            return fail("1d. 4 parallel rules completion");
        }
        for (uint16_t k : outKeys) {
            if (st->syntheticHeldState[k].load(std::memory_order_acquire) != 0U) {
                return fail("1e. all 4 outputs released");
            }
        }
    }

    // ---- 2. Composite Hold + ROI Rising-Edge Arming & Falling-Edge Cancel ------------
    {
        RuleProfile prof{};
        prof.EnsureBaseLayer();

        // Rule 0: Hold VK_XBUTTON2 + ScreenRoi -> Tap 'F' (25ms) + Inc "roi_fires"
        RuleChain rTap = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
        rTap.enabled = true;
        rTap.settings.cooldownMs = 0U;
        rTap.trigger.type = TriggerType::MouseButton;
        rTap.trigger.vkCode = VK_XBUTTON2;
        rTap.trigger.mode = TriggerMode::Hold;
        rTap.conditions.nodes[0].screenRoi.persistenceFrames = 1U;
        rTap.actions.clear();
        ActionNode incF{};
        incF.kind = ActionNodeKind::SetVar;
        incF.setVar.name = "roi_fires";
        incF.setVar.op   = SetVarOp::Inc;
        incF.setVar.value = 1.0;
        ActionNode tapF{};
        tapF.kind = ActionNodeKind::KeyAction;
        tapF.keyAction.mode   = KeyActionMode::Tap;
        tapF.keyAction.vkCode = 'F';
        tapF.keyAction.downMs = 25.0;
        tapF.keyAction.upMs   = 0.0;
        rTap.actions = {incF, tapF};

        // Rule 1: Hold VK_XBUTTON1 + ScreenRoi -> HoldWhileHeld 'G' (cancels on ROI false)
        RuleChain rHold = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
        rHold.enabled = true;
        rHold.trigger.type = TriggerType::MouseButton;
        rHold.trigger.vkCode = VK_XBUTTON1;
        rHold.trigger.mode = TriggerMode::Hold;
        rHold.settings.releaseToAbort = true;
        rHold.actions.clear();
        ActionNode holdG{};
        holdG.kind = ActionNodeKind::KeyAction;
        holdG.keyAction.mode   = KeyActionMode::HoldWhileHeld;
        holdG.keyAction.vkCode = 'G';
        rHold.actions = {holdG};

        prof.rules = {rTap, rHold};
        const auto snap = RuleCompiler::Compile(prof);
        CompiledSnapshotHolder holder;
        holder.PublishSnapshot(snap, st.get());
        sched->SetSnapshotHolder(&holder);
        const uint16_t roiSlot = snap->FindVarSlot("roi_fires");

        // Press XBUTTON2 while ROI 0 is false -> armed, must NOT fire yet
        pushKey(VK_XBUTTON2, true, te->ReadTsc());
        sched->CoordinatorTick(te->ReadTsc());
        if (sched->GetVarValue(roiSlot) != 0LL || sched->GetActiveWorkerCount() != 0U) {
            return fail("2a. Hold+ROI armed wait");
        }

        // Rising edge ROI 0 -> fires once
        sched->SetScreenRoiMatched(0U, true);
        sched->EvaluateDynamicAndTimers(te->ReadTsc());
        Sleep(4U);
        if (sched->GetVarValue(roiSlot) != 1LL || sched->GetActiveWorkerCount() != 1U) {
            return fail("2b. Hold+ROI rising edge");
        }
        // Repeated tick while worker is STILL running must NOT level-restart
        sched->EvaluateDynamicAndTimers(te->ReadTsc());
        if (sched->GetVarValue(roiSlot) != 1LL) {
            return fail("2c. no level-restart while active");
        }
        // Wait for tap to finish while still held + ROI true -> held-true completion re-fires!
        if (!waitUntilIdle(300U)) {
            return fail("2d. Hold+ROI tap finish");
        }
        sched->EvaluateDynamicAndTimers(te->ReadTsc());
        Sleep(4U);
        if (sched->GetVarValue(roiSlot) != 2LL) {
            return fail("2e. held-true completion re-fire");
        }
        pushKey(VK_XBUTTON2, false, te->ReadTsc());
        sched->CoordinatorTick(te->ReadTsc());
        if (!waitUntilIdle(300U)) {
            return fail("2f. XBUTTON2 release");
        }

        // Falling edge cancel on HoldWhileHeld + ROI 1
        sched->SetScreenRoiMatched(1U, true);
        pushKey(VK_XBUTTON1, true, te->ReadTsc());
        sched->CoordinatorTick(te->ReadTsc());
        Sleep(5U);
        if (!hub->FlushAndDrainForTest(500U) ||
            sched->GetActiveWorkerCount() != 1U ||
            st->syntheticHeldState['G'].load(std::memory_order_acquire) != 1U) {
            return fail("2g. HoldWhileHeld+ROI start");
        }
        sched->SetScreenRoiMatched(1U, false);
        sched->EvaluateDynamicAndTimers(te->ReadTsc());
        if (!waitUntilIdle(300U) || !hub->FlushAndDrainForTest(500U) ||
            st->syntheticHeldState['G'].load(std::memory_order_acquire) != 0U) {
            return fail("2h. HoldWhileHeld+ROI falling-edge cancel");
        }
        pushKey(VK_XBUTTON1, false, te->ReadTsc());
        sched->CoordinatorTick(te->ReadTsc());
        sched->SetScreenRoiMatched(0U, false);
        sched->SetScreenRoiMatched(1U, false);
        sched->SetSnapshotHolder(nullptr);
    }

    // ---- 3. All 5 Re-Trigger Policies (Ignore / Restart / Queue / Cancel / Parallel) --
    {
        RuleProfile prof{};
        prof.EnsureBaseLayer();

        auto waitVar = [&](uint16_t slot, int64_t expected, uint32_t timeoutMs) -> bool {
            const ULONGLONG dl = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
            while (sched->GetVarValue(slot) != expected) {
                if (GetTickCount64() >= dl) {
                    return false;
                }
                Sleep(1U);
            }
            return true;
        };

        auto makePolicyRule = [](uint16_t vk, ConcurrencyPolicy cp, const char* varName, uint8_t maxPar = 4U) {
            RuleChain rc{};
            rc.enabled = true;
            rc.settings.concurrency = cp;
            rc.settings.maxParallelInstances = maxPar;
            rc.trigger.vkCode = vk;
            rc.trigger.mode   = TriggerMode::Tap;
            ActionNode inc{};
            inc.kind = ActionNodeKind::SetVar;
            inc.setVar.name  = varName;
            inc.setVar.op    = SetVarOp::Inc;
            inc.setVar.value = 1.0;
            ActionNode w{};
            w.kind = ActionNodeKind::Wait;
            w.wait.waitMs = 50.0;
            rc.actions = {inc, w};
            return rc;
        };

        prof.rules = {
            makePolicyRule('I', ConcurrencyPolicy::Ignore,   "cnt_i"),
            makePolicyRule('R', ConcurrencyPolicy::Restart,  "cnt_r"),
            makePolicyRule('W', ConcurrencyPolicy::Queue,    "cnt_w"),
            makePolicyRule('C', ConcurrencyPolicy::Cancel,   "cnt_c"),
            makePolicyRule('P', ConcurrencyPolicy::Parallel, "cnt_p", 3U)
        };
        const auto snap = RuleCompiler::Compile(prof);
        sched->SetCompiledSnapshot(snap);

        const uint16_t vI = snap->FindVarSlot("cnt_i");
        const uint16_t vR = snap->FindVarSlot("cnt_r");
        const uint16_t vW = snap->FindVarSlot("cnt_w");
        const uint16_t vC = snap->FindVarSlot("cnt_c");
        const uint16_t vP = snap->FindVarSlot("cnt_p");

        const int64_t bI = sched->GetVarValue(vI);
        const int64_t bR = sched->GetVarValue(vR);
        const int64_t bW = sched->GetVarValue(vW);
        const int64_t bC = sched->GetVarValue(vC);
        const int64_t bP = sched->GetVarValue(vP);

        // Ignore
        pushKey('I', true, te->ReadTsc()); sched->CoordinatorTick(te->ReadTsc());
        Sleep(4U);
        pushKey('I', true, te->ReadTsc()); sched->CoordinatorTick(te->ReadTsc());
        if (!waitVar(vI, bI + 1LL, 50U) || sched->GetActiveWorkerCount() != 1U) {
            return fail("3a. policy Ignore");
        }
        if (!waitUntilIdle(300U)) return fail("3a. wait");

        // Restart
        pushKey('R', true, te->ReadTsc()); sched->CoordinatorTick(te->ReadTsc());
        if (!waitVar(vR, bR + 1LL, 50U)) return fail("3b. policy Restart 1");
        pushKey('R', true, te->ReadTsc()); sched->CoordinatorTick(te->ReadTsc());
        if (!waitVar(vR, bR + 2LL, 50U) || sched->GetActiveWorkerCount() != 1U) {
            return fail("3b. policy Restart");
        }
        if (!waitUntilIdle(300U)) return fail("3b. wait");

        // Queue (1-deep: 3 triggers -> 2 runs total)
        pushKey('W', true, te->ReadTsc()); sched->CoordinatorTick(te->ReadTsc());
        if (!waitVar(vW, bW + 1LL, 50U)) return fail("3c. policy Queue initial");
        pushKey('W', true, te->ReadTsc()); sched->CoordinatorTick(te->ReadTsc());
        pushKey('W', true, te->ReadTsc()); sched->CoordinatorTick(te->ReadTsc());
        if (sched->GetVarValue(vW) != bW + 1LL) {
            return fail("3c. policy Queue before finish");
        }
        if (!waitUntilIdle(400U) || sched->GetVarValue(vW) != bW + 2LL) {
            return fail("3c. policy Queue 1-deep");
        }

        // Cancel
        pushKey('C', true, te->ReadTsc()); sched->CoordinatorTick(te->ReadTsc());
        if (!waitVar(vC, bC + 1LL, 50U) || sched->GetActiveWorkerCount() != 1U) return fail("3d. policy Cancel start");
        pushKey('C', true, te->ReadTsc()); sched->CoordinatorTick(te->ReadTsc());
        if (!waitUntilIdle(100U) || sched->GetVarValue(vC) != bC + 1LL) {
            return fail("3d. policy Cancel stop");
        }

        // Parallel capped at maxParallelInstances = 3
        for (int k = 0; k < 5; ++k) {
            pushKey('P', true, te->ReadTsc());
            sched->CoordinatorTick(te->ReadTsc());
        }
        if (sched->GetActiveWorkerCount() != 3U || !waitVar(vP, bP + 3LL, 50U)) {
            return fail("3e. policy Parallel maxParallelInstances");
        }
        if (!waitUntilIdle(300U)) return fail("3e. wait");
    }

    // ---- 4. Absolute __rdtscp() Phase-Locked Timing Accuracy + <1us Abort ----------
    {
        RuleProfile prof{};
        prof.EnsureBaseLayer();

        // 10 sequential Tap steps of (2ms down + 2ms up) = 40ms total phase-locked
        RuleChain paced{};
        paced.enabled = true;
        paced.trigger.vkCode = 'T';
        paced.trigger.mode   = TriggerMode::Tap;
        for (int i = 0; i < 10; ++i) {
            ActionNode ka{};
            ka.kind = ActionNodeKind::KeyAction;
            ka.keyAction.mode   = KeyActionMode::Tap;
            ka.keyAction.vkCode = 'K';
            ka.keyAction.downMs = 2.0;
            ka.keyAction.upMs   = 2.0;
            paced.actions.push_back(ka);
        }

        // Long 500ms wait rule to verify instant cancel abort
        RuleChain longWait{};
        longWait.enabled = true;
        longWait.trigger.vkCode = 'L';
        longWait.trigger.mode   = TriggerMode::Tap;
        ActionNode wn{};
        wn.kind = ActionNodeKind::Wait;
        wn.wait.waitMs = 500.0;
        longWait.actions.push_back(wn);

        prof.rules = {paced, longWait};
        sched->SetCompiledSnapshot(RuleCompiler::Compile(prof));

        const uint64_t tStart = te->ReadTsc();
        pushKey('T', true, tStart);
        sched->CoordinatorTick(tStart);
        if (!waitUntilIdle(500U)) {
            return fail("4a. phase-locked finish");
        }
        const uint64_t tEnd = te->ReadTsc();
        const double elapsedMs = te->TscToMilliseconds(tEnd - tStart);
        if (elapsedMs < 36.0 || elapsedMs > 65.0) {
            return fail("4b. phase-locked elapsed accuracy");
        }

        // Instant abort of 500ms wait
        pushKey('L', true, te->ReadTsc());
        sched->CoordinatorTick(te->ReadTsc());
        Sleep(5U);
        if (sched->GetActiveWorkerCount() != 1U) {
            return fail("4c. long wait active");
        }
        const uint64_t abortT0 = te->ReadTsc();
        sched->AbortAllWorkers();
        const double abortMs = te->TscToMilliseconds(te->ReadTsc() - abortT0);
        if (sched->GetActiveWorkerCount() != 0U || abortMs > 15.0) {
            return fail("4d. fast cancel abort");
        }
    }

    // ---- 5. appOverrideExe Foreground Exe Filtering ----------------------------------
    {
        RuleProfile prof{};
        prof.EnsureBaseLayer();
        RuleChain appRule{};
        appRule.enabled = true;
        appRule.settings.appOverrideExe = "Valorant.exe";
        appRule.trigger.vkCode = 'E';
        appRule.trigger.mode   = TriggerMode::Tap;
        ActionNode sv{};
        sv.kind = ActionNodeKind::SetVar;
        sv.setVar.name  = "app_ok";
        sv.setVar.op    = SetVarOp::Inc;
        sv.setVar.value = 1.0;
        appRule.actions.push_back(sv);
        prof.rules.push_back(appRule);

        const auto snap = RuleCompiler::Compile(prof);
        sched->SetCompiledSnapshot(snap);
        const uint16_t slot = snap->FindVarSlot("app_ok");
        const int64_t baseApp = sched->GetVarValue(slot);

        st->SetForegroundExeLower("notepad.exe");
        pushKey('E', true, te->ReadTsc());
        sched->CoordinatorTick(te->ReadTsc());
        (void)waitUntilIdle(100U);
        if (sched->GetVarValue(slot) != baseApp) {
            return fail("5a. appOverrideExe mismatch");
        }

        st->SetForegroundExeLower("VALORANT.exe");
        pushKey('E', true, te->ReadTsc());
        sched->CoordinatorTick(te->ReadTsc());
        if (!waitUntilIdle(200U) || sched->GetVarValue(slot) != baseApp + 1LL) {
            return fail("5b. appOverrideExe match");
        }
    }

    // ---- 6. Local-Only Jitter (Chain Jitter Ignored, Local Node Override Honored) ----
    {
        RuleProfile prof{};
        prof.EnsureBaseLayer();
        RuleChain jRule{};
        jRule.enabled = true;
        jRule.settings.jitter = JitterConfig{JitterMode::Uniform, 45U}; // deprecated chain jitter
        jRule.trigger.vkCode = 'J';
        jRule.trigger.mode   = TriggerMode::Tap;

        ActionNode wExact{};
        wExact.kind = ActionNodeKind::Wait;
        wExact.wait.waitMs = 5.0;

        ActionNode wLocal{};
        wLocal.kind = ActionNodeKind::Wait;
        wLocal.wait.waitMs = 5.0;
        wLocal.wait.jitterOverride = JitterConfig{JitterMode::Gaussian, 30U};

        jRule.actions = {wExact, wLocal};
        prof.rules.push_back(jRule);

        const auto snap = RuleCompiler::Compile(prof);
        if (!snap || snap->rules.size() != 1U || snap->actions.size() != 2U) {
            return fail("6a. local jitter compile");
        }
        const auto& cr  = snap->rules[0];
        const auto& ca0 = snap->actions[0];
        const auto& ca1 = snap->actions[1];
        if (cr.jitterMode != JitterMode::Exact || cr.jitterPct != 0U ||
            ca0.hasJitterOverride ||
            ca0.effectiveJitterMode != static_cast<uint8_t>(JitterMode::Exact) ||
            ca0.effectiveJitterPct != 0U ||
            !ca1.hasJitterOverride ||
            ca1.effectiveJitterMode != static_cast<uint8_t>(JitterMode::Gaussian) ||
            ca1.effectiveJitterPct != 30U) {
            return fail("6b. local jitter fields");
        }

        uint64_t rng = 0x123456789ABCDEF0ULL;
        const uint64_t baseNs  = 10'000'000ULL;
        const uint64_t baseTsc = te->NanosecondsToTsc(baseNs);
        double sumSqU = 0.0;
        double sumSqG = 0.0;
        for (int i = 0; i < 1024; ++i) {
            const uint64_t ex = sched->ApplyJitterAndSpeedTsc(baseNs, 1.0f, JitterMode::Exact, 45U, rng);
            if (ex != baseTsc) {
                return fail("6c. exact jitter");
            }
            const uint64_t u = sched->ApplyJitterAndSpeedTsc(baseNs, 1.0f, JitterMode::Uniform, 30U, rng);
            const uint64_t g = sched->ApplyJitterAndSpeedTsc(baseNs, 1.0f, JitterMode::Gaussian, 30U, rng);
            const double du = static_cast<double>(u) - static_cast<double>(baseTsc);
            const double dg = static_cast<double>(g) - static_cast<double>(baseTsc);
            sumSqU += du * du;
            sumSqG += dg * dg;
        }
        if (!(sumSqG < sumSqU * 0.6)) {
            return fail("6d. gaussian vs uniform variance");
        }
    }

    // ---- 7. AlwaysActive+ROI, Toggle+ROI & Hold+ROI Hot-Swap --------------------------
    {
        // 7a. AlwaysActive + ScreenRoi rising edge via PublishScreenRoiStates + EvaluateDynamicAndTimers
        {
            RuleProfile prof{};
            prof.EnsureBaseLayer();

            RuleChain alwaysRoi = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
            alwaysRoi.enabled = true;
            alwaysRoi.settings.cooldownMs = 0U;
            alwaysRoi.trigger.type = TriggerType::AlwaysActive;
            alwaysRoi.trigger.mode = TriggerMode::Tap; // verify RuleCompiler::Compile normalizes to AlwaysActive
            alwaysRoi.conditions.nodes[0].screenRoi.persistenceFrames = 1U;
            alwaysRoi.actions.clear();
            ActionNode incAlways{};
            incAlways.kind = ActionNodeKind::SetVar;
            incAlways.setVar.name  = "always_roi_fires";
            incAlways.setVar.op    = SetVarOp::Inc;
            incAlways.setVar.value = 1.0;
            ActionNode tapH{};
            tapH.kind = ActionNodeKind::KeyAction;
            tapH.keyAction.mode   = KeyActionMode::Tap;
            tapH.keyAction.vkCode = 'H';
            tapH.keyAction.downMs = 20.0;
            tapH.keyAction.upMs   = 0.0;
            alwaysRoi.actions = {incAlways, tapH};
            prof.rules = {alwaysRoi};

            const auto snap = RuleCompiler::Compile(prof, 200ULL);
            if (!snap || snap->rules.size() != 1U ||
                snap->rules[0].triggerMode != TriggerMode::AlwaysActive ||
                snap->rules[0].triggerType != TriggerType::AlwaysActive) {
                return fail("7a0. AlwaysActive compile normalization");
            }

            CompiledSnapshotHolder holder;
            holder.PublishSnapshot(snap, st.get());
            sched->SetSnapshotHolder(&holder);
            sched->SyncSnapshotAtTickBoundary();
            const uint16_t alwaysSlot = snap->FindVarSlot("always_roi_fires");
            const int64_t  baseAlways = sched->GetVarValue(alwaysSlot);

            const uint64_t zeroBits[4]{0ULL, 0ULL, 0ULL, 0ULL};
            holder.PublishScreenRoiStates(snap->generation, zeroBits, 4U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            if (sched->GetVarValue(alwaysSlot) != baseAlways || sched->GetActiveWorkerCount() != 0U) {
                return fail("7a1. AlwaysActive+ROI idle while ROI=false");
            }

            const uint64_t roi0Bits[4]{1ULL, 0ULL, 0ULL, 0ULL};
            holder.PublishScreenRoiStates(snap->generation, roi0Bits, 4U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            Sleep(4U);
            if (sched->GetVarValue(alwaysSlot) != baseAlways + 1LL) {
                return fail("7a2. AlwaysActive+ROI rising edge fire");
            }

            holder.PublishScreenRoiStates(snap->generation, zeroBits, 4U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            if (!waitUntilIdle(300U)) {
                return fail("7a3. AlwaysActive+ROI settle");
            }
            sched->SetSnapshotHolder(nullptr);
        }

        // 7b. Toggle + ScreenRoi (toggle ON while ROI=false -> wait -> ROI=true fires -> toggle OFF stops)
        {
            RuleProfile prof{};
            prof.EnsureBaseLayer();

            RuleChain togRoi = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
            togRoi.enabled = true;
            togRoi.settings.cooldownMs = 0U;
            togRoi.settings.releaseToAbort = true;
            togRoi.trigger.type   = TriggerType::Key;
            togRoi.trigger.vkCode = 'M';
            togRoi.trigger.mode   = TriggerMode::Toggle;
            togRoi.conditions.nodes[0].screenRoi.persistenceFrames = 1U;
            togRoi.actions.clear();
            ActionNode incTog{};
            incTog.kind = ActionNodeKind::SetVar;
            incTog.setVar.name  = "toggle_roi_fires";
            incTog.setVar.op    = SetVarOp::Inc;
            incTog.setVar.value = 1.0;
            ActionNode holdN{};
            holdN.kind = ActionNodeKind::KeyAction;
            holdN.keyAction.mode   = KeyActionMode::HoldWhileHeld;
            holdN.keyAction.vkCode = 'N';
            togRoi.actions = {incTog, holdN};
            prof.rules = {togRoi};

            const auto snap = RuleCompiler::Compile(prof, 201ULL);
            CompiledSnapshotHolder holder;
            holder.PublishSnapshot(snap, st.get());
            sched->SetSnapshotHolder(&holder);
            sched->SyncSnapshotAtTickBoundary();
            const uint16_t togSlot = snap->FindVarSlot("toggle_roi_fires");
            const int64_t  baseTog = sched->GetVarValue(togSlot);

            const uint64_t zeroBits[4]{0ULL, 0ULL, 0ULL, 0ULL};
            holder.PublishScreenRoiStates(snap->generation, zeroBits, 4U);

            // Toggle ON while ROI=false, then release toggle key
            pushKey('M', true, te->ReadTsc());
            sched->CoordinatorTick(te->ReadTsc());
            pushKey('M', false, te->ReadTsc());
            sched->CoordinatorTick(te->ReadTsc());
            Sleep(3U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            if (sched->GetVarValue(togSlot) != baseTog || sched->GetActiveWorkerCount() != 0U) {
                return fail("7b1. Toggle+ROI armed while ROI=false");
            }
            if (sched->GetNextCoordinatorDeadlineTsc() > te->ReadTsc() + te->NanosecondsToTsc(1'000'000ULL)) {
                return fail("7b1. An armed Toggle+ROI is looked at periodically");
            }

            // ROI=true -> fires and holds 'N' even though 'M' is released
            const uint64_t roi0Bits[4]{1ULL, 0ULL, 0ULL, 0ULL};
            holder.PublishScreenRoiStates(snap->generation, roi0Bits, 4U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            Sleep(5U);
            if (!hub->FlushAndDrainForTest(500U) ||
                sched->GetVarValue(togSlot) != baseTog + 1LL ||
                sched->GetActiveWorkerCount() != 1U ||
                st->syntheticHeldState['N'].load(std::memory_order_acquire) != 1U) {
                return fail("7b2. Toggle+ROI fires on ROI=true");
            }

            // Toggle OFF -> stops worker and releases 'N'
            pushKey('M', true, te->ReadTsc());
            sched->CoordinatorTick(te->ReadTsc());
            pushKey('M', false, te->ReadTsc());
            sched->CoordinatorTick(te->ReadTsc());
            if (!waitUntilIdle(300U) || !hub->FlushAndDrainForTest(500U) ||
                st->syntheticHeldState['N'].load(std::memory_order_acquire) != 0U) {
                return fail("7b3. Toggle+ROI stops on toggle OFF");
            }

            // Subsequent ticks while ROI=true must not re-fire once toggled OFF
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            if (sched->GetVarValue(togSlot) != baseTog + 1LL || sched->GetActiveWorkerCount() != 0U) {
                return fail("7b4. Toggle+ROI stays off");
            }

            // The same toggle without a condition must let the engine thread sleep while it is on
            togRoi.conditions.nodes.clear();
            togRoi.actions = {incTog};
            prof.rules = {togRoi};
            const auto plain = RuleCompiler::Compile(prof, 202ULL);
            holder.PublishSnapshot(plain, st.get());
            sched->SyncSnapshotAtTickBoundary();
            const uint16_t plainSlot = plain->FindVarSlot("toggle_roi_fires");
            const int64_t  basePlain = sched->GetVarValue(plainSlot);
            pushKey('M', true, te->ReadTsc());
            sched->CoordinatorTick(te->ReadTsc());
            pushKey('M', false, te->ReadTsc());
            sched->CoordinatorTick(te->ReadTsc());
            if (!waitUntilIdle(300U) || sched->GetVarValue(plainSlot) != basePlain + 1LL) {
                return fail("7b5. Plain toggle fires");
            }
            if (sched->GetNextCoordinatorDeadlineTsc() < te->ReadTsc() + te->NanosecondsToTsc(1'000'000'000ULL)) {
                return fail("7b6. A plain toggle that is on asks for no periodic look");
            }
            sched->SetSnapshotHolder(nullptr);
        }

        // 7c. Hold + ScreenRoi across snapshot hot-swap and falling edge release
        {
            RuleProfile prof{};
            prof.EnsureBaseLayer();

            RuleChain holdRoi = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
            holdRoi.enabled = true;
            holdRoi.settings.cooldownMs = 0U;
            holdRoi.settings.releaseToAbort = true;
            holdRoi.trigger.type   = TriggerType::MouseButton;
            holdRoi.trigger.vkCode = VK_XBUTTON2;
            holdRoi.trigger.mode   = TriggerMode::Hold;
            holdRoi.conditions.nodes[0].screenRoi.persistenceFrames = 1U;
            holdRoi.actions.clear();
            ActionNode incHold{};
            incHold.kind = ActionNodeKind::SetVar;
            incHold.setVar.name  = "hold_hotswap_fires";
            incHold.setVar.op    = SetVarOp::Inc;
            incHold.setVar.value = 1.0;
            ActionNode holdB{};
            holdB.kind = ActionNodeKind::KeyAction;
            holdB.keyAction.mode   = KeyActionMode::HoldWhileHeld;
            holdB.keyAction.vkCode = 'B';
            holdRoi.actions = {incHold, holdB};
            prof.rules = {holdRoi};

            const auto snap1 = RuleCompiler::Compile(prof, 202ULL);
            const auto snap2 = RuleCompiler::Compile(prof, 203ULL);
            CompiledSnapshotHolder holder;
            holder.PublishSnapshot(snap1, st.get());
            sched->SetSnapshotHolder(&holder);
            sched->SyncSnapshotAtTickBoundary();
            const uint16_t holdSlot = snap1->FindVarSlot("hold_hotswap_fires");
            const int64_t  baseHold = sched->GetVarValue(holdSlot);

            const uint64_t zeroBits[4]{0ULL, 0ULL, 0ULL, 0ULL};
            holder.PublishScreenRoiStates(snap1->generation, zeroBits, 4U);

            // Press and hold XBUTTON2 while ROI=false
            pushKey(VK_XBUTTON2, true, te->ReadTsc());
            sched->CoordinatorTick(te->ReadTsc());
            if (sched->GetVarValue(holdSlot) != baseHold || sched->GetActiveWorkerCount() != 0U) {
                return fail("7c1. Hold+ROI armed before hot-swap");
            }

            // Hot-swap snapshot while XBUTTON2 stays physically held
            holder.PublishSnapshot(snap2, st.get());
            sched->SyncSnapshotAtTickBoundary();

            const uint64_t roi0Bits[4]{1ULL, 0ULL, 0ULL, 0ULL};
            holder.PublishScreenRoiStates(snap2->generation, roi0Bits, 4U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            Sleep(5U);
            if (!hub->FlushAndDrainForTest(500U) ||
                sched->GetVarValue(holdSlot) != baseHold + 1LL ||
                sched->GetActiveWorkerCount() != 1U ||
                st->syntheticHeldState['B'].load(std::memory_order_acquire) != 1U) {
                return fail("7c2. Hold+ROI fires after snapshot hot-swap");
            }

            // Falling edge on ROI cancels HoldWhileHeld
            holder.PublishScreenRoiStates(snap2->generation, zeroBits, 4U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            if (!waitUntilIdle(300U) || !hub->FlushAndDrainForTest(500U) ||
                st->syntheticHeldState['B'].load(std::memory_order_acquire) != 0U) {
                return fail("7c3. Hold+ROI falling edge release");
            }

            pushKey(VK_XBUTTON2, false, te->ReadTsc());
            sched->CoordinatorTick(te->ReadTsc());
            sched->SetSnapshotHolder(nullptr);
        }

        // 7d. Zero-Worker-Hop Atomic Single-Tap Dispatch (ScreenTriggerBot 1-action Tap LMB)
        {
            RuleProfile prof{};
            prof.EnsureBaseLayer();

            RuleChain atomicBot = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
            if (atomicBot.conditions.nodes.empty() ||
                atomicBot.conditions.nodes[0].screenRoi.radiusPx != 0U ||
                atomicBot.conditions.nodes[0].screenRoi.reactionDelayMs != 0.0 ||
                atomicBot.conditions.nodes[0].screenRoi.reactionJitterMs != 0.0 ||
                atomicBot.settings.cooldownMs != 20U) {
                return fail("7d0. ScreenTriggerBot atomic template defaults");
            }
            atomicBot.enabled = true;
            atomicBot.settings.cooldownMs = 0U;
            atomicBot.conditions.nodes[0].screenRoi.reactionDelayMs  = 0.5;
            atomicBot.conditions.nodes[0].screenRoi.reactionJitterMs = 0.25;
            prof.rules = {atomicBot};

            const auto snap = RuleCompiler::Compile(prof, 204ULL);
            if (!snap || snap->rules.size() != 1U || snap->screenRois.size() != 1U ||
                !snap->rules[0].isAtomicSingleTap ||
                snap->rules[0].atomicTapVk != VK_LBUTTON ||
                snap->rules[0].atomicTapDownNs != 15'000'000ULL ||
                snap->screenRois[0].reactionDelayUs != 500ULL ||
                snap->screenRois[0].reactionJitterUs != 250ULL) {
                return fail("7d1. atomic single-tap compile metadata");
            }

            CompiledSnapshotHolder holder;
            holder.PublishSnapshot(snap, st.get());
            sched->SetSnapshotHolder(&holder);
            sched->SyncSnapshotAtTickBoundary();

            const uint64_t zeroBits[4]{0ULL, 0ULL, 0ULL, 0ULL};
            holder.PublishScreenRoiStates(snap->generation, zeroBits, 4U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            if (st->syntheticHeldState[VK_LBUTTON].load(std::memory_order_acquire) != 0U ||
                sched->GetActiveWorkerCount() != 0U ||
                sched->HasActiveAuxTimedReleaseForVk(VK_LBUTTON)) {
                return fail("7d2. atomic single-tap idle while ROI=false");
            }

            const uint64_t roi0Bits[4]{1ULL, 0ULL, 0ULL, 0ULL};
            holder.PublishScreenRoiStates(snap->generation, roi0Bits, 4U);
            const uint64_t tFire0 = te->ReadTsc();
            sched->EvaluateDynamicAndTimers(tFire0);
            const uint64_t tFire1 = te->ReadTsc();
            const double dispatchUs = te->TscToMicroseconds(tFire1 - tFire0);

            if (dispatchUs >= 50.0 ||
                sched->GetActiveWorkerCount() != 0U ||
                st->syntheticHeldState[VK_LBUTTON].load(std::memory_order_acquire) != 1U ||
                !sched->HasActiveAuxTimedReleaseForVk(VK_LBUTTON)) {
                return fail("7d3. atomic single-tap coordinator dispatch < 50us");
            }

            // While ROI remains true & aux timed release is pending, must not re-fire
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            if (sched->GetActiveWorkerCount() != 0U ||
                !sched->HasActiveAuxTimedReleaseForVk(VK_LBUTTON) ||
                st->syntheticHeldState[VK_LBUTTON].load(std::memory_order_acquire) != 1U) {
                return fail("7d4. atomic single-tap held-true guard");
            }

            // Clear ROI and wait past downMs (15ms) -> Coordinator AuxTimedRelease releases LMB cleanly
            holder.PublishScreenRoiStates(snap->generation, zeroBits, 4U);
            Sleep(20U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
            if (!hub->FlushAndDrainForTest(500U) ||
                sched->HasActiveAuxTimedReleaseForVk(VK_LBUTTON) ||
                st->syntheticHeldState[VK_LBUTTON].load(std::memory_order_acquire) != 0U) {
                return fail("7d5. atomic single-tap timed release");
            }

            sched->SetSnapshotHolder(nullptr);
        }
    }

    // ---- 8. The rule lookup tables, against the plain scan they replaced --------------
    if (const char* const what = sched->RunRuleLookupSelfTest()) {
        return fail(what);
    }

    // ---- 9. Stops from another thread while flows start and end: nothing may stay down --
    {
        RuleProfile prof{};
        prof.EnsureBaseLayer();
        const auto add = [&](uint16_t trigger, uint16_t output, KeyActionMode mode) {
            RuleChain rc{};
            rc.enabled = true;
            rc.trigger.vkCode = trigger;
            rc.trigger.mode = TriggerMode::Hold;
            ActionNode ka{};
            ka.kind = ActionNodeKind::KeyAction;
            ka.keyAction.mode = mode;
            ka.keyAction.vkCode = output;
            ka.keyAction.downMs = 0.02;
            ka.keyAction.upMs = 0.02;
            rc.actions.push_back(ka);
            if (mode == KeyActionMode::Tap) rc.actions.push_back(ka);
            prof.rules.push_back(rc);
        };
        add('Q', 'G', KeyActionMode::HoldWhileHeld); // no worker wakes for this one
        add('W', 'H', KeyActionMode::Tap);
        sched->SetCompiledSnapshot(RuleCompiler::Compile(prof));

        std::atomic<bool> done{false};
        std::thread stopper([&]() noexcept { // the part of AbortAllWorkers that meets a launch
            while (!done.load(std::memory_order_acquire)) {
                for (auto& w : sched->workers_) {
                    w.cancelGen.fetch_add(1U, std::memory_order_seq_cst);
                }
                sched->ForEachBusyWorker([&](size_t i, const WorkerSlot&) noexcept { sched->CancelWorkerSlot(i); });
                for (int i = 0; i < 40; ++i) _mm_pause();
            }
        });
        for (uint32_t n = 0U; n < 3'000U; ++n) {
            for (const bool down : {true, false}) {
                pushKey('Q', down, te->ReadTsc());
                pushKey('W', down, te->ReadTsc());
                sched->CoordinatorTick(te->ReadTsc());
                for (uint32_t i = 0U; i < (n * 7U) % 64U; ++i) _mm_pause();
            }
        }
        done.store(true, std::memory_order_release);
        stopper.join();
        if (!waitUntilIdle(5'000U) || !hub->FlushAndDrainForTest(5'000U) ||
            st->graphTelemetry.activeInstances.load() != 0U ||
            st->syntheticHeldState['G'].load(std::memory_order_acquire) != 0U ||
            st->syntheticHeldState['H'].load(std::memory_order_acquire) != 0U) {
            return fail("9. stops while flows start and end");
        }
    }

    sched->Shutdown();
    hub->Shutdown();
    transport.Shutdown(false);
    return true;
}

} // namespace mask::runtime
