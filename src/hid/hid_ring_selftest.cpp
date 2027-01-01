// Tests and benchmark of the frame queue: Mask's writer against the driver's own reader code (compiled in
// from third_party/hidmaestro_ring), with HID class and the driver's threads simulated. Private memory
// only: no device, no input.

#include "native_hid_internal.hpp"
#include "ring_sim_driver.hpp"

#include <memory>
#include <utility>
#include <vector>

namespace mask::hid {

using namespace hid_internal;

namespace {

[[nodiscard]] bool Fail(const char* what) {
    std::printf("    ring: %s\n", what);
    return false;
}

void SpinNs(uint64_t ns, uint64_t ticksPerUs) noexcept {
    const uint64_t until = __rdtsc() + ns * ticksPerUs / 1'000ULL;
    while (__rdtsc() < until) _mm_pause();
}

// Writes frame `n` straight into the ring, as the transport would.
bool Put(HidRingWriter& w, uint32_t n, bool overtakes = false) {
    auto& about = w.Next();
    about = {};
    about.frameSeq = n * 2U;
    about.edges = 1U;
    about.overtakes = overtakes;
    uint8_t payload[8]{};
    std::memcpy(payload, &n, sizeof(n));
    return w.Publish(payload, sizeof(payload));
}

// The next frame, or -1.
int64_t Get(HmRingReader& r) {
    uint8_t payload[HM_RING_PAYLOAD]{};
    uint32_t size = 0U, seq = 0U, n = 0U;
    if (!HmRingTake(&r, payload, &size, &seq)) return -1;
    std::memcpy(&n, payload, sizeof(n));
    return size == 8U && seq == n * 2U ? static_cast<int64_t>(n) : -2;
}

[[nodiscard]] HANDLE Mapping() noexcept {
    return CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(HmRingShared), nullptr);
}

[[nodiscard]] HANDLE Same(HANDLE h) noexcept {
    HANDLE out = nullptr;
    (void)DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &out, 0U, FALSE, DUPLICATE_SAME_ACCESS);
    return out;
}

// One step at a time, on one thread: every rule of the contract, at positions around the 32-bit wrap.
[[nodiscard]] bool Protocol(uint32_t first) {
    const HANDLE mapping = Mapping();
    if (mapping == nullptr) return false;
    struct Closer { HANDLE h; ~Closer() { CloseHandle(h); } } const closer{mapping};
    auto w = std::make_unique<HidRingWriter>();
    if (!w->OpenOn(Same(mapping), first) || w->ReaderHere()) return Fail("open");
    HmRingShared* const ring = w->View();

    HmRingReader a{};
    if (!HmRingAttach(&a, ring, sizeof(*ring)) || HmRingTake(&a, nullptr, nullptr, nullptr) || !HmRingAdopt(&a) ||
        HmRingAdopt(&a) || !w->ReaderHere() || Get(a) != -1) return Fail("join");

    // A signal goes out once per sleep, and never to a reader that is awake.
    if (HmRingArm(&a) || !Put(*w, 1U) || Put(*w, 2U) || !HmRingReady(&a) || !HmRingArm(&a) || Put(*w, 3U)) return Fail("wakeup");
    bool skipped = false;
    if (Get(a) != 1 || Get(a) != 2 || w->Finished() != 0U) return Fail("order");
    HmRingDelivered(&a);
    if (w->Finished() != 2U || w->Settle(skipped).frameSeq != 2U || skipped || w->Settle(skipped).frameSeq != 4U || skipped ||
        Get(a) != 3 || Get(a) != -1) return Fail("confirmation");
    HmRingDelivered(&a);
    (void)w->Settle(skipped);

    // A stop goes out next, whatever waits before it, and what it overtook is marked.
    for (uint32_t n = 10U; n < 72U; ++n) (void)Put(*w, n);
    if (Get(a) != 10) return Fail("before the stop");
    (void)Put(*w, 100U, true);
    (void)Put(*w, 101U);
    if (Get(a) != 100 || w->Finished() != 0U) return Fail("the stop must be next");
    HmRingDelivered(&a);
    if (w->Finished() != 63U || w->Settle(skipped).frameSeq != 20U || skipped) return Fail("after the stop");
    for (uint32_t n = 11U; n < 72U; ++n) {
        if (w->Settle(skipped).frameSeq != n * 2U || !skipped) return Fail("overtaken frames must be marked");
    }
    if (w->Settle(skipped).frameSeq != 200U || skipped || Get(a) != 101) return Fail("behind the stop");
    HmRingDelivered(&a);
    (void)w->Settle(skipped);

    // The device restarts with a frame taken and two waiting: those two go to the next device, once,
    // even while the old one is still running.
    for (uint32_t n = 200U; n < 203U; ++n) (void)Put(*w, n);
    if (Get(a) != 200) return Fail("before a restart");
    HmRingReader b{};
    if (!HmRingAttach(&b, ring, sizeof(*ring)) || !HmRingAdopt(&b) || Get(a) != -1 || HmRingAdopt(&a) || Get(b) != 201) {
        return Fail("two devices at once");
    }
    HmRingDetach(&a);
    if (!w->ReaderHere() || Get(b) != 202 || Get(b) != -1) return Fail("the old device leaves");
    HmRingDetach(&b);
    if (w->ReaderHere() || w->Finished() != 3U) return Fail("the device leaves");
    for (int i = 0; i < 3; ++i) if ((void)w->Settle(skipped), skipped) return Fail("taken frames are not skipped");

    // The program dies with frames waiting and one half written; the next one starts behind them.
    HmRingReader c{};
    if (!HmRingAttach(&c, ring, sizeof(*ring)) || !HmRingAdopt(&c)) return Fail("third device");
    for (uint32_t n = 300U; n < 340U; ++n) (void)Put(*w, n);
    ring->slots[ring->tail % HM_RING_SLOTS].frameSeq = 0xDEADU;
    if (Get(c) != 300) return Fail("before the program dies");
    w->Close();
    if (!w->OpenOn(Same(mapping)) || w->ReaderHere() || Get(c) != -1 || !HmRingAdopt(&c) || !w->ReaderHere() || w->Finished() != 0U) {
        return Fail("next program");
    }
    if (Get(c) != -1) return Fail("a dead program's frame");
    for (uint32_t n = 400U; n < 463U; ++n) (void)Put(*w, n);
    for (uint32_t n = 400U; n < 463U; ++n) if (Get(c) != n) return Fail("the next program's frames");

    // The driver sees the program's pipe close: a device made later must not deliver the leftovers.
    (void)Put(*w, 500U);
    HmRingForget(&c);
    HmRingReader d{};
    if (w->ReaderHere() || HmRingAdopt(&c) || !HmRingAttach(&d, ring, sizeof(*ring)) || HmRingAdopt(&d) || Get(d) != -1) {
        return Fail("a program that is gone");
    }
    w->NewSession();
    if (!HmRingAdopt(&d) || !w->ReaderHere() || Get(d) != -1) return Fail("a new session");
    (void)Put(*w, 501U);
    if (Get(d) != 501 || Get(d) != -1) return Fail("the new session's frame");

    // Damage is passed over and marked, never delivered.
    HmRingDelivered(&d);
    (void)w->Settle(skipped);
    (void)Put(*w, 502U);
    ring->slots[(ring->tail - 1U) % HM_RING_SLOTS].size = 4'000U;
    if (Get(d) != -1 || w->Finished() != 1U || ((void)w->Settle(skipped), !skipped)) return Fail("a damaged frame");
    return true;
}

// Neither side talks to one it does not understand.
[[nodiscard]] bool Versions() {
    const HANDLE mapping = Mapping();
    if (mapping == nullptr) return false;
    struct Closer { HANDLE h; ~Closer() { CloseHandle(h); } } const closer{mapping};
    auto w = std::make_unique<HidRingWriter>();
    HmRingReader r{};
    if (!w->OpenOn(Same(mapping))) return Fail("versions: open");
    HmRingShared& ring = *w->View();
    const auto attaches = [&] { return HmRingAttach(&r, &ring, sizeof(ring)) != 0; };
    if (HmRingAttach(&r, &ring, 4'096U) || HmRingAttach(&r, nullptr, sizeof(ring)) || !attaches()) return Fail("versions: size");
    ring.layout = 2U; // a later Mask that still fits this driver
    if (!attaches()) return Fail("versions: newer, compatible");
    ring.layoutCompat = 2U; // one that does not
    if (attaches() || HmRingAdopt(&r) || w->ReaderHere()) return Fail("versions: newer, not compatible");
    ring.layoutCompat = 1U;
    ring.slotCount = 128U;
    if (attaches()) return Fail("versions: slots");
    ring.slotCount = HM_RING_SLOTS;
    ring.magic = 0U; // not filled in yet
    if (attaches()) return Fail("versions: unfinished");
    ring.magic = HM_RING_MAGIC;
    auto older = std::make_unique<HidRingWriter>();
    if (older->OpenOn(Same(mapping)) || older->Offered()) return Fail("versions: this Mask, a later section");
    return true;
}

[[nodiscard]] double Median(std::vector<double> v) {
    std::nth_element(v.begin(), v.begin() + static_cast<ptrdiff_t>(v.size() / 2U), v.end());
    return v[v.size() / 2U];
}

} // namespace

bool NativeHidTransport::RunRingSelfTest() noexcept {
    try {
        for (const uint32_t first : {0U, 0U - 5U, 0U - 40U, 0U - 150U, 0x7FFFFFF0U}) if (!Protocol(first)) return false;
        if (!Versions()) return false;

        // Moving between the two ways: nothing is lost, and a stop reaches the device on either.
        auto owner = std::make_unique<NativeHidTransport>();
        auto& t = *owner;
        if (!t.InitializeLoopbackBench(true)) return Fail("transport");
        auto& slot = t.slots_[0];
        auto& in = *slot.inputView;
        auto& ack = *const_cast<HIDMaestroSharedAck*>(slot.ackView);
        t.SetAckWaitEnabled(true);
        t.SetAckTimeoutUs(200U);
        const auto acknowledge = [&] { std::atomic_ref<uint32_t>(ack.deliveredSeq).store(slot.localSeqNo, std::memory_order_release); };
        // Today's driver: the section is offered, nobody joins, everything goes the old way.
        if (!slot.ring.Open(nullptr) || !t.SubmitMouse(1U, 0, 0) || slot.ring.InUse() || in.seqNo != 2U) return Fail("old driver");
        HmRingReader r{};
        if (!HmRingAttach(&r, slot.ring.View(), sizeof(HmRingShared)) || !HmRingAdopt(&r)) return Fail("transport: join");
        // The old way's last frame is not delivered yet, so the ring has to wait for it.
        if (t.SubmitMouse(3U, 0, 0) || slot.ring.InUse() || in.seqNo != 2U) return Fail("ring before the last old frame");
        acknowledge();
        if (!t.SubmitMouse(3U, 0, 0) || !t.SubmitMouse(1U, 0, 0) || !slot.ring.InUse() || in.seqNo != 0U || in.extendedReportSize != 0) {
            return Fail("moving to the ring");
        }
        uint8_t p[HM_RING_PAYLOAD]{};
        uint32_t size = 0U, seq = 0U;
        if (!HmRingTake(&r, p, &size, &seq) || p[0] != 3U || seq != 4U) return Fail("first ring frame");
        // The driver takes the program for gone: a stop lands in the old section, and the frame that was
        // still in the ring is counted.
        HmRingForget(&r);
        const uint64_t lost = slot.lostEdges.load();
        if (!t.ReleaseAllNeutral() || slot.ring.InUse() || in.seqNo != 8U || in.extendedReportData[0] != 0U ||
            slot.lostEdges.load() - lost != 1U || HmRingTake(&r, p, &size, &seq)) return Fail("stop without a ring reader");
        acknowledge();
        if (!HmRingAdopt(&r) || !t.SubmitMouse(1U, 0, 0) || !slot.ring.InUse() || !HmRingTake(&r, p, &size, &seq) ||
            p[0] != 1U || HmRingTake(&r, p, &size, &seq)) return Fail("back to the ring");
        // A driver that hangs: the ring fills up to its limit, stops still get through, and what is too old
        // is dropped rather than delivered late.
        uint32_t taken = 0U;
        while (taken < 200U && t.SubmitMouse(taken % 2U, 0, 0)) ++taken;
        if (taken != HidRingWriter::kRoom - 1U) return Fail("full ring");
        for (int i = 0; i < 100; ++i) if (!t.ReleaseAllNeutral()) return Fail("repeated stops at a hung driver");
        if (!HmRingTake(&r, p, &size, &seq) || p[0] != 0U || seq != slot.localSeqNo || HmRingTake(&r, p, &size, &seq)) {
            return Fail("the stop is the next frame");
        }
        HmRingDelivered(&r);
        t.SettleRingLocked(slot);
        const uint64_t before = slot.lostEdges.load();
        if (!t.SubmitMouse(1U, 0, 0)) return Fail("after the stop");
        t.ringStaleUs_ = 1'000ULL;
        Sleep(3U);
        if (t.SubmitMouse(0U, 0, 0) || HmRingTake(&r, p, &size, &seq) || !t.SubmitMouse(1U, 5, 0) || !HmRingTake(&r, p, &size, &seq) ||
            p[0] != 1U || p[2] != 5U) return Fail("frames too old to deliver");
        HmRingDelivered(&r);
        t.SettleRingLocked(slot);
        if (slot.lostEdges.load() - before != 1U ||
            slot.sentEdges.load() != slot.acceptedEdges.load() + slot.lostEdges.load()) return Fail("the count");
        HmRingDetach(&r);
        t.Shutdown(false);
        return RunRingStress(200'000ULL, false);
    } catch (...) {
        return false;
    }
}

// Every frame once and in order, through slow reads, stalls, device restarts and both counters wrapping;
// then again with a stop after every few frames, where the books have to balance to the last frame.
bool NativeHidTransport::RunRingStress(uint64_t frames, bool verbose) noexcept {
    try {
        for (const bool stops : {false, true}) {
            const uint64_t total = stops ? frames / 4ULL : frames;
            auto owner = std::make_unique<NativeHidTransport>();
            auto& t = *owner;
            if (!t.InitializeLoopbackBench(true)) return Fail("stress: transport");
            // Only the mouse lane has a simulated driver here; closing the other two keeps stops from
            // waiting on unread one-frame sections (kReleaseWaitUs each).
            AcquireSRWLockExclusive(&t.lifecycleLock_);
            t.CloseSlotLocked(t.slots_[1]);
            t.CloseSlotLocked(t.slots_[2]);
            ReleaseSRWLockExclusive(&t.lifecycleLock_);
            auto& slot = t.slots_[0];
            auto& ack = *const_cast<HIDMaestroSharedAck*>(slot.ackView);
            if (!slot.ring.Open(nullptr, 0U - static_cast<uint32_t>(total / 2ULL))) return Fail("stress: ring");
            // Counts by two: wraps in the middle as well.
            slot.localSeqNo = 0U - 2U * static_cast<uint32_t>(total / 2ULL);
            t.SetAckWaitEnabled(true);
            const uint64_t us = t.UsToTsc(1U);

            uint64_t received = 0U, next = 1U, neutrals = 0U, wrong = 0U, floor = 0U, peak = 0U; // under the driver's lock
            std::atomic<uint64_t> lastSeen{0};
            RingSimDriver::Hooks h{};
            h.report = [&](const uint8_t* p, uint32_t size, uint32_t) {
                uint64_t n = 0U;
                std::memcpy(&n, p + 2, 6U);
                if (size != 8U) ++wrong;
                if (n == 0U) {
                    ++neutrals;
                    floor = next; // nothing sent before this stop may follow it
                } else {
                    if (stops ? n < next : n != next) ++wrong;
                    next = n + 1U;
                    ++received;
                }
                const auto behind = static_cast<int32_t>(std::atomic_ref<uint32_t>(slot.ring.View()->tail).load(std::memory_order_relaxed) -
                    static_cast<uint32_t>(std::atomic_ref<uint64_t>(slot.ring.View()->claim).load(std::memory_order_relaxed)));
                if (behind > 0) peak = (std::max)(peak, static_cast<uint64_t>(behind)); // the writer stores tail last
                lastSeen.store(received + neutrals, std::memory_order_release);
            };
            h.acknowledge = [&](uint32_t seq) { std::atomic_ref<uint32_t>(ack.deliveredSeq).store(seq, std::memory_order_release); };
            uint32_t random = 0x2545F491U;
            h.beforeRead = [&](uint64_t) {
                random ^= random << 13U; random ^= random >> 17U; random ^= random << 5U;
                if ((random & 0x3FFFU) == 0U) SpinNs(20'000U, us);        // a slow read
                else if ((random & 0x7FFFFU) == 1U) Sleep(3U);            // a stall
            };
            RingSimDriver driver(slot.ring.View(), slot.inputEvent, std::move(h), 2U, slot.inputView);
            driver.Start();
            while (!slot.ring.ReaderHere()) SwitchToThread();

            std::atomic<bool> done{false};
            uint32_t restarts = 0U;
            std::thread device([&] { // unplugged and back, over and over, half the time without tidying up
                const uint64_t step = total / 40ULL + 1ULL;
                uint64_t at = step;
                while (!done.load(std::memory_order_acquire)) {
                    if (lastSeen.load(std::memory_order_acquire) < at) { Sleep(1U); continue; }
                    at = lastSeen.load(std::memory_order_acquire) + step;
                    driver.Stop((restarts++ & 1U) != 0U);
                    driver.Start();
                }
            });

            const auto start = GetTickCount64();
            const auto deadline = start + 100'000ULL;
            bool ok = true;
            uint64_t sent = 0U, stopped = 0U;
            uint32_t burst = 1U;
            uint32_t button = 0U;
            while (sent < total && ok) {
                for (uint32_t i = 0U; i < burst && (stops || sent < total) && ok; ++i) {
                    const uint64_t n = sent + 1U;
                    uint8_t p[8]{};
                    button ^= 1U; // one change per frame, so edges count frames
                    p[0] = static_cast<uint8_t>(button);
                    std::memcpy(p + 2, &n, 6U);
                    while (!t.SubmitRawPacket(HidDeviceRole::Mouse, nullptr, 0, nullptr, p, 8)) {
                        if (GetTickCount64() > deadline) { ok = false; break; }
                    }
                    ++sent;
                }
                if (!stops) { burst = 4096U; continue; }
                ok = ok && t.ReleaseAllNeutral() && GetTickCount64() <= deadline;
                ++stopped;
                button = 0U;
                burst = (burst * 7U + 3U) % 90U | 1U; // odd: the stop always lets go of the button
                if (stopped % 3U == 0U) SpinNs(3'000U, us);
            }
            const auto settled = [&] {
                AcquireSpin(slot.spinGuard);
                t.SettleRingLocked(slot);
                const bool empty = slot.ring.Pending() == 0U;
                ReleaseSpin(slot.spinGuard);
                return empty;
            };
            while (ok && !settled()) { ok = GetTickCount64() <= deadline; SwitchToThread(); }
            const double seconds = static_cast<double>(GetTickCount64() - start) / 1000.0;
            done.store(true, std::memory_order_release);
            device.join();
            driver.Stop(true);

            const uint64_t accepted = slot.acceptedEdges.load();
            const uint64_t lost = slot.lostEdges.load();
            const uint64_t missing = sent - received;
            // With stops: every click that did not arrive is counted, and hardly any that did. (A stop at a
            // device that just restarted uses the one-frame section, whose last frame can count as both.)
            const bool balanced = stops
                ? slot.sentEdges.load() == accepted + lost + slot.unacceptedEdges.load() && lost >= missing &&
                  lost <= missing + (stopped - (std::min)(stopped, neutrals)) + 2ULL * restarts && neutrals != 0U && missing != 0U && floor != 0U
                : received == total && lost == 0U && accepted == total && slot.ring.InUse();
            ok = ok && wrong == 0U && balanced && peak > 1U;
            if (verbose || !ok) {
                std::printf("  Ring stress%s: sent=%llu received=%llu stops=%llu of %llu counted lost=%llu wrong=%llu restarts=%u most waiting=%llu in %.1f s\n",
                    stops ? ", stopping" : "", static_cast<unsigned long long>(sent), static_cast<unsigned long long>(received),
                    static_cast<unsigned long long>(neutrals), static_cast<unsigned long long>(stopped), static_cast<unsigned long long>(lost), static_cast<unsigned long long>(wrong),
                    restarts, static_cast<unsigned long long>(peak), seconds);
                if (!ok) {
                    std::printf("    detail: sentEdges=%llu accepted=%llu unaccepted=%u pending=%u missing=%llu floor=%llu\n",
                        static_cast<unsigned long long>(slot.sentEdges.load()), static_cast<unsigned long long>(accepted),
                        slot.unacceptedEdges.load(), slot.ring.Pending(), static_cast<unsigned long long>(missing),
                        static_cast<unsigned long long>(floor));
                }
            }
            if (!ok) return Fail("stress");
        }
        return true;
    } catch (...) {
        return false;
    }
}

namespace {

// The least a reader can do on either protocol, with nothing but the protocol in the way. `sleeps`: it waits
// on the input event whenever it has nothing to do. `turnNs`: how long HID class takes to come back.
struct BenchReader {
    HIDMaestroSharedInput* in{};
    HIDMaestroSharedSignal* signal{};
    uint32_t* ackSeq{};
    HmRingShared* ring{};
    HANDLE event{};
    bool sleeps{};
    uint64_t turnNs{};
    uint64_t ticksPerUs{};
    std::atomic<uint64_t> count{0};
    std::atomic<uint64_t> lastTsc{0};
    std::atomic<uint64_t> firstTsc{0};
    std::atomic<uint64_t> armTsc{0};
    std::atomic<bool> stop{false};
    std::atomic<bool> ready{false};
    uint64_t check{0};

    void Got(const uint8_t* p) noexcept {
        const uint64_t now = __rdtsc();
        check += p[2];
        if (firstTsc.load(std::memory_order_relaxed) == 0ULL) firstTsc.store(now, std::memory_order_relaxed);
        lastTsc.store(now, std::memory_order_relaxed);
        count.fetch_add(1U, std::memory_order_release);
        if (turnNs != 0U) SpinNs(turnNs, ticksPerUs);
    }

    void OneFrame() noexcept {
        uint32_t last = std::atomic_ref<uint32_t>(in->seqNo).load(std::memory_order_acquire);
        ready.store(true);
        std::atomic_ref<int32_t> waiters(signal->inputWaiters);
        std::atomic_ref<uint32_t> handoff(signal->inputHandoff);
        while (!stop.load(std::memory_order_relaxed)) {
            if (sleeps) { // as SharedInputWorkerProc of 2.1.0
                waiters.fetch_add(1);
                const uint32_t handed = handoff.exchange(0U);
                if (handed == 0U || (handed & 1U) != 0U) (void)WaitForSingleObject(event, 50U);
                waiters.fetch_sub(1);
            }
            const uint32_t seq = std::atomic_ref<uint32_t>(in->seqNo).load(std::memory_order_acquire);
            if (seq == last || (seq & 1U) != 0U) { if (!sleeps) _mm_pause(); continue; }
            HIDMaestroSharedInput copy;
            std::memcpy(&copy, in, sizeof(copy));
            std::atomic_thread_fence(std::memory_order_acquire);
            if (std::atomic_ref<uint32_t>(in->seqNo).load(std::memory_order_relaxed) != seq) continue;
            last = seq;
            Got(copy.extendedReportData);
            (void)std::atomic_ref<uint32_t>(*ackSeq).exchange(seq);
        }
    }

    void Ring() noexcept {
        HmRingReader r{};
        (void)HmRingAttach(&r, ring, sizeof(*ring));
        (void)HmRingAdopt(&r);
        ready.store(true);
        uint8_t p[HM_RING_PAYLOAD];
        uint32_t size = 0U, seq = 0U;
        while (!stop.load(std::memory_order_relaxed)) {
            if (HmRingTake(&r, p, &size, &seq)) {
                Got(p);
                (void)std::atomic_ref<uint32_t>(*ackSeq).exchange(seq);
                HmRingDelivered(&r);
            } else if (!sleeps) {
                _mm_pause();
            } else if (!HmRingArm(&r)) {
                (void)WaitForSingleObject(event, 50U);
            }
        }
        HmRingDetach(&r);
    }
};

} // namespace

bool NativeHidTransport::RunRingBenchmark() noexcept {
    struct Result { double frameNs{0}, firstNs{0}, burstNs{0}, blockedNs{0}; };
    try {
        const auto run = [](bool ring, bool sleeps, uint64_t turnNs, uint32_t frames, uint32_t bursts) -> Result {
            auto owner = std::make_unique<NativeHidTransport>();
            auto& t = *owner;
            if (!t.InitializeLoopbackBench(true)) return {};
            auto& slot = t.slots_[0];
            slot.signalMapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(HIDMaestroSharedSignal), nullptr);
            slot.signalView = static_cast<HIDMaestroSharedSignal*>(
                MapViewOfFile(slot.signalMapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(HIDMaestroSharedSignal)));
            if (slot.signalView == nullptr) return {};
            slot.signalView->layout = 1;
            slot.signalView->driverCaps = kSignalCapInputWaiters;
            t.SetAckWaitEnabled(true);
            t.SetAckTimeoutUs(50'000U);
            const uint64_t us = t.UsToTsc(1U);
            BenchReader b{};
            b.in = slot.inputView;
            b.signal = slot.signalView;
            b.ackSeq = &const_cast<HIDMaestroSharedAck*>(slot.ackView)->deliveredSeq;
            b.event = slot.inputEvent;
            b.sleeps = sleeps;
            b.turnNs = turnNs;
            b.ticksPerUs = us;
            if (ring && !slot.ring.Open(nullptr)) return {};
            b.ring = slot.ring.View();
            std::thread reader([&b, ring] {
                (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
                if (ring) b.Ring(); else b.OneFrame();
            });
            while (!b.ready.load()) SwitchToThread();
            (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
            uint8_t p[8]{};
            uint64_t sent = 0U;
            const auto send = [&] {
                p[2] = static_cast<uint8_t>(++sent);
                while (!t.SubmitRawPacket(HidDeviceRole::Mouse, nullptr, 0, nullptr, p, 8)) {}
            };
            const auto drained = [&] { while (b.count.load(std::memory_order_acquire) != sent) _mm_pause(); };
            const double nsPerTick = 1'000.0 / static_cast<double>(us);
            Result out{};
            for (uint32_t i = 0; i < 64U; ++i) send();
            drained();
            uint64_t t0 = __rdtsc();
            for (uint32_t i = 0; i < frames; ++i) send();
            drained();
            out.frameNs = static_cast<double>(__rdtsc() - t0) * nsPerTick / frames;
            std::vector<double> first, burst, blocked;
            for (uint32_t i = 0; i < bursts; ++i) {
                SpinNs(sleeps ? 60'000U : 3'000U + turnNs, us); // the reader is asleep, or idle, again
                b.firstTsc.store(0ULL);
                t0 = __rdtsc();
                for (uint32_t k = 0; k < 16U; ++k) send();
                const uint64_t t1 = __rdtsc();
                drained();
                blocked.push_back(static_cast<double>(t1 - t0) * nsPerTick);
                first.push_back(static_cast<double>(b.firstTsc.load() - t0) * nsPerTick);
                burst.push_back(static_cast<double>(b.lastTsc.load() - t0) * nsPerTick);
            }
            (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
            b.stop.store(true);
            (void)SetEvent(slot.inputEvent);
            reader.join();
            out.firstNs = Median(std::move(first));
            out.burstNs = Median(std::move(burst));
            out.blockedNs = Median(std::move(blocked));
            return out;
        };

        std::printf("\n  Frame queue against the one-frame protocol (simulated reader on another thread, medians of 9 rounds)\n");
        std::printf("  %-38s %12s %14s %14s %16s\n", "", "ns/frame", "first of 16", "last of 16", "writer busy");
        for (const bool sleeps : {false, true}) {
            for (const uint64_t turnNs : {0ULL, 10'000ULL}) {
                std::vector<double> v[2][4];
                for (int round = 0; round < 9; ++round) {
                    for (const bool ring : {false, true}) {
                        const Result r = run(ring, sleeps, turnNs, turnNs != 0U ? 2'000U : sleeps ? 10'000U : 100'000U, 200U);
                        if (r.frameNs == 0.0) return Fail("benchmark");
                        v[ring][0].push_back(r.frameNs);
                        v[ring][1].push_back(r.firstNs);
                        v[ring][2].push_back(r.burstNs);
                        v[ring][3].push_back(r.blockedNs);
                    }
                }
                for (const bool ring : {false, true}) {
                    std::printf("  %-9s reader %-6s HID class %2llu us %9.0f %14.0f %14.0f %16.0f\n", ring ? "ring" : "one frame",
                        sleeps ? "parked" : "awake", static_cast<unsigned long long>(turnNs / 1'000ULL),
                        Median(v[ring][0]), Median(v[ring][1]), Median(v[ring][2]), Median(v[ring][3]));
                }
            }
        }

        // What today's driver costs: the ring is offered and nobody joins.
        std::vector<double> plain, offered;
        for (int round = 0; round < 41; ++round) {
            for (const bool offer : {false, true}) {
                auto owner = std::make_unique<NativeHidTransport>();
                auto& t = *owner;
                if (!t.InitializeLoopbackBench(false)) return false;
                auto& slot = t.slots_[0];
                if (offer && !slot.ring.Open(nullptr)) return false;
                (void)CloseHandle(std::exchange(slot.inputEvent, nullptr)); // leave the signal out of it
                uint8_t p[8]{};
                const uint64_t t0 = __rdtsc();
                for (uint32_t i = 0; i < 20'000U; ++i) {
                    p[2] = static_cast<uint8_t>(i);
                    (void)t.SubmitRawPacket(HidDeviceRole::Mouse, nullptr, 0, nullptr, p, 8);
                }
                (offer ? offered : plain).push_back(static_cast<double>(__rdtsc() - t0) * 1'000.0 /
                    static_cast<double>(t.UsToTsc(1U)) / 20'000.0);
            }
        }
        std::printf("  Without a ring driver: %.1f ns per frame, %.1f with the ring offered\n", Median(plain), Median(offered));
        return RunRingStress(10'000'000ULL, true);
    } catch (...) {
        return false;
    }
}

} // namespace mask::hid
