// Handoff self-test, engine thread: input threads that run the engine's pass themselves while it sleeps. No
// event may wait for the engine's idle timeout, run twice, or make an input thread wait for a stop.

#include "app/app.hpp"
#include "engine/handoff_probe.hpp"
#include "engine/rule_compiler.hpp"
#include "input/input_pipeline.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <vector>

namespace mask::app {

using namespace mask::rules;
using mask::core::HandoffProbe;
using mask::runtime::FrozenThread;
using mask::runtime::HandoffChaos;
using mask::runtime::HandoffDevice;
using mask::runtime::HandoffSpinUs;
using mask::runtime::HandoffUsSince;

bool App::RunHandoffSelfTest() noexcept {
    HandoffDevice device{};
    if (!device.Start()) return false;
    auto& state = sharedState_;
    const auto oldSpin = state.spinPolicy.load();
    const auto oldPoll = state.armedPollIntervalUs.load();
    const auto oldStop = state.globalStopAllVk.load();
    auto* const oldState = mask::input::GameInputGlobalContext::sharedState;
    state.automationPaused.store(false);
    state.simulateOnly.store(false);
    state.benchDryRunOutput.store(false);
    state.inspectorEnabled.store(false);
    state.globalStopAllVk.store(VK_F9);
    state.armedPollIntervalUs.store(20'000U); // the longest idle wait: a lost wake-up costs 20 ms, not 1
    mask::input::GameInputGlobalContext::sharedState = &state;

    RuleWorkspace ws{};
    ws.globalBase.profileId = "handoff-global";
    RuleProfile prof{};
    prof.profileId = "handoff";
    prof.inheritsGlobal = false;
    prof.EnsureBaseLayer();
    const auto add = [&](uint16_t trigger, uint16_t output, KeyActionMode action, double downMs, size_t steps) {
        RuleChain r{};
        r.id = "handoff-" + std::to_string(trigger);
        r.enabled = true;
        r.settings.suppressTrigger = false;
        r.settings.concurrency = ConcurrencyPolicy::Queue;
        r.trigger.vkCode = trigger;
        r.trigger.mode = action == KeyActionMode::HoldWhileHeld ? TriggerMode::Hold : TriggerMode::Press;
        ActionNode a{};
        a.kind = ActionNodeKind::KeyAction;
        a.keyAction.mode = action;
        a.keyAction.vkCode = output;
        a.keyAction.downMs = downMs;
        r.actions.assign(steps, a);
        prof.rules.push_back(std::move(r));
    };
    add('B', VK_LBUTTON, KeyActionMode::HoldWhileHeld, 0.0, 1U);
    add('N', 'F', KeyActionMode::Tap, 0.3, 2U);
    add('M', VK_RBUTTON, KeyActionMode::Tap, 0.0, 1U); // sent by the pass itself
    ws.profiles = {std::move(prof)};
    snapshotHolder_.PublishSnapshot(mask::runtime::RuleCompiler::CompileWorkspace(ws, snapshotHolder_.PublishedGeneration() + 1ULL), &state);

    const auto startEngine = [&] {
        std::atomic<bool> ready{false};
        state.engineRunning.store(true);
        engineThread_ = std::thread([this, &ready]() noexcept { EngineThreadMain(false, &ready); });
        while (!ready.load()) Sleep(1U);
    };
    const auto stopEngine = [&] {
        state.engineRunning.store(false);
        mask::input::WakeEngine();
        if (engineThread_.joinable()) engineThread_.join();
    };
    const auto key = [&](uint16_t vk, bool down, bool borrowed = true) {
        state.physicalKeyState[vk].store(down ? 1U : 0U);
        const mask::core::InputTriggerEvent ev{__rdtsc(), vk, down, {}};
        if (borrowed) {
            const mask::input::EngineBorrow borrow; // as every real input source does
            while (!state.inputEventQueue.try_push(ev)) _mm_pause();
            mask::input::WakeEngine();
        } else {
            while (!state.inputEventQueue.try_push(ev)) _mm_pause();
            mask::input::WakeEngine();
        }
    };
    const auto settle = [&] { // workers done and lanes empty, without waking anyone
        const ULONGLONG until = GetTickCount64() + 1'000U;
        while (GetTickCount64() < until) {
            if (state.inputEventQueue.empty() && ruleScheduler_.GetActiveWorkerCount() == 0U && outputHub_.IsIdle()) {
                HandoffSpinUs(100U);
                return true;
            }
            _mm_pause();
        }
        return false;
    };
    bool ok = true;
    const auto fail = [&](const char* what, double a = 0.0, double b = 0.0) {
        std::printf("    [handoff: engine] %s (%.1f, %.1f)\n", what, a, b);
        ok = false;
    };
    const uint16_t left = HandoffDevice::CodeOf(VK_LBUTTON);

    startEngine();
    Sleep(5U);

    // 1. A press after a rest goes out at once, however long the engine has slept.
    {
        std::vector<double> late;
        for (uint32_t i = 0; i < 90U; ++i) {
            if ((i & 1U) == 0U) Sleep(1U + (i * 7U) % 28U); else HandoffSpinUs((i * 13U) % 400U);
            const size_t before = device.Count();
            const uint64_t t0 = __rdtsc();
            key('B', (i & 1U) == 0U, (i & 2U) == 0U);
            if (!device.WaitForCount(before + 1U, 500U)) { fail("an edge never arrived", i); break; }
            const double us = HandoffUsSince(t0);
            if (us > 12'000.0) late.push_back(us);
        }
        if (late.size() > 1U) fail("presses waited for the idle timeout", static_cast<double>(late.size()), late.front());
    }

    // 2. A stop hotkey lets go at once, and the input thread that brought it does not wait for the workers.
    if (ok) {
        if (!settle()) fail("busy before a stop hotkey");
        const size_t before = device.Count();
        key('B', true);
        if (!device.WaitForCount(before + 1U, 500U)) fail("no press before a stop hotkey");
        const ULONGLONG until = GetTickCount64() + 500U;
        while (!HandoffProbe::WorkerHolds(ruleScheduler_, 0U) && GetTickCount64() < until) _mm_pause();
        Sleep(3U); // the engine is parked again
        double callerUs = 0.0;
        bool released = false;
        {
            FrozenThread worker(HandoffProbe::WorkerThread(ruleScheduler_, 0U));
            const uint64_t t0 = __rdtsc();
            key(VK_F9, true);
            callerUs = HandoffUsSince(t0);
            released = device.WaitForCount(before + 2U, 20U);
        }
        key(VK_F9, false);
        key('B', false);
        if (!settle() || !device.AllUp()) fail("stuck after a stop hotkey");
        if (callerUs > 10'000.0) fail("a stop hotkey held up the input thread, us", callerUs);
        if (!released) fail("a stop hotkey's release waited for the worker");
        key('B', true);
        if (!device.WaitForCount(before + 3U, 200U)) fail("no press after a stop hotkey");
        key('B', false);
        if (!settle()) fail("busy after a stop hotkey");
    }

    // 3. Switching simulation or dry run on and off while a button is down leaves nothing down.
    for (uint32_t i = 0; ok && i < 20U; ++i) {
        auto& flag = (i & 1U) == 0U ? state.simulateOnly : state.benchDryRunOutput;
        key('B', true);
        key('N', true);
        HandoffSpinUs(i * 40U);
        flag.store(true);
        if ((i & 2U) != 0U) key('B', false);
        mask::input::WakeEngine();
        Sleep(2U);
        flag.store(false);
        mask::input::WakeEngine();
        key('B', false);
        key('N', false);
        if (!settle()) fail("busy after a switch", i);
        const size_t before = device.Count();
        key('B', true);
        key('B', false);
        if (!device.WaitForCount(before + 1U, 200U) || !settle() || !device.AllUp()) {
            fail("stuck or silent after a switch", i, static_cast<double>(device.Count() - before));
        }
    }

    // 4. Three input threads, random pauses everywhere, the engine restarted in between.
    if (ok) {
        device.Forget();
        std::atomic<bool> stop{false};
        std::array<uint32_t, 3> presses{};
        constexpr std::array<uint16_t, 3> triggers{'B', 'N', 'M'};
        std::vector<std::thread> sources;
        std::vector<HANDLE> victims;
        for (uint32_t s = 0; s < triggers.size(); ++s) {
            sources.emplace_back([&, s] {
                uint32_t r = 0x9E3779B9U * (s + 1U);
                while (!stop.load()) {
                    r ^= r << 13U; r ^= r >> 17U; r ^= r << 5U;
                    key(triggers[s], true, (r & 7U) != 0U);
                    HandoffSpinUs((r >> 8U) % 60U);
                    key(triggers[s], false, (r & 0x70U) != 0U);
                    ++presses[s];
                    // Slow enough for the timed rule to queue at most one run, long enough for the engine to park.
                    HandoffSpinUs(s == 1U ? 1'500U : 100U + (r >> 16U) % 500U);
                }
            });
            victims.push_back(sources.back().native_handle());
        }
        for (int round = 0; round < 3; ++round) {
            victims.push_back(engineThread_.native_handle());
            victims.push_back(HandoffProbe::WorkerThread(ruleScheduler_, 0U));
            victims.push_back(HandoffProbe::WorkerThread(ruleScheduler_, 1U));
            {
                const HandoffChaos chaos(victims);
                Sleep(250U);
            }
            victims.resize(triggers.size());
            if (round == 1) { // the input threads keep going; what they send meanwhile waits in the queue
                stopEngine();
                HandoffSpinUs(300U);
                if (!device.AllUp()) fail("left down by an engine shutdown");
                startEngine();
            }
        }
        stop.store(true);
        for (auto& t : sources) t.join();
        if (!settle()) fail("busy after the stress run");
        if (!device.AllUp()) fail("stuck key after the stress run");
        const uint16_t f = HandoffDevice::CodeOf('F'), right = HandoffDevice::CodeOf(VK_RBUTTON);
        for (const uint16_t code : {left, f, right}) {
            if (device.Edges(code, true) != device.Edges(code, false)) fail("presses and releases differ", device.Edges(code, true), device.Edges(code, false));
        }
        if (device.Edges(left, true) != presses[0]) fail("held button", device.Edges(left, true), presses[0]);
        if (device.Edges(right, true) != presses[2]) fail("instant tap", device.Edges(right, true), presses[2]);
        std::printf("    handoff stress: %u + %u + %u presses, %zu edges\n", presses[0], presses[1], presses[2], device.Count());
    }

    stopEngine();
    device.Stop();
    snapshotHolder_.PublishSnapshot(nullptr, &state);
    state.spinPolicy.store(oldSpin);
    state.armedPollIntervalUs.store(oldPoll);
    state.globalStopAllVk.store(oldStop);
    mask::input::GameInputGlobalContext::sharedState = oldState;
    return ok;
}

} // namespace mask::app
