// `--bench-latency`: times one trigger through the whole engine, from the queued key event to the written
// report, finely enough to compare two builds by tens of nanoseconds. Run the builds in turn, several times,
// and compare medians. Always uses the loopback device, so nothing is ever clicked or typed.

#include "app/app.hpp"
#include "engine/parallel_output_hub.hpp"
#include "engine/rule_compiler.hpp"
#include "hid/native_hid_transport.hpp"
#include "input/input_pipeline.hpp"

#include <algorithm>
#include <cstdio>
#include <vector>

namespace mask::app {

int App::RunLatencyBenchmark() noexcept {
    using namespace mask::rules;
    auto& transport = mask::hid::NativeHidTransport::Instance();
    if (!transport.InitializeLoopbackBench(false)) {
        std::printf("FAILED: no loopback device.\n");
        return 1;
    }
    sharedState_.automationPaused.store(false);
    sharedState_.simulateOnly.store(false);
    sharedState_.benchDryRunOutput.store(false);
    sharedState_.inspectorEnabled.store(false);
    mask::input::GameInputGlobalContext::sharedState = &sharedState_;

    RuleWorkspace ws{};
    ws.globalBase.profileId = "bench-global";
    RuleProfile prof{};
    prof.profileId = "bench";
    prof.inheritsGlobal = false;
    prof.EnsureBaseLayer();
    const auto add = [&](uint16_t trigger, uint16_t output, TriggerMode mode, KeyActionMode action, double downMs) {
        auto r = CreateRuleFromTemplate(TemplateKind::SimpleRemap);
        r.id = "bench-" + std::to_string(trigger);
        r.enabled = true;
        r.settings.suppressTrigger = false;
        r.trigger.type = TriggerType::Key;
        r.trigger.vkCode = trigger;
        r.trigger.mode = mode;
        r.actions[0].keyAction.vkCode = output;
        r.actions[0].keyAction.mode = action;
        r.actions[0].keyAction.downMs = downMs;
        r.actions[0].keyAction.upMs = 0.0;
        if (action == KeyActionMode::Tap) r.actions.push_back(r.actions[0]); // two taps need a worker
        prof.rules.push_back(std::move(r));
    };
    add('B', VK_LBUTTON, TriggerMode::Hold, KeyActionMode::HoldWhileHeld, 0.0);
    add('N', 'F', TriggerMode::Press, KeyActionMode::Tap, 1.0);
    // What an ordinary profile looks like: rules that must be passed over.
    for (uint16_t vk = VK_F13; vk <= VK_F24; ++vk) add(vk, 'G', TriggerMode::Press, KeyActionMode::Tap, 1.0);
    ws.profiles = {std::move(prof)};
    snapshotHolder_.PublishSnapshot(mask::runtime::RuleCompiler::CompileWorkspace(ws, 1ULL), &sharedState_);

    sharedState_.spinPolicy.store(1U);
    sharedState_.engineRunning.store(true);
    std::atomic<bool> ready{false};
    engineThread_ = std::thread([this, &ready]() noexcept { EngineThreadMain(false, &ready); });
    while (!ready.load()) Sleep(1U);
    const auto priority = GetThreadPriority(GetCurrentThread());
    (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL); // as the input thread's peers

    bool ok = true;
    const uint64_t limit = timingEngine_.NanosecondsToTsc(100'000'000ULL);
    const auto waitFor = [&](uint64_t packets) {
        const uint64_t start = timingEngine_.ReadTsc();
        while (transport.SubmittedPackets() < packets) {
            if (timingEngine_.ReadTsc() - start > limit) return false;
            _mm_pause();
        }
        return true;
    };
    // Returns the time to the first report, and separately what queueing and waking cost the caller.
    const auto edge = [&](uint16_t vk, bool down, uint64_t reports, double& callerNs) {
        const uint64_t before = transport.SubmittedPackets();
        sharedState_.physicalKeyState[vk].store(down ? 1U : 0U);
        const uint64_t t0 = timingEngine_.ReadTsc();
        {
            const mask::input::EngineBorrow borrow; // as every real input source does
            ok = sharedState_.inputEventQueue.try_push(mask::core::InputTriggerEvent{t0, vk, down, {}}) && ok;
            mask::input::WakeEngine();
        }
        const uint64_t t1 = timingEngine_.ReadTsc();
        ok = (reports == 0U || waitFor(before + 1U)) && ok;
        const uint64_t t2 = timingEngine_.ReadTsc();
        ok = (reports == 0U || waitFor(before + reports)) && ok;
        callerNs = static_cast<double>(t1 - t0) * 1e9 / static_cast<double>(timingEngine_.GetTscFrequencyHz());
        return static_cast<double>(t2 - t0) * 1e9 / static_cast<double>(timingEngine_.GetTscFrequencyHz());
    };
    const auto print = [](const char* name, std::vector<double>& ns) {
        std::sort(ns.begin(), ns.end());
        const auto at = [&](double q) { return ns[static_cast<size_t>(q * static_cast<double>(ns.size() - 1U))]; };
        std::printf("%-34s p10 %8.0f  p50 %8.0f  p90 %8.0f ns\n", name, at(0.1), at(0.5), at(0.9));
    };

    std::vector<double> ns{}, caller{};
    double c = 0.0;
    for (uint32_t i = 0; i < 20'000U && ok; ++i) {
        const double t = edge('B', (i & 1U) == 0U, 1U, c);
        if (i >= 200U) { ns.push_back(t); caller.push_back(c); }
    }
    if (ok) {
        print("Busy, direct rule", ns);
        print("Busy, cost to the input thread", caller);
    }
    for (const uint32_t policy : {0U, 1U}) {
        sharedState_.spinPolicy.store(policy);
        std::vector<double> direct{}, worker{};
        for (uint32_t i = 0; i < 120U && ok; ++i) {
            Sleep(12U + i % 5U);
            const double t = edge('B', (i & 1U) == 0U, 1U, c);
            if (i >= 4U) direct.push_back(t);
        }
        for (uint32_t i = 0; i < 100U && ok; ++i) {
            Sleep(12U + i % 5U);
            const double t = edge('N', true, 4U, c); // two taps
            (void)edge('N', false, 0U, c);
            if (i >= 4U) worker.push_back(t);
        }
        if (!ok) break;
        print(policy == 0U ? "Rested, auto, direct rule" : "Rested, max precision, direct rule", direct);
        print(policy == 0U ? "Rested, auto, timed rule" : "Rested, max precision, timed rule", worker);
    }

    (void)SetThreadPriority(GetCurrentThread(), priority);
    sharedState_.engineRunning.store(false);
    mask::input::WakeEngine();
    engineThread_.join();
    transport.Shutdown(false);
    if (!ok) std::printf("FAILED: a report did not arrive.\n");
    return ok ? 0 : 1;
}

} // namespace mask::app
