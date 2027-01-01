// RegistrationRig: a simulated HID driver (one-frame section, optional ACK) feeding a simulated
// Windows class queue (100 entries, drops when full) with its own reader. Test and bench code only.

#include "engine/registration_rig.hpp"

#include "engine/parallel_rule_scheduler.hpp"
#include "engine/rule_compiler.hpp"
#include "engine/simulated_driver_gate.hpp"

#include "parallel_output_internal.hpp"
#include "../hid/ring_sim_driver.hpp"

#include <timeapi.h>

#include <mutex>
#include <vector>

namespace mask::hid {

namespace {

using Clock = std::chrono::steady_clock;

struct RigEdge {
    uint8_t code{0};
    bool    down{false};
    double  atMs{0.0};
    int64_t x{0};                   // mouse: how far it had moved when this happened
};

// The same scenarios run a second time with a driver that takes frames from the multi-frame ring.
bool g_ringDriver = false;

struct RigConfig {
    bool     ring{g_ringDriver};
    bool     keyboard{false};
    bool     ack{true};
    bool     confirm{true};
    bool     oldPolicy{false};
    bool     gate{false};           // the driver sleeps until signalled, as the real one; otherwise it polls
    bool     signalAck{false};      // signal ackEvent after deliveredSeq, as HIDMaestro 2.1.0 does by default
    bool     typematic{false};      // Windows repeats the last key pressed after 250 ms, then every 33 ms
    uint32_t driverUs{2};           // per frame
    uint32_t readerUs{2};           // per queue entry
    uint32_t stallAtFrame{0};       // the driver sleeps before this frame (1-based)
    uint32_t stallMs{0};
    uint32_t dropFrom{0};           // the reader discards entries [dropFrom, dropFrom + dropCount)
    uint32_t dropCount{0};
    uint32_t lostAfterMs{1'000};    // as in the app; shortened where a test waits for it
    uint32_t giveUpMs{2'000};
    uint32_t silentAfterMs{250};
    uint32_t reportDelayUs{0};      // Mask hears about an edge this long after the target received it
    uint32_t skipReport{0};         // this report (1-based) never reaches Mask, though the target got the edge
};

void BusyWaitUs(uint32_t us) noexcept {
    const auto until = Clock::now() + std::chrono::microseconds(us);
    while (Clock::now() < until) _mm_pause();
}

// The way the mouse went, as the driver saw it.
struct RigMotion { int64_t x{0}, y{0}, wheel{0}, farX{0}, nearX{0}; };

constexpr std::array<uint16_t, 3> kButtons{VK_LBUTTON, VK_RBUTTON, VK_MBUTTON};
constexpr std::array<uint16_t, 3> kKeys{'A', 'S', VK_LSHIFT};

} // namespace

// One is enough for every rig.
[[nodiscard]] mask::timing::TimingEngine& SharedTiming() {
    static mask::timing::TimingEngine engine;
    return engine;
}

class RegistrationRig {
public:
    explicit RegistrationRig(const RigConfig& cfg) : cfg_(cfg) {}
    ~RegistrationRig() { Stop(); }
    RegistrationRig(const RegistrationRig&) = delete;
    RegistrationRig& operator=(const RegistrationRig&) = delete;

    [[nodiscard]] bool Start() {
        auto& t = NativeHidTransport::Instance();
        if (!t.InitializeLoopbackBench(cfg_.ack)) return false;
        t.legacyOverwrite_ = cfg_.oldPolicy;
        t.edgeLostAfterUs_ = cfg_.lostAfterMs * 1'000ULL;
        t.silentAfterUs_ = cfg_.silentAfterMs * 1'000ULL;
        slot_ = &t.slots_[cfg_.keyboard ? 1U : 0U];
        slot_->paceLikeLive = !cfg_.oldPolicy;
        if (cfg_.gate) {
            HANDLE mapping = nullptr;
            HIDMaestroSharedSignal* const view = SimulatedDriverGate::MapSection(mapping);
            if (view == nullptr) return false;
            gate_ = std::make_unique<SimulatedDriverGate>(slot_->inputEvent, *view);
            slot_->signalMapping = mapping;
            slot_->signalView = view;
        }
        before_ = Lane();
        state = std::make_unique<mask::core::EngineSharedState>();
        hub = std::make_unique<ParallelOutputHub>(*state, SharedTiming());
        previousHub_ = ParallelOutputHub::s_activeHub_.load();
        hub->stallGiveUpUs_ = cfg_.giveUpMs * 1'000ULL;
        hub->Start();
        start_ = Clock::now();
        t.ringStaleUs_ = cfg_.giveUpMs * 1'000ULL;
        if (UsesRing()) {
            // Both 32-bit counters wrap within the first few dozen frames of every scenario.
            if (!slot_->ring.Open(nullptr, 0U - 25U)) return false;
            slot_->localSeqNo = 0U - 30U;
            StartRingDriver();
        } else {
            driver_ = std::thread([this] { DriverMain(); });
        }
        reader_ = std::thread([this] { ReaderMain(); });
        if (DelaysReports()) reporter_ = std::thread([this] { ReporterMain(); });
        return true;
    }

    void Stop() {
        if (!hub) return;
        hub->Shutdown();
        stop_.store(true);
        if (gate_) gate_->Stop();
        if (driver_.joinable()) driver_.join();
        if (ringDriver_) ringDriver_->Stop(true);
        if (reader_.joinable()) reader_.join();
        if (reporter_.joinable()) reporter_.join();
        ParallelOutputHub::s_activeHub_.store(previousHub_);
        NativeHidTransport::Instance().legacyOverwrite_ = false;
        NativeHidTransport::Instance().edgeLostAfterUs_ = 1'000'000ULL;
        NativeHidTransport::Instance().silentAfterUs_ = 250'000ULL;
        NativeHidTransport::Instance().ringStaleUs_ = 2'000'000ULL;
        NativeHidTransport::Instance().Shutdown(false);
        hub.reset();
    }

    [[nodiscard]] uint16_t Vk(uint32_t i) const noexcept { return cfg_.keyboard ? kKeys[i % 3U] : kButtons[i % 3U]; }
    [[nodiscard]] uint8_t Code(uint32_t i) const noexcept {
        constexpr uint8_t kUsage[3]{4U, 22U, 225U};
        return cfg_.keyboard ? kUsage[i % 3U] : static_cast<uint8_t>(i % 3U);
    }

    // Taps button/key i % 3, waiting for room as a rule worker does.
    [[nodiscard]] bool Tap(uint32_t i) {
        const auto until = Clock::now() + std::chrono::seconds(3);
        HubSubmit r = HubSubmit::Full;
        while ((r = hub->TryTapInstant(kHubWorkerBench, 1U, Vk(i), -1)) == HubSubmit::Full && Clock::now() < until) {
            SwitchToThread();
        }
        return r == HubSubmit::Ok;
    }

    // Everything queued has left the hub, the driver and the simulated Windows queue.
    [[nodiscard]] bool Drain(uint32_t timeoutMs) {
        if (!hub->FlushAndDrainForTest(timeoutMs)) return false;
        const auto until = Clock::now() + std::chrono::milliseconds(timeoutMs);
        while (Clock::now() < until) {
            if (seen_.load() == slot_->localSeqNo) {
                const std::lock_guard lock(queueLock_);
                if (queue_.empty() && !readerBusy_) return true;
            }
            SwitchToThread();
        }
        return false;
    }

    [[nodiscard]] std::vector<RigEdge> Received() { const std::lock_guard lock(queueLock_); return received_; }
    [[nodiscard]] uint32_t Written() const { return std::atomic_ref<uint32_t>(slot_->localSeqNo).load(std::memory_order_acquire); }
    [[nodiscard]] bool LaneAsleep() const { return Queue().laneWaiting.load(std::memory_order_acquire); }
    // The lane thread is parked and the driver and Windows are done with everything so far.
    [[nodiscard]] bool AtRest() {
        const std::lock_guard lock(queueLock_);
        return LaneAsleep() && Queue().fifo.empty() && seen_.load() == Written() && queue_.empty() && !readerBusy_ &&
            slot_->ledger.Outstanding() == 0U;
    }
    [[nodiscard]] RigMotion Motion() { const std::lock_guard lock(queueLock_); return motion_; }
    // How long after key `a` the lane remembers key `b` being asked for.
    [[nodiscard]] double AskedApartUs(uint8_t a, uint8_t b) const {
        const auto& t = hub->kbLane_.changeEnqTsc;
        return static_cast<double>(static_cast<int64_t>(t[b] - t[a])) * 1e6 / static_cast<double>(SharedTiming().GetTscFrequencyHz());
    }
    [[nodiscard]] double NowMs() const { return std::chrono::duration<double, std::milli>(Clock::now() - start_).count(); }
    [[nodiscard]] uint64_t DroppedByReader() const noexcept { return droppedByReader_.load(); }
    [[nodiscard]] uint32_t Repeats() const noexcept { return repeats_.load(); }
    [[nodiscard]] uint64_t HandedOver() const noexcept { return gate_ ? gate_->HandedOver() : 0ULL; }
    [[nodiscard]] uint32_t Seen() const noexcept { return seen_.load(); }

    [[nodiscard]] mask::core::LaneDelivery Lane() const {
        const auto s = NativeHidTransport::Instance().QueryDeliveryStats();
        return cfg_.keyboard ? s.keyboard : s.mouse;
    }
    [[nodiscard]] uint64_t LostDelta() const { return Lane().lost - before_.lost; }
    [[nodiscard]] uint64_t SentDelta() const { return Lane().sent - before_.sent; }
    [[nodiscard]] uint64_t ConfirmedDelta() const { return Lane().confirmed - before_.confirmed; }
    [[nodiscard]] uint64_t RejectedDelta() const { return Lane().rejected - before_.rejected; }

    // Exactly taps 0..n-1, each a press then its release, in order.
    [[nodiscard]] bool ReceivedExactly(uint32_t taps) {
        const auto got = Received();
        if (got.size() != 2ULL * taps) return false;
        for (uint32_t i = 0; i < taps; ++i) {
            if (got[2U * i].code != Code(i) || !got[2U * i].down ||
                got[2U * i + 1U].code != Code(i) || got[2U * i + 1U].down) return false;
        }
        return true;
    }

    [[nodiscard]] bool UsesRing() const noexcept { return cfg_.ring && cfg_.ack && !cfg_.oldPolicy; }
    [[nodiscard]] bool RingInUse() const noexcept { return slot_->ring.InUse(); }
    [[nodiscard]] int32_t RingPeak() const noexcept { return ringPeak_.load(); }
    // The device goes away and a new one takes its place. Not `clean`: its host process died.
    void RestartRingDriver(bool clean, uint32_t awayMs) {
        ringDriver_->Stop(clean);
        Sleep(awayMs);
        ringDriver_->Start();
    }

    // Stands in for Windows, so nothing is typed into real apps.
    static void SetSender(WindowsInput::SendFn send) { NativeHidTransport::Instance().windowsInput_.SetSender(send); }
    static void SetBlocked(bool on) { NativeHidTransport::Instance().windowsBlocked_.store(on); }
    static void ForgetWindowsKeys() { NativeHidTransport::Instance().keysViaWindows_.store(false); }

    std::unique_ptr<mask::core::EngineSharedState> state{};
    std::unique_ptr<ParallelOutputHub> hub{};

private:
    // As the patched driver would: the C reader from third_party/hidmaestro_ring on Mask's own ring.
    void StartRingDriver() {
        RingSimDriver::Hooks h{};
        h.report = [this](const uint8_t* payload, uint32_t size, uint32_t seq) {
            std::array<uint8_t, 8> now{};
            std::memcpy(now.data(), payload, (std::min<size_t>)(size, now.size()));
            BusyWaitUs(cfg_.driverUs);
            Enqueue(ringLast_, now);
            ringLast_ = now;
            const auto behind = static_cast<int32_t>(std::atomic_ref<uint32_t>(slot_->ring.View()->tail).load() -
                static_cast<uint32_t>(std::atomic_ref<uint64_t>(slot_->ring.View()->claim).load())); // tail is stored last
            if (behind > ringPeak_.load()) ringPeak_.store(behind);
            seen_.store(seq, std::memory_order_release);
        };
        h.acknowledge = [this](uint32_t seq) {
            auto& ack = *const_cast<HIDMaestroSharedAck*>(slot_->ackView);
            std::atomic_ref<uint32_t>(ack.deliveredSeq).store(seq, std::memory_order_release);
        };
        h.beforeRead = [this](uint64_t n) {
            if (n != cfg_.stallAtFrame) return;
            const auto until = Clock::now() + std::chrono::milliseconds(cfg_.stallMs);
            while (Clock::now() < until && !stop_.load()) Sleep(1);
        };
        ringDriver_ = std::make_unique<RingSimDriver>(slot_->ring.View(), slot_->inputEvent, std::move(h), 1U);
        ringDriver_->Start();
        // The driver joins within half a second of the start; a scenario begins once it has.
        while (!slot_->ring.ReaderHere()) SwitchToThread();
    }
    [[nodiscard]] ParallelOutputHub::DeviceLane& Queue() const { return cfg_.keyboard ? hub->kbLane_ : hub->mouseLane_; }

    // As the real driver: reads whatever the section holds now, then tells HID class.
    void DriverMain() {
        // The real driver host and Windows' input thread both outrank ordinary threads.
        (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        uint32_t frames = 0;
        std::array<uint8_t, 8> last{};
        bool look = !gate_; // with the gate, one look at the section per wakeup and no more
        while (!stop_.load(std::memory_order_acquire)) {
            if (!look) {
                if (!gate_->Wait()) return;
                look = true;
            }
            auto& in = *slot_->inputView;
            const uint32_t seq = std::atomic_ref<uint32_t>(in.seqNo).load(std::memory_order_acquire);
            if (seq == seen_.load(std::memory_order_relaxed) || (seq & 1U) != 0U) {
                look = !gate_ || (seq & 1U) != 0U; // half written: read again, as the real driver does
                _mm_pause();
                continue;
            }
            ++frames;
            if (frames == cfg_.stallAtFrame) {
                // Sleep(1) may take 15 ms: go by the clock.
                const auto until = Clock::now() + std::chrono::milliseconds(cfg_.stallMs);
                while (Clock::now() < until && !stop_.load()) Sleep(1);
                continue; // look again: the section may hold a newer frame by now
            }
            std::array<uint8_t, 8> now{};
            std::memcpy(now.data(), in.extendedReportData, 8U);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (std::atomic_ref<uint32_t>(in.seqNo).load(std::memory_order_relaxed) != seq) continue;
            BusyWaitUs(cfg_.driverUs);
            Enqueue(last, now);
            last = now;
            seen_.store(seq, std::memory_order_release);
            if (cfg_.ack) {
                auto& ack = *const_cast<HIDMaestroSharedAck*>(slot_->ackView);
                std::atomic_ref<uint32_t>(ack.deliveredSeq).store(seq, std::memory_order_release);
                if (cfg_.signalAck && slot_->ackEvent != nullptr) (void)SetEvent(slot_->ackEvent);
            }
            look = !gate_;
        }
    }

    void Enqueue(const std::array<uint8_t, 8>& last, const std::array<uint8_t, 8>& now) {
        const std::lock_guard lock(queueLock_);
        const auto add = [&](uint8_t code, bool down) {
            if (queue_.size() - queueHead_ < 100U) queue_.push_back({code, down, 0.0, motion_.x}); // else gone, silently
        };
        if (!cfg_.keyboard) {
            motion_.x += static_cast<int16_t>(now[2] | (now[3] << 8U));
            motion_.y += static_cast<int16_t>(now[4] | (now[5] << 8U));
            motion_.wheel += static_cast<int8_t>(now[6]);
            motion_.farX = (std::max)(motion_.farX, motion_.x);
            motion_.nearX = (std::min)(motion_.nearX, motion_.x);
            for (uint8_t b = 0; b < 5U; ++b) {
                if (((last[0] ^ now[0]) >> b) & 1U) add(b, ((now[0] >> b) & 1U) != 0U);
            }
            return;
        }
        const auto has = [](const std::array<uint8_t, 8>& s, uint8_t k) {
            return std::find(s.begin() + 2, s.end(), k) != s.end();
        };
        for (size_t i = 2; i < 8U; ++i) if (last[i] != 0U && !has(now, last[i])) add(last[i], false);
        for (uint8_t b = 0; b < 8U; ++b) {
            if (((last[0] ^ now[0]) >> b) & 1U) add(static_cast<uint8_t>(224U + b), ((now[0] >> b) & 1U) != 0U);
        }
        for (size_t i = 2; i < 8U; ++i) if (now[i] != 0U && !has(last, now[i])) add(now[i], true);
    }

    void ReaderMain() {
        (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        uint32_t entry = 0;
        RigEdge held{};
        Clock::time_point repeatAt{};
        auto& transport = NativeHidTransport::Instance();
        while (!stop_.load(std::memory_order_acquire)) {
            RigEdge e{};
            {
                const std::lock_guard lock(queueLock_);
                if (queueHead_ == queue_.size()) {
                    queue_.clear();
                    queueHead_ = 0;
                    readerBusy_ = false;
                } else {
                    e = queue_[queueHead_++];
                    readerBusy_ = true;
                }
            }
            if (!readerBusy_) {
                if (cfg_.typematic && held.down && Clock::now() >= repeatAt) {
                    transport.OnWindowsReportedEdge(HidDeviceRole::Keyboard, held.code, true);
                    repeatAt = Clock::now() + std::chrono::milliseconds(33);
                    repeats_.fetch_add(1U);
                }
                BusyWaitUs(1);
                continue;
            }
            BusyWaitUs(cfg_.readerUs);
            ++entry;
            if (entry > cfg_.dropFrom && entry <= cfg_.dropFrom + cfg_.dropCount) {
                droppedByReader_.fetch_add(1);
                continue;
            }
            if (e.down || e.code == held.code) {
                held = e;
                repeatAt = Clock::now() + std::chrono::milliseconds(250);
            }
            e.atMs = std::chrono::duration<double, std::milli>(Clock::now() - start_).count();
            {
                const std::lock_guard lock(queueLock_);
                received_.push_back(e);
            }
            if (cfg_.confirm && DelaysReports()) {
                const std::lock_guard lock(queueLock_);
                reports_.push_back({e, Clock::now()});
            } else if (cfg_.confirm) {
                const auto role = cfg_.keyboard ? HidDeviceRole::Keyboard : HidDeviceRole::Mouse;
                transport.OnWindowsReportedEdge(role, e.code, e.down);
            }
        }
    }

    [[nodiscard]] bool DelaysReports() const noexcept {
        return cfg_.reportDelayUs != 0U || cfg_.skipReport != 0U;
    }

    // Mask's own Raw Input listener, running behind the target.
    void ReporterMain() {
        (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        size_t next = 0;
        while (!stop_.load(std::memory_order_acquire)) {
            std::pair<RigEdge, Clock::time_point> r{};
            {
                const std::lock_guard lock(queueLock_);
                if (next < reports_.size()) r = reports_[next];
            }
            if (r.second == Clock::time_point{}) {
                BusyWaitUs(2);
                continue;
            }
            ++next;
            const auto due = r.second + std::chrono::microseconds(cfg_.reportDelayUs);
            while (Clock::now() < due && !stop_.load()) _mm_pause();
            if (next == cfg_.skipReport) continue;
            NativeHidTransport::Instance().OnWindowsReportedEdge(
                cfg_.keyboard ? HidDeviceRole::Keyboard : HidDeviceRole::Mouse, r.first.code, r.first.down);
        }
    }

    RigConfig cfg_{};
    NativeHidTransport::SlotChannel* slot_{nullptr};
    ParallelOutputHub* previousHub_{nullptr};
    mask::core::LaneDelivery before_{};
    Clock::time_point start_{};
    std::unique_ptr<SimulatedDriverGate> gate_{};
    std::thread driver_{};
    std::unique_ptr<RingSimDriver> ringDriver_{};
    std::array<uint8_t, 8> ringLast_{};
    std::atomic<int32_t> ringPeak_{0}; // most frames seen waiting
    std::thread reader_{};
    std::thread reporter_{};
    std::vector<std::pair<RigEdge, Clock::time_point>> reports_{};
    std::atomic<bool> stop_{false};
    std::atomic<uint32_t> seen_{0};
    std::atomic<uint32_t> repeats_{0};
    std::atomic<uint64_t> droppedByReader_{0};
    std::mutex queueLock_{};
    std::vector<RigEdge> queue_{};
    RigMotion motion_{};
    size_t queueHead_{0};
    std::atomic<bool> readerBusy_{false};
    std::vector<RigEdge> received_{};
};

namespace {

// Under the new policy every edge arrives exactly once, in order, and nothing is reported lost. Under the old
// one the same scenario must lose edges, or it proves nothing.
[[nodiscard]] bool NothingLost(const char* name, RigConfig cfg, uint32_t taps) {
    for (const bool oldPolicy : {false, true}) {
        if (oldPolicy && cfg.ring) break; // shown in the first round
        cfg.oldPolicy = oldPolicy;
        RegistrationRig rig(cfg);
        bool ok = rig.Start();
        for (uint32_t i = 0; ok && i < taps; ++i) ok = rig.Tap(i);
        ok = ok && rig.Drain(4000U);
        ok = ok && (!rig.UsesRing() || rig.RingInUse());
        const bool exact = ok && rig.ReceivedExactly(taps);
        const auto got = rig.Received().size();
        const bool good = oldPolicy
            ? (ok && !exact)
            : (exact && rig.LostDelta() == 0ULL && rig.SentDelta() == 2ULL * taps &&
               (!cfg.confirm || rig.ConfirmedDelta() == 2ULL * taps));
        if (!good) {
            std::printf("    [%s/%s/%s] ok=%d received=%zu of %u lost=%llu confirmed=%llu\n", name,
                cfg.keyboard ? "keys" : "mouse", oldPolicy ? "old policy should lose" : "new policy", ok ? 1 : 0, got, 2U * taps,
                static_cast<unsigned long long>(rig.LostDelta()), static_cast<unsigned long long>(rig.ConfirmedDelta()));
            return false;
        }
    }
    return true;
}

// With no confirmation from Windows, Mask can only pace itself: a reader Windows does not schedule for
// long enough can still miss an edge, unseen. Holds the pacing to losing far less than the old policy.
[[nodiscard]] bool PacedBlind(const char* name, RigConfig cfg, uint32_t taps) {
    size_t missing[2]{};
    cfg.confirm = false;
    cfg.silentAfterMs = 50U; // nothing will report here, so do not sit out the full wait
    for (int attempt = 0; attempt < 3; ++attempt) { // a starved PC can stop the reader itself
        for (const bool oldPolicy : {false, true}) {
            cfg.oldPolicy = oldPolicy;
            RegistrationRig rig(cfg);
            bool ok = rig.Start();
            for (uint32_t i = 0; ok && i < taps; ++i) ok = rig.Tap(i);
            if (!ok || !rig.Drain(4000U)) return false;
            missing[oldPolicy ? 1 : 0] = 2ULL * taps - (std::min<size_t>)(2ULL * taps, rig.Received().size());
        }
        if (missing[1] != 0U && missing[0] * 4U <= missing[1]) return true;
    }
    std::printf("    [%s/%s] missing %zu, old policy %zu\n", name, cfg.keyboard ? "keys" : "mouse", missing[0], missing[1]);
    return false;
}

[[nodiscard]] bool Fail(const char* what, bool keyboard) {
    std::printf("    [%s] %s\n", keyboard ? "keys" : "mouse", what);
    return false;
}

// The virtual device restarts five times under steady traffic: what waited in the ring goes to the new
// device, nothing twice, nothing out of order.
[[nodiscard]] bool RestartsLoseNothing(bool keyboard, bool clean) {
    RigConfig cfg{};
    cfg.keyboard = keyboard;
    cfg.driverUs = 20U;
    RegistrationRig rig(cfg);
    if (!rig.Start()) return Fail("restart: start", keyboard);
    bool ok = true;
    for (uint32_t i = 0; i < 600U && ok; ++i) {
        ok = rig.Tap(i);
        if (i % 100U == 99U) rig.RestartRingDriver(clean, i % 200U == 99U ? 0U : 30U);
    }
    ok = ok && rig.Drain(4000U);
    if (ok && rig.ReceivedExactly(600U) && rig.LostDelta() == 0U && rig.ConfirmedDelta() == 1'200U && rig.RingPeak() > 1) return true;
    std::printf("    ok %d, received %zu of 1200, lost %llu, confirmed %llu, most waiting %d\n", ok ? 1 : 0, rig.Received().size(),
        static_cast<unsigned long long>(rig.LostDelta()), static_cast<unsigned long long>(rig.ConfirmedDelta()), rig.RingPeak());
    return Fail("device restarts", keyboard);
}

// A stop during a dead driver returns at once, drops the queue, and ends with everything up.
[[nodiscard]] bool StopDuringStall(bool keyboard) {
    RigConfig cfg{};
    cfg.keyboard = keyboard;
    cfg.stallAtFrame = 21U;
    cfg.stallMs = 300U;
    RegistrationRig rig(cfg);
    if (!rig.Start()) return Fail("stop: start", keyboard);
    bool ok = rig.hub->SetKeyDown(1U, 1U, rig.Vk(1)); // held across the stop
    for (uint32_t i = 0; i < 600U && ok; ++i) ok = rig.Tap(i * 3U);
    Sleep(20U);
    const auto t0 = Clock::now();
    ParallelOutputHub::ReleaseActiveHubNeutral();
    const bool direct = NativeHidTransport::Instance().ReleaseAllNeutral();
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    ok = ok && direct && rig.Drain(1000U);
    const auto got = rig.Received();
    std::array<bool, 256> down{};
    for (const auto& e : got) down[e.code] = e.down;
    const bool allUp = std::find(down.begin(), down.end(), true) == down.end();
    if (!ok || ms > 150.0 /* a few ms on an idle PC */ || !allUp || got.size() > 60U) {
        std::printf("    stop took %.1f ms, received %zu, all up %d, ok %d\n", ms, got.size(), allUp ? 1 : 0, ok ? 1 : 0);
        return Fail("stop during a stall", keyboard);
    }
    return true;
}

// Windows discards edges it was given (as with a touchpad's typing filter): each one is counted.
[[nodiscard]] bool SilentDropIsCounted(bool keyboard) {
    RigConfig cfg{};
    cfg.keyboard = keyboard;
    cfg.dropFrom = 20U;
    cfg.dropCount = 24U;
    cfg.lostAfterMs = 100U;
    RegistrationRig rig(cfg);
    if (!rig.Start()) return Fail("drop: start", keyboard);
    bool ok = true;
    for (uint32_t i = 0; i < 100U && ok; ++i) ok = rig.Tap(i);
    ok = ok && rig.Drain(3000U);
    Sleep(150U);
    if (!ok || rig.DroppedByReader() != 24U || rig.LostDelta() != 24U || rig.ConfirmedDelta() != 176U) {
        std::printf("    dropped %llu, reported lost %llu\n", static_cast<unsigned long long>(rig.DroppedByReader()),
            static_cast<unsigned long long>(rig.LostDelta()));
        return Fail("edges Windows discarded must be counted", keyboard);
    }
    return true;
}

// FrameSafe stretches instant taps; EveryClick keeps a rule's own hold even when the driver stalls.
[[nodiscard]] bool HoldTimes(bool keyboard) {
    for (const bool frameSafe : {true, false}) {
        RigConfig cfg{};
        cfg.keyboard = keyboard;
        cfg.stallAtFrame = frameSafe ? 0U : 2U;
        cfg.stallMs = 40U;
        RegistrationRig rig(cfg);
        if (!rig.Start()) return Fail("hold: start", keyboard);
        bool ok = true;
        size_t want = 0;
        if (frameSafe) {
            rig.state->registrationMode.store(1U);
            rig.state->frameSafeHoldMs.store(12U);
            rig.state->frameSafeGapMs.store(8U);
            for (int i = 0; i < 4 && ok; ++i) ok = rig.Tap(0);
            want = 8;
        } else {
            ok = rig.Tap(1);
            ok = ok && rig.hub->SetKeyDown(1U, 1U, rig.Vk(0));
            Sleep(20U);
            ok = ok && rig.hub->SetKeyUp(1U, 1U, rig.Vk(0));
            want = 4;
        }
        ok = ok && rig.Drain(1000U);
        const auto got = rig.Received();
        if (!ok || got.size() != want) return Fail("hold: count", keyboard);
        for (size_t i = frameSafe ? 1U : 3U; i < got.size(); ++i) {
            const double gap = got[i].atMs - got[i - 1U].atMs;
            const double need = frameSafe ? (got[i].down ? 8.0 : 12.0) : 15.0;
            if (gap < need - 0.5) {
                std::printf("    %s %.2f ms, needs %.2f\n", got[i].down ? "gap" : "hold", gap, need);
                return Fail("hold or gap too short", keyboard);
            }
        }
    }
    return true;
}

// Room runs out while the driver is stuck: a press is refused whole and counted, never half sent.
[[nodiscard]] bool RefusedWhole(bool keyboard) {
    RigConfig cfg{};
    cfg.keyboard = keyboard;
    cfg.stallAtFrame = 2U;
    cfg.stallMs = 60U;
    RegistrationRig rig(cfg);
    if (!rig.Start()) return Fail("full: start", keyboard);
    uint32_t taken = 0;
    uint32_t refused = 0;
    for (uint32_t i = 0; i < 2'200U; ++i) {
        // The coordinator's path: it cannot wait, and always sends the release.
        if (rig.hub->SetKeyDown(kHubWorkerLegacyCoord, 1U, rig.Vk(0))) ++taken; else ++refused;
        if (!rig.hub->SetKeyUp(kHubWorkerLegacyCoord, 1U, rig.Vk(0))) return Fail("full: release refused", keyboard);
    }
    if (!rig.Drain(4000U)) return Fail("full: drain", keyboard);
    const auto got = rig.Received();
    bool alternates = got.size() == 2ULL * taken;
    for (size_t i = 0; i < got.size() && alternates; ++i) alternates = got[i].down == ((i & 1U) == 0U);
    if (refused == 0U || !alternates || rig.RejectedDelta() != refused || rig.LostDelta() != 0U) {
        std::printf("    taken %u refused %u received %zu\n", taken, refused, got.size());
        return Fail("a full lane must refuse whole presses", keyboard);
    }
    return true;
}

// The driver sleeps between frames and wakes only when Mask signals or hands a frame over. Taps go out back to
// back and with pauses around the time it needs to fall asleep, where a wakeup would be missed.
[[nodiscard]] bool SleepingDriver(bool keyboard) {
    uint64_t handedOver = 0;
    // The first three loop straight back to the wait after writing deliveredSeq (tightest wakeup race).
    // The fourth also signals ackEvent as HIDMaestro 2.1.0 does by default, giving the awake handoff window.
    constexpr struct { uint32_t driverUs; bool signalAck; } kCases[]{
        {0U, false}, {3U, false}, {20U, false}, {3U, true}
    };
    for (const auto& tc : kCases) {
        RigConfig cfg{};
        cfg.keyboard = keyboard;
        cfg.gate = true;
        cfg.signalAck = tc.signalAck;
        cfg.driverUs = tc.driverUs;
        RegistrationRig rig(cfg);
        if (!rig.Start()) return Fail("sleeping driver: start", keyboard);
        constexpr uint32_t kTaps = 3'000U;
        bool ok = true;
        for (uint32_t i = 0; i < kTaps && ok; ++i) {
            ok = rig.Tap(i);
            if (i % 2U == 1U) BusyWaitUs(i % 41U);
        }
        ok = ok && rig.Drain(4000U);
        if (!ok || !rig.ReceivedExactly(kTaps) || rig.LostDelta() != 0U) {
            std::printf("    driver %u us (signalAck %d): received %zu of %u, lost %llu\n", tc.driverUs,
                tc.signalAck ? 1 : 0, rig.Received().size(), 2U * kTaps,
                static_cast<unsigned long long>(rig.LostDelta()));
            return Fail("a sleeping driver missed a frame", keyboard);
        }
        handedOver += rig.HandedOver();
    }
    // Otherwise the path without a signal was never tried.
    return handedOver != 0U ? true : Fail("sleeping driver: nothing was handed over", keyboard);
}

// Seven keys: the seventh is refused and counted, and none of the six is disturbed.
[[nodiscard]] bool SeventhKey() {
    RigConfig cfg{};
    cfg.keyboard = true;
    RegistrationRig rig(cfg);
    if (!rig.Start()) return Fail("seven: start", true);
    bool ok = true;
    for (uint16_t vk = 'B'; vk <= 'G'; ++vk) ok = ok && rig.hub->SetKeyDown(1U, 1U, vk);
    ok = ok && rig.hub->TryKeyDown(1U, 1U, 'A') == HubSubmit::Full && !rig.hub->SetKeyDown(1U, 1U, 'A') &&
        rig.hub->TryTapInstant(2U, 1U, 'A', -1) == HubSubmit::Full;
    ok = ok && rig.hub->SetKeyDown(1U, 1U, VK_LCONTROL); // modifiers have their own bits
    ok = ok && rig.hub->SetKeyUp(1U, 1U, 'B') && rig.hub->SetKeyDown(1U, 1U, 'A');
    rig.hub->ReleaseAllOwnedByWorker(1U);
    ok = ok && rig.Drain(1000U);
    return (ok && rig.Received().size() == 16U && rig.RejectedDelta() == 1U) ? true : Fail("seventh key", true);
}

// A device that takes nothing for seconds: the backlog is counted, and the device ends in the right state.
[[nodiscard]] bool LongOutage() {
    RigConfig cfg{};
    cfg.stallAtFrame = 2U;
    cfg.stallMs = 300U;
    cfg.giveUpMs = 100U;
    RegistrationRig rig(cfg);
    if (!rig.Start()) return Fail("outage: start", false);
    bool ok = true;
    for (uint32_t i = 0; i < 20U && ok; ++i) ok = rig.Tap(i);
    ok = ok && rig.hub->SetKeyDown(1U, 1U, VK_LBUTTON);
    Sleep(380U);
    ok = ok && rig.Drain(1000U);
    const auto got = rig.Received();
    // Frame 1 arrived, frame 2 was waiting in the section, the rest was given up; then the held button.
    return (ok && got.size() == 3U && got.back().down && got.back().code == 0U && rig.LostDelta() == 39U)
        ? true : Fail("long outage", false);
}

// One report can let go of a key and press another. Losing it loses two edges, not one.
[[nodiscard]] bool LostSwapsCountBothKeys() {
    RigConfig cfg{};
    cfg.keyboard = true;
    cfg.stallAtFrame = 2U;
    cfg.stallMs = 300U;
    cfg.giveUpMs = 100U;
    RegistrationRig rig(cfg);
    if (!rig.Start()) return Fail("lost swaps: start", true);
    bool ok = rig.hub->SetKeyDown(1U, 1U, 'A');
    for (uint32_t i = 0; i < 10U && ok; ++i) {
        ok = rig.hub->SetSeamlessSwap(1U, 1U, (i & 1U) != 0U ? 'S' : 'A', (i & 1U) != 0U ? 'A' : 'S');
    }
    Sleep(380U);
    ok = ok && rig.Drain(1000U);
    // Swap 1 was waiting in the section; the other nine were given up.
    if (ok && rig.LostDelta() == 18U) return true;
    std::printf("    ok %d, reported lost %llu\n", ok ? 1 : 0, static_cast<unsigned long long>(rig.LostDelta()));
    return Fail("lost swaps count both keys", true);
}

// A device as slow as the real one, and a lane at rest: each press is with the driver before the call that
// made it returns, the lane thread sleeps on, and nothing is lost, doubled or reordered.
[[nodiscard]] bool SentByTheCaller(bool keyboard) {
    RigConfig cfg{};
    cfg.keyboard = keyboard;
    cfg.driverUs = 100U;
    cfg.readerUs = 20U;
    RegistrationRig rig(cfg);
    if (!rig.Start()) return Fail("own thread: start", keyboard);
    constexpr uint32_t kTaps = 150U;
    uint32_t direct = 0;
    bool ok = true;
    for (uint32_t i = 0; i < kTaps && ok; ++i) {
        for (const bool down : {true, false}) {
            const auto until = Clock::now() + std::chrono::milliseconds(200);
            while (!rig.AtRest() && Clock::now() < until) _mm_pause();
            const uint32_t before = rig.Written();
            ok = ok && (down ? rig.hub->SetKeyDown(1U, 1U, rig.Vk(i)) : rig.hub->SetKeyUp(1U, 1U, rig.Vk(i)));
            if (rig.Written() != before && rig.LaneAsleep()) ++direct;
        }
    }
    // The same again without waiting, so sending here and by the lane thread take turns.
    for (uint32_t i = kTaps; i < 2U * kTaps && ok; ++i) {
        ok = rig.Tap(i);
        if (i % 7U == 0U) BusyWaitUs(500U);
    }
    ok = ok && rig.Drain(3000U) && rig.ReceivedExactly(2U * kTaps);
    if (ok && direct > kTaps && rig.LostDelta() == 0U && rig.SentDelta() == 4ULL * kTaps) return true;
    std::printf("    ok %d, %u of %u sent by the caller, received %zu\n", ok ? 1 : 0, direct, 2U * kTaps, rig.Received().size());
    return Fail("sent by the calling thread", keyboard);
}

// Motion that piles up behind a slow driver may share reports, but only between two changes of a button or
// wheel, and only while it keeps going the same way. Every change must find the mouse exactly where it would
// have been, and the way there must turn at the same places.
[[nodiscard]] bool MotionTotals() {
    RigConfig cfg{};
    cfg.driverUs = 60U;
    RegistrationRig rig(cfg);
    if (!rig.Start()) return Fail("motion: start", false);
    std::vector<int64_t> wantX;
    int64_t x = 0;
    int64_t y = 0;
    int64_t wheel = 0;
    int64_t farX = 0;
    int64_t nearX = 0;
    uint32_t moves = 0;
    uint32_t rnd = 12'345U;
    bool ok = true;
    for (uint32_t i = 0; i < 60U && ok; ++i) {
        const int32_t way = (i % 3U) == 2U ? -1 : 1;
        for (uint32_t k = 0; k < 40U && ok; ++k, ++moves) {
            rnd = rnd * 1'664'525U + 1'013'904'223U;
            const int32_t dx = way * static_cast<int32_t>((k % 20U) == 19U ? 100'000U : (rnd >> 24U));
            const int32_t dy = ((i & 1U) != 0U ? -1 : 1) * static_cast<int32_t>((rnd >> 16U) & 0x3FU);
            ok = rig.hub->SetMouseDelta(1U, 1U, dx, dy);
            x += dx;
            y += dy;
            farX = (std::max)(farX, x);
            nearX = (std::min)(nearX, x);
        }
        if ((i & 3U) == 3U) {
            ok = ok && rig.hub->SetMouseDelta(1U, 1U, 0, 0, 1);
            ++wheel;
        } else {
            ok = ok && rig.hub->SetKeyDown(1U, 1U, rig.Vk(i));
            wantX.push_back(x);
            ok = ok && rig.hub->SetMouseDelta(1U, 1U, 7, 0) && rig.hub->SetKeyUp(1U, 1U, rig.Vk(i));
            x += 7;
            farX = (std::max)(farX, x);
            wantX.push_back(x);
        }
    }
    ok = ok && rig.Drain(4000U);
    const auto got = rig.Received();
    bool places = got.size() == wantX.size();
    for (size_t i = 0; i < got.size() && places; ++i) places = got[i].x == wantX[i] && got[i].down == ((i & 1U) == 0U);
    const auto path = rig.Motion();
    const uint32_t frames = rig.Seen() / 2U;
    if (ok && places && path.x == x && path.y == y && path.wheel == wheel && path.farX == farX && path.nearX == nearX &&
        frames < moves / 2U && rig.LostDelta() == 0U) return true;
    std::printf("    ok %d, places %d, x %lld of %lld, y %lld of %lld, wheel %lld of %lld, %u reports for %u moves\n", ok ? 1 : 0,
        places ? 1 : 0, static_cast<long long>(path.x), static_cast<long long>(x), static_cast<long long>(path.y),
        static_cast<long long>(y), static_cast<long long>(path.wheel), static_cast<long long>(wheel), frames, moves);
    return Fail("motion totals", false);
}

// Keys pressed while the driver is busy may share a report. Each press and release still arrives, presses in
// the order they were made, and a modifier pressed after a key stays after it.
[[nodiscard]] bool JoinedKeys() {
    RigConfig cfg{};
    cfg.keyboard = true;
    cfg.driverUs = 200U;
    RegistrationRig rig(cfg);
    if (!rig.Start()) return Fail("joined keys: start", true);
    constexpr uint8_t kCtrl = 224U, kA = 4U, kC = 6U, kD = 7U, kS = 22U;
    constexpr uint32_t kRounds = 40U;
    bool ok = true;
    for (uint32_t i = 0; i < kRounds && ok; ++i) {
        for (const uint16_t vk : {uint16_t{'S'}, uint16_t{'D'}, uint16_t{'A'}}) ok = ok && rig.hub->SetKeyDown(1U, 1U, vk);
        ok = ok && rig.hub->SetKeyDown(1U, 1U, VK_LCONTROL) && rig.hub->SetKeyDown(1U, 1U, 'C');
        for (const uint16_t vk : {uint16_t{'C'}, uint16_t{VK_LCONTROL}, uint16_t{'A'}, uint16_t{'S'}, uint16_t{'D'}}) {
            ok = ok && rig.hub->SetKeyUp(1U, 1U, vk);
        }
    }
    ok = ok && rig.Drain(4000U);
    const auto got = rig.Received();
    ok = ok && got.size() == 10ULL * kRounds;
    constexpr std::array<uint8_t, 5> kOrder{kS, kD, kA, kCtrl, kC};
    for (size_t i = 0; i < got.size() && ok; i += 10U) {
        std::array<bool, 256> up{};
        for (size_t k = 0; k < 5U; ++k) {
            ok = ok && got[i + k].down && got[i + k].code == kOrder[k] && !got[i + 5U + k].down && !up[got[i + 5U + k].code];
            up[got[i + 5U + k].code] = true;
        }
    }
    const uint32_t frames = rig.Seen() / 2U;
    if (!ok || frames >= 7U * kRounds || rig.LostDelta() != 0U || rig.SentDelta() != 10ULL * kRounds) {
        std::printf("    received %zu of %u in %u reports\n", got.size(), 10U * kRounds, frames);
        return Fail("joined keys", true);
    }

    // Two holds that shared their press keep their own lengths: S was asked for 5 ms after A.
    RigConfig stall = cfg;
    stall.stallAtFrame = 1U;
    stall.stallMs = 30U;
    rig.Stop();
    RegistrationRig late(stall);
    if (!late.Start()) return Fail("joined holds: start", true);
    ok = late.hub->SetKeyDown(1U, 1U, 'D') && late.hub->SetKeyDown(1U, 1U, 'A');
    BusyWaitUs(5'000U);
    ok = ok && late.hub->SetKeyDown(1U, 1U, 'S') && late.Drain(1000U) && late.Seen() == 4U &&
        late.AskedApartUs(kA, kS) >= 4'900.0;
    for (const uint16_t vk : {uint16_t{'A'}, uint16_t{'S'}, uint16_t{'D'}}) ok = ok && late.hub->SetKeyUp(1U, 1U, vk);
    return ok && late.Drain(1000U) && late.Received().size() == 6U ? true : Fail("joined holds", true);
}

// E toggles an endless loop of one timed key press, as the graph compiler emits it ("hold for" has no
// pause between a release and the next press). Runs through the real scheduler, hub and transport.
class ToggleFlow {
public:
    // `watch` adds a second loop beside it that never waits: G is held while Q is down, else let go.
    // `stopOnRelease` is the profile's "When released: stop", which must not end a toggled flow.
    ToggleFlow(RegistrationRig& rig, double downMs, double upMs, bool watch = false, bool stopOnRelease = false,
               KeySend send = KeySend::Settings) : rig_(rig) {
        using namespace mask::rules;
        RuleProfile prof{};
        prof.EnsureBaseLayer();
        RuleChain rc{};
        rc.enabled = true;
        rc.trigger.vkCode = 'E';
        rc.trigger.mode = TriggerMode::Toggle;
        ActionNode begin{};
        begin.kind = ActionNodeKind::LoopStart;
        begin.loopStart.count = 0U;
        ActionNode tap{};
        tap.kind = ActionNodeKind::KeyAction;
        tap.keyAction.mode = KeyActionMode::Tap;
        tap.keyAction.vkCode = 'F';
        tap.keyAction.downMs = downMs;
        tap.keyAction.upMs = upMs;
        tap.keyAction.send = send;
        ActionNode end{};
        end.kind = ActionNodeKind::LoopEnd;
        rc.settings.releaseToAbort = stopOnRelease;
        rc.actions = {begin, tap, end};
        prof.rules.push_back(rc);
        if (watch) {
            ActionNode check{};
            check.kind = ActionNodeKind::IfCheck;
            check.ifCheck.condition.kind = ConditionKind::StateCheck;
            check.ifCheck.condition.stateCheck.kind = StateCheckKind::KeyHeld;
            check.ifCheck.condition.stateCheck.vkCode = 'Q';
            ActionNode otherwise{};
            otherwise.kind = ActionNodeKind::ElseBranch;
            ActionNode endIf{};
            endIf.kind = ActionNodeKind::EndIf;
            ActionNode hold = tap;
            hold.keyAction.mode = KeyActionMode::DownOnly;
            hold.keyAction.vkCode = 'G';
            hold.keyAction.downMs = hold.keyAction.upMs = 0.0;
            ActionNode let = hold;
            let.keyAction.mode = KeyActionMode::UpOnly;
            rc.actions = {begin, check, hold, otherwise, let, endIf, end};
            prof.rules.push_back(rc);
        }
        sched_ = std::make_unique<mask::runtime::ParallelRuleScheduler>(*rig.state, SharedTiming(), *rig.hub);
        sched_->Start();
        sched_->SetCompiledSnapshot(mask::runtime::RuleCompiler::Compile(prof));
    }
    ~ToggleFlow() { sched_->Shutdown(); }
    ToggleFlow(const ToggleFlow&) = delete;
    ToggleFlow& operator=(const ToggleFlow&) = delete;

    void Toggle() {
        for (const bool down : {true, false}) {
            const uint64_t t = mask::timing::TimingEngine::ReadTsc();
            rig_.state->physicalKeyState['E'].store(down ? 1U : 0U, std::memory_order_release);
            (void)rig_.state->inputEventQueue.try_push(mask::core::InputTriggerEvent{t, 'E', down, {}});
            sched_->CoordinatorTick(t);
        }
    }

    // Starts the flow, waits for `edges` edges to arrive, stops it, and returns their times since the start.
    [[nodiscard]] std::vector<RigEdge> Run(size_t edges, uint32_t timeoutMs) {
        const size_t before = rig_.Received().size();
        const double t0 = rig_.NowMs();
        Toggle();
        while (rig_.Received().size() < before + edges && rig_.NowMs() - t0 < timeoutMs) Sleep(1U);
        Toggle();
        (void)rig_.Drain(1000U);
        const auto all = rig_.Received();
        std::vector<RigEdge> out(all.begin() + static_cast<ptrdiff_t>(before), all.end());
        for (auto& e : out) e.atMs -= t0;
        return out;
    }

    [[nodiscard]] size_t Running() const noexcept { return sched_->GetActiveWorkerCount(); }

private:
    RegistrationRig& rig_;
    std::unique_ptr<mask::runtime::ParallelRuleScheduler> sched_{};
};

[[nodiscard]] uint64_t ProcessCpuUs() noexcept {
    FILETIME a{}, b{}, kernel{}, user{};
    (void)GetProcessTimes(GetCurrentProcess(), &a, &b, &kernel, &user);
    const auto us = [](const FILETIME& f) { return ((static_cast<uint64_t>(f.dwHighDateTime) << 32U) | f.dwLowDateTime) / 10ULL; };
    return us(kernel) + us(user);
}

// Two loops on one toggle: F taps at its rate while the other loop only checks something. Letting go of
// the trigger key changes nothing, and switching the flow off lets go of the key the second loop held.
[[nodiscard]] bool ToggleBesideWatcher() {
    constexpr uint8_t kF = 9U;
    constexpr uint8_t kG = 10U;
    const char* why = "";
    for (int attempt = 0; attempt < 3; ++attempt) { // a busy PC can delay the test itself
        RigConfig cfg{};
        cfg.keyboard = true;
        RegistrationRig rig(cfg);
        if (!rig.Start()) return Fail("watcher: start", true);
        ToggleFlow flow(rig, 5.0, 0.0, true, true);
        const auto held = [&rig](uint8_t code) {
            bool down = false;
            for (const auto& e : rig.Received()) if (e.code == code) down = e.down;
            return down;
        };
        const auto presses = [&rig](uint8_t code) {
            const auto all = rig.Received();
            return std::count_if(all.begin(), all.end(), [code](const RigEdge& e) { return e.code == code && e.down; });
        };
        why = "";
        for (int start = 0; start < 2 && *why == '\0'; ++start) {
            const auto before = presses(kF);
            const uint64_t cpu0 = ProcessCpuUs();
            const double t0 = rig.NowMs();
            flow.Toggle(); // press and let go
            Sleep(100U);
            if (flow.Running() != 2U) { why = "letting go of the trigger ended a toggled flow"; break; }
            rig.state->physicalKeyState['Q'].store(1U, std::memory_order_release);
            Sleep(100U);
            const bool gDown = held(kG);
            const double ms = rig.NowMs() - t0;
            const auto taps = presses(kF) - before;
            const double busy = static_cast<double>(ProcessCpuUs() - cpu0) / 1000.0 / ms;
            flow.Toggle();
            Sleep(20U);
            rig.state->physicalKeyState['Q'].store(0U, std::memory_order_release);
            (void)rig.Drain(1000U);
            if (!gDown) why = "the checking loop did not press its key";
            else if (static_cast<double>(taps) < ms / 5.0 * 0.9) why = "the tapping loop lost its rate";
            else if (flow.Running() != 0U) why = "switching off did not end both loops";
            else if (held(kF) || held(kG)) why = "a key stayed down after switching off";
            // The simulated driver and reader spin on a core each; a third means the check spins too.
            else if (busy > 2.6) why = "the checking loop uses a whole core";
            if (*why != '\0') std::printf("    start %d: %lld taps in %.0f ms, %.1f cores\n", start, static_cast<long long>(taps), ms, busy);
        }
        // Switched on and off at every point of a tap: nothing may stay down.
        rig.state->physicalKeyState['Q'].store(1U, std::memory_order_release);
        for (uint32_t i = 0; i < 24U && *why == '\0'; ++i) {
            flow.Toggle();
            BusyWaitUs(400U * i);
            flow.Toggle();
            for (int n = 0; n < 50 && flow.Running() != 0U; ++n) Sleep(1U);
            (void)rig.Drain(1000U);
            if (held(kF) || held(kG)) why = "a key stayed down after a quick on and off";
        }
        if (*why == '\0') return true;
    }
    return Fail(why, true);
}

// A repeating key keeps its rate and its hold from the first press, on the first start and on a restart,
// however long Windows' reports take, and one missing report costs at most a moment.
[[nodiscard]] bool RateFromFirstPress(double downMs, double upMs, uint32_t reportDelayUs, uint32_t skipReport) {
    double period = 0.0;
    double shortest = 0.0;
    double total = 0.0;
    size_t edges = 0;
    for (int attempt = 0; attempt < 3; ++attempt) { // a busy PC can delay the test itself
        RigConfig cfg{};
        cfg.keyboard = true;
        cfg.reportDelayUs = reportDelayUs;
        cfg.skipReport = skipReport;
        RegistrationRig rig(cfg);
        if (!rig.Start()) return Fail("rate: start", true);
        ToggleFlow flow(rig, downMs, upMs);
        bool good = true;
        for (int start = 0; start < 2 && good; ++start) {
            const auto e = flow.Run(41U, 400U);
            edges = e.size();
            good = edges >= 41U;
            if (!good) break;
            std::vector<double> periods;
            std::vector<double> holds;
            for (size_t i = 0; i < 20U; ++i) periods.push_back(e[2U * i + 2U].atMs - e[2U * i].atMs);
            for (size_t i = 0; i < 20U; ++i) holds.push_back(e[2U * i + 1U].atMs - e[2U * i].atMs);
            std::nth_element(periods.begin(), periods.begin() + 10, periods.end());
            std::nth_element(holds.begin(), holds.begin() + 2, holds.end());
            period = periods[10];
            shortest = holds[2]; // the third shortest: the test's own clock may be interrupted
            total = e[40].atMs - e[0].atMs;
            const double want = downMs + upMs;
            good = period < want * 1.05 && shortest > downMs * 0.85 && total < 20.0 * want * 1.1 + (skipReport != 0U ? 40.0 : 5.0);
            Sleep(20U);
        }
        if (good && rig.LostDelta() == (skipReport != 0U ? 1U : 0U)) return true;
    }
    std::printf("    %.0f/%.0f ms, reports after %u us, missing #%u: %zu edges, period %.2f, hold %.2f, 20 presses in %.1f ms\n",
        downMs, upMs, reportDelayUs, skipReport, edges, period, shortest, total);
    return Fail("rate from the first press", true);
}

// Windows repeats a key held for long: the repeats confirm nothing and the release still matches.
[[nodiscard]] bool LongHoldRepeats() {
    RigConfig cfg{};
    cfg.keyboard = true;
    cfg.typematic = true;
    RegistrationRig rig(cfg);
    if (!rig.Start()) return Fail("repeat: start", true);
    bool ok = rig.hub->SetKeyDown(1U, 1U, rig.Vk(0));
    Sleep(330U);
    ok = ok && rig.hub->SetKeyUp(1U, 1U, rig.Vk(0)) && rig.Tap(0) && rig.Drain(1000U);
    return (ok && rig.Repeats() != 0U && rig.Received().size() == 4U && rig.ConfirmedDelta() == 4U && rig.LostDelta() == 0U)
        ? true : Fail("repeats of a held key", true);
}

// What the stand-in for Windows was given. `calls` counts SendInput calls that took something.
struct FakeWindows {
    std::mutex lock;
    std::vector<std::pair<uint16_t, bool>> got; // scan code, down
    std::vector<Clock::time_point> at;
    uint32_t calls{0};
    std::atomic<int> refuse{0};       // calls to refuse first
    std::atomic<uint32_t> stallMs{0}; // the next call takes this long, so more input piles up behind it

    static FakeWindows& Get() { static FakeWindows f; return f; }
    static UINT WINAPI Send(UINT n, LPINPUT in, int) {
        auto& f = Get();
        if (const uint32_t ms = f.stallMs.exchange(0U); ms != 0U) Sleep(ms);
        if (f.refuse.load() > 0) { f.refuse.fetch_sub(1); return 0U; }
        const std::lock_guard g(f.lock);
        for (UINT i = 0; i < n; ++i) {
            f.got.emplace_back(in[i].ki.wScan, (in[i].ki.dwFlags & KEYEVENTF_KEYUP) == 0U);
            f.at.push_back(Clock::now());
        }
        ++f.calls;
        return n;
    }
    void Clear() { const std::lock_guard g(lock); got.clear(); at.clear(); calls = 0U; }
    [[nodiscard]] bool Is(std::initializer_list<std::pair<uint16_t, bool>> want) {
        const std::lock_guard g(lock);
        return std::equal(got.begin(), got.end(), want.begin(), want.end());
    }
};

// Each key goes out, and is let go of, the way its own node asked for; batching never merges or reorders.
[[nodiscard]] bool KeysChooseTheirWay() {
    constexpr uint16_t kA = 0x1EU, kS = 0x1FU, kD = 0x20U; // scan codes
    struct Swap {
        Swap() { RegistrationRig::SetSender(&FakeWindows::Send); }
        ~Swap() {
            (void)NativeHidTransport::Instance().ReleaseAllNeutral();
            RegistrationRig::SetBlocked(false);
            RegistrationRig::ForgetWindowsKeys();
            RegistrationRig::SetSender(&::SendInput);
        }
    } const swap;
    auto& win = FakeWindows::Get();
    auto& transport = NativeHidTransport::Instance();
    const bool settingWas = transport.WindowsInputOn();
    RigConfig cfg{};
    cfg.keyboard = true;
    RegistrationRig rig(cfg);
    if (!rig.Start()) return Fail("own way: start", true);
    auto& hub = *rig.hub;
    const auto down = [&hub](uint16_t vk, KeySend send) { return hub.SetKeyDown(1U, 1U, vk, -1, 0ULL, send); };
    const auto up = [&hub](uint16_t vk) { return hub.SetKeyUp(1U, 1U, vk); };
    const auto device = [&rig](std::initializer_list<std::pair<int, bool>> want) {
        const auto got = rig.Received();
        return std::equal(got.begin(), got.end(), want.begin(), want.end(),
                          [](const RigEdge& e, const auto& w) { return e.code == w.first && e.down == w.second; });
    };

    // Two keys held at once on two ways: neither sees the other, and a stop lets go of both.
    win.Clear();
    bool ok = down('A', KeySend::Device) && down('S', KeySend::Windows) && down('D', KeySend::WindowsSingle) && up('A') && up('S') && up('D') && rig.Drain(1000U);
    if (!ok || !device({{4, true}, {4, false}}) || !win.Is({{kS, true}, {kD, true}, {kS, false}, {kD, false}})) return Fail("own way: two keys", true);
    win.Clear();
    ok = down('A', KeySend::Device) && down('S', KeySend::Windows) && rig.Drain(1000U);
    hub.ReleaseAllNeutral();
    ok = ok && rig.Drain(1000U);
    if (!ok || rig.Received().size() != 4U || !win.Is({{kS, true}, {kS, false}})) return Fail("own way: stop", true);

    // The setting only decides for keys that leave it to the setting, and a held key keeps its way.
    win.Clear();
    transport.SetWindowsInput(true);
    ok = down('A', KeySend::Device) && down('S', KeySend::Settings) && up('A') && up('S') && rig.Drain(1000U);
    transport.SetWindowsInput(settingWas);
    if (!ok || rig.Received().size() != 6U || !win.Is({{kS, true}, {kS, false}})) return Fail("own way: with the setting on", true);

    // Four taps that pile up while Windows is busy: batched they share calls, single they never do.
    for (const KeySend send : {KeySend::Windows, KeySend::WindowsSingle}) {
        win.Clear();
        win.stallMs = 40U;
        ok = down('D', send);
        for (const char vk : {'A', 'S', 'A', 'S'}) ok = ok && hub.TryTapInstant(1U, 1U, static_cast<uint16_t>(vk), -1, send) == HubSubmit::Ok;
        ok = ok && rig.Drain(1000U) && up('D') && rig.Drain(1000U);
        const bool order = win.Is({{kD, true}, {kA, true}, {kA, false}, {kS, true}, {kS, false}, {kA, true}, {kA, false}, {kS, true}, {kS, false}, {kD, false}});
        if (!ok || !order || (send == KeySend::Windows ? win.calls > 6U : win.calls != 10U)) {
            std::printf("    %u calls, order %d\n", win.calls, order ? 1 : 0);
            return Fail("own way: batches", true);
        }
    }

    // A hold that piled up keeps its length, in a batch too.
    win.Clear();
    win.stallMs = 30U;
    ok = down('D', KeySend::Windows) && down('S', KeySend::Windows);
    BusyWaitUs(5'000U);
    ok = ok && up('S') && up('D') && rig.Drain(1000U);
    if (!ok || win.got.size() != 4U || win.at[2] - win.at[1] < std::chrono::microseconds(4'500)) return Fail("own way: hold length", true);

    // Refused for a moment (the lock screen): nothing is lost, doubled or reordered.
    win.Clear();
    win.refuse = 3;
    ok = hub.TryTapInstant(1U, 1U, 'A', -1, KeySend::Windows) == HubSubmit::Ok &&
         hub.TryTapInstant(1U, 1U, 'S', -1, KeySend::Windows) == HubSubmit::Ok && rig.Drain(2000U);
    if (!ok || !win.Is({{kA, true}, {kA, false}, {kS, true}, {kS, false}}) || rig.LostDelta() != 0U) return Fail("own way: refused", true);

    // A whole flow keeps its rate, and leaves nothing down.
    for (const KeySend send : {KeySend::Windows, KeySend::WindowsSingle}) {
        bool good = false;
        for (int attempt = 0; attempt < 3 && !good; ++attempt) { // a busy PC can delay the test itself
            ToggleFlow flow(rig, 5.0, 0.0, false, false, send);
            win.Clear();
            flow.Toggle();
            Sleep(150U);
            flow.Toggle();
            for (int n = 0; n < 50 && flow.Running() != 0U; ++n) Sleep(1U);
            ok = rig.Drain(1000U);
            const std::lock_guard g(win.lock);
            good = ok && win.got.size() >= 50U && !win.got.back().second;
            for (size_t i = 0; i < win.got.size(); ++i) good = good && win.got[i] == std::pair<uint16_t, bool>{uint16_t{0x21}, i % 2U == 0U};
        }
        if (!good) return Fail("own way: flow", true);
    }

    // After a teardown nothing more goes to Windows.
    win.Clear();
    RegistrationRig::SetBlocked(true);
    ok = down('S', KeySend::Windows) && up('S') && rig.Drain(1000U);
    return ok && win.got.empty() && rig.Received().size() == 6U ? true : Fail("own way: after a teardown", true);
}

} // namespace

bool RunRegistrationSelfTest() noexcept {
    if (!EdgeLedger::RunEdgeLedgerSelfTest()) {
        std::printf("    edge ledger\n");
        return false;
    }
    // This process only, while the test runs: Sleep(1) otherwise takes up to 15 ms.
    struct FineSleep {
        FineSleep() noexcept { timeBeginPeriod(1U); }
        ~FineSleep() { timeEndPeriod(1U); }
    } const fineSleep;
    try {
        for (const bool keyboard : {false, true}) {
            RigConfig base{};
            base.keyboard = keyboard;
            base.typematic = keyboard;

            RigConfig stall = base;       // driver stops for longer than one ACK wait (8 ms)
            stall.driverUs = 20U;
            stall.stallAtFrame = 50U;
            stall.stallMs = 40U;
            RigConfig slowWindows = base; // driver accepts at once, Windows reads slowly
            slowWindows.readerUs = 100U;
            RigConfig noAck = base;
            noAck.ack = false;
            noAck.driverUs = 100U;
            RigConfig full = base;
            full.stallAtFrame = 500U;
            full.stallMs = 60U;
            if (!NothingLost("driver stall", stall, 200U) ||
                !NothingLost("slow Windows queue", slowWindows, 400U) ||
                !PacedBlind("slow queue, no confirmation", slowWindows, 200U) ||
                !NothingLost("driver without ACK", noAck, 60U) ||
                !PacedBlind("no ACK, no confirmation", noAck, 60U) ||
                !NothingLost("full lane", full, 2'500U) ||
                !StopDuringStall(keyboard) || !SilentDropIsCounted(keyboard) ||
                !SentByTheCaller(keyboard) || !HoldTimes(keyboard) || !RefusedWhole(keyboard) || !SleepingDriver(keyboard)) return false;
        }
        for (const uint32_t delayUs : {50U, 3'000U, 8'000U}) {
            if (!RateFromFirstPress(5.0, 0.0, delayUs, 0U) || !RateFromFirstPress(3.0, 2.0, delayUs, 0U)) return false;
        }
        // Report 7 is a press, report 8 a release.
        if (!RateFromFirstPress(5.0, 0.0, 50U, 7U) || !RateFromFirstPress(5.0, 0.0, 1'000U, 8U)) return false;
        if (!MotionTotals() || !JoinedKeys() || !KeysChooseTheirWay() || !ToggleBesideWatcher() || !LongHoldRepeats() || !SeventhKey() || !LongOutage() ||
            !LostSwapsCountBothKeys()) return false;

        // Again with a driver that takes frames from the ring.
        struct RingRound {
            RingRound() noexcept { g_ringDriver = true; }
            ~RingRound() { g_ringDriver = false; }
        } const ringRound;
        std::printf("    ring round\n");
        for (const bool keyboard : {false, true}) {
            RigConfig base{};
            base.keyboard = keyboard;
            base.typematic = keyboard;
            RigConfig stall = base;
            stall.driverUs = 20U;
            stall.stallAtFrame = 50U;
            stall.stallMs = 40U;
            RigConfig slowWindows = base;
            slowWindows.readerUs = 100U;
            RigConfig full = base;
            full.stallAtFrame = 500U;
            full.stallMs = 60U;
            if (!NothingLost("ring, driver stall", stall, 200U) ||
                !NothingLost("ring, slow Windows queue", slowWindows, 400U) ||
                !PacedBlind("ring, no confirmation", slowWindows, 200U) ||
                !NothingLost("ring, full lane", full, 2'500U) ||
                !RestartsLoseNothing(keyboard, true) || !RestartsLoseNothing(keyboard, false) ||
                !StopDuringStall(keyboard) || !SilentDropIsCounted(keyboard) ||
                !HoldTimes(keyboard) || !RefusedWhole(keyboard)) return false;
        }
        return RateFromFirstPress(5.0, 0.0, 1'000U, 0U) && RateFromFirstPress(5.0, 0.0, 50U, 7U) &&
               ToggleBesideWatcher() && LongHoldRepeats() && SeventhKey();
    } catch (...) {
        return false;
    }
}

RegistrationBenchResult RunRegistrationBench(bool keyboard, bool oldPolicy, uint32_t taps) noexcept {
    RegistrationBenchResult out{};
    try {
        RigConfig cfg{};
        cfg.keyboard = keyboard;
        cfg.oldPolicy = oldPolicy;
        cfg.driverUs = 5U;
        cfg.readerUs = 20U;
        RegistrationRig rig(cfg);
        if (!rig.Start()) return out;
        const auto t0 = Clock::now();
        for (uint32_t i = 0; i < taps; ++i) if (rig.Tap(i)) out.sent += 2U;
        (void)rig.Drain(10'000U);
        out.seconds  = std::chrono::duration<double>(Clock::now() - t0).count();
        out.received = rig.Received().size();
        out.lost     = rig.LostDelta();
    } catch (...) {
        out = {};
    }
    return out;
}

} // namespace mask::hid
