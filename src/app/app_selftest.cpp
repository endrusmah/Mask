#include "app/app.hpp"

#include "engine/handoff_probe.hpp"
#include "engine/registration_rig.hpp"
#include "persist/profile_json.hpp"
#include "persist/profile_json_v3.hpp"
#include "graph/graph_document.hpp"
#include "graph/graph_store.hpp"
#include "graph/graph_compiler.hpp"
#include "ui/canvas_view.hpp"
#include "ui/inspector_view.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace mask::triggers { bool RunVisionBenchmark() noexcept; }

namespace mask::app {

namespace {

bool RunTriggerBenchmarks() {
    using namespace mask::rules;
    using namespace mask::runtime;
    if (!mask::triggers::RunVisionBenchmark()) return false;
    auto& transport = mask::hid::NativeHidTransport::Instance();
    if (!transport.InitializeLoopbackBench(false)) return false;
    auto st = std::make_unique<mask::core::EngineSharedState>();
    st->simulateOnly.store(false);
    st->spinPolicy.store(1U);
    auto te = std::make_unique<mask::timing::TimingEngine>();
    te->CalibrateTscFrequency();
    auto hub = std::make_unique<mask::hid::ParallelOutputHub>(*st, *te);
    CompiledSnapshotHolder holder;
    auto sched = std::make_unique<ParallelRuleScheduler>(*st, *te, *hub);
    hub->Start();
    sched->Start();
    sched->SetSnapshotHolder(&holder);
    auto run = [&](int mode) {
        RuleProfile profile{};
        profile.EnsureBaseLayer();
        auto r = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
        r.enabled = true;
        r.settings.cooldownMs = 0;
        r.trigger.type = TriggerType::AlwaysActive;
        r.trigger.mode = TriggerMode::AlwaysActive;
        r.actions[0].keyAction.downMs = r.actions[0].keyAction.upMs = 0.0;
        constexpr uint32_t count = 20000;
        if (mode == 1) {
            auto& action = r.actions[0];
            action.kind = ActionNodeKind::RepeatOutput;
            action.repeatOutput.timingMode = RepeatTimingMode::DownUpMs;
            action.repeatOutput.downMs = action.repeatOutput.upMs = 0;
            action.repeatOutput.repeats = count;
        } else if (mode == 2) {
            ActionNode begin{}, end{};
            begin.kind = ActionNodeKind::LoopStart;
            begin.loopStart.count = count;
            end.kind = ActionNodeKind::LoopEnd;
            r.actions = { begin, r.actions[0], end };
        }
        profile.rules.push_back(r);
        const auto snap = RuleCompiler::Compile(profile, 1ULL + mode);
        if (!snap || snap->screenRois.size() != 1 || snap->rules.size() != 1) return false;
        holder.PublishSnapshot(snap, st.get());
        sched->SyncSnapshotAtTickBoundary();
        auto tick = [&](uint64_t bits) {
            holder.PublishScreenRoiStates(snap->generation, &bits, 1);
            sched->CoordinatorTick(te->ReadTsc());
        };
        tick(0);
        if (!hub->FlushAndDrainForTest(1000)) return false;
        const auto before = transport.SubmittedPackets();
        const auto start = te->ReadTsc();
        const auto deadline = start + te->NanosecondsToTsc(3000000000ULL);
        const auto clicks = mode == 3 ? 256U : mode ? count : 2000U;
        if (mode == 3) {
            // Keep a screen match high, honoring the actual scheduler deadline.
            tick(1);
            for (unsigned i = 1; i < clicks;) {
                auto next = sched->GetNextCoordinatorDeadlineTsc();
                if (next >= deadline) return false;
                while (te->ReadTsc() < next) _mm_pause();
                const bool space = hub->PendingEdges(VK_LBUTTON) < 8;
                if (space) {
                    sched->CoordinatorTick(te->ReadTsc());
                    ++i;
                }
            }
            tick(0);
        } else if (mode) tick(1);
        else for (unsigned i = 0; i < clicks; ++i) { tick(1); tick(0); }
        while (transport.SubmittedPackets() < before + clicks*2ULL || sched->GetActiveWorkerCount()) {
            if (te->ReadTsc() >= deadline) break;
            _mm_pause();
        }
        const auto duration = te->TscToNanoseconds(te->ReadTsc() - start);
        const auto actual = transport.SubmittedPackets() - before;
        std::printf("  %s: %.2f ns/click (%llu reports)\n",
                    mode == 0 ? "ROI publish + two ticks + output" : mode == 1 ? "RepeatOutput" : mode == 2 ? "Loop tap" : "Continuous ROI rearm",
                    static_cast<double>(duration) / clicks, static_cast<unsigned long long>(actual));
        return actual == clicks*2ULL && hub->FlushAndDrainForTest(1000) &&
               st->activeMouseButtonMask.load() == 0 && !sched->GetActiveWorkerCount();
    };
    const bool ok = run(0) && run(1) && run(2) && run(3);
    sched->Shutdown();
    hub->Shutdown();
    transport.Shutdown(false);
    return ok;
}

[[nodiscard]] bool RunTriggerBotEndToEndSelfTest() noexcept {
    using namespace mask::rules;
    using namespace mask::core;
    using namespace mask::runtime;
    using namespace mask::triggers;

    // 1. Verify RGB <-> HSV / CIELAB target conversion & ConvertTargetColorSpace
    {
        constexpr uint8_t srcR = 255U;
        constexpr uint8_t srcG = 64U;
        constexpr uint8_t srcB = 32U;

        float hsv[3]{};
        PixelTriggerEngine::RgbToTargetColor(ColorSpaceMode::Hsv, srcR, srcG, srcB, hsv);
        uint8_t hr = 0U, hg = 0U, hb = 0U;
        PixelTriggerEngine::TargetColorToRgb(ColorSpaceMode::Hsv, hsv, hr, hg, hb);
        if (std::abs(static_cast<int>(hr) - static_cast<int>(srcR)) > 3 ||
            std::abs(static_cast<int>(hg) - static_cast<int>(srcG)) > 3 ||
            std::abs(static_cast<int>(hb) - static_cast<int>(srcB)) > 3) {
            return false;
        }

        float lab[3]{};
        PixelTriggerEngine::RgbToTargetColor(ColorSpaceMode::CieLab, srcR, srcG, srcB, lab);
        uint8_t lr = 0U, lg = 0U, lb = 0U;
        PixelTriggerEngine::TargetColorToRgb(ColorSpaceMode::CieLab, lab, lr, lg, lb);
        if (std::abs(static_cast<int>(lr) - static_cast<int>(srcR)) > 4 ||
            std::abs(static_cast<int>(lg) - static_cast<int>(srcG)) > 4 ||
            std::abs(static_cast<int>(lb) - static_cast<int>(srcB)) > 4) {
            return false;
        }

        float convCol[3]{ static_cast<float>(srcR), static_cast<float>(srcG), static_cast<float>(srcB) };
        float convTol[3]{ 28.0f, 28.0f, 28.0f };
        PixelTriggerEngine::ConvertTargetColorSpace(ColorSpaceMode::Rgb, ColorSpaceMode::Hsv, convCol, convTol);
        PixelTriggerEngine::ConvertTargetColorSpace(ColorSpaceMode::Hsv, ColorSpaceMode::CieLab, convCol, convTol);
        PixelTriggerEngine::ConvertTargetColorSpace(ColorSpaceMode::CieLab, ColorSpaceMode::Rgb, convCol, convTol);
        if (std::abs(static_cast<int>(std::lround(convCol[0])) - static_cast<int>(srcR)) > 5 ||
            std::abs(static_cast<int>(std::lround(convCol[1])) - static_cast<int>(srcG)) > 5 ||
            std::abs(static_cast<int>(std::lround(convCol[2])) - static_cast<int>(srcB)) > 5 ||
            convTol[0] <= 0.0f) {
            return false;
        }
    }

    // 2. End-to-End Trigger Bot Compilation + CompiledSnapshotHolder ROI Publish +
    //    ParallelRuleScheduler < 1 ms Dispatch Latency across AlwaysActive, Toggle, and Hold
    auto& transport = mask::hid::NativeHidTransport::Instance();
    if (!transport.InitializeLoopbackBench(false)) {
        return false;
    }

    auto st    = std::make_unique<EngineSharedState>();
    auto te    = std::make_unique<mask::timing::TimingEngine>();
    auto hub   = std::make_unique<mask::hid::ParallelOutputHub>(*st, *te);
    auto sched = std::make_unique<ParallelRuleScheduler>(*st, *te, *hub);

    st->benchDryRunOutput.store(false, std::memory_order_release);
    st->simulateOnly.store(false, std::memory_order_release);
    hub->Start();
    sched->Start();
    Sleep(2U);

    auto cleanup = [&](bool ok) noexcept -> bool {
        sched->SetSnapshotHolder(nullptr);
        sched->Shutdown();
        hub->Shutdown();
        transport.Shutdown(false);
        return ok;
    };

    auto makeTriggerBotRule = [](TriggerType type, TriggerMode mode, uint16_t vk,
                                 ColorSpaceMode space, const char* varName, uint16_t outVk) {
        RuleChain rc = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
        rc.enabled = true;
        rc.settings.cooldownMs = 0U;
        rc.trigger.type   = type;
        rc.trigger.mode   = mode;
        rc.trigger.vkCode = vk;
        rc.conditions.nodes[0].screenRoi.colorSpace        = space;
        rc.conditions.nodes[0].screenRoi.persistenceFrames = 1U;
        rc.actions.clear();

        ActionNode inc{};
        inc.kind          = ActionNodeKind::SetVar;
        inc.setVar.name   = varName;
        inc.setVar.op     = SetVarOp::Inc;
        inc.setVar.value  = 1.0;

        ActionNode tap{};
        tap.kind             = ActionNodeKind::KeyAction;
        tap.keyAction.mode   = KeyActionMode::Tap;
        tap.keyAction.vkCode = outVk;
        tap.keyAction.downMs = 5.0;
        tap.keyAction.upMs   = 0.0;

        rc.actions = { inc, tap };
        return rc;
    };

    RuleProfile prof{};
    prof.EnsureBaseLayer();
    prof.rules.push_back(makeTriggerBotRule(
        TriggerType::AlwaysActive, TriggerMode::AlwaysActive, 0U,
        ColorSpaceMode::Hsv, "tb_always", 'J'));
    prof.rules.push_back(makeTriggerBotRule(
        TriggerType::Key, TriggerMode::Toggle, 'K',
        ColorSpaceMode::CieLab, "tb_toggle", 'L'));
    prof.rules.push_back(makeTriggerBotRule(
        TriggerType::MouseButton, TriggerMode::Hold, VK_XBUTTON1,
        ColorSpaceMode::Rgb, "tb_hold", 'M'));

    const auto snap = RuleCompiler::Compile(prof, 1ULL);
    if (snap == nullptr || snap->rules.size() != 3U || snap->screenRois.size() != 3U) {
        return cleanup(false);
    }
    if (snap->rules[0].triggerType != TriggerType::AlwaysActive ||
        snap->rules[0].triggerMode != TriggerMode::AlwaysActive ||
        snap->screenRois[0].colorSpace != ColorSpaceMode::Hsv ||
        snap->screenRois[1].colorSpace != ColorSpaceMode::CieLab ||
        snap->screenRois[2].colorSpace != ColorSpaceMode::Rgb) {
        return cleanup(false);
    }

    CompiledSnapshotHolder holder;
    holder.PublishSnapshot(snap, st.get());
    sched->SetSnapshotHolder(&holder);
    sched->SyncSnapshotAtTickBoundary();

    const uint16_t slotAlways = snap->FindVarSlot("tb_always");
    const uint16_t slotToggle = snap->FindVarSlot("tb_toggle");
    const uint16_t slotHold   = snap->FindVarSlot("tb_hold");
    if (slotAlways == kInvalidSlot || slotToggle == kInvalidSlot || slotHold == kInvalidSlot) {
        return cleanup(false);
    }

    auto pushKey = [&](uint16_t vk, bool down, uint64_t tsc) {
        st->physicalKeyState[vk & 0xFFU].store(down ? 1U : 0U, std::memory_order_release);
        (void)st->inputEventQueue.try_push(InputTriggerEvent{ tsc, vk, down, {} });
    };

    auto waitUntilIdle = [&](uint32_t timeoutMs) -> bool {
        const ULONGLONG dl = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
        while (sched->GetActiveWorkerCount() > 0U) {
            if (GetTickCount64() >= dl) {
                return false;
            }
            Sleep(1U);
        }
        return true;
    };

    auto measureRoiDispatchLt1Ms = [&](uint32_t roiBit, uint16_t varSlot, int64_t targetVal) -> bool {
        const uint64_t roiBits = (1ULL << roiBit);
        holder.PublishScreenRoiStates(snap->generation, &roiBits, 1U);
        const uint64_t t0 = te->ReadTsc();
        sched->EvaluateDynamicAndTimers(t0);
        const uint64_t deadline = t0 + te->NanosecondsToTsc(10'000'000ULL);
        uint64_t t1 = deadline;
        for (;;) {
            if (sched->GetVarValue(varSlot) >= targetVal) {
                t1 = te->ReadTsc();
                break;
            }
            if (te->ReadTsc() >= deadline) {
                return false;
            }
            _mm_pause();
        }
        return te->TscToNanoseconds(t1 - t0) < 1'000'000ULL;
    };

    // AlwaysActive: ROI 0 false -> 0 fires; ROI 0 true -> < 1 ms dispatch
    const uint64_t zeroBits = 0ULL;
    holder.PublishScreenRoiStates(snap->generation, &zeroBits, 1U);
    sched->EvaluateDynamicAndTimers(te->ReadTsc());
    if (sched->GetVarValue(slotAlways) != 0LL) {
        return cleanup(false);
    }
    if (!measureRoiDispatchLt1Ms(0U, slotAlways, 1LL)) {
        return cleanup(false);
    }
    holder.PublishScreenRoiStates(snap->generation, &zeroBits, 1U);
    sched->EvaluateDynamicAndTimers(te->ReadTsc());
    if (!waitUntilIdle(300U)) {
        return cleanup(false);
    }

    // Toggle: Press+release 'K' arms while ROI 1 false -> 0 fires; ROI 1 true -> < 1 ms dispatch
    pushKey('K', true, te->ReadTsc());
    sched->CoordinatorTick(te->ReadTsc());
    pushKey('K', false, te->ReadTsc());
    sched->CoordinatorTick(te->ReadTsc());
    if (sched->GetVarValue(slotToggle) != 0LL) {
        return cleanup(false);
    }
    if (!measureRoiDispatchLt1Ms(1U, slotToggle, 1LL)) {
        return cleanup(false);
    }
    pushKey('K', true, te->ReadTsc());
    sched->CoordinatorTick(te->ReadTsc());
    pushKey('K', false, te->ReadTsc());
    sched->CoordinatorTick(te->ReadTsc());
    holder.PublishScreenRoiStates(snap->generation, &zeroBits, 1U);
    if (!waitUntilIdle(300U)) {
        return cleanup(false);
    }

    // Hold: Hold VK_XBUTTON1 while ROI 2 false -> 0 fires; ROI 2 true -> < 1 ms dispatch
    pushKey(VK_XBUTTON1, true, te->ReadTsc());
    sched->CoordinatorTick(te->ReadTsc());
    if (sched->GetVarValue(slotHold) != 0LL) {
        return cleanup(false);
    }
    if (!measureRoiDispatchLt1Ms(2U, slotHold, 1LL)) {
        return cleanup(false);
    }
    pushKey(VK_XBUTTON1, false, te->ReadTsc());
    sched->CoordinatorTick(te->ReadTsc());
    holder.PublishScreenRoiStates(snap->generation, &zeroBits, 1U);
    if (!waitUntilIdle(300U) || !hub->FlushAndDrainForTest(500U)) {
        return cleanup(false);
    }

    // 3. Verify Atomic 1x1 (radiusPx == 0) + isAtomicSingleTap zero-worker-hop dispatch (< 100 us)
    //    AND reactionDelayMs / reactionJitterMs JSON roundtrip + compilation to reactionDelayUs / reactionJitterUs.
    {
        RuleChain atomRule = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
        atomRule.enabled = true;
        atomRule.settings.cooldownMs = 0U;
        atomRule.trigger.type = TriggerType::AlwaysActive;
        atomRule.trigger.mode = TriggerMode::AlwaysActive;
        atomRule.conditions.nodes[0].screenRoi.radiusPx         = 0U;
        atomRule.conditions.nodes[0].screenRoi.reactionDelayMs  = 0.5;
        atomRule.conditions.nodes[0].screenRoi.reactionJitterMs = 0.25;
        atomRule.actions[0].keyAction.downMs                    = 5.0;

        std::string jsonStr;
        if (!mask::profile_json_v3::SerializeRuleToJson(atomRule, jsonStr)) {
            return cleanup(false);
        }
        RuleChain parsedRule{};
        bool hasImportedCmd = false;
        if (!mask::profile_json_v3::DeserializeRuleFromJson(jsonStr, parsedRule, hasImportedCmd)) {
            return cleanup(false);
        }
        if (parsedRule.conditions.nodes.empty() ||
            parsedRule.conditions.nodes[0].screenRoi.radiusPx != 0U ||
            std::fabs(parsedRule.conditions.nodes[0].screenRoi.reactionDelayMs - 0.5) > 1e-6 ||
            std::fabs(parsedRule.conditions.nodes[0].screenRoi.reactionJitterMs - 0.25) > 1e-6) {
            return cleanup(false);
        }

        RuleProfile atomProf{};
        atomProf.EnsureBaseLayer();
        atomProf.rules.push_back(std::move(parsedRule));
        const auto atomSnap = RuleCompiler::Compile(atomProf, 2ULL);
        if (atomSnap == nullptr ||
            atomSnap->rules.size() != 1U ||
            atomSnap->screenRois.size() != 1U ||
            atomSnap->screenRois[0].radiusPx != 0U ||
            atomSnap->screenRois[0].reactionDelayUs != 500ULL ||
            atomSnap->screenRois[0].reactionJitterUs != 250ULL ||
            !atomSnap->rules[0].isAtomicSingleTap ||
            atomSnap->rules[0].atomicTapVk != VK_LBUTTON) {
            return cleanup(false);
        }

        holder.PublishSnapshot(atomSnap, st.get());
        sched->SyncSnapshotAtTickBoundary();
        holder.PublishScreenRoiStates(atomSnap->generation, &zeroBits, 1U);
        sched->EvaluateDynamicAndTimers(te->ReadTsc());

        const uint64_t roiBit0 = 1ULL;
        holder.PublishScreenRoiStates(atomSnap->generation, &roiBit0, 1U);
        const uint64_t t0 = te->ReadTsc();
        sched->EvaluateDynamicAndTimers(t0);
        const uint64_t t1 = te->ReadTsc();

        // Zero-worker-hop: must dispatch directly on Coordinator with 0 active workers in < 100 us
        if (sched->GetActiveWorkerCount() != 0U ||
            st->syntheticHeldState[VK_LBUTTON].load(std::memory_order_acquire) != 1U ||
            te->TscToNanoseconds(t1 - t0) >= 100'000ULL) {
            return cleanup(false);
        }

        // Wait for aux timed release after downMs (5 ms)
        holder.PublishScreenRoiStates(atomSnap->generation, &zeroBits, 1U);
        const ULONGLONG relDeadline = GetTickCount64() + 100ULL;
        while (st->syntheticHeldState[VK_LBUTTON].load(std::memory_order_acquire) != 0U) {
            if (GetTickCount64() >= relDeadline) {
                return cleanup(false);
            }
            Sleep(1U);
            sched->EvaluateDynamicAndTimers(te->ReadTsc());
        }
        if (!hub->FlushAndDrainForTest(500U)) {
            return cleanup(false);
        }
    }

    return cleanup(true);
}

[[nodiscard]] bool RunTscCalibrationAndJitterCheck(mask::timing::TimingEngine& te, std::string& outDetail) {
    const uint64_t freq = te.GetTscFrequencyHz();
    if (freq == 0ULL) {
        outDetail = "tscFreq=0";
        return false;
    }

    constexpr int kSamples = 25;
    const uint64_t stepTsc = te.NanosecondsToTsc(500'000ULL); // 0.5 ms
    for (int i = 0; i < kSamples; ++i) {
        const uint64_t target = te.ReadTsc() + stepTsc;
        const uint64_t actual = te.WaitUntilTsc(target);
        te.RecordJitterSampleTsc(target, actual);
    }

    uint64_t p50 = 0, p99 = 0, maxNs = 0;
    te.ComputeJitterPercentiles(p50, p99, maxNs);

    char buf[128]{};
    snprintf(buf, sizeof(buf), "freq=%.2fGHz%s p50=%.2fus p99=%.2fus max=%.2fus",
             static_cast<double>(freq) / 1e9, te.HasInvariantTsc() ? "" : " (varies)",
             static_cast<double>(p50) / 1e3,
             static_cast<double>(p99) / 1e3,
             static_cast<double>(maxNs) / 1e3);
    outDetail = buf;
    return p99 < 15'000'000ULL;
}

template <typename Fn>
bool RunCheck(const char* name, Fn&& fn, int& passed, int& total, std::string& logOut) {
    ++total;
    const bool ok = fn();
    if (ok) {
        ++passed;
    }
    char line[256]{};
    snprintf(line, sizeof(line), "  [%s] %s\n", ok ? "PASS" : "FAIL", name);
    std::printf("%s", line);
    logOut += line;
    return ok;
}

} // namespace

// =====================================================================================
//  CLI Self-Test (`--self-test`) — Zero Skipped Checks
// =====================================================================================

int App::RunSelfTest() noexcept {
    std::printf("Mask v3 Native Engine Self-Test\n");
    std::printf("================================\n");

    int passed = 0;
    int total  = 0;
    std::string logOut;

    std::string tscDetail;
    const bool tscOk = RunTscCalibrationAndJitterCheck(timingEngine_, tscDetail);
    {
        ++total;
        if (tscOk) ++passed;
        char line[256]{};
        snprintf(line, sizeof(line), "  [%s] TSC Calibration & Precision Jitter (%s)\n",
                 tscOk ? "PASS" : "FAIL", tscDetail.c_str());
        std::printf("%s", line);
        logOut += line;
    }

    RunCheck("NativeHidTransport::RunTransportSelfTest (Seqlock, Wire Layouts, Sim-Only)",
             []() noexcept { return mask::hid::NativeHidTransport::RunTransportSelfTest(); },
             passed, total, logOut);
    RunCheck("HID delivery (independent reader, identical frames, sequence wrap)",
             []() noexcept { double rate{}; return mask::hid::NativeHidTransport::RunDeliveryProbe(4096U, rate); },
             passed, total, logOut);

    RunCheck("Windows input (Scan Codes, One Call per Report, Refused Calls, Release)",
             []() noexcept { return mask::hid::WindowsInput::RunSelfTest(); },
             passed, total, logOut);

    RunCheck("MacroRuntime::RunSimdEquivalenceSelfTest (Deadline Scan + SAD 16x16/32x32 AVX2==SSE2)",
             []() noexcept { return mask::runtime::MacroRuntime::RunSimdEquivalenceSelfTest(); },
             passed, total, logOut);

    RunCheck("MacroRuntime::RunRuleRuntimeSelfTest (Tap-Hold, Multi-Tap, Chord, SOCD, 32 Layers, Vars, Bezier, If/Loop)",
             []() noexcept { return mask::runtime::MacroRuntime::RunRuleRuntimeSelfTest(); },
             passed, total, logOut);

    RunCheck("ParallelOutputHub::RunParallelOutputSelfTest (3-Lane MMCSS, Compositor, Preemption, Mouse Lock)",
             []() noexcept { return mask::hid::ParallelOutputHub::RunParallelOutputSelfTest(); },
             passed, total, logOut);
    RunCheck("Registration (Slow/Stalled Device, Full Queues, Stop, No ACK: Every Press and Release Arrives or Is Counted)",
             []() noexcept { return mask::hid::RunRegistrationSelfTest(); },
             passed, total, logOut);

    RunCheck("ParallelRuleScheduler::RunParallelSchedulerSelfTest (32 Workers, Composite Hold+ROI, Re-Trigger, Jitter)",
             []() noexcept { return mask::runtime::ParallelRuleScheduler::RunParallelSchedulerSelfTest(); },
             passed, total, logOut);

    double trigAvgUs = 0.0;
    const bool pixOk = mask::triggers::PixelTriggerEngine::RunTriggerSelfTest(trigAvgUs);
    {
        ++total;
        if (pixOk) ++passed;
        char line[256]{};
        snprintf(line, sizeof(line), "  [%s] PixelTriggerEngine::RunTriggerSelfTest (avgEval=%.3f us)\n",
                 pixOk ? "PASS" : "FAIL", trigAvgUs);
        std::printf("%s", line);
        logOut += line;
    }

    RunCheck("PixelTriggerEngine::RunSaveMigrationSelfTest",
             []() noexcept { return mask::triggers::PixelTriggerEngine::RunSaveMigrationSelfTest(); },
             passed, total, logOut);

    RunCheck("TriggerBot End-to-End (HSV/CIELAB/RGB + ROI Publish + <1ms AlwaysActive/Toggle/Hold Dispatch)",
             []() noexcept { return RunTriggerBotEndToEndSelfTest(); },
             passed, total, logOut);

    RunCheck("AudioTriggerEngine::RunAudioTriggerSelfTest (WASAPI Band Meters + Threshold Hysteresis)",
             []() noexcept { return mask::triggers::AudioTriggerEngine::RunAudioTriggerSelfTest(); },
             passed, total, logOut);

    RunCheck("RemapEngine::RunRemapSelfTest (Per-Device Layer Suppression & Transitions)",
             []() noexcept { return mask::remap::RemapEngine::RunRemapSelfTest(); },
             passed, total, logOut);

    RunCheck("RemapEngine::RunSaveMigrationSelfTest",
             []() noexcept { return mask::remap::RemapEngine::RunSaveMigrationSelfTest(); },
             passed, total, logOut);

    RunCheck("GamepadEngine::RunGamepadSelfTest (Deadzone, Stick-WASD, Gyro, Dual-Stage, Virtual 64B Pack)",
             []() noexcept { return mask::gamepad::GamepadEngine::RunGamepadSelfTest(); },
             passed, total, logOut);

    RunCheck("MacroRecorder::RunRecorderSelfTest (Capture, Quantize, StripMicroPauses, SpeedScale)",
             []() noexcept { return mask::recorder::MacroRecorder::RunRecorderSelfTest(); },
             passed, total, logOut);

    RunCheck("AppSwitcher::RunAppSwitcherSelfTest (Foreground Rule Matching & Fallback)",
             []() noexcept { return mask::switcher::AppSwitcher::RunAppSwitcherSelfTest(); },
             passed, total, logOut);

    RunCheck("RadialOverlay::RunRadialOverlaySelfTest (Per-Pixel Alpha Wheel + Sector Hit-Test)",
             []() noexcept { return mask::ui::RadialOverlay::RunRadialOverlaySelfTest(); },
             passed, total, logOut);

    RunCheck("ComplexSequenceEngine::RunControlFlowSelfTest (Control Flow + Command Approval)",
             []() noexcept { return mask::workflows::ComplexSequenceEngine::RunControlFlowSelfTest(); },
             passed, total, logOut);

    RunCheck("ComplexSequenceEngine::RunSaveMigrationSelfTest",
             []() noexcept { return mask::workflows::ComplexSequenceEngine::RunSaveMigrationSelfTest(); },
             passed, total, logOut);

    RunCheck("Watchdog::RunWatchdogSelfTest (Stall Detection + Panic Chord + Safe Release)",
             []() noexcept { return mask::safety::Watchdog::RunWatchdogSelfTest(); },
             passed, total, logOut);

    RunCheck("Settings v1/v2->v3 Migration (SanitizeSettings + RunSettingsMigrationSelfTest)",
             []() noexcept { return mask::settings::RunSettingsMigrationSelfTest(); },
             passed, total, logOut);

    RunCheck("Legacy Binary Profile Migration (v1/v2/v3 .bin + Atomic Write + SanitizeTrigger)",
             []() noexcept { return storage::RunProfileMigrationSelfTest(); },
             passed, total, logOut);

    RunCheck("Legacy Full-Bank .bin->v3 Migration (profiles*/sequences/triggers/remaps + .bak)",
             []() noexcept { return mask::profile_json_v3::RunLegacyMigrationSelfTest(); },
             passed, total, logOut);

    RunCheck("ProfileJsonV2SelfTest (Legacy v1/v2 JSON Export Upgrade)",
             []() noexcept { return mask::profile_json::RunProfileJsonSelfTest(); },
             passed, total, logOut);

    RunCheck("ProfileJsonV3SelfTest (Schema v3 Roundtrip, Workspace GlobalBase Override, .bak Fallback)",
             []() noexcept { return mask::profile_json_v3::RunProfileJsonV3SelfTest(); },
             passed, total, logOut);

    RunCheck("GraphDocument (Edits, Undo/Redo, Clipboard, Sanitize)",
             []() noexcept { return mask::graph::RunGraphDocumentSelfTest(); },
             passed, total, logOut);

    RunCheck("GraphStore (Bank .bin Atomic Save, JSON v3 Roundtrip, Trust Gate, Legacy Import)",
             []() noexcept { return mask::graph::RunGraphStoreSelfTest(); },
             passed, total, logOut);

    RunCheck("GraphCompiler (Flows, Loops, Branches, Link Settings, Telemetry Slots)",
             []() noexcept { return mask::graph::RunGraphCompilerSelfTest(); },
             passed, total, logOut);

    RunCheck("Inspector (Commands, Clamping, Undo Groups, Titles)",
             []() noexcept { return mask::ui::RunInspectorSelfTest(); },
             passed, total, logOut);

    RunCheck("Canvas (Pan/Zoom, Ports, Ortho Wires, Hit Corridors)",
             []() noexcept { return mask::ui::RunCanvasSelfTest(); },
             passed, total, logOut);

    RunCheck("Handoff (Borrowed Engine Pass, First Press, Inline Send: Nothing Lost, Doubled, Stuck or Late)",
             [this]() noexcept { const bool parts = mask::runtime::RunHandoffSelfTest();
                 return RunHandoffSelfTest() && parts; },
             passed, total, logOut);

    std::printf("--------------------------------\n");
    std::printf("Summary: %d / %d checks passed.\n", passed, total);
    return (passed == total) ? 0 : 1;
}

// =====================================================================================
//  100% Native C++23 End-to-End Benchmark (`--bench`)
// =====================================================================================

int App::RunBenchmark() noexcept {
    auto& transport = mask::hid::NativeHidTransport::Instance();
    bool liveHw = false;
    if (transport.IsProcessElevated() && transport.IsUmdf2DriverInstalled()) {
        if (transport.InitializeLiveHardware(L"logitech-g502-hero", L"keychron-q6", L"xbox-360") &&
            transport.AreControllersLive()) {
            liveHw = true;
        }
    }
    if (!liveHw) {
        if (!transport.InitializeLoopbackBench(false)) {
            std::printf("FAILED: Unable to initialize NativeHidTransport loopback shared memory.\n");
            return 1;
        }
    }

    const char* modeBanner = liveHw
        ? "[Live Native UMDF2 Hardware]"
        : "[Native C++23 UMDF2 Shared-Memory Loopback]";
    std::printf("Mask v3 End-to-End Benchmark %s\n", modeBanner);
    std::printf("Pipeline: InputTriggerEvent -> EngineThreadMain -> ParallelRuleScheduler -> ParallelOutputHub -> NativeHidTransport::SubmitSingleItem\n");

    mask::hid::NativeHidTelemetry initial{};
    transport.QueryTelemetry(initial);
    if (liveHw && !initial.deliverySupported[0]) {
        std::printf("Cannot verify mouse delivery without driver ACK support.\n");
        transport.Shutdown(false);
        return 1;
    }

    // Configure clean isolated rule: VK_'B' -> LMB Click (zero delay for pure pipeline measurement)
    sharedState_.automationPaused.store(false, std::memory_order_release);
    sharedState_.simulateOnly.store(false, std::memory_order_release);
    sharedState_.benchDryRunOutput.store(false, std::memory_order_release);
    sharedState_.inspectorEnabled.store(false, std::memory_order_release);
    sharedState_.armedPollIntervalUs.store(1000U, std::memory_order_release);
    sharedState_.spinPolicy.store(1U, std::memory_order_release); // MaxPrecision spin lead for deterministic latency
    model_.settings.spinPolicy = 1U;

    mask::rules::RuleWorkspace benchWs{};
    benchWs.globalBase.profileId = "bench-global";
    benchWs.globalBase.name      = "Bench Global";
    mask::rules::RuleProfile benchProf{};
    benchProf.profileId      = "bench";
    benchProf.name           = "Bench";
    benchProf.inheritsGlobal = false;
    benchProf.EnsureBaseLayer();

    auto rule = mask::rules::CreateRuleFromTemplate(mask::rules::TemplateKind::SimpleRemap);
    rule.id                          = "bench-remap";
    rule.name                        = "Bench B->LMB";
    rule.enabled                     = true;
    rule.settings.suppressTrigger    = false;
    rule.trigger.type                = mask::rules::TriggerType::Key;
    rule.trigger.vkCode              = 'B';
    rule.trigger.codeStr             = "B";
    rule.trigger.mode                = mask::rules::TriggerMode::Hold;
    rule.actions[0].keyAction.vkCode = VK_LBUTTON;
    rule.actions[0].keyAction.codeStr = "LMB";
    rule.actions[0].keyAction.mode   = mask::rules::KeyActionMode::HoldWhileHeld;
    // Two timed taps need a rule worker; the hold above runs on the coordinator.
    auto tapRule = rule;
    tapRule.id = "bench-taps";
    tapRule.trigger.vkCode = 'N';
    tapRule.trigger.codeStr = "N";
    tapRule.trigger.mode = mask::rules::TriggerMode::Press;
    tapRule.actions[0].keyAction.vkCode = VK_RBUTTON;
    tapRule.actions[0].keyAction.codeStr = "RMB";
    tapRule.actions[0].keyAction.mode = mask::rules::KeyActionMode::Tap;
    tapRule.actions[0].keyAction.downMs = 5.0;
    tapRule.actions[0].keyAction.upMs = 1.0;
    tapRule.actions.push_back(tapRule.actions[0]);
    benchProf.rules.push_back(std::move(rule));
    benchProf.rules.push_back(std::move(tapRule));
    benchWs.profiles = { std::move(benchProf) };
    benchWs.activeProfileIdx = 0U;

    auto snap = mask::runtime::RuleCompiler::CompileWorkspace(benchWs, 1ULL);
    snapshotHolder_.PublishSnapshot(snap, &sharedState_);

    // Start EngineThreadMain (which starts ParallelOutputHub + ParallelRuleScheduler)
    sharedState_.engineRunning.store(true, std::memory_order_release);
    std::atomic<bool> engReady{false};
    engineThread_ = std::thread([this, &engReady]() noexcept { EngineThreadMain(true, &engReady); });

    while (!engReady.load(std::memory_order_acquire)) {
        Sleep(1);
    }

    auto wakeEngine = [this]() noexcept {
        sharedState_.engineWakeSeq.fetch_add(1U, std::memory_order_release);
        if (HANDLE ew = mask::input::GameInputGlobalContext::engineWakeEvent) {
            SetEvent(ew);
        }
    };

    auto stopBench = [&]() noexcept {
        sharedState_.engineRunning.store(false, std::memory_order_release);
        wakeEngine();
        if (engineThread_.joinable()) engineThread_.join();
        transport.Shutdown(false);
    };
    auto failBench = [&](const char* phase) noexcept {
        std::printf("Benchmark failed during %s (queue rejected input or report count mismatch).\n", phase);
        stopBench();
        return 1;
    };

    // Require one submitted report for each edge, including warm-up releases.
    constexpr size_t kWarmup = 10U;
    constexpr size_t kLatencySamples = 500U;
    std::vector<double> latUs(kLatencySamples, 0.0);
    const auto edgeBudget = timingEngine_.NanosecondsToTsc(50'000'000ULL);
    auto expected = transport.SubmittedPackets();
    for (size_t i = 0; i < kWarmup + kLatencySamples; ++i) {
        for (bool down : {true, false}) {
            const auto start = timingEngine_.ReadTsc();
            sharedState_.physicalKeyState['B'].store(down ? 1U : 0U, std::memory_order_release);
            if (!sharedState_.inputEventQueue.try_push(mask::core::InputTriggerEvent{start, 'B', down, {}})) {
                return failBench("input dispatch");
            }
            wakeEngine();
            ++expected;
            while (transport.SubmittedPackets() < expected) {
                if (timingEngine_.ReadTsc() - start >= edgeBudget) return failBench("edge timeout");
                _mm_pause();
            }
            const auto elapsed = timingEngine_.ReadTsc() - start;
            if (transport.SubmittedPackets() != expected) return failBench("edge count");
            if (down && i >= kWarmup) {
                latUs[i - kWarmup] = static_cast<double>(timingEngine_.TscToNanoseconds(elapsed)) / 1000.0;
            }
        }
    }

    std::sort(latUs.begin(), latUs.end());
    const double p50Us = latUs[(kLatencySamples * 50U) / 100U];
    const double p99Us = latUs[(kLatencySamples * 99U) / 100U];
    const double maxUs = latUs.back();

    // Single triggers after a pause, when every thread has gone to sleep: what a player feels.
    for (const uint32_t policy : {0U, 1U}) {
        sharedState_.spinPolicy.store(policy, std::memory_order_release);
        for (const bool worker : {false, true}) {
            constexpr size_t kSparse = 30U;
            std::array<double, kSparse> us{};
            for (size_t i = 0; i < kSparse; ++i) {
                Sleep(70U);
                const uint16_t vk = worker ? 'N' : 'B';
                const auto before = transport.SubmittedPackets();
                const auto start = timingEngine_.ReadTsc();
                for (const bool down : {true, false}) {
                    sharedState_.physicalKeyState[vk].store(down ? 1U : 0U, std::memory_order_release);
                    (void)sharedState_.inputEventQueue.try_push(mask::core::InputTriggerEvent{timingEngine_.ReadTsc(), vk, down, {}});
                    wakeEngine();
                    if (!down) break;
                    while (transport.SubmittedPackets() == before) {
                        if (timingEngine_.ReadTsc() - start >= edgeBudget) return failBench("sparse trigger");
                        _mm_pause();
                    }
                    us[i] = timingEngine_.TscToMicroseconds(timingEngine_.ReadTsc() - start);
                }
                while (transport.SubmittedPackets() < before + (worker ? 4U : 2U)) {
                    if (timingEngine_.ReadTsc() - start >= edgeBudget * 2U) return failBench("sparse release");
                    _mm_pause();
                }
            }
            std::sort(us.begin(), us.end());
            std::printf("  After a pause, %s, %s: median = %.1f us | p90 = %.1f us | max = %.1f us\n",
                policy == 1U ? "max precision" : "auto         ", worker ? "timed rule" : "direct    ",
                us[kSparse / 2U], us[kSparse * 9U / 10U], us.back());
        }
    }

    // 2. 10,000-Click Sustained Throughput (20,000 HID mouse reports through ParallelOutputHub MMCSS lane)
    constexpr uint64_t kClicks  = 10'000ULL;
    constexpr uint64_t kReports = kClicks * 2ULL;

    const uint64_t tpStartPackets = mask::bridge::HIDMaestroHost::SubmittedPackets();
    const uint64_t targetPackets  = tpStartPackets + kReports;
    const uint64_t tpStartTsc     = timingEngine_.ReadTsc();

    const uint64_t tpDeadline = tpStartTsc + timingEngine_.NanosecondsToTsc(10'000'000'000ULL);
    for (uint64_t c = 0ULL; c < kClicks; ++c) {
        if ((c & 255ULL) == 0ULL) {
            while (tpStartPackets + c * 2ULL > transport.SubmittedPackets() + 1536ULL) {
                if (timingEngine_.ReadTsc() >= tpDeadline) return failBench("output backlog");
                _mm_pause();
            }
        }
        if (!outputHub_.SetKeyDown(mask::hid::kHubWorkerBench, 1U, VK_LBUTTON, 0, c * 2ULL + 1ULL) ||
            !outputHub_.SetKeyUp(mask::hid::kHubWorkerBench, 1U, VK_LBUTTON, 0, c * 2ULL + 2ULL)) {
            return failBench("output enqueue");
        }
    }
    while (transport.SubmittedPackets() < targetPackets) {
        if (timingEngine_.ReadTsc() >= tpDeadline) return failBench("output drain");
        _mm_pause();
    }
    if (liveHw) {
        while (transport.WaitAckPending(mask::hid::HidDeviceRole::Mouse)) {
            if (timingEngine_.ReadTsc() >= tpDeadline) return failBench("final driver ACK");
            _mm_pause();
        }
    }
    const auto tpEndTsc = timingEngine_.ReadTsc();
    if (!outputHub_.FlushAndDrainForTest(1000U) ||
        sharedState_.benchLastCompleteToken.load(std::memory_order_acquire) != kReports ||
        sharedState_.activeMouseButtonMask.load(std::memory_order_acquire) != 0U) {
        return failBench("final release");
    }
    const uint64_t tpEndPackets = mask::bridge::HIDMaestroHost::SubmittedPackets();
    const uint64_t actualReports = (tpEndPackets > tpStartPackets)
        ? (tpEndPackets - tpStartPackets)
        : 0ULL;
    const double elapsedSec   = (std::max)(1e-6, static_cast<double>(timingEngine_.TscToNanoseconds(tpEndTsc - tpStartTsc)) / 1e9);
    const double clicksPerSec = static_cast<double>(actualReports / 2ULL) / elapsedSec;
    const double reportsPerSec = static_cast<double>(actualReports) / elapsedSec;

    mask::hid::NativeHidTelemetry finalStats{};
    transport.QueryTelemetry(finalStats);
    if (liveHw && (finalStats.ackTimeouts != initial.ackTimeouts ||
                   !finalStats.deliverySupported[0] ||
                   finalStats.deliveredSeq[0] != finalStats.mouseSeqNo)) {
        return failBench("driver ACK verification");
    }
    stopBench();

    std::printf("  500-Sample E2E Latency : p50 = %.2f us | p99 = %.2f us | max = %.2f us\n", p50Us, p99Us, maxUs);
    std::printf("  10,000-Click Throughput: %.0f clicks/sec (%.0f HID reports/sec in %.2f ms, reports=%llu)\n",
                clicksPerSec, reportsPerSec, elapsedSec * 1000.0, static_cast<unsigned long long>(actualReports));

    if (!liveHw) {
        if (!RunTriggerBenchmarks()) return 1;
        double rate{};
        if (!mask::hid::NativeHidTransport::RunDeliveryProbe(20000U, rate)) {
            std::printf("FAILED: independent loopback receiver verification.\n");
            return 1;
        }
        for (const bool keyboard : {false, true}) {
            for (const bool oldPolicy : {true, false}) {
                const auto r = mask::hid::RunRegistrationBench(keyboard, oldPolicy, 5'000U);
                std::printf("  Registration, slow reader, %s, %s: sent=%llu received=%llu missing=%llu reported lost=%llu (%.0f clicks/s)\n",
                    keyboard ? "keys " : "mouse", oldPolicy ? "old policy" : "now       ",
                    static_cast<unsigned long long>(r.sent), static_cast<unsigned long long>(r.received),
                    static_cast<unsigned long long>(r.sent - (std::min)(r.sent, r.received)),
                    static_cast<unsigned long long>(r.lost), r.seconds > 0.0 ? r.received / 2.0 / r.seconds : 0.0);
            }
        }
        std::printf("  Independent loopback reader: 20000/20000 reports verified in order (%.0f reports/sec)\n", rate);
    }
    return (actualReports == kReports) ? 0 : 1;
}

// =====================================================================================
//  Non-Blocking In-UI Diagnostic Runners (Settings Tab 0)
// =====================================================================================

void App::RunSelfTestInUi(HWND hwnd) noexcept {
    int passed = 0;
    int total  = 0;
    std::wstring summary;

    auto check = [&](const wchar_t* label, bool ok) {
        ++total;
        if (ok) ++passed;
        summary += ok ? L"[PASS] " : L"[FAIL] ";
        summary += label;
        summary += L"\n";
    };

    // No check may type into the user's apps.
    auto& transport = mask::hid::NativeHidTransport::Instance();
    const bool viaWindows = transport.WindowsInputOn();
    transport.SetWindowsInput(false);

    std::string tscDet;
    check(L"TSC Calibration & Jitter", RunTscCalibrationAndJitterCheck(timingEngine_, tscDet));
    check(L"NativeHidTransport (Seqlock + Wire + Sim)", mask::hid::NativeHidTransport::RunTransportSelfTest());
    check(L"MacroRuntime SIMD Equivalence (AVX2==SSE2)", mask::runtime::MacroRuntime::RunSimdEquivalenceSelfTest());
    check(L"MacroRuntime Schema v3 Engine", mask::runtime::MacroRuntime::RunRuleRuntimeSelfTest());
    double trigMs = 0.0;
    check(L"PixelTriggerEngine (ROI + Save Migration)", mask::triggers::PixelTriggerEngine::RunTriggerSelfTest(trigMs) &&
                                                      mask::triggers::PixelTriggerEngine::RunSaveMigrationSelfTest());
    check(L"AudioTriggerEngine (WASAPI Band Trigger)", mask::triggers::AudioTriggerEngine::RunAudioTriggerSelfTest());
    check(L"RemapEngine + GamepadEngine", mask::remap::RemapEngine::RunRemapSelfTest() &&
                                         mask::gamepad::GamepadEngine::RunGamepadSelfTest());
    check(L"Recorder + AppSwitcher + RadialOverlay", mask::recorder::MacroRecorder::RunRecorderSelfTest() &&
                                                     mask::switcher::AppSwitcher::RunAppSwitcherSelfTest() &&
                                                     mask::ui::RadialOverlay::RunRadialOverlaySelfTest());
    check(L"ComplexSequenceEngine", mask::workflows::ComplexSequenceEngine::RunControlFlowSelfTest() &&
                                    mask::workflows::ComplexSequenceEngine::RunSaveMigrationSelfTest());
    check(L"Settings + JSON v2/v3 + Legacy .bin Migrations",
          mask::settings::RunSettingsMigrationSelfTest() &&
          storage::RunProfileMigrationSelfTest() &&
          mask::profile_json_v3::RunLegacyMigrationSelfTest() &&
          mask::profile_json::RunProfileJsonSelfTest() &&
          mask::profile_json_v3::RunProfileJsonV3SelfTest());
    transport.SetWindowsInput(viaWindows);

    wchar_t hdr[96]{};
    swprintf_s(hdr, L"In-UI Self-Test: %d / %d passed (Run --self-test for destructive Watchdog check).\n", passed, total);
    model_.lastSelfTestOutput = std::wstring(hdr) + summary;
    ShowToast(hwnd, (passed == total) ? L"All in-UI self-test checks passed." : L"Some self-test checks failed.");
    if (hwnd != nullptr) InvalidateRect(hwnd, nullptr, FALSE);
}

void App::RunBenchmarkInUi(HWND hwnd) noexcept {
    // Run isolated SIMD + RuleCompiler + MacroRuntime 10k-cycle bench safely without colliding with live GUI transport
    auto st = std::make_unique<mask::core::EngineSharedState>();
    mask::timing::TimingEngine te;
    st->simulateOnly.store(true, std::memory_order_release);
    st->benchDryRunOutput.store(true, std::memory_order_release);
    mask::input::InputDispatcher disp(*st, true);
    mask::runtime::MacroRuntime  rt(*st, te, disp);

    auto rule = mask::rules::CreateRuleFromTemplate(mask::rules::TemplateKind::SimpleRemap);
    rule.enabled                     = true;
    rule.trigger.vkCode              = 'B';
    rule.actions[0].keyAction.vkCode = VK_LBUTTON;
    rule.actions[0].keyAction.mode   = mask::rules::KeyActionMode::HoldWhileHeld;

    mask::rules::RuleProfile prof{};
    prof.EnsureBaseLayer();
    prof.rules.push_back(std::move(rule));
    rt.SetCompiledSnapshot(mask::runtime::RuleCompiler::Compile(prof));

    constexpr size_t kN = 500U;
    std::vector<double> latUs(kN, 0.0);
    for (size_t i = 0U; i < kN; ++i) {
        const uint64_t t0 = te.ReadTsc();
        st->physicalKeyState['B'].store(1U, std::memory_order_release);
        (void)st->inputEventQueue.try_push(mask::core::InputTriggerEvent{t0, 'B', true, {}});
        rt.ProcessPendingQueues(t0);
        rt.EvaluateAndExecute(t0);
        const uint64_t t1 = te.ReadTsc();
        latUs[i] = static_cast<double>(te.TscToNanoseconds(t1 - t0)) / 1000.0;

        st->physicalKeyState['B'].store(0U, std::memory_order_release);
        (void)st->inputEventQueue.try_push(mask::core::InputTriggerEvent{t1, 'B', false, {}});
        rt.ProcessPendingQueues(t1);
        mask::core::OutputBatchItem drop{};
        while (st->outputBatchQueue.try_pop(drop)) {}
    }

    std::sort(latUs.begin(), latUs.end());
    const uint64_t tp0 = te.ReadTsc();
    uint64_t reports = 0ULL;
    for (uint64_t c = 0ULL; c < 10'000ULL; ++c) {
        const uint64_t ts = te.ReadTsc();
        st->physicalKeyState['B'].store(1U, std::memory_order_release);
        (void)st->inputEventQueue.try_push(mask::core::InputTriggerEvent{ts, 'B', true, {}});
        rt.ProcessPendingQueues(ts);
        st->physicalKeyState['B'].store(0U, std::memory_order_release);
        (void)st->inputEventQueue.try_push(mask::core::InputTriggerEvent{ts, 'B', false, {}});
        rt.ProcessPendingQueues(ts);
        mask::core::OutputBatchItem item{};
        while (st->outputBatchQueue.try_pop(item)) {
            ++reports;
        }
    }
    const uint64_t tp1 = te.ReadTsc();
    const double sec = (std::max)(1e-6, static_cast<double>(te.TscToNanoseconds(tp1 - tp0)) / 1e9);

    wchar_t out[256]{};
    swprintf_s(
        out,
        L"[Native C++23 Runtime Bench] p50=%.2f us  p99=%.2f us  max=%.2f us\n10,000 clicks = %.0f clicks/sec (%.0f reports/sec)",
        latUs[(kN * 50U) / 100U],
        latUs[(kN * 99U) / 100U],
        latUs.back(),
        static_cast<double>(reports / 2ULL) / sec,
        static_cast<double>(reports) / sec
    );
    model_.lastBenchOutput = out;
    ShowToast(hwnd, L"Completed Native C++23 latency & throughput benchmark.");
    if (hwnd != nullptr) InvalidateRect(hwnd, nullptr, FALSE);
}

} // namespace mask::app
