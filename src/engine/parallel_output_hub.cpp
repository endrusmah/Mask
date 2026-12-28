// ParallelOutputHub core: lifecycle, lane threads (drain + inspector feed), worker/neutral
// release paths and the direct/flush entry points. Per-device setters live in
// parallel_output_setters.cpp and the self-test in parallel_output_selftest.cpp.

#include "parallel_output_internal.hpp"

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
}

ParallelOutputHub::~ParallelOutputHub() noexcept {
    Shutdown();
}

void ParallelOutputHub::AcquireSpin(std::atomic_flag& flag) noexcept {
    while (flag.test_and_set(std::memory_order_acquire)) {
        while (flag.test(std::memory_order_relaxed)) _mm_pause();
    }
}

void ParallelOutputHub::ReleaseSpin(std::atomic_flag& flag) noexcept {
    flag.clear(std::memory_order_release);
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
    gamepadWakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    for (DeviceLane* lane : {&mouseLane_, &kbLane_, &gamepadLane_}) {
        lane->waitTimer = CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    mouseLane_.laneWaiting.store(false, std::memory_order_relaxed);
    kbLane_.laneWaiting.store(false, std::memory_order_relaxed);
    gamepadLane_.laneWaiting.store(false, std::memory_order_relaxed);

    running_.store(true, std::memory_order_release);
    s_activeHub_.store(this, std::memory_order_release);

    mouseThread_    = std::thread([this]() noexcept { LaneThreadMain(mouseLane_, mouseWakeEvent_); });
    keyboardThread_ = std::thread([this]() noexcept { LaneThreadMain(kbLane_, kbWakeEvent_); });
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
        if (gamepadWakeEvent_ != nullptr) (void)SetEvent(gamepadWakeEvent_);
    }

    if (mouseThread_.joinable())    mouseThread_.join();
    if (keyboardThread_.joinable()) keyboardThread_.join();
    if (gamepadThread_.joinable())  gamepadThread_.join();

    for (DeviceLane* lane : {&mouseLane_, &kbLane_, &gamepadLane_}) {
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
[[nodiscard]] std::array<uint64_t, 5> ControlsOf(const mask::core::OutputBatchItem& item) noexcept {
    std::array<uint64_t, 5> bits{};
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

// Holds a transition back until the control it changes has been in its current state long enough: the
// time the rule asked for (a stall must not squash a 20 ms press into nothing) and, in FrameSafe mode,
// the minimum hold and gap. Order never changes. Returns false if a stop cancelled the item.
bool ParallelOutputHub::WaitForEdgeSpacing(
    DeviceLane& lane, const mask::core::OutputBatchItem& item, uint64_t index) noexcept {
    const auto now = ControlsOf(item);
    if (now == lane.downBits) return true;
    const bool frameSafe = sharedState_.registrationMode.load(std::memory_order_relaxed) ==
        static_cast<uint8_t>(mask::core::RegistrationMode::FrameSafe);
    const uint64_t minHold = frameSafe
        ? timingEngine_.NanosecondsToTsc(sharedState_.frameSafeHoldMs.load(std::memory_order_relaxed) * 1'000'000ULL) : 0ULL;
    const uint64_t minGap = frameSafe
        ? timingEngine_.NanosecondsToTsc(sharedState_.frameSafeGapMs.load(std::memory_order_relaxed) * 1'000'000ULL) : 0ULL;

    uint64_t due = 0ULL;
    uint64_t base = 0ULL;
    uint8_t  dueCode = 0U;
    bool     dueWasDown = false;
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
                dueCode    = static_cast<uint8_t>(c < 256U ? c : 224U + (c - 256U));
                dueWasDown = !press;
            }
        }
    }
    const uint64_t slack = timingEngine_.MicrosecondsToTsc(kSpacingSlackUs);
    // The target's clock starts when the change arrives, not when it was sent. This change will take about
    // as long to get there, so only a change that is later than usual moves the next one.
    bool settling = due > base + slack && !item.IsGamepad();
    const uint64_t need = due - base;
    const uint64_t margin = timingEngine_.MicrosecondsToTsc(kReportMarginUs);
    const uint64_t overdue = timingEngine_.MicrosecondsToTsc(kOverdueLimitUs);
    uint64_t takenBy = base;
    const uint64_t settleBy = mask::timing::TimingEngine::ReadTsc() + timingEngine_.MicrosecondsToTsc(kSettleLimitUs);
    for (;;) {
        const uint64_t t = mask::timing::TimingEngine::ReadTsc();
        if (settling) {
            const auto a = NativeHidTransport::Instance().ArrivalOf(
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

void ParallelOutputHub::NoteEdges(DeviceLane& lane, const mask::core::OutputBatchItem& item) noexcept {
    const auto now = ControlsOf(item);
    if (now == lane.downBits) return;
    const uint64_t t = mask::timing::TimingEngine::ReadTsc();
    for (size_t w = 0; w < now.size(); ++w) {
        for (uint64_t diff = now[w] ^ lane.downBits[w]; diff != 0ULL; diff &= diff - 1ULL) {
            const size_t c = w * 64U + FirstSetBitIndex64(diff);
            lane.changeTsc[c]    = t;
            lane.changeEnqTsc[c] = item.enqueueTsc;
        }
    }
    lane.downBits = now;
}

// The device came back after dropping behind: give it the state it should be in now.
void ParallelOutputHub::RetryResync(DeviceLane& lane) noexcept {
    const SubmitWait wait{lane.resync.IsGamepad() ? SubmitWait::Mode::Replace : SubmitWait::Mode::Immediate, nullptr, 0ULL};
    const SubmitResult r = NativeHidTransport::Instance().SubmitLaneItem(lane.resync, false, wait);
    if (r == SubmitResult::Busy || r == SubmitResult::Cancelled) return;
    if (r == SubmitResult::Written) NoteEdges(lane, lane.resync);
    lane.resyncPending = false;
    lane.stalled       = false;
    lane.stallSinceTsc = 0ULL;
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

    const mask::core::OutputBatchItem whole = item;
    SubmitResult result = SubmitResult::Cancelled;
    if (suppress || neutral || lane.stalled || !item.IsTransition() || WaitForEdgeSpacing(lane, item, index)) {
        const auto role = static_cast<HidDeviceRole>(item.kind);
        SubmitWait wait{SubmitWait::Mode::Normal, &lane.discardBefore, index};
        if (neutral) wait = SubmitWait{SubmitWait::Mode::Release, nullptr, 0ULL};
        for (;;) {
            if (lane.stalled && !neutral) {
                wait.mode = item.IsGamepad() ? SubmitWait::Mode::Replace : SubmitWait::Mode::Immediate;
            }
            result = transport.SubmitLaneItem(item, suppress, wait);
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
            if (item.IsTransition() && !item.IsGamepad()) transport.CountLost(role, 1U);
        }
        if (result == SubmitResult::Busy) {
            lane.resync = whole;
            lane.resync.dx = lane.resync.dy = lane.resync.wheel = lane.resync.pan = 0;
            lane.resyncPending = true;
        }
    }

    if (result == SubmitResult::Written) {
        if (!suppress) {
            NoteEdges(lane, whole);
            lane.stallSinceTsc = 0ULL;
            lane.resyncPending = false;
            if (!item.IsGamepad()) lane.stalled = false;
        }
        sharedState_.benchTotalBatches.fetch_add(1ULL, std::memory_order_release);
        if (item.benchToken != 0ULL) {
            sharedState_.benchLastCompleteTsc.store(mask::timing::TimingEngine::ReadTsc(), std::memory_order_release);
            sharedState_.benchLastCompleteToken.store(item.benchToken, std::memory_order_release);
            sharedState_.benchCompletedCount.fetch_add(1ULL, std::memory_order_release);
        }
        if (sharedState_.outputFailureStreak.load(std::memory_order_relaxed) != 0U) {
            sharedState_.outputFailureStreak.store(0U, std::memory_order_relaxed);
        }
    } else if (result != SubmitResult::Cancelled && !dryRun && !simOnly && !item.IsSimulated() &&
               (item.IsMouse() || item.IsKeyboard()) && transport.AreControllersLive()) {
        const uint32_t prev = sharedState_.outputFailureStreak.load(std::memory_order_relaxed);
        if (prev < 1'000'000U) {
            sharedState_.outputFailureStreak.store(prev + 1U, std::memory_order_relaxed);
        }
    }
    return complete();
}

void ParallelOutputHub::LaneThreadMain(DeviceLane& lane, HANDLE wakeEvent) noexcept {
    (void)SetThreadDescription(GetCurrentThread(), &lane == &mouseLane_ ? L"Mask mouse output"
        : &lane == &kbLane_ ? L"Mask key output" : L"Mask pad output");
    HANDLE mmcss = mask::timing::TimingEngine::BoostThreadToProAudio();

    for (;;) {
        if (DrainLaneItem(lane)) {
            while (DrainLaneItem(lane)) {}
            // Briefly bridge gaps inside a burst, then park when idle.
            const auto policy = sharedState_.spinPolicy.load(std::memory_order_relaxed);
            const unsigned spins = policy == 1U ? 1536U : (policy == 2U ? 0U : 64U);
            for (unsigned i = 0; i < spins && lane.fifo.empty(); ++i) _mm_pause();
            if (!lane.fifo.empty()) continue;
        }

        lane.laneWaiting.store(true, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);

        if (!lane.fifo.empty()) {
            lane.laneWaiting.store(false, std::memory_order_release);
            continue;
        }
        if (!running_.load(std::memory_order_acquire)) {
            lane.laneWaiting.store(false, std::memory_order_release);
            break;
        }

        if (lane.resyncPending) RetryResync(lane);
        if (wakeEvent != nullptr) {
            (void)WaitForSingleObject(wakeEvent, lane.resyncPending ? 5U : INFINITE);
        } else {
            Sleep(1U);
        }
        lane.laneWaiting.store(false, std::memory_order_release);
    }

    while (DrainLaneItem(lane)) {
    }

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
        if (!AcquireWithRoom(kbGuard_, kbLane_, kbWakeEvent_, 2U, true, workerId)) AcquireSpin(kbGuard_);
        bool anyReleased = false;
        bool anyRestored = false;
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
                    anyReleased = true;
                } else if (newHighestTier < prevTier) {
                    activeTier_[vk] = newHighestTier;
                    restoreExclude[w] |= (1ULL << bitIdx);
                    if (!isSim) {
                        mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, vk, false);
                    }
                    anyRestored = true;
                }
            }
        }

        if (anyReleased || anyRestored) {
            if (!isSim) {
                sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
            }
            const uint64_t noExclude[4]{};
            if (anyRestored) {
                mask::core::OutputBatchItem relItem = BuildKeyboardBatchItemLocked(
                    restoreExclude, nowTsc, 0ULL, -1, isSim);
                relItem.SetTransition(true);
                relItem.SetRequireAck(true);
                (void)PushToLaneLocked(kbLane_, kbWakeEvent_, relItem);

                mask::core::OutputBatchItem pressItem = BuildKeyboardBatchItemLocked(
                    noExclude, nowTsc, 0ULL, -1, isSim);
                pressItem.SetTransition(true);
                sharedState_.activeKeyModifierMask.store(pressItem.modifiersMask, std::memory_order_release);
                (void)PushToLaneLocked(kbLane_, kbWakeEvent_, pressItem);
            } else {
                mask::core::OutputBatchItem relItem = BuildKeyboardBatchItemLocked(
                    noExclude, nowTsc, 0ULL, -1, isSim);
                relItem.SetTransition(true);
                sharedState_.activeKeyModifierMask.store(relItem.modifiersMask, std::memory_order_release);
                (void)PushToLaneLocked(kbLane_, kbWakeEvent_, relItem);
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

        AcquireSpin(mouseGuard_);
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
        AcquireSpin(kbGuard_);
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
        StartDiscardLocked(kbLane_);
        (void)PushToLaneLocked(kbLane_, kbWakeEvent_, neutralKb);
        ReleaseSpin(kbGuard_);
    }

    // 3. Gamepad lane neutral
    {
        AcquireSpin(gamepadGuard_);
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
        if (!AcquireWithRoom(kbGuard_, kbLane_, kbWakeEvent_, 1U, true, kHubWorkerLegacyCoord)) return false;
        const bool ok = PushToLaneLocked(kbLane_, kbWakeEvent_, item);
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
    const uint64_t targetG = gamepadLane_.enqueuedCount.load(std::memory_order_acquire);

    if (mouseWakeEvent_ != nullptr)   (void)SetEvent(mouseWakeEvent_);
    if (kbWakeEvent_ != nullptr)      (void)SetEvent(kbWakeEvent_);
    if (gamepadWakeEvent_ != nullptr) (void)SetEvent(gamepadWakeEvent_);

    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    for (;;) {
        const bool doneM = mouseLane_.completedCount.load(std::memory_order_acquire) >= targetM;
        const bool doneK = kbLane_.completedCount.load(std::memory_order_acquire) >= targetK;
        const bool doneG = gamepadLane_.completedCount.load(std::memory_order_acquire) >= targetG;
        if (doneM && doneK && doneG) {
            return true;
        }
        if (GetTickCount64() >= deadline) {
            return false;
        }
        Sleep(1U);
    }
}

} // namespace mask::hid
