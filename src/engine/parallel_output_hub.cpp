// ParallelOutputHub core: lifecycle, lane threads (drain + inspector feed), worker/neutral
// release paths and the direct/flush entry points. Per-device setters live in
// parallel_output_setters.cpp and the self-test in parallel_output_selftest.cpp.

#include "parallel_output_internal.hpp"

#include <bit>
#include <numeric>
#include <utility>

namespace mask::hid {

using namespace output_hub_internal;

std::atomic<ParallelOutputHub*> ParallelOutputHub::s_activeHub_{nullptr};

ParallelOutputHub::ParallelOutputHub(
    mask::core::EngineSharedState& sharedState,
    mask::timing::TimingEngine& timingEngine
) noexcept
    : sharedState_(sharedState)
    , timingEngine_(timingEngine) {
    activeTier_.fill(kHubUnheldTier);
    sendOf_.fill(KeySend::Device);
}

ParallelOutputHub::~ParallelOutputHub() noexcept {
    Shutdown();
}

void ParallelOutputHub::AcquireSpin(std::atomic_flag& flag) noexcept {
    SpinAcquire(flag);
}

void ParallelOutputHub::ReleaseSpin(std::atomic_flag& flag) noexcept {
    SpinRelease(flag);
}

uint8_t ParallelOutputHub::ClampTier(uint8_t tier) noexcept {
    return (tier < static_cast<uint8_t>(kNumPriorityTiers))
        ? tier
        : static_cast<uint8_t>(kNumPriorityTiers - 1U);
}

uint8_t ParallelOutputHub::HighestOwnerTier(const uint64_t tierBits[kNumPriorityTiers]) noexcept {
    for (int t = static_cast<int>(kNumPriorityTiers) - 1; t >= 0; --t) {
        if (tierBits[t] != 0ULL) {
            return static_cast<uint8_t>(t);
        }
    }
    return kHubUnheldTier;
}

void ParallelOutputHub::Start() noexcept {
    if (running_.load(std::memory_order_acquire)) {
        return;
    }

    mouseWakeEvent_   = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    kbWakeEvent_      = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    winKeyWakeEvent_  = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    gamepadWakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    for (DeviceLane* lane : {&mouseLane_, &kbLane_, &winKeyLane_, &gamepadLane_}) {
        lane->waitTimer = CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    mouseLane_.laneWaiting.store(false, std::memory_order_relaxed);
    kbLane_.laneWaiting.store(false, std::memory_order_relaxed);
    winKeyLane_.laneWaiting.store(false, std::memory_order_relaxed);
    gamepadLane_.laneWaiting.store(false, std::memory_order_relaxed);

    running_.store(true, std::memory_order_release);
    s_activeHub_.store(this, std::memory_order_release);

    mouseThread_    = std::thread([this]() noexcept { LaneThreadMain(mouseLane_, mouseWakeEvent_); });
    keyboardThread_ = std::thread([this]() noexcept { LaneThreadMain(kbLane_, kbWakeEvent_); });
    winKeyThread_   = std::thread([this]() noexcept { LaneThreadMain(winKeyLane_, winKeyWakeEvent_); });
    gamepadThread_  = std::thread([this]() noexcept { LaneThreadMain(gamepadLane_, gamepadWakeEvent_); });
}

void ParallelOutputHub::Shutdown() noexcept {
    ParallelOutputHub* expected = this;
    (void)s_activeHub_.compare_exchange_strong(
        expected, nullptr, std::memory_order_acq_rel, std::memory_order_relaxed);

    const bool wasRunning = running_.exchange(false, std::memory_order_acq_rel);
    if (wasRunning) {
        if (mouseWakeEvent_ != nullptr)   (void)SetEvent(mouseWakeEvent_);
        if (kbWakeEvent_ != nullptr)      (void)SetEvent(kbWakeEvent_);
        if (winKeyWakeEvent_ != nullptr)  (void)SetEvent(winKeyWakeEvent_);
        if (gamepadWakeEvent_ != nullptr) (void)SetEvent(gamepadWakeEvent_);
    }

    if (mouseThread_.joinable())    mouseThread_.join();
    if (keyboardThread_.joinable()) keyboardThread_.join();
    if (winKeyThread_.joinable())   winKeyThread_.join();
    if (gamepadThread_.joinable())  gamepadThread_.join();

    for (DeviceLane* lane : {&mouseLane_, &kbLane_, &winKeyLane_, &gamepadLane_}) {
        if (lane->waitTimer != nullptr) CloseHandle(lane->waitTimer);
        lane->waitTimer = nullptr;
    }
    if (mouseWakeEvent_ != nullptr) {
        CloseHandle(mouseWakeEvent_);
        mouseWakeEvent_ = nullptr;
    }
    if (kbWakeEvent_ != nullptr) {
        CloseHandle(kbWakeEvent_);
        kbWakeEvent_ = nullptr;
    }
    if (winKeyWakeEvent_ != nullptr) {
        CloseHandle(winKeyWakeEvent_);
        winKeyWakeEvent_ = nullptr;
    }
    if (gamepadWakeEvent_ != nullptr) {
        CloseHandle(gamepadWakeEvent_);
        gamepadWakeEvent_ = nullptr;
    }
}

void ParallelOutputHub::PushInspectorEvent(const mask::core::OutputBatchItem& item) const noexcept {
    mask::core::InspectorEvent ev{};
    ev.timestampTsc   = item.enqueueTsc;
    ev.latencyUs      = 0.0f;
    ev.matchedRuleIdx = item.ruleIndex;
    ev.rawVk          = 0U;
    ev.isDown         = true;
    ev.activeLayer    = sharedState_.activeRemapLayer.load(std::memory_order_relaxed);
    ev.deviceSlot     = item.deviceSlot;
    ev.outputKind     = item.kind;
    ev.simulated      = item.IsSimulated();
    ev.batchCount     = 1U;

    // Hand-rolled: this runs on the output path, where printf's locale machinery is far too slow.
    char buf[64]{};
    char* p = buf;
    const auto text = [&](const char* t) noexcept { while (*t != '\0') *p++ = *t++; };
    const auto dec = [&](int32_t v) noexcept { p = std::to_chars(p, buf + sizeof(buf) - 1, v).ptr; };
    const auto hex = [&](uint32_t v, int digits) noexcept {
        for (int i = digits - 1; i >= 0; --i) *p++ = "0123456789ABCDEF"[(v >> (4 * i)) & 0xFU];
    };
    text(ev.simulated ? "Sim" : "Out");
    if (item.IsMouse()) {
        text(" Mouse btn=0x"); hex(item.buttonsMask, item.buttonsMask > 0xFU ? 4 : 1);
        text(" ("); dec(item.dx); text(","); dec(item.dy); text(")");
    } else if (item.IsKeyboard()) {
        text(" Kbd mod=0x"); hex(item.modifiersMask, 2);
        text(" keys="); dec(item.keyCount);
    } else if (item.IsGamepad()) {
        text(" Pad btn=0x"); hex(item.gpButtons, 4);
        text(" lt="); dec(item.gpLt); text(" rt="); dec(item.gpRt);
    } else {
        text(" Lane kind="); dec(item.kind);
    }
    ev.SetSummaryAscii(buf);
    sharedState_.TryPushInspectorEvent(ev);
}

namespace {

constexpr uint64_t kStallGiveUpGamepadUs = 100'000ULL; // no game reading the pad is normal
constexpr uint64_t kStallGiveUpExitUs    = 100'000ULL;
constexpr uint64_t kSettleLimitUs        = 250'000ULL;  // a driver that does not take the change
constexpr uint64_t kOverdueLimitUs       = 20'000ULL;   // a report that should have come by now
constexpr uint64_t kReportMarginUs       = 2'000ULL;    // ordinary unevenness of reports
constexpr uint64_t kCatchUpUs            = 200ULL;
constexpr uint64_t kSpacingSlackUs       = 50ULL;      // not worth a wait

// Every control an item can hold down: mouse buttons, HID key usages + modifiers, or pad buttons.
[[nodiscard]] inline LaneControls ControlsOf(const mask::core::OutputBatchItem& item) noexcept {
    LaneControls bits{};
    if (item.IsMouse()) {
        bits[0] = item.buttonsMask;
    } else if (item.IsKeyboard()) {
        for (uint8_t i = 0; i < item.keyCount && i < 6U; ++i) {
            const uint8_t k = item.hidKeyCodes[i];
            if (k != 0U) bits[k >> 6U] |= 1ULL << (k & 63U);
        }
        bits[4] = item.modifiersMask;
    } else {
        bits[0] = item.gpButtons;
    }
    return bits;
}

} // namespace

// When the changes in `item` may go out, 0 if at once. Also gives the change that decides it.
uint64_t ParallelOutputHub::EdgeDueTsc(
    const DeviceLane& lane, const mask::core::OutputBatchItem& item, const LaneControls& now,
    uint64_t& base, uint8_t& code, bool& wasDown) const noexcept {
    const bool frameSafe = sharedState_.registrationMode.load(std::memory_order_relaxed) ==
        static_cast<uint8_t>(mask::core::RegistrationMode::FrameSafe);
    const uint64_t minHold = frameSafe
        ? timingEngine_.NanosecondsToTsc(sharedState_.frameSafeHoldMs.load(std::memory_order_relaxed) * 1'000'000ULL) : 0ULL;
    const uint64_t minGap = frameSafe
        ? timingEngine_.NanosecondsToTsc(sharedState_.frameSafeGapMs.load(std::memory_order_relaxed) * 1'000'000ULL) : 0ULL;

    uint64_t due = 0ULL;
    for (size_t w = 0; w < now.size(); ++w) {
        for (uint64_t diff = now[w] ^ lane.downBits[w]; diff != 0ULL; diff &= diff - 1ULL) {
            const uint32_t bit = FirstSetBitIndex64(diff);
            const size_t c = w * 64U + bit;
            if (lane.changeTsc[c] == 0ULL) continue;
            const bool press = ((now[w] >> bit) & 1ULL) != 0ULL;
            uint64_t need = press ? minGap : minHold;
            if (!press && item.enqueueTsc > lane.changeEnqTsc[c]) {
                // Give back a little of an earlier delay per hold, or each one would slow the rule for good.
                const uint64_t asked = item.enqueueTsc - lane.changeEnqTsc[c];
                need = (std::max)(need, asked - (std::min)(asked / 16U, timingEngine_.MicrosecondsToTsc(kCatchUpUs)));
            }
            if (lane.changeTsc[c] + need > due) {
                due        = lane.changeTsc[c] + need;
                base       = lane.changeTsc[c];
                code       = static_cast<uint8_t>(c < 256U ? c : 224U + (c - 256U));
                wasDown    = !press;
            }
        }
    }
    return due;
}

// Holds a transition back until the control it changes has been in its current state long enough: the
// time the rule asked for (a stall must not squash a 20 ms press into nothing) and, in FrameSafe mode,
// the minimum hold and gap. Order never changes. Returns false if a stop cancelled the item.
bool ParallelOutputHub::WaitForEdgeSpacing(
    DeviceLane& lane, const mask::core::OutputBatchItem& item, const LaneControls& now, uint64_t index, bool mayWait) noexcept {
    if (now == lane.downBits) return true;
    uint64_t base = 0ULL;
    uint8_t  dueCode = 0U;
    bool     dueWasDown = false;
    uint64_t due = EdgeDueTsc(lane, item, now, base, dueCode, dueWasDown);
    const uint64_t slack = timingEngine_.MicrosecondsToTsc(kSpacingSlackUs);
    // Nothing to keep apart, as for nearly every press: due the moment the last change was made.
    if (due <= base + slack) return true;
    const bool viaWindows = NativeHidTransport::Instance().UsesWindowsInput(item);
    // The target's clock starts when the change arrives, not when it was sent. This change will take about
    // as long to get there, so only a change that is later than usual moves the next one.
    bool settling = !item.IsGamepad();
    const uint64_t need = due - base;
    const uint64_t margin = timingEngine_.MicrosecondsToTsc(kReportMarginUs);
    const uint64_t overdue = timingEngine_.MicrosecondsToTsc(kOverdueLimitUs);
    uint64_t takenBy = base;
    const uint64_t settleBy = mask::timing::TimingEngine::ReadTsc() + timingEngine_.MicrosecondsToTsc(kSettleLimitUs);
    for (;;) {
        const uint64_t t = mask::timing::TimingEngine::ReadTsc();
        if (settling) {
            // Windows takes its own on the spot, and reports none of them back.
            const auto a = viaWindows ? NativeHidTransport::EdgeArrival{{1ULL, 0ULL, 0ULL}, true} : NativeHidTransport::Instance().ArrivalOf(
                static_cast<HidDeviceRole>(item.kind), dueCode, dueWasDown);
            const uint64_t late = a.report.lateTsc == 0ULL ? overdue
                : (std::max)(a.report.lateTsc, a.report.usualTsc + margin);
            if (!a.taken) {
                takenBy = t;
                settling = t < settleBy;
            } else if (a.report.tsc > 1ULL) {
                settling = false;
                if (a.report.tsc > base + late) due = (std::max)(due, a.report.tsc - a.report.usualTsc + need);
            } else {
                if (takenBy > base) due = (std::max)(due, takenBy + need);
                // Nothing reports here, or the report is not late yet, or it is so late it must be lost.
                const uint64_t waited = t - takenBy;
                if (a.report.tsc == 1ULL || (t + slack >= due && (waited < late || waited > late + overdue))) settling = false;
            }
        }
        if (!settling && t + slack >= due) return true;
        if (!mayWait) return false;
        if (lane.discardBefore.load(std::memory_order_acquire) > index) return false;
        if (!running_.load(std::memory_order_acquire)) return true;
        // Sleep in slices to notice a stop. The timer alone may be half a millisecond late, so the last
        // stretch is timed exactly.
        const uint64_t left = due > t ? due - t : 0ULL;
        if (left != 0ULL && left < timingEngine_.MicrosecondsToTsc(1'000ULL)) {
            (void)timingEngine_.WaitUntilTscOrCancel(due, lane.waitTimer, nullptr, nullptr, 0U);
            continue;
        }
        LARGE_INTEGER wake{};
        wake.QuadPart = left != 0ULL ? -5'000LL : -1'000LL;
        if (lane.waitTimer != nullptr && SetWaitableTimer(lane.waitTimer, &wake, 0, nullptr, nullptr, FALSE)) {
            (void)WaitForSingleObject(lane.waitTimer, 20U);
        } else {
            (void)SwitchToThread();
        }
    }
}

// How many keys or buttons this item changes compared with the item before it.
uint32_t ParallelOutputHub::TakeAskedEdges(DeviceLane& lane, const LaneControls& now) noexcept {
    uint32_t edges = 0U;
    for (size_t w = 0; w < now.size(); ++w) edges += static_cast<uint32_t>(std::popcount(now[w] ^ lane.askedBits[w]));
    lane.askedBits = now;
    return edges;
}

void ParallelOutputHub::NoteEdges(DeviceLane& lane, const LaneControls& now, uint64_t askedTsc, uint64_t changedTsc) noexcept {
    if (now == lane.downBits) return;
    const uint64_t t = changedTsc != 0ULL ? changedTsc : mask::timing::TimingEngine::ReadTsc();
    for (size_t w = 0; w < now.size(); ++w) {
        for (uint64_t diff = now[w] ^ lane.downBits[w]; diff != 0ULL; diff &= diff - 1ULL) {
            const size_t c = w * 64U + FirstSetBitIndex64(diff);
            lane.changeTsc[c]    = t;
            lane.changeEnqTsc[c] = askedTsc;
        }
    }
    lane.downBits = now;
}

// The device came back after dropping behind: give it the state it should be in now.
void ParallelOutputHub::RetryResync(DeviceLane& lane) noexcept {
    const SubmitWait wait{lane.resync.IsGamepad() ? SubmitWait::Mode::Replace : SubmitWait::Mode::Immediate, nullptr, 0ULL};
    const SubmitResult r = NativeHidTransport::Instance().SubmitLaneItem(lane.resync, false, wait);
    if (r == SubmitResult::Busy || r == SubmitResult::Cancelled) return;
    if (r == SubmitResult::Written) NoteEdges(lane, ControlsOf(lane.resync), lane.resync.enqueueTsc);
    lane.resyncPending = false;
    lane.stalled       = false;
    lane.stallSinceTsc = 0ULL;
}

// A frame went out: what every path has to record, apart from the lane's own state.
void ParallelOutputHub::NoteWritten(uint64_t benchToken) noexcept {
    if (benchToken != 0ULL) {
        sharedState_.benchLastCompleteTsc.store(mask::timing::TimingEngine::ReadTsc(), std::memory_order_release);
        sharedState_.benchLastCompleteToken.store(benchToken, std::memory_order_release);
        sharedState_.benchCompletedCount.fetch_add(1ULL, std::memory_order_release);
    }
    if (sharedState_.outputFailureStreak.load(std::memory_order_relaxed) != 0U) {
        sharedState_.outputFailureStreak.store(0U, std::memory_order_relaxed);
    }
}

// Sends up to `n` new items from the thread that made them, without queueing them, while the lane thread is
// parked with nothing queued. Returns how many went out; the caller queues the rest. The caller holds the
// lane's producer guard, so nothing can be queued ahead of them meanwhile.
size_t ParallelOutputHub::SendDirectLocked(DeviceLane& lane, const mask::core::OutputBatchItem* items, size_t n) noexcept {
    // Nothing is queued yet, so there is no wake-up to miss and a plain look is enough. `draining` decides:
    // acquiring it shows everything its last holder wrote.
    if (&lane == &winKeyLane_ || !lane.laneWaiting.load(std::memory_order_acquire) ||
        lane.draining.test_and_set(std::memory_order_acquire)) return 0U;
    mask::core::AtHandoff(mask::core::HandoffPoint::InlineTaken);
    size_t sent = 0U;
    if (lane.fifo.empty()) {
        while (sent < n && SendNow(lane, items[sent])) ++sent;
        if (sent != 0U) {
            // They count as queued and done. Done first: nobody may see one as still on its way.
            lane.completedCount.store(lane.popped, std::memory_order_release);
            lane.enqueuedCount.store(lane.enqueuedCount.load(std::memory_order_relaxed) + sent, std::memory_order_release);
        }
    }
    mask::core::AtHandoff(mask::core::HandoffPoint::InlineDone);
    ReleaseSpin(lane.draining);
    return sent;
}

// Only ever does what the lane thread would have done at once: anything that needs a wait, a retry or a stop
// is left alone for the lane thread. The caller holds the lane's producer guard and `draining`.
bool ParallelOutputHub::SendNow(DeviceLane& lane, const mask::core::OutputBatchItem& next) noexcept {
    const uint64_t index = lane.popped;
    if (lane.stalled || lane.resyncPending || (lane.inPair && lane.pairSuppressed) ||
        (next.simulatedFlag & kNeutral) != 0U || lane.discardBefore.load(std::memory_order_acquire) > index) return false;
    // Motion too large for one report is sent in parts, and a part must not be sent twice.
    const auto within = [](int32_t v, int32_t limit) noexcept { return v >= -limit && v <= limit; };
    if (next.IsMouse() && !(within(next.dx, 32'767) && within(next.dy, 32'767) &&
                            within(next.wheel, 127) && within(next.pan, 127))) return false;

    auto& transport = NativeHidTransport::Instance();
    if (transport.UsesWindowsInput(next) ||
        transport.SuppressesWrites(next, sharedState_.benchDryRunOutput.load(std::memory_order_relaxed),
                                   sharedState_.simulateOnly.load(std::memory_order_acquire))) return false;
    const LaneControls controls = ControlsOf(next);
    if (next.IsTransition() && !WaitForEdgeSpacing(lane, next, controls, index, false)) return false;

    mask::core::OutputBatchItem item = next;
    const bool pairStart = (item.simulatedFlag & kPairStart) != 0U;
    item.simulatedFlag &= static_cast<uint8_t>(~kPairStart);
    uint64_t writtenTsc = 0ULL;
    if (transport.SubmitLaneItem(item, false, SubmitWait{SubmitWait::Mode::Immediate, &lane.discardBefore, index, true, &writtenTsc}) !=
        SubmitResult::Written) return false;

    lane.inPair         = pairStart;
    lane.pairSuppressed = false;
    lane.askedBits = controls;
    NoteEdges(lane, controls, item.enqueueTsc, writtenTsc);
    lane.stallSinceTsc = 0ULL;
    NoteWritten(item.benchToken);
    ++lane.popped;
    return true;
}

// A report that only moves the mouse. An empty one is left alone: it was sent to be noticed.
static bool OnlyMoves(const mask::core::OutputBatchItem& item) noexcept {
    return item.IsMouse() && !item.IsTransition() && item.wheel == 0 && item.pan == 0 && item.benchToken == 0ULL &&
        (item.simulatedFlag & (kPairStart | kNeutral)) == 0U && (item.dx != 0 || item.dy != 0);
}

// Adds the motion in `next` to `item`. Only motion that carries on the same way: turning back at a screen
// edge ends somewhere else than the sum of both moves would.
static bool JoinMotion(mask::core::OutputBatchItem& item, const mask::core::OutputBatchItem& next) noexcept {
    if (!OnlyMoves(next) || next.buttonsMask != item.buttonsMask || next.deviceSlot != item.deviceSlot) return false;
    const auto turns = [](int32_t a, int32_t b) noexcept { return (a > 0 && b < 0) || (a < 0 && b > 0); };
    const int64_t x = static_cast<int64_t>(item.dx) + next.dx;
    const int64_t y = static_cast<int64_t>(item.dy) + next.dy;
    if (turns(item.dx, next.dx) || turns(item.dy, next.dy) || x != static_cast<int32_t>(x) || y != static_cast<int32_t>(y)) return false;
    item.dx = static_cast<int32_t>(x);
    item.dy = static_cast<int32_t>(y);
    return true;
}

// Adds the presses in `next` to the presses in `item`, or releases to releases, for keys only: Windows turns
// one key report into one event per key, but one mouse report into one event for all its buttons, which some
// games read only in part. A press never shares a report with a release, so every change stays visible.
// Within a report Windows takes modifiers first and then the keys in their order, so new keys go to the end,
// and a modifier may not join a key pressed before it.
static bool JoinKeys(const LaneControls& down, mask::core::OutputBatchItem& item, const LaneControls& now,
                     const mask::core::OutputBatchItem& next, const LaneControls& then) noexcept {
    if (!next.IsKeyboard() || !next.IsTransition() || next.benchToken != 0ULL || (next.simulatedFlag & kNeutral) != 0U ||
        next.deviceSlot != item.deviceSlot) return false;
    LaneControls first{};
    LaneControls second{};
    uint64_t pressed = 0ULL;
    uint64_t released = 0ULL;
    uint64_t twice = 0ULL;
    for (size_t w = 0; w < first.size(); ++w) {
        first[w]  = now[w] ^ down[w];
        second[w] = then[w] ^ now[w];
        pressed  |= (first[w] & now[w]) | (second[w] & then[w]);
        released |= (first[w] & down[w]) | (second[w] & now[w]);
        twice    |= first[w] & second[w];
    }
    if (twice != 0ULL || (pressed != 0ULL) == (released != 0ULL)) return false;
    if (pressed != 0ULL && second[4] != 0ULL) {
        if ((first[0] | first[1] | first[2] | first[3]) != 0ULL || (second[4] & (~second[4] + 1ULL)) < first[4]) return false;
    }
    mask::core::OutputBatchItem joined = next;
    if (pressed != 0ULL) {
        joined.keyCount = item.keyCount;
        for (size_t i = 0; i < 6U; ++i) joined.hidKeyCodes[i] = item.hidKeyCodes[i];
        for (uint8_t i = 0; i < next.keyCount && i < 6U; ++i) {
            const uint8_t k = next.hidKeyCodes[i];
            if (k == 0U || ((now[k >> 6U] >> (k & 63U)) & 1ULL) != 0ULL) continue;
            if (joined.keyCount >= 6U) return false;
            joined.hidKeyCodes[joined.keyCount++] = k;
        }
    }
    item = joined;
    item.simulatedFlag &= static_cast<uint8_t>(~kPairStart);
    return true;
}

// The device was behind and can take a report now: what is already queued and may share it, does. Stops at
// the first item that may not, so nothing is ever overtaken.
void ParallelOutputHub::JoinWaiting(
    DeviceLane& lane, mask::core::OutputBatchItem& item, JoinedKeys& keys, bool dryRun, bool simOnly) noexcept {
    const auto& transport = NativeHidTransport::Instance();
    while (const mask::core::OutputBatchItem* const next = lane.fifo.peek()) {
        if (lane.discardBefore.load(std::memory_order_acquire) > lane.popped || transport.UsesWindowsInput(*next) ||
            transport.SuppressesWrites(*next, dryRun, simOnly)) return;
        if (item.IsMouse()) {
            if (!JoinMotion(item, *next)) return;
        } else {
            // Each key keeps its own due time and its own asked time, so joining never shortens a hold.
            const LaneControls then = ControlsOf(*next);
            if (keys.count == keys.steps.size() || !WaitForEdgeSpacing(lane, *next, then, lane.popped, false) ||
                !JoinKeys(lane.downBits, item, keys.steps[keys.count - 1U].controls, *next, then)) return;
            keys.steps[keys.count++] = {then, next->enqueueTsc};
            keys.edges += TakeAskedEdges(lane, then);
            lane.inPair = (next->simulatedFlag & kPairStart) != 0U;
        }
        mask::core::OutputBatchItem taken{};
        (void)lane.fifo.try_pop(taken);
        ++lane.popped;
    }
}

bool ParallelOutputHub::DrainLaneItem(DeviceLane& lane) noexcept {
    mask::core::OutputBatchItem item{};
    if (!lane.fifo.try_pop(item)) {
        return false;
    }
    const uint64_t index = lane.popped++;
    const auto complete = [&]() noexcept {
        lane.completedCount.store(lane.popped, std::memory_order_release);
        return true;
    };

    const bool neutral = (item.simulatedFlag & kNeutral) != 0U;
    const bool pairStart = (item.simulatedFlag & kPairStart) != 0U;
    item.simulatedFlag &= static_cast<uint8_t>(~(kPairStart | kNeutral));

    if (!neutral && lane.discardBefore.load(std::memory_order_acquire) > index) {
        lane.inPair = false;
        return complete();
    }

    auto& transport = NativeHidTransport::Instance();
    const bool dryRun  = sharedState_.benchDryRunOutput.load(std::memory_order_relaxed);
    const bool simOnly = sharedState_.simulateOnly.load(std::memory_order_acquire);

    // Both halves of a pair go the same way, even if simulation is switched between them. A stop frame
    // is real whenever the device still has something down, whatever the mode is now.
    bool suppress = transport.SuppressesWrites(item, dryRun, simOnly);
    if (lane.inPair) suppress = lane.pairSuppressed;
    if (neutral && lane.downBits != std::array<uint64_t, 5>{}) suppress = false;
    lane.inPair         = pairStart;
    lane.pairSuppressed = suppress;

    mask::core::OutputBatchItem whole = item; // the state the device should end up in
    SubmitResult result = SubmitResult::Cancelled;
    size_t inRun = 1U; // items this submit covers
    size_t sentRun = 0U;
    std::array<uint32_t, WindowsInput::kMaxRun> asked{}; // edges of each item in the run
    LaneControls controls = ControlsOf(item); // of `whole`
    asked[0] = TakeAskedEdges(lane, controls);
    if (suppress || neutral || lane.stalled || !item.IsTransition() || WaitForEdgeSpacing(lane, item, controls, index)) {
        // Keys on their way to Windows: whatever else is waiting and due now shares the call. Every press
        // and release stays its own event, in order.
        std::array<mask::core::OutputBatchItem, WindowsInput::kMaxRun> run{};
        const auto heldBefore = lane.downBits;
        const bool viaRun = &lane == &winKeyLane_ && !suppress;
        const uint64_t runStart = mask::timing::TimingEngine::ReadTsc();
        run[0] = item;
        if (viaRun && !neutral && !lane.stalled && item.Send() == KeySend::Windows && item.IsTransition()) {
            NoteEdges(lane, controls, item.enqueueTsc);
            while (inRun < run.size()) {
                const mask::core::OutputBatchItem* next = lane.fifo.peek();
                if (next == nullptr || (next->simulatedFlag & kNeutral) != 0U || next->Send() != KeySend::Windows ||
                    !next->IsTransition() || transport.SuppressesWrites(*next, dryRun, simOnly) ||
                    lane.discardBefore.load(std::memory_order_acquire) > lane.popped) break;
                uint64_t base = 0ULL;
                uint8_t code = 0U;
                bool wasDown = false;
                const LaneControls nextControls = ControlsOf(*next);
                if (EdgeDueTsc(lane, *next, nextControls, base, code, wasDown) >
                    mask::timing::TimingEngine::ReadTsc() + timingEngine_.MicrosecondsToTsc(kSpacingSlackUs)) break;
                (void)lane.fifo.try_pop(run[inRun]);
                ++lane.popped;
                lane.inPair = (run[inRun].simulatedFlag & kPairStart) != 0U;
                run[inRun].simulatedFlag &= static_cast<uint8_t>(~kPairStart);
                whole = run[inRun];
                controls = nextControls;
                asked[inRun] = TakeAskedEdges(lane, controls);
                NoteEdges(lane, controls, whole.enqueueTsc);
                ++inRun;
            }
        }
        const auto role = static_cast<HidDeviceRole>(item.kind);
        SubmitWait wait{SubmitWait::Mode::Normal, &lane.discardBefore, index};
        if (neutral) wait = SubmitWait{SubmitWait::Mode::Release, nullptr, 0ULL};
        const bool joinsKeys = &lane == &kbLane_ && !suppress && !neutral && !pairStart && item.IsTransition() && item.benchToken == 0ULL;
        const bool joins = joinsKeys || (!suppress && !neutral && !pairStart && OnlyMoves(item));
        JoinedKeys keys;
        if (joinsKeys) keys.steps[0] = {controls, item.enqueueTsc};
        for (;;) {
            if (joins && !lane.stalled) {
                // At once if the device keeps up. If not, wait for it first and only then settle what to send.
                SubmitWait step = wait;
                step.mode = SubmitWait::Mode::Immediate;
                step.inlineTry = true;
                result = transport.SubmitLaneItem(item, false, step);
                if (result == SubmitResult::Busy) {
                    step = wait;
                    step.roomOnly = true;
                    result = transport.SubmitLaneItem(item, false, step);
                }
                if (result == SubmitResult::Room) {
                    JoinWaiting(lane, item, keys, dryRun, simOnly);
                    if (keys.count > 1U) {
                        whole = item;
                        controls = keys.steps[keys.count - 1U].controls;
                        asked[0] += std::exchange(keys.edges, 0U);
                    }
                    continue;
                }
            } else {
            if (lane.stalled && !neutral) {
                wait.mode = item.IsGamepad() ? SubmitWait::Mode::Replace : SubmitWait::Mode::Immediate;
            }
            result = viaRun ? transport.SubmitKeyRun(&run[sentRun], inRun - sentRun, wait, sentRun)
                            : transport.SubmitLaneItem(item, suppress, wait);
            }
            if (result == SubmitResult::Cancelled && lane.discardBefore.load(std::memory_order_acquire) <= index) {
                (void)SwitchToThread(); // a direct neutral release has the device for a moment
                continue;
            }
            if (result != SubmitResult::Busy) break;

            const uint64_t now = mask::timing::TimingEngine::ReadTsc();
            if (lane.stallSinceTsc == 0ULL) lane.stallSinceTsc = now;
            const uint64_t limitUs = !running_.load(std::memory_order_acquire) ? kStallGiveUpExitUs
                : (item.IsGamepad() ? kStallGiveUpGamepadUs : stallGiveUpUs_);
            if (now - lane.stallSinceTsc < timingEngine_.MicrosecondsToTsc(limitUs)) continue;
            if (item.IsGamepad() && !lane.stalled) {
                lane.stalled = true;
                continue;
            }
            // The device has taken nothing for seconds. Clicks that arrive much later would be worse
            // than lost ones: count them, and remember only the final state.
            lane.stalled = true;
            break;
        }
        if (result == SubmitResult::Busy || result == SubmitResult::Unavailable) {
            if (item.IsTransition() && !item.IsGamepad()) {
                transport.CountLost(role, std::accumulate(asked.begin() + sentRun, asked.begin() + inRun, 0U));
            }
        }
        if (viaRun && result == SubmitResult::Written) {
            // A hold counts from when Windows had the press, not from when it was offered.
            const uint64_t sentAt = mask::timing::TimingEngine::ReadTsc();
            for (auto& t : lane.changeTsc) if (t >= runStart) t = sentAt;
        } else if (viaRun) {
            // Some of it may be down: a stop must not take this lane for empty.
            for (size_t w = 0; w < lane.downBits.size(); ++w) lane.downBits[w] |= heldBefore[w];
        }
        if (result == SubmitResult::Written) {
            // In turn, as if they had gone out one by one, so each key's hold is measured from its own request.
            for (size_t i = 0; i + 1U < keys.count; ++i) NoteEdges(lane, keys.steps[i].controls, keys.steps[i].askedTsc);
        }
        if (result == SubmitResult::Busy) {
            lane.resync = whole;
            lane.resync.dx = lane.resync.dy = lane.resync.wheel = lane.resync.pan = 0;
            lane.resyncPending = true;
        }
    }

    if (result == SubmitResult::Written) {
        if (!suppress) {
            NoteEdges(lane, controls, whole.enqueueTsc);
            lane.stallSinceTsc = 0ULL;
            lane.resyncPending = false;
            if (!item.IsGamepad()) lane.stalled = false;
        }
        NoteWritten(item.benchToken);
    } else if (result != SubmitResult::Cancelled && !dryRun && !simOnly && !item.IsSimulated() &&
               (item.IsMouse() || item.IsKeyboard()) && (transport.CanReachApps() || transport.UsesWindowsInput(item))) {
        const uint32_t prev = sharedState_.outputFailureStreak.load(std::memory_order_relaxed);
        if (prev < 1'000'000U) {
            sharedState_.outputFailureStreak.store(prev + 1U, std::memory_order_relaxed);
        }
    }
    return complete();
}

void ParallelOutputHub::LaneThreadMain(DeviceLane& lane, HANDLE wakeEvent) noexcept {
    (void)SetThreadDescription(GetCurrentThread(), &lane == &mouseLane_ ? L"Mask mouse output"
        : &lane == &kbLane_ ? L"Mask key output" : &lane == &winKeyLane_ ? L"Mask key output (Windows)" : L"Mask pad output");
    HANDLE mmcss = mask::timing::TimingEngine::BoostThreadToProAudio();

    AcquireSpin(lane.draining);
    for (;;) {
        if (DrainLaneItem(lane)) {
            while (DrainLaneItem(lane)) {}
            // Briefly bridge gaps inside a burst, then park when idle.
            const auto policy = sharedState_.spinPolicy.load(std::memory_order_relaxed);
            const unsigned spins = policy == 1U ? 1536U : (policy == 2U ? 0U : 64U);
            for (unsigned i = 0; i < spins && lane.fifo.empty(); ++i) _mm_pause();
            if (!lane.fifo.empty()) continue;
        }

        // From here until the lane is taken back, a producer may be sending: touch nothing but the queue's
        // public ends.
        if (lane.resyncPending) RetryResync(lane);
        const DWORD parkMs = lane.resyncPending ? 5U : INFINITE;
        ReleaseSpin(lane.draining);
        mask::core::AtHandoff(mask::core::HandoffPoint::LaneReleased);
        lane.laneWaiting.store(true, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        mask::core::AtHandoff(mask::core::HandoffPoint::LaneParked);

        if (!lane.fifo.empty()) {
            lane.laneWaiting.store(false, std::memory_order_release);
            AcquireSpin(lane.draining);
            continue;
        }
        if (!running_.load(std::memory_order_acquire)) {
            lane.laneWaiting.store(false, std::memory_order_release);
            AcquireSpin(lane.draining);
            break;
        }

        if (wakeEvent != nullptr) {
            (void)WaitForSingleObject(wakeEvent, parkMs);
        } else {
            Sleep(1U);
        }
        mask::core::AtHandoff(mask::core::HandoffPoint::LaneWoke);
        lane.laneWaiting.store(false, std::memory_order_release);
        AcquireSpin(lane.draining);
    }

    while (DrainLaneItem(lane)) {
    }
    ReleaseSpin(lane.draining);

    mask::timing::TimingEngine::RevertThreadProAudio(mmcss);
}

void ParallelOutputHub::ReleaseAllOwnedByWorker(uint8_t workerId) noexcept {
    if (workerId >= kMaxHubWorkers) {
        return;
    }
    const uint64_t workerBit = (1ULL << workerId);
    const uint64_t nowTsc    = mask::timing::TimingEngine::ReadTsc();
    const bool isSim         = sharedState_.simulateOnly.load(std::memory_order_acquire);

    // 1. Mouse lane: clear mouseLockOwners_ + all mouse button VKs
    {
        constexpr uint16_t kMouseButtonVks[5]{
            VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2
        };

        if (!AcquireWithRoom(mouseGuard_, mouseLane_, mouseWakeEvent_, 2U, true, workerId)) AcquireSpin(mouseGuard_);
        for (size_t t = 0U; t < kNumPriorityTiers; ++t) {
            mouseLockOwners_[t] &= ~workerBit;
        }

        bool anyReleased     = false;
        uint32_t restoreMask = 0U;
        for (const uint16_t vk : kMouseButtonVks) {
            const uint8_t prevTier = activeTier_[vk];
            if (prevTier == kHubUnheldTier) {
                continue;
            }
            for (size_t t = 0U; t < kNumPriorityTiers; ++t) {
                tierOwners_[vk][t] &= ~workerBit;
            }
            const uint8_t newHighestTier = HighestOwnerTier(tierOwners_[vk]);
            const uint32_t btnBit = mask::bridge::hm::VkToHMMouseButtonBit(vk);

            if (newHighestTier == kHubUnheldTier) {
                activeTier_[vk] = kHubUnheldTier;
                activeMouseButtons_ &= ~btnBit;
                sharedState_.syntheticHeldState[vk].store(0U, std::memory_order_release);
                if (!isSim) {
                    mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, vk, false);
                }
                anyReleased = true;
            } else if (newHighestTier < prevTier) {
                activeTier_[vk] = newHighestTier;
                restoreMask |= btnBit;
                if (!isSim) {
                    mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, vk, false);
                }
            }
        }

        if (anyReleased || restoreMask != 0U) {
            sharedState_.activeMouseButtonMask.store(activeMouseButtons_, std::memory_order_release);
            if (!isSim) {
                sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
            }
            if (restoreMask != 0U) {
                mask::core::OutputBatchItem relItem = mask::core::OutputBatchItem::MakeMouse(
                    activeMouseButtons_ & ~restoreMask, 0, 0, 0, 0, nowTsc, 0ULL, -1, 0U, isSim);
                relItem.SetTransition(true);
                relItem.SetRequireAck(true);
                (void)PushToLaneLocked(mouseLane_, mouseWakeEvent_, relItem);

                mask::core::OutputBatchItem pressItem = mask::core::OutputBatchItem::MakeMouse(
                    activeMouseButtons_, 0, 0, 0, 0, nowTsc, 0ULL, -1, 0U, isSim);
                pressItem.SetTransition(true);
                (void)PushToLaneLocked(mouseLane_, mouseWakeEvent_, pressItem);
            } else {
                mask::core::OutputBatchItem relItem = mask::core::OutputBatchItem::MakeMouse(
                    activeMouseButtons_, 0, 0, 0, 0, nowTsc, 0ULL, -1, 0U, isSim);
                relItem.SetTransition(true);
                (void)PushToLaneLocked(mouseLane_, mouseWakeEvent_, relItem);
            }
        }
        ReleaseSpin(mouseGuard_);
    }

    // 2. Keyboard lane: clear all keyboard VKs owned by workerId
    {
        if (!AcquireKeysWithRoom(2U, true, workerId)) AcquireSpin(kbGuard_);
        // Per keyboard: the one a key went out on hears about its release.
        uint16_t releasedVk[2]{};
        uint16_t restoredVk[2]{};
        uint64_t restoreExclude[4]{};

        for (size_t w = 0U; w < 4U; ++w) {
            uint64_t bits = heldKbVkBits_[w];
            while (bits != 0ULL) {
                const uint32_t bitIdx = FirstSetBitIndex64(bits);
                bits &= (bits - 1ULL);
                const uint16_t vk = static_cast<uint16_t>((w << 6U) | bitIdx);
                const uint8_t prevTier = activeTier_[vk];
                if (prevTier == kHubUnheldTier) {
                    continue;
                }
                for (size_t t = 0U; t < kNumPriorityTiers; ++t) {
                    tierOwners_[vk][t] &= ~workerBit;
                }
                const uint8_t newHighestTier = HighestOwnerTier(tierOwners_[vk]);
                if (newHighestTier == kHubUnheldTier) {
                    activeTier_[vk] = kHubUnheldTier;
                    heldKbVkBits_[w] &= ~(1ULL << bitIdx);
                    sharedState_.syntheticHeldState[vk].store(0U, std::memory_order_release);
                    sharedState_.syntheticKeyBits[w].fetch_and(~(1ULL << bitIdx), std::memory_order_acq_rel);
                    if (!isSim) {
                        mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, vk, false);
                    }
                    releasedVk[ViaWindows(vk) ? 1U : 0U] = vk;
                } else if (newHighestTier < prevTier) {
                    activeTier_[vk] = newHighestTier;
                    restoreExclude[w] |= (1ULL << bitIdx);
                    if (!isSim) {
                        mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, vk, false);
                    }
                    restoredVk[ViaWindows(vk) ? 1U : 0U] = vk;
                }
            }
        }

        for (size_t k = 0U; k < 2U; ++k) {
            const uint16_t vk = restoredVk[k] != 0U ? restoredVk[k] : releasedVk[k];
            if (vk == 0U) continue;
            const bool anyRestored = restoredVk[k] != 0U;
            if (!isSim) {
                sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
            }
            const uint64_t noExclude[4]{};
            if (anyRestored) {
                mask::core::OutputBatchItem relItem = BuildKeyboardBatchItemLocked(
                    vk, restoreExclude, nowTsc, 0ULL, -1, isSim);
                relItem.SetTransition(true);
                relItem.SetRequireAck(true);
                (void)PushToLaneLocked(KeyLane(vk), KeyWake(vk), relItem);

                mask::core::OutputBatchItem pressItem = BuildKeyboardBatchItemLocked(
                    vk, noExclude, nowTsc, 0ULL, -1, isSim);
                pressItem.SetTransition(true);
                sharedState_.activeKeyModifierMask.store(pressItem.modifiersMask, std::memory_order_release);
                (void)PushToLaneLocked(KeyLane(vk), KeyWake(vk), pressItem);
            } else {
                mask::core::OutputBatchItem relItem = BuildKeyboardBatchItemLocked(
                    vk, noExclude, nowTsc, 0ULL, -1, isSim);
                relItem.SetTransition(true);
                sharedState_.activeKeyModifierMask.store(relItem.modifiersMask, std::memory_order_release);
                (void)PushToLaneLocked(KeyLane(vk), KeyWake(vk), relItem);
            }
        }
        ReleaseSpin(kbGuard_);
    }

    // 3. Gamepad lane: clear workerId contribution and emit consolidated update/neutral
    {
        if (!AcquireWithRoom(gamepadGuard_, gamepadLane_, gamepadWakeEvent_, 2U, true, workerId)) AcquireSpin(gamepadGuard_);
        const bool wasSlotActive = gamepadSlots_[workerId].active;
        gamepadSlots_[workerId] = GamepadContribution{};
        if (wasSlotActive) {
            bool anyActive = false;
            mask::core::OutputBatchItem item = BuildGamepadMergedItemLocked(nowTsc, -1, isSim, anyActive);
            const bool wasPrevActive = gamepadPreviouslyActive_;
            gamepadPreviouslyActive_ = anyActive;
            item.SetTransition(anyActive != wasPrevActive);
            if (!isSim) {
                sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
            }
            (void)PushToLaneLocked(gamepadLane_, gamepadWakeEvent_, item);
        }
        ReleaseSpin(gamepadGuard_);
    }
}

void ParallelOutputHub::ReleaseAllNeutral() noexcept {
    const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
    const bool isSim      = sharedState_.simulateOnly.load(std::memory_order_acquire);

    // 1. Mouse lane neutral
    {
        constexpr uint16_t kMouseButtonVks[5]{
            VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2
        };

        mouseLane_.stopWaiting.store(true, std::memory_order_release);
        AcquireSpin(mouseGuard_);
        mouseLane_.stopWaiting.store(false, std::memory_order_release);
        for (size_t t = 0U; t < kNumPriorityTiers; ++t) {
            mouseLockOwners_[t] = 0ULL;
        }
        for (const uint16_t vk : kMouseButtonVks) {
            for (size_t t = 0U; t < kNumPriorityTiers; ++t) {
                tierOwners_[vk][t] = 0ULL;
            }
            activeTier_[vk] = kHubUnheldTier;
            if (sharedState_.syntheticHeldState[vk].exchange(0U, std::memory_order_acq_rel) != 0U && !isSim) {
                mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, vk, false);
            }
        }
        activeMouseButtons_ = 0U;
        sharedState_.activeMouseButtonMask.store(0U, std::memory_order_release);

        mask::core::OutputBatchItem neutralMouse = mask::core::OutputBatchItem::MakeMouse(
            0U, 0, 0, 0, 0, nowTsc, 0ULL, -1, 0U, isSim);
        neutralMouse.SetTransition(true);
        neutralMouse.SetRequireAck(true);
        neutralMouse.simulatedFlag |= kNeutral;
        StartDiscardLocked(mouseLane_);
        (void)PushToLaneLocked(mouseLane_, mouseWakeEvent_, neutralMouse);
        ReleaseSpin(mouseGuard_);
    }

    // 2. Keyboard lane neutral
    {
        kbLane_.stopWaiting.store(true, std::memory_order_release);
        winKeyLane_.stopWaiting.store(true, std::memory_order_release);
        AcquireSpin(kbGuard_);
        kbLane_.stopWaiting.store(false, std::memory_order_release);
        winKeyLane_.stopWaiting.store(false, std::memory_order_release);
        for (size_t w = 0U; w < 4U; ++w) {
            uint64_t bits = heldKbVkBits_[w];
            while (bits != 0ULL) {
                const uint32_t bitIdx = FirstSetBitIndex64(bits);
                bits &= (bits - 1ULL);
                const uint16_t vk = static_cast<uint16_t>((w << 6U) | bitIdx);
                for (size_t t = 0U; t < kNumPriorityTiers; ++t) {
                    tierOwners_[vk][t] = 0ULL;
                }
                activeTier_[vk] = kHubUnheldTier;
                if (sharedState_.syntheticHeldState[vk].exchange(0U, std::memory_order_acq_rel) != 0U && !isSim) {
                    mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, vk, false);
                }
            }
            heldKbVkBits_[w] = 0ULL;
            sharedState_.syntheticKeyBits[w].store(0ULL, std::memory_order_release);
        }
        sharedState_.activeKeyModifierMask.store(0U, std::memory_order_release);

        mask::core::OutputBatchItem neutralKb = mask::core::OutputBatchItem::MakeKeyboard(
            0U, nullptr, 0U, nowTsc, 0ULL, -1, 0U, isSim);
        neutralKb.SetTransition(true);
        neutralKb.SetRequireAck(true);
        neutralKb.simulatedFlag |= kNeutral;
        neutralKb.keySend = static_cast<uint8_t>(KeySend::Device);
        StartDiscardLocked(kbLane_);
        StartDiscardLocked(winKeyLane_);
        (void)PushToLaneLocked(kbLane_, kbWakeEvent_, neutralKb);
        neutralKb.keySend = static_cast<uint8_t>(KeySend::Windows);
        (void)PushToLaneLocked(winKeyLane_, winKeyWakeEvent_, neutralKb);
        ReleaseSpin(kbGuard_);
    }

    // 3. Gamepad lane neutral
    {
        gamepadLane_.stopWaiting.store(true, std::memory_order_release);
        AcquireSpin(gamepadGuard_);
        gamepadLane_.stopWaiting.store(false, std::memory_order_release);
        gamepadSlots_.fill(GamepadContribution{});
        gamepadPreviouslyActive_ = false;

        mask::core::OutputBatchItem neutralGp = mask::core::OutputBatchItem::MakeGamepad(
            0U, 0U, 0U, 0, 0, 0, 0, nowTsc, 0ULL, -1, 0U, isSim);
        neutralGp.SetTransition(true);
        neutralGp.SetRequireAck(true);
        neutralGp.simulatedFlag |= kNeutral;
        StartDiscardLocked(gamepadLane_);
        (void)PushToLaneLocked(gamepadLane_, gamepadWakeEvent_, neutralGp);
        ReleaseSpin(gamepadGuard_);
    }
}

void ParallelOutputHub::ReleaseActiveHubNeutral() noexcept {
    ParallelOutputHub* hub = s_activeHub_.load(std::memory_order_acquire);
    if (hub != nullptr) {
        hub->ReleaseAllNeutral();
    }
}

bool ParallelOutputHub::EnqueueDirectBatchItem(const mask::core::OutputBatchItem& rawItem) noexcept {
    mask::core::OutputBatchItem item = rawItem;
    const bool isSim = sharedState_.simulateOnly.load(std::memory_order_acquire) || item.IsSimulated();
    item.SetSimulated(isSim);
    item.simulatedFlag &= static_cast<uint8_t>(~(kPairStart | kNeutral));
    if (item.enqueueTsc == 0ULL) {
        item.enqueueTsc = mask::timing::TimingEngine::ReadTsc();
    }

    if (item.IsMouse()) {
        if (!AcquireWithRoom(mouseGuard_, mouseLane_, mouseWakeEvent_, 1U, true, kHubWorkerLegacyCoord)) return false;
        const bool ok = PushToLaneLocked(mouseLane_, mouseWakeEvent_, item);
        ReleaseSpin(mouseGuard_);
        return ok;
    }
    if (item.IsKeyboard()) {
        if (!AcquireKeysWithRoom(1U, true, kHubWorkerLegacyCoord)) return false;
        const KeySend send = ResolveSend(item.Send());
        item.keySend = static_cast<uint8_t>(send);
        const bool viaWindows = send != KeySend::Device;
        const bool ok = PushToLaneLocked(viaWindows ? winKeyLane_ : kbLane_, viaWindows ? winKeyWakeEvent_ : kbWakeEvent_, item);
        ReleaseSpin(kbGuard_);
        return ok;
    }
    if (item.IsGamepad()) {
        if (!AcquireWithRoom(gamepadGuard_, gamepadLane_, gamepadWakeEvent_, 1U, true, kHubWorkerLegacyCoord)) return false;
        const bool ok = PushToLaneLocked(gamepadLane_, gamepadWakeEvent_, item);
        ReleaseSpin(gamepadGuard_);
        return ok;
    }
    return false;
}

bool ParallelOutputHub::FlushAndDrainForTest(uint32_t timeoutMs) noexcept {
    const uint64_t targetM = mouseLane_.enqueuedCount.load(std::memory_order_acquire);
    const uint64_t targetK = kbLane_.enqueuedCount.load(std::memory_order_acquire);
    const uint64_t targetW = winKeyLane_.enqueuedCount.load(std::memory_order_acquire);
    const uint64_t targetG = gamepadLane_.enqueuedCount.load(std::memory_order_acquire);

    if (mouseWakeEvent_ != nullptr)   (void)SetEvent(mouseWakeEvent_);
    if (kbWakeEvent_ != nullptr)      (void)SetEvent(kbWakeEvent_);
    if (winKeyWakeEvent_ != nullptr)  (void)SetEvent(winKeyWakeEvent_);
    if (gamepadWakeEvent_ != nullptr) (void)SetEvent(gamepadWakeEvent_);

    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    for (;;) {
        const bool doneM = mouseLane_.completedCount.load(std::memory_order_acquire) >= targetM;
        const bool doneK = kbLane_.completedCount.load(std::memory_order_acquire) >= targetK;
        const bool doneW = winKeyLane_.completedCount.load(std::memory_order_acquire) >= targetW;
        const bool doneG = gamepadLane_.completedCount.load(std::memory_order_acquire) >= targetG;
        if (doneM && doneK && doneW && doneG) {
            return true;
        }
        if (GetTickCount64() >= deadline) {
            return false;
        }
        Sleep(1U);
    }
}

} // namespace mask::hid
