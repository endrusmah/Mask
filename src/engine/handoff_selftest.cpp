// Handoff self-test, scheduler and output hub: a press sent before its worker wakes, a release sent before it
// notices the key came up, and reports sent by the thread that queued them. Each must reach the device once.

#include "engine/handoff_probe.hpp"
#include "engine/rule_compiler.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>

namespace mask::runtime {

namespace {

using namespace mask::rules;
using mask::core::HandoffProbe;
using mask::hid::HubSubmit;

struct Rig {
    std::unique_ptr<mask::core::EngineSharedState> state{std::make_unique<mask::core::EngineSharedState>()};
    std::unique_ptr<mask::timing::TimingEngine>    timing{std::make_unique<mask::timing::TimingEngine>()};
    std::unique_ptr<mask::hid::ParallelOutputHub>  hub{std::make_unique<mask::hid::ParallelOutputHub>(*state, *timing)};
    std::unique_ptr<ParallelRuleScheduler>         sched{std::make_unique<ParallelRuleScheduler>(*state, *timing, *hub)};
    HandoffDevice device{};
    uint64_t      generation{0ULL};

    [[nodiscard]] bool Start() {
        if (!device.Start()) return false;
        hub->Start();
        sched->Start();
        Sleep(5U); // every worker and lane is parked
        return true;
    }
    ~Rig() {
        sched->Shutdown();
        hub->Shutdown();
        device.Stop();
    }

    void Use(std::vector<RuleChain> rules) {
        RuleProfile prof{};
        prof.EnsureBaseLayer();
        prof.rules = std::move(rules);
        auto snap = std::make_shared<CompiledRuleSnapshot>(*RuleCompiler::Compile(prof));
        snap->generation = ++generation;
        sched->SetCompiledSnapshot(std::move(snap));
        device.Forget();
    }
    void Key(uint16_t vk, bool down) noexcept { // one engine pass, as after a real key event
        state->physicalKeyState[vk].store(down ? 1U : 0U);
        const uint64_t now = timing->ReadTsc();
        (void)state->inputEventQueue.try_push(mask::core::InputTriggerEvent{now, vk, down, {}});
        sched->CoordinatorTick(now);
    }
    [[nodiscard]] bool Quiet(uint32_t timeoutMs = 1'000U) {
        const ULONGLONG until = GetTickCount64() + timeoutMs;
        while (sched->GetActiveWorkerCount() != 0U) {
            if (GetTickCount64() > until) return false;
            _mm_pause();
        }
        if (!hub->FlushAndDrainForTest(timeoutMs)) return false;
        HandoffSpinUs(50U); // the last report is still on its way through the device
        return true;
    }
};

[[nodiscard]] ActionNode KeyStep(KeyActionMode mode, uint16_t vk, double downMs = 0.0, double upMs = 0.0) {
    ActionNode a{};
    a.kind = ActionNodeKind::KeyAction;
    a.keyAction.mode = mode;
    a.keyAction.vkCode = vk;
    a.keyAction.downMs = downMs;
    a.keyAction.upMs = upMs;
    return a;
}

[[nodiscard]] RuleChain Rule(uint16_t trigger, TriggerMode mode, std::vector<ActionNode> actions,
                             ConcurrencyPolicy policy = ConcurrencyPolicy::Restart) {
    RuleChain r{};
    r.id = "handoff-" + std::to_string(trigger);
    r.enabled = true;
    r.trigger.vkCode = trigger;
    r.trigger.mode = mode;
    r.settings.concurrency = policy;
    r.actions = std::move(actions);
    return r;
}

[[nodiscard]] bool Fail(const char* what, double a = 0.0, double b = 0.0) {
    std::printf("    %s (%.1f, %.1f)\n", what, a, b);
    return false;
}

constexpr uint16_t kF = 'F';

// Exactly `times` presses, each followed by its release, and nothing left down.
[[nodiscard]] bool Tapped(const HandoffDevice& d, uint16_t vk, uint32_t times) {
    const uint16_t code = HandoffDevice::CodeOf(vk);
    return d.Edges(code, true) == times && d.Edges(code, false) == times && d.AllUp();
}

// The key comes up before the worker has even woken for the press.
[[nodiscard]] bool CancelledBeforeTheWorkerWakes(Rig& rig) {
    rig.Use({Rule('Q', TriggerMode::Hold, {KeyStep(KeyActionMode::HoldWhileHeld, kF)})});
    {
        FrozenThread worker(HandoffProbe::WorkerThread(*rig.sched, 0U));
        rig.Key('Q', true);
        const bool pressed = rig.device.WaitForCount(1U, 100U);
        rig.Key('Q', false);
        worker.Thaw();
        if (!pressed) return Fail("the press waited for the worker");
    }
    if (!rig.Quiet() || !Tapped(rig.device, kF, 1U)) return Fail("cancel before wake", static_cast<double>(rig.device.Count()));
    return true;
}

// The same key again at once, before the last run's worker has noticed that it is over.
[[nodiscard]] bool QuickPressesAllCount(Rig& rig) {
    const uint16_t code = HandoffDevice::CodeOf(kF);
    for (const auto policy : {ConcurrencyPolicy::Restart, ConcurrencyPolicy::Ignore, ConcurrencyPolicy::Queue, ConcurrencyPolicy::Parallel}) {
        rig.Use({Rule('Q', TriggerMode::Hold, {KeyStep(KeyActionMode::HoldWhileHeld, kF)}, policy)});
        for (uint32_t i = 0; i < 200U; ++i) {
            rig.Key('Q', true);
            HandoffSpinUs(i % 40U);
            rig.Key('Q', false);
            if ((i & 7U) == 0U && !rig.Quiet()) return Fail("stuck after a short press");
        }
        if (!rig.Quiet() || !rig.device.AllUp()) return Fail("stuck key after short presses");
        if (rig.device.Edges(code, true) != 200U) {
            std::printf("    policy %u: %u of 200 quick presses arrived\n", static_cast<unsigned>(policy), rig.device.Edges(code, true));
            return false;
        }
    }
    return true;
}

// Letting go must not wait for a worker that is slow to wake.
[[nodiscard]] bool ReleaseDoesNotWaitForTheWorker(Rig& rig) {
    rig.Use({Rule('Q', TriggerMode::Hold, {KeyStep(KeyActionMode::HoldWhileHeld, kF)})});
    rig.Key('Q', true);
    const ULONGLONG until = GetTickCount64() + 500U;
    while (!HandoffProbe::WorkerHolds(*rig.sched, 0U) && GetTickCount64() < until) _mm_pause();
    bool released = false;
    {
        FrozenThread worker(HandoffProbe::WorkerThread(*rig.sched, 0U));
        rig.Key('Q', false);
        released = rig.device.WaitForCount(2U, 30U);
    }
    if (!rig.Quiet() || !Tapped(rig.device, kF, 1U)) return Fail("release twice or not at all", static_cast<double>(rig.device.Count()));
    return released || Fail("the release waited for the worker");
}

// The worker only learns of the press later, but the hold counts from the press.
[[nodiscard]] bool HoldLengthIgnoresALateWorker(Rig& rig) {
    const auto tap = KeyStep(KeyActionMode::Tap, kF, 20.0, 1.0);
    rig.Use({Rule('Q', TriggerMode::Press, {tap, tap})});
    double best = 1e9; // the shortest of a few: a busy PC can only make a hold longer
    for (int i = 0; i < 3; ++i) {
        rig.device.Forget();
        {
            FrozenThread worker(HandoffProbe::WorkerThread(*rig.sched, 0U));
            rig.Key('Q', true);
            HandoffSpinUs(5'000U);
        }
        rig.Key('Q', false);
        if (!rig.Quiet() || !Tapped(rig.device, kF, 2U)) return Fail("late worker: taps", static_cast<double>(rig.device.Count()));
        const double us = HandoffUsSince(rig.device.At(0U).tsc) - HandoffUsSince(rig.device.At(1U).tsc);
        if (us < 18'500.0) return Fail("a 20 ms hold came out short, us", us);
        best = (std::min)(best, us);
    }
    return best < 22'000.0 || Fail("a late worker stretched a 20 ms hold, us", best);
}

// A backed-up lane for one kind of key must not hold up the engine, which serves every rule.
[[nodiscard]] bool FullOtherLaneDoesNotBlockTheEngine(Rig& rig) {
    const auto tap = KeyStep(KeyActionMode::Tap, kF, 1.0, 1.0);
    rig.Use({Rule('Q', TriggerMode::Press, {tap, tap})});
    if (!HandoffProbe::BlockWindowsLane(*rig.hub)) return Fail("could not fill the lane");
    const uint64_t t0 = __rdtsc();
    rig.Key('Q', true);
    const double us = HandoffUsSince(t0);
    HandoffProbe::UnblockWindowsLane(*rig.hub);
    rig.Key('Q', false);
    if (!rig.Quiet(3'000U) || !Tapped(rig.device, kF, 2U)) return Fail("full lane: taps", static_cast<double>(rig.device.Count()));
    return us < 10'000.0 || Fail("a full lane held up the engine, us", us);
}

[[nodiscard]] bool FirstStepsOfEveryKind(Rig& rig) {
    const auto wheel = KeyStep(KeyActionMode::Tap, mask::core::kVkWheelUp, 1.0, 1.0);
    rig.Use({Rule('Q', TriggerMode::Press, {wheel, wheel, wheel})});
    rig.Key('Q', true);
    if (!rig.Quiet() || rig.device.Wheel() != 3) return Fail("wheel ticks", rig.device.Wheel(), 3.0);
    rig.Key('Q', false);

    ActionNode start{}, end{};
    start.kind = ActionNodeKind::LoopStart;
    start.loopStart.count = 3U;
    end.kind = ActionNodeKind::LoopEnd;
    const auto tap = KeyStep(KeyActionMode::Tap, kF, 1.0, 1.0);
    rig.Use({Rule('Q', TriggerMode::Press, {start, tap, end}),
             Rule('W', TriggerMode::Press, {tap, start, tap, end})});
    rig.Key('Q', true);
    if (!rig.Quiet() || !Tapped(rig.device, kF, 3U)) return Fail("loop first", static_cast<double>(rig.device.Count()), 6.0);
    rig.device.Forget();
    rig.Key('W', true);
    if (!rig.Quiet() || !Tapped(rig.device, kF, 4U)) return Fail("loop after a press", static_cast<double>(rig.device.Count()), 8.0);

    // Instant taps, with the next step on the same key.
    const auto instant = KeyStep(KeyActionMode::Tap, VK_LBUTTON);
    rig.Use({Rule('Q', TriggerMode::Press, {instant, instant, instant})});
    for (int i = 0; i < 20; ++i) {
        rig.Key('Q', true);
        if (!rig.Quiet()) return Fail("instant taps: stuck");
        rig.Key('Q', false);
    }
    if (!Tapped(rig.device, VK_LBUTTON, 60U)) return Fail("instant taps", static_cast<double>(rig.device.Count()), 120.0);

    auto locked = Rule('Q', TriggerMode::Press, {tap, tap});
    locked.settings.exclusiveMouseLock = true;
    rig.Use({locked});
    rig.Key('Q', true);
    if (!rig.Quiet() || !Tapped(rig.device, kF, 2U)) return Fail("exclusive mouse", static_cast<double>(rig.device.Count()), 4.0);
    return true;
}

// The keyboard takes six keys: a seventh press waits for room, once.
[[nodiscard]] bool SevenKeysDown(Rig& rig) {
    const auto tap = KeyStep(KeyActionMode::Tap, kF, 1.0, 1.0);
    rig.Use({Rule('Q', TriggerMode::Press, {tap, tap})});
    for (uint16_t vk = '1'; vk <= '6'; ++vk) (void)rig.hub->SetKeyDown(mask::hid::kHubWorkerBench, 1U, vk);
    rig.Key('Q', true);
    Sleep(5U);
    const uint32_t early = rig.device.Edges(HandoffDevice::CodeOf(kF), true);
    (void)rig.hub->SetKeyUp(mask::hid::kHubWorkerBench, 1U, '1');
    const bool quiet = rig.Quiet();
    rig.hub->ReleaseAllOwnedByWorker(mask::hid::kHubWorkerBench);
    rig.Key('Q', false);
    if (!quiet || !rig.Quiet() || early != 0U || !Tapped(rig.device, kF, 2U)) {
        return Fail("seventh key", early, rig.device.Edges(HandoffDevice::CodeOf(kF), true));
    }
    return true;
}

// Triggers that land anywhere in a run, its last instant included.
[[nodiscard]] bool EveryPolicyKeepsItsPresses(Rig& rig) {
    const auto tap = KeyStep(KeyActionMode::Tap, kF, 0.4, 0.1);
    const uint16_t code = HandoffDevice::CodeOf(kF);
    const HandoffChaos atHandoffs({});
    for (const auto policy : {ConcurrencyPolicy::Queue, ConcurrencyPolicy::Restart, ConcurrencyPolicy::Parallel, ConcurrencyPolicy::Cancel}) {
        rig.Use({Rule('Q', TriggerMode::Press, {tap, tap}, policy)});
        for (uint32_t i = 0; i < 150U; ++i) {
            rig.device.Forget();
            rig.Key('Q', true);
            if (policy == ConcurrencyPolicy::Queue && (i & 1U) != 0U) {
                (void)rig.device.WaitForCount(4U, 200U); // the run is about to end
                HandoffSpinUs(100U + i % 7U);
            } else {
                HandoffSpinUs((i * 37U) % 1'100U);
            }
            rig.Key('Q', true);
            const bool quiet = rig.Quiet();
            const uint32_t downs = rig.device.Edges(code, true), ups = rig.device.Edges(code, false);
            const bool enough = policy == ConcurrencyPolicy::Queue ? downs == 4U : downs >= 1U;
            if (!quiet || !enough || downs != ups || !rig.device.AllUp()) {
                std::printf("    policy %u, round %u: %u presses, %u releases, quiet %d\n",
                    static_cast<unsigned>(policy), i, downs, ups, quiet ? 1 : 0);
                return false;
            }
        }
        rig.Key('Q', false);
    }
    return true;
}

// Several threads press, release and tap while threads stop at random. Each owns two buttons or keys, so what
// the device saw of them must be exactly what was asked for.
[[nodiscard]] bool ManyProducers(Rig& rig) {
    rig.Use({});
    constexpr std::array<std::array<uint16_t, 2>, 3> own{{{VK_LBUTTON, 'A'}, {VK_RBUTTON, 'S'}, {VK_MBUTTON, 'D'}}};
    std::array<std::array<uint32_t, 2>, 3> asked{};
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> late{0U};
    std::vector<std::thread> producers;
    std::vector<HANDLE> victims{HandoffProbe::LaneThread(*rig.hub, 0U), HandoffProbe::LaneThread(*rig.hub, 1U)};
    for (uint32_t p = 0; p < own.size(); ++p) {
        producers.emplace_back([&, p] {
            uint32_t r = 0x9E3779B9U * (p + 1U);
            const auto worker = static_cast<uint8_t>(40U + p);
            while (!stop.load()) {
                r ^= r << 13U; r ^= r >> 17U; r ^= r << 5U;
                const uint32_t which = (r >> 4U) & 1U;
                const uint16_t vk = own[p][which];
                if ((r & 1U) != 0U) {
                    if (rig.hub->TapInstant(worker, 1U, vk, -1)) ++asked[p][which];
                } else if (rig.hub->SetKeyDown(worker, 1U, vk)) {
                    ++asked[p][which];
                    if ((r & 0x700U) == 0U) HandoffSpinUs(300U);
                    if (!rig.hub->SetKeyUp(worker, 1U, vk)) late.fetch_add(1U);
                }
                if ((r & 0x3000U) == 0U) HandoffSpinUs((r >> 16U) % 400U); // long enough for the lanes to park
            }
        });
        victims.push_back(producers.back().native_handle());
    }
    {
        const HandoffChaos chaos(victims);
        Sleep(400U);
        stop.store(true);
        for (auto& t : producers) t.join();
    }
    // Nobody pokes the lanes here: whatever is still queued must go out by itself.
    size_t expected = 0U;
    for (const auto& pair : asked) expected += 2U * (pair[0] + pair[1]);
    (void)rig.device.WaitForCount(expected, 2'000U);
    for (uint32_t p = 0; p < own.size(); ++p) {
        for (uint32_t k = 0; k < 2U; ++k) {
            if (!Tapped(rig.device, own[p][k], asked[p][k])) {
                return Fail("many producers", rig.device.Edges(HandoffDevice::CodeOf(own[p][k]), true), asked[p][k]);
            }
        }
    }
    return late.load() == 0U || Fail("a release was refused", late.load());
}

// Shutting down in the middle of traffic, and starting again, leaves nothing down.
[[nodiscard]] bool RestartMidTraffic(Rig& rig) {
    const auto tap = KeyStep(KeyActionMode::Tap, kF, 0.3, 0.1);
    for (int i = 0; i < 4; ++i) {
        rig.Use({Rule('Q', TriggerMode::Hold, {KeyStep(KeyActionMode::HoldWhileHeld, VK_LBUTTON)}),
                 Rule('W', TriggerMode::Press, {tap, tap, tap})});
        rig.Key('Q', true);
        rig.Key('W', true);
        HandoffSpinUs(static_cast<uint32_t>(i) * 250U);
        rig.sched->Shutdown();
        rig.hub->Shutdown();
        HandoffSpinUs(200U);
        if (!rig.device.AllUp()) return Fail("left down by a shutdown", i);
        rig.hub->Start();
        rig.sched->Start();
        rig.device.Forget();
        rig.Key('Q', false);
        rig.Key('Q', true);
        rig.Key('Q', false);
        if (!rig.Quiet() || !Tapped(rig.device, VK_LBUTTON, 1U)) return Fail("no press after a restart", static_cast<double>(rig.device.Count()));
    }
    return true;
}

} // namespace

bool RunHandoffSelfTest() {
    struct Test { const char* name; bool (*run)(Rig&); };
    constexpr Test tests[]{
        {"cancelled before the worker wakes", &CancelledBeforeTheWorkerWakes},
        {"quick presses", &QuickPressesAllCount},
        {"release does not wait for the worker", &ReleaseDoesNotWaitForTheWorker},
        {"hold length", &HoldLengthIgnoresALateWorker},
        {"full lane", &FullOtherLaneDoesNotBlockTheEngine},
        {"first steps", &FirstStepsOfEveryKind},
        {"seven keys", &SevenKeysDown},
        {"concurrency policies", &EveryPolicyKeepsItsPresses},
        {"many producers", &ManyProducers},
        {"restart", &RestartMidTraffic},
    };
    bool ok = true;
    for (const auto& t : tests) {
        Rig rig{};
        if (!rig.Start()) return Fail("start");
        const uint64_t t0 = __rdtsc();
        const bool passed = t.run(rig);
        if (!passed || HandoffUsSince(t0) > 3e6) std::printf("    [handoff: %s] %s, %.0f ms\n", t.name, passed ? "ok" : "FAILED", HandoffUsSince(t0) / 1e3);
        ok = passed && ok;
    }
    return ok;
}

} // namespace mask::runtime
