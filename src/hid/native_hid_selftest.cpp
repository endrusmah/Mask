// NativeHidTransport self-tests: seqlock delivery probe, wire layouts, simulate-only mode.
// Split from native_hid_transport.cpp: test-only code, kept out of the runtime parts.

#include "native_hid_internal.hpp"

namespace mask::hid {

using namespace hid_internal;

// =====================================================================================
//  Self-Test (Seqlock Atomicity, Encoders, Win32 Loopback Signaling, Simulate-Only)
// =====================================================================================

// Separate reader, anonymous Win32 mappings only. Start near wrap and
// include repeated, byte-identical frames as well as down/up transitions.
bool NativeHidTransport::RunDeliveryProbe(uint32_t count, double& rate) noexcept {
    rate = 0;
    if (count < 8 || count % 4 != 0) return false;
    NativeHidTransport probe;
    if (!probe.InitializeLoopbackBench(true)) return false;
    auto& slot = probe.slots_[0];
    if (!slot.ackView || !slot.ackEvent) return false;
    slot.signalMapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                           0, sizeof(HIDMaestroSharedSignal), nullptr);
    if (!slot.signalMapping) return false;
    slot.signalView = static_cast<HIDMaestroSharedSignal*>(
        MapViewOfFile(slot.signalMapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(HIDMaestroSharedSignal)));
    if (!slot.signalView) return false;
    auto& signal = *slot.signalView;
    signal.layout = 1;
    signal.driverCaps = kSignalCapInputWaiters;
    auto& ack = *const_cast<HIDMaestroSharedAck*>(slot.ackView);
    auto& input = *slot.inputView;
    constexpr uint32_t seed = 0xfffffff8U;
    slot.localSeqNo = input.seqNo = ack.deliveredSeq = seed;
    const auto initialEpoch = slot.tagEpoch;
    probe.SetAckWaitEnabled(true, 50U);
    slot.lastWriteTsc = 1ULL; // the seeded sequence stands for a frame already written
    const auto deadline = GetTickCount64() + 10000ULL;
    std::atomic<bool> failed{false};
    std::atomic<bool> ready{false};
    const auto buttons = [](uint32_t i) { return (i % 4U < 2U) ? 1U : 0U; };
    uint32_t received = 0;
    std::thread reader([&] {
        uint32_t last = seed;
        uint64_t lastTag = static_cast<uint64_t>(initialEpoch) << 32 | seed;
        ready.store(true, std::memory_order_release);
        while (received < count && !failed.load(std::memory_order_acquire)) {
            const auto handoff = std::atomic_ref<uint32_t>(signal.inputHandoff).load(std::memory_order_acquire);
            if (handoff == 0 || handoff == last || (handoff & 1U)) {
                if (GetTickCount64() >= deadline) break;
                _mm_pause();
                continue;
            }
            const auto seq = std::atomic_ref<uint32_t>(input.seqNo).load(std::memory_order_acquire);
            if (handoff != seq) break;
            const auto tag = slot.reportTag.load(std::memory_order_acquire);
            const uint8_t expected[8]{static_cast<uint8_t>(buttons(received))};
            if (seq != NextEvenSeq(last + 1U) || tag <= lastTag ||
                static_cast<uint32_t>(tag) != seq || (tag >> 62) != 1U ||
                input.extendedReportSize != 8 ||
                std::memcmp(input.extendedReportData, expected, sizeof(expected)) != 0 ||
                std::atomic_ref<uint32_t>(input.seqNo).load(std::memory_order_acquire) != seq) break;
            last = seq;
            lastTag = tag;
            ++received;
            std::atomic_ref<uint32_t>(ack.deliveredSeq).store(seq, std::memory_order_release);
            // Wake parked writers periodically. The fast path must also work
            // when only the shared acknowledgment changes.
            if ((received & 63U) == 0U) (void)SetEvent(slot.ackEvent);
        }
        if (received != count) failed.store(true, std::memory_order_release);
    });
    while (!ready.load(std::memory_order_acquire)) SwitchToThread();
    LARGE_INTEGER start{}, finish{}, frequency{};
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    for (uint32_t i = 0; i < count; ++i) {
        if (failed.load(std::memory_order_acquire) || GetTickCount64() >= deadline ||
            !probe.SubmitMouse(NativeMouseReport{buttons(i)}) ||
            probe.ackTimeouts_.load(std::memory_order_relaxed) != 0) {
            failed.store(true, std::memory_order_release);
            break;
        }
    }
    reader.join();
    QueryPerformanceCounter(&finish);
    if (failed.load() || received != count || probe.SubmittedPackets() != count ||
        probe.WaitAckPending(HidDeviceRole::Mouse) || finish.QuadPart <= start.QuadPart) return false;
    rate = static_cast<double>(count) * frequency.QuadPart / (finish.QuadPart - start.QuadPart);
    return true;
}

bool NativeHidTransport::RunTransportSelfTest() noexcept {
    // 1. Verify NextEvenSeq wrap-around (skipping 0 -> 2).
    if (NextEvenSeq(1U) != 2U || NextEvenSeq(0xFFFFFFFFU) != 2U) {
        return false;
    }

    // 2. Verify Logitech G502 HERO 8-byte mouse wire layout (exact match to HIDMaestro.Core).
    {
        uint8_t frame[8]{};
        EncodeMouseG502Frame8(0x0003U, 123, -45, 1, -2, frame);
        const uint8_t expected[8]{ 0x03U, 0x00U, 0x7BU, 0x00U, 0xD3U, 0xFFU, 0x01U, 0xFEU };
        if (std::memcmp(frame, expected, 8U) != 0) {
            return false;
        }
    }

    // 3. Verify Keychron Q6 8-byte keyboard wire layout + modifier folding.
    {
        uint8_t frame[8]{};
        const uint8_t keys[3]{ 0x04U /* A */, 0xE1U /* LShift */, 0x2CU /* Space */ };
        EncodeKeyboardBootFrame8(0x01U /* LCtrl */, keys, 3, frame);
        const uint8_t expected[8]{ 0x03U, 0x00U, 0x04U, 0x2CU, 0x00U, 0x00U, 0x00U, 0x00U };
        if (std::memcmp(frame, expected, 8U) != 0) {
            return false;
        }
    }

    // 4. Verify Xbox 360 + Xbox Series + DualSense gamepad encoders.
    {
        NativeGamepadReport gp{};
        gp.buttons = 0x1011U; // A (0x1000) + Start (0x0010) + DPad Up (0x0001 -> Hat=1)
        gp.lt      = 128U;
        gp.rt      = 255U;
        gp.lx      = 32767;
        gp.ly      = 32767;   // UP
        gp.rx      = -16384;
        gp.ry      = -16384;

        uint8_t xb360[18]{};
        uint8_t gip14[14]{};
        EncodeGamepadXbox360Data18(gp, xb360, gip14);
        // Check LX=0xFFFF, LY=0x0000, A(bit0)+Start(bit7)=0x81, Hat=1 (<<2 = 0x04)
        if (xb360[0] != 0xFFU || xb360[1] != 0xFFU || xb360[2] != 0x00U || xb360[3] != 0x00U ||
            xb360[14] != 0x81U || xb360[15] != 0x04U) {
            return false;
        }
        if (gip14[2] != 0x00U || gip14[3] != 0x00U ||
            gip14[12] != 0x01U || (gip14[13] & 0x3EU) != ((1U << 2U) | 0x02U)) {
            return false;
        }

        uint8_t xbSeries[17]{};
        EncodeGamepadXboxSeriesData17(gp, xbSeries);
        if (xbSeries[0] != 0xFFU || xbSeries[1] != 0xFFU || xbSeries[12] != 0x81U || xbSeries[14] != 1U) {
            return false;
        }

        uint8_t ds[64]{};
        EncodeGamepadDualSenseExtended64(gp, 7U, ds);
        // ReportId=0x01, LX=0xFF, LY=0x00, LT=128, RT=255, seq=7, hat=0 (North) | Cross(0x20), Start(0x20)|LTdig(0x04)|RTdig(0x08)=0x2C
        if (ds[0] != 0x01U || ds[1] != 0xFFU || ds[2] != 0x00U || ds[5] != 128U || ds[6] != 255U ||
            ds[7] != 7U || ds[8] != 0x20U || ds[9] != 0x2CU) {
            return false;
        }
    }

    // 5. Verify Win32 Loopback Shared-Memory + Seqlock Even Atomicity + Event Signal + Simulate-Only Suppression.
    {
        NativeHidTransport testTransport{};
        if (!testTransport.InitializeLoopbackBench(true)) {
            return false;
        }

        SlotChannel& mSlot = testTransport.slots_[0];
        SlotChannel& kSlot = testTransport.slots_[1];
        SlotChannel& gSlot = testTransport.slots_[2];
        if (!mSlot.inputView || !mSlot.inputEvent || !kSlot.inputView || !gSlot.inputView) {
            return false;
        }

        // Batch submit 1 mouse, 1 keyboard, 1 gamepad item (dryRun=true allowed in LoopbackBench when !simulateOnly).
        const uint8_t keyA[1]{ 0x04U };
        const mask::core::OutputBatchItem items[3]{
            mask::core::OutputBatchItem::MakeMouse(1U, 10, -5, 1, 0),
            mask::core::OutputBatchItem::MakeKeyboard(0x02U, keyA, 1U),
            mask::core::OutputBatchItem::MakeGamepad(0x1000U, 200U, 0U, 1000, -1000, 0, 0)
        };
        if (testTransport.SubmitBatch(items, 3, true, false) != 0) {
            return false;
        }

        const uint32_t mSeq1 = std::atomic_ref<uint32_t>(mSlot.inputView->seqNo).load(std::memory_order_acquire);
        const uint32_t kSeq1 = std::atomic_ref<uint32_t>(kSlot.inputView->seqNo).load(std::memory_order_acquire);
        const uint32_t gSeq1 = std::atomic_ref<uint32_t>(gSlot.inputView->seqNo).load(std::memory_order_acquire);
        if (mSeq1 != 2U || kSeq1 != 2U || gSeq1 != 2U) {
            return false;
        }
        if ((mSeq1 & 1U) != 0U || (kSeq1 & 1U) != 0U || (gSeq1 & 1U) != 0U) {
            return false;
        }
        if (mSlot.inputView->extendedReportSize != 8 || mSlot.inputView->extendedReportData[0] != 1U ||
            kSlot.inputView->extendedReportSize != 8 || kSlot.inputView->extendedReportData[0] != 2U ||
            kSlot.inputView->extendedReportData[2] != 0x04U ||
            gSlot.inputView->dataSize != 18 || gSlot.inputView->data[14] != 1U) {
            return false;
        }

        // Verify Win32 auto-reset events were genuinely signaled and consume them.
        if (WaitForSingleObject(mSlot.inputEvent, 0U) != WAIT_OBJECT_0 ||
            WaitForSingleObject(kSlot.inputEvent, 0U) != WAIT_OBJECT_0 ||
            WaitForSingleObject(gSlot.inputEvent, 0U) != WAIT_OBJECT_0) {
            return false;
        }

        // Simulate-Only must suppress shared memory writes & event signaling completely.
        testTransport.SetSimulateOnly(true);
        if (testTransport.SubmitBatch(items, 3, false, true) != 0) {
            return false;
        }
        if (std::atomic_ref<uint32_t>(mSlot.inputView->seqNo).load(std::memory_order_acquire) != 2U ||
            std::atomic_ref<uint32_t>(kSlot.inputView->seqNo).load(std::memory_order_acquire) != 2U ||
            std::atomic_ref<uint32_t>(gSlot.inputView->seqNo).load(std::memory_order_acquire) != 2U) {
            return false;
        }
        if (WaitForSingleObject(mSlot.inputEvent, 0U) != WAIT_TIMEOUT ||
            WaitForSingleObject(kSlot.inputEvent, 0U) != WAIT_TIMEOUT ||
            WaitForSingleObject(gSlot.inputEvent, 0U) != WAIT_TIMEOUT) {
            return false;
        }

        // Verify per-item simulatedFlag suppression when global simulateOnly is off.
        testTransport.SetSimulateOnly(false);
        mask::core::OutputBatchItem simItem = mask::core::OutputBatchItem::MakeMouse(1U, 0, 0);
        simItem.SetSimulated(true);
        if (testTransport.SubmitBatch(&simItem, 1, false, false) != 0) {
            return false;
        }
        if (std::atomic_ref<uint32_t>(mSlot.inputView->seqNo).load(std::memory_order_acquire) != 2U ||
            WaitForSingleObject(mSlot.inputEvent, 0U) != WAIT_TIMEOUT) {
            return false;
        }

        // Verify ReleaseAllNeutral writes neutral frame & signals events.
        if (!testTransport.ReleaseAllNeutral()) {
            return false;
        }
        if (std::atomic_ref<uint32_t>(mSlot.inputView->seqNo).load(std::memory_order_acquire) != 4U ||
            mSlot.inputView->extendedReportData[0] != 0U ||
            kSlot.inputView->extendedReportData[2] != 0U) {
            return false;
        }

        NativeHidTelemetry telem{};
        testTransport.QueryTelemetry(telem);
        if (!telem.initialized || !telem.loopbackActive || telem.controllersLive ||
            telem.submittedPackets < 6ULL || telem.simulatedPackets != 4ULL) {
            return false;
        }

        if (HasDelivered(0U, 0xfffffffeU) || !HasDelivered(2U, 0xfffffffeU) ||
            telem.reportTags[0] == telem.reportTags[1] || telem.reportTags[1] == telem.reportTags[2] ||
            static_cast<uint32_t>(telem.reportTags[0]) != telem.mouseSeqNo) return false;
        // The loopback ACK mapping is writable and has no driver consumer.
        if (!mSlot.ackView) return false;
        auto& ack = *const_cast<HIDMaestroSharedAck*>(mSlot.ackView);
        const auto timeouts = telem.ackTimeouts;
        const uint32_t held = mSlot.localSeqNo;
        if (testTransport.SubmitSingleItem(items[0], true, false, true) || mSlot.localSeqNo != held) return false;
        testTransport.QueryTelemetry(telem);
        if (telem.ackTimeouts != timeouts + 1) return false;
        std::atomic_ref<uint32_t>(ack.deliveredSeq).store(mSlot.localSeqNo, std::memory_order_release);
        if (!testTransport.SubmitSingleItem(items[0], true, false, true)) return false;
        testTransport.QueryTelemetry(telem);
        if (telem.ackTimeouts != timeouts + 1) return false;
        testTransport.Shutdown(false);
    }

    // 6. Verify native Win32 OS checks run cleanly.
    (void)IsUmdf2DriverInstalled();
    (void)IsProcessElevated();

    // 7. The multi-frame queue, for a driver that has one.
    return RunRingSelfTest();
}

} // namespace mask::hid
