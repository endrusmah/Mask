// ParallelOutputHub offline self-test (3 lanes, compositor, preemption, mouse lock).
// Split from parallel_output_hub.cpp: test-only code.

#include "parallel_output_internal.hpp"

namespace mask::hid {

using namespace output_hub_internal;

bool ParallelOutputHub::RunParallelOutputSelfTest() noexcept {
    auto& transport = NativeHidTransport::Instance();
    if (!transport.InitializeLoopbackBench(false)) {
        return false;
    }

    ParallelOutputHub* const prevActiveHub = s_activeHub_.load(std::memory_order_acquire);
    std::unique_ptr<mask::core::EngineSharedState> statePtr(
        new (std::nothrow) mask::core::EngineSharedState());
    std::unique_ptr<mask::timing::TimingEngine> timingPtr(
        new (std::nothrow) mask::timing::TimingEngine());
    if (!statePtr || !timingPtr) {
        transport.Shutdown(false);
        return false;
    }
    mask::core::EngineSharedState& state = *statePtr;
    mask::timing::TimingEngine& timing   = *timingPtr;
    state.benchDryRunOutput.store(false, std::memory_order_release);
    state.simulateOnly.store(false, std::memory_order_release);

    std::unique_ptr<ParallelOutputHub> hubPtr(
        new (std::nothrow) ParallelOutputHub(state, timing));
    if (!hubPtr) {
        transport.Shutdown(false);
        return false;
    }
    ParallelOutputHub& hub = *hubPtr;
    hub.Start();

    bool ok = true;
    auto fail = [&]() noexcept {
        ok = false;
    };

    // Case 1: 3 isolated device lanes (Mouse + Keyboard + Gamepad)
    {
        const uint64_t pkts0 = transport.SubmittedPackets();
        if (!hub.SetKeyDown(0U, 1U, 'W', 0, 1001ULL) ||
            !hub.SetKeyDown(0U, 1U, VK_LBUTTON, 0, 1002ULL) ||
            !hub.SetMouseDelta(0U, 1U, 12, -8, 0, 0, 0, 1003ULL) ||
            !hub.SetGamepadContribution(kHubWorkerGamepad, 1U, 0x1000U, 128U, 0U, 12000, -8000, 0, 0, true, 0)) {
            fail();
        }
        if (!hub.FlushAndDrainForTest(500U)) {
            fail();
        }
        NativeHidTelemetry telem{};
        transport.QueryTelemetry(telem);
        if (transport.SubmittedPackets() < pkts0 + 4ULL ||
            state.syntheticHeldState['W'].load(std::memory_order_acquire) != 1U ||
            state.syntheticHeldState[VK_LBUTTON].load(std::memory_order_acquire) != 1U ||
            state.activeMouseButtonMask.load(std::memory_order_acquire) != mask::bridge::hm::MouseBtn_Left ||
            state.benchLastCompleteToken.load(std::memory_order_acquire) == 0ULL ||
            state.benchCompletedCount.load(std::memory_order_acquire) < 3ULL ||
            telem.mouseSeqNo < 2U || (telem.mouseSeqNo & 1U) != 0U ||
            telem.kbSeqNo < 2U || (telem.kbSeqNo & 1U) != 0U ||
            telem.gamepadSeqNo < 2U || (telem.gamepadSeqNo & 1U) != 0U) {
            fail();
        }
        hub.ReleaseAllOwnedByWorker(0U);
        hub.ReleaseAllOwnedByWorker(kHubWorkerGamepad);
        if (!hub.FlushAndDrainForTest(500U)) {
            fail();
        }
    }

    // Case 2: Idempotent double-down / single-up
    if (ok) {
        const uint64_t pkts0 = transport.SubmittedPackets();
        if (!hub.SetKeyDown(1U, 1U, 'A') || !hub.SetKeyDown(1U, 1U, 'A')) {
            fail();
        }
        if (!hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 1ULL ||
            state.syntheticHeldState['A'].load(std::memory_order_acquire) != 1U) {
            fail();
        }
        if (!hub.SetKeyUp(1U, 1U, 'A') || !hub.SetKeyUp(1U, 1U, 'A')) {
            fail();
        }
        if (!hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 2ULL ||
            state.syntheticHeldState['A'].load(std::memory_order_acquire) != 0U) {
            fail();
        }

        const uint64_t pktsM = transport.SubmittedPackets();
        if (!hub.SetKeyDown(1U, 1U, VK_RBUTTON) || !hub.SetKeyDown(1U, 1U, VK_RBUTTON)) {
            fail();
        }
        if (!hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pktsM + 1ULL ||
            state.activeMouseButtonMask.load(std::memory_order_acquire) != mask::bridge::hm::MouseBtn_Right) {
            fail();
        }
        if (!hub.SetKeyUp(1U, 1U, VK_RBUTTON) || !hub.SetKeyUp(1U, 1U, VK_RBUTTON)) {
            fail();
        }
        if (!hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pktsM + 2ULL ||
            state.activeMouseButtonMask.load(std::memory_order_acquire) != 0U) {
            fail();
        }
    }

    // Case 3: Same-priority OR merge (KB + Gamepad)
    if (ok) {
        const uint64_t pkts0 = transport.SubmittedPackets();
        if (!hub.SetKeyDown(2U, 1U, 'D') || !hub.SetKeyDown(3U, 1U, 'D')) {
            fail();
        }
        if (!hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 1ULL ||
            state.syntheticHeldState['D'].load(std::memory_order_acquire) != 1U) {
            fail();
        }
        if (!hub.SetKeyUp(2U, 1U, 'D')) {
            fail();
        }
        if (!hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 1ULL ||
            state.syntheticHeldState['D'].load(std::memory_order_acquire) != 1U) {
            fail();
        }
        if (!hub.SetKeyUp(3U, 1U, 'D')) {
            fail();
        }
        if (!hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 2ULL ||
            state.syntheticHeldState['D'].load(std::memory_order_acquire) != 0U) {
            fail();
        }

        if (!hub.SetGamepadContribution(4U, 1U, 0x1000U, 0U, 0U, 0, 0, 0, 0, true) ||
            !hub.SetGamepadContribution(5U, 1U, 0x2000U, 0U, 0U, 0, 0, 0, 0, true) ||
            !hub.SetGamepadContribution(4U, 1U, 0U, 0U, 0U, 0, 0, 0, 0, false) ||
            !hub.SetGamepadContribution(5U, 1U, 0U, 0U, 0U, 0, 0, 0, 0, false) ||
            !hub.FlushAndDrainForTest(500U)) {
            fail();
        }
    }

    // Case 4: Higher-priority preemption + lower-priority hold restoration
    if (ok) {
        const uint64_t pkts0 = transport.SubmittedPackets();
        if (!hub.SetKeyDown(6U, 1U, 'E') || !hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 1ULL) {
            fail();
        }
        // Higher tier preempts -> emits Release(RequireAck) + Press = 2 packets
        if (!hub.SetKeyDown(7U, 2U, 'E') || !hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 3ULL ||
            state.syntheticHeldState['E'].load(std::memory_order_acquire) != 1U) {
            fail();
        }
        // Higher tier releases -> emits Release(RequireAck) + Press restoring lower hold = 2 packets
        if (!hub.SetKeyUp(7U, 2U, 'E') || !hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 5ULL ||
            state.syntheticHeldState['E'].load(std::memory_order_acquire) != 1U) {
            fail();
        }
        // Lower tier releases -> emits 1 Release packet -> unheld
        if (!hub.SetKeyUp(6U, 1U, 'E') || !hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 6ULL ||
            state.syntheticHeldState['E'].load(std::memory_order_acquire) != 0U) {
            fail();
        }

        // Same preemption + restoration check on Mouse button
        const uint64_t pktsM = transport.SubmittedPackets();
        if (!hub.SetKeyDown(6U, 0U, VK_LBUTTON) ||
            !hub.SetKeyDown(7U, 3U, VK_LBUTTON) ||
            !hub.SetKeyUp(7U, 3U, VK_LBUTTON) ||
            !hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pktsM + 5ULL ||
            state.activeMouseButtonMask.load(std::memory_order_acquire) != mask::bridge::hm::MouseBtn_Left) {
            fail();
        }
        if (!hub.SetKeyUp(6U, 0U, VK_LBUTTON) || !hub.FlushAndDrainForTest(500U) ||
            state.activeMouseButtonMask.load(std::memory_order_acquire) != 0U) {
            fail();
        }
    }

    // Case 5: exclusiveMouseLock
    if (ok) {
        hub.SetExclusiveMouseLock(8U, 2U, true);
        if (!hub.FlushAndDrainForTest(500U)) {
            fail();
        }
        const uint64_t pkts0 = transport.SubmittedPackets();
        if (hub.SetMouseDelta(9U, 1U, 40, 40)) {
            fail(); // Strictly lower tier must be blocked
        }
        if (!hub.SetMouseDelta(8U, 2U, 10, -5)) {
            fail(); // Lock holder at tier 2 allowed
        }
        if (!hub.SetMouseDelta(10U, 3U, 5, 5)) {
            fail(); // Strictly higher tier 3 allowed
        }
        if (!hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 2ULL) {
            fail();
        }
        hub.SetExclusiveMouseLock(8U, 2U, false);
        if (!hub.SetMouseDelta(9U, 1U, 20, 20) ||
            !hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 3ULL) {
            fail();
        }
    }

    // Case 6: ReleaseAllOwnedByWorker + SeamlessSwap + ReleaseActiveHubNeutral
    if (ok) {
        if (!hub.SetKeyDown(11U, 2U, 'Q') ||
            !hub.SetKeyDown(11U, 2U, 'R') ||
            !hub.SetKeyDown(11U, 2U, VK_MBUTTON) ||
            !hub.SetGamepadContribution(11U, 2U, 0x4000U, 0U, 255U, 0, 0, 0, 0, true)) {
            fail();
        }
        hub.SetExclusiveMouseLock(11U, 2U, true);
        if (!hub.SetKeyDown(12U, 1U, 'Q') || !hub.SetKeyDown(12U, 1U, 'Z')) {
            fail();
        }
        if (!hub.FlushAndDrainForTest(500U)) {
            fail();
        }

        hub.ReleaseAllOwnedByWorker(11U);
        if (!hub.FlushAndDrainForTest(500U)) {
            fail();
        }
        if (state.syntheticHeldState['R'].load(std::memory_order_acquire) != 0U ||
            state.syntheticHeldState['Q'].load(std::memory_order_acquire) != 1U ||
            state.syntheticHeldState['Z'].load(std::memory_order_acquire) != 1U ||
            state.activeMouseButtonMask.load(std::memory_order_acquire) != 0U ||
            !hub.SetMouseDelta(12U, 1U, 3, 3) ||
            !hub.FlushAndDrainForTest(500U)) {
            fail();
        }

        const uint64_t pktsSwap = transport.SubmittedPackets();
        if (!hub.SetSeamlessSwap(12U, 1U, 'Z', 'X') ||
            !hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pktsSwap + 1ULL ||
            state.syntheticHeldState['Z'].load(std::memory_order_acquire) != 0U ||
            state.syntheticHeldState['X'].load(std::memory_order_acquire) != 1U) {
            fail();
        }

        ParallelOutputHub::ReleaseActiveHubNeutral();
        if (!hub.FlushAndDrainForTest(500U) ||
            state.syntheticHeldState['Q'].load(std::memory_order_acquire) != 0U ||
            state.syntheticHeldState['X'].load(std::memory_order_acquire) != 0U ||
            state.activeMouseButtonMask.load(std::memory_order_acquire) != 0U) {
            fail();
        }
    }

    // A full ring with only one free entry must not expose half a tap.
    if (ok) {
        mask::core::SPSCQueue<uint32_t, 4> q;
        uint32_t v{};
        if (!q.try_push(9) || !q.try_push_pair(1,2) || q.try_push_pair(3,4) || q.size_approx() != 3 ||
            !q.try_push(8) || q.try_push(7) || q.size_approx() != 4 || !q.try_pop(v) || v != 9 || !q.try_pop(v) || v != 1 ||
            !q.try_pop(v) || v != 2 || !q.try_pop(v) || v != 8 || !q.empty() || !q.try_push(3) || !q.try_push_pair(4,5) ||
            !q.try_pop(v) || v != 3 || !q.try_pop(v) || v != 4 || !q.try_pop(v) || v != 5 || !q.empty()) fail();
        const auto before = transport.SubmittedPackets();
        if (!hub.SetKeyDown(2,1,'K') || !hub.TapInstant(3,1,'K',-1) ||
            !hub.TapInstant(3,1,'J',-1) || !hub.TapInstant(3,1,VK_LBUTTON,-1) ||
            !hub.FlushAndDrainForTest(1000) || transport.SubmittedPackets() != before + 7 || // a tap on a held key is a release and a press
            !state.syntheticHeldState['K'].load() || state.syntheticHeldState['J'].load() ||
            state.activeMouseButtonMask.load() || !hub.SetKeyUp(2,1,'K') ||
            !hub.FlushAndDrainForTest(1000)) fail();
    }

    // Cross multiple FIFO wraps without pacing the producer. Check both
    // edges of each click were submitted and no synthetic hold remains.
    if (ok) {
        const auto before = transport.SubmittedPackets();
        constexpr size_t clicks = 2 * kHubLaneFifoCapacity;
        for (size_t i = 0; i < clicks && ok; ++i) {
            ok = hub.SetKeyDown(11U, 1U, VK_LBUTTON) && hub.SetKeyUp(11U, 1U, VK_LBUTTON);
        }
        if (!hub.FlushAndDrainForTest(2000U) ||
            transport.SubmittedPackets() != before + 2 * clicks ||
            state.activeMouseButtonMask.load(std::memory_order_acquire) != 0U) fail();
    }

    hub.Shutdown();
    s_activeHub_.store(prevActiveHub, std::memory_order_release);
    transport.Shutdown(false);
    return ok;
}

} // namespace mask::hid
