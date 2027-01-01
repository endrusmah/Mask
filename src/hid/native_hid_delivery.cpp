// NativeHidTransport delivery control: decides when the next frame may be written (driver ACK,
// Windows confirmation, pacing), works out which edges a frame carries, and keeps the counts.
//
// Two places can lose an edge after Mask produced it. The shared section holds one frame, so writing
// early overwrites the last one. After the driver, Windows' own mouse/keyboard queue holds about 100
// entries and drops what does not fit without telling anyone; Raw Input reports from our own device
// show how far Windows has read, which bounds how many edges may be in that queue.

#include "native_hid_internal.hpp"

#include <utility>

namespace mask::hid {

using namespace hid_internal;

namespace {

constexpr uint32_t kMaxInFlightEdges  = 32U;     // a third of the smallest documented class queue
constexpr uint32_t kMaxSilentEdges    = 64U;     // hard ceiling while Windows reports nothing
constexpr uint64_t kSilentProbeUs     = 50'000ULL;
constexpr uint64_t kTokenUs           = 250ULL;  // unconfirmed pace: 4,000 reports/s after a burst
constexpr uint32_t kTokenBurst        = 32U;
constexpr uint64_t kNoAckSpacingUs    = 1'000ULL;
constexpr uint64_t kReleaseWaitUs     = 2'000ULL;
constexpr uint64_t kSpinBeforeParkUs  = 150ULL;
constexpr uint64_t kRepeatFloorUs     = 200'000ULL; // Windows waits at least 250 ms before repeating a key
constexpr LONGLONG kParkSlice100Ns    = 5'000LL; // 500 us

// HID usages the Windows keyboard driver reports as one ordinary make and one ordinary break.
[[nodiscard]] constexpr bool IsConfirmableUsage(uint32_t u) noexcept {
    if (u == 70U || u == 72U) return false; // PrintScreen and Pause use special sequences
    return (u >= 4U && u <= 99U) || u == 101U || (u >= 104U && u <= 115U) || (u >= 224U && u <= 231U);
}

} // namespace

void NativeHidTransport::OpenSlotCountersLocked(SlotChannel& slot, size_t roleIdx) noexcept {
    slot.waitTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    slot.lastState.fill(0U);
    slot.paceLikeLive = false;
    slot.paceTokens   = kTokenBurst;
    slot.paceTsc      = __rdtsc();
    slot.lastEdgeTsc  = 0ULL;
    slot.firstEdgeTsc = 0ULL;
    slot.lastWriteTsc = 0ULL;
    slot.unacceptedEdges.store(0U, std::memory_order_relaxed);
    slot.unacceptedUnseen = 0U;
    slot.ledger.Reset(roleIdx == static_cast<size_t>(HidDeviceRole::Keyboard)
        ? kRepeatFloorUs * tscTicksPerUs_.load(std::memory_order_relaxed) : 0ULL);
}

NativeHidTransport::EdgeSet NativeHidTransport::DiffEdges(
    const SlotChannel& slot, size_t roleIdx, const uint8_t* ext, int32_t extLen, const uint8_t*, int32_t) noexcept {
    EdgeSet out{};
    const int32_t skip = (slot.info.reportId != 0U) ? 1 : 0;
    if (ext == nullptr || extLen < 8 + skip || roleIdx > static_cast<size_t>(HidDeviceRole::Keyboard)) {
        return out;
    }
    ext += skip;
    const auto add = [&](uint8_t code, bool down, bool confirmable) noexcept {
        ++out.total;
        if (confirmable && out.confirmable < out.edges.size()) out.edges[out.confirmable++] = {code, down};
    };

    if (roleIdx == static_cast<size_t>(HidDeviceRole::Mouse)) {
        std::memcpy(out.state.data(), ext, 2U);
        const auto now  = static_cast<uint32_t>(out.state[0] | (out.state[1] << 8U));
        const auto prev = static_cast<uint32_t>(slot.lastState[0] | (slot.lastState[1] << 8U));
        for (uint32_t diff = now ^ prev; diff != 0U; diff &= diff - 1U) {
            unsigned long bit = 0;
            (void)_BitScanForward(&bit, diff);
            add(static_cast<uint8_t>(bit), ((now >> bit) & 1U) != 0U, bit < 5U);
        }
        return out;
    }

    std::memcpy(out.state.data(), ext, 8U);
    if (out.state == slot.lastState) return out;
    const auto has = [](const std::array<uint8_t, 8>& s, uint8_t key) noexcept {
        for (size_t i = 2U; i < 8U; ++i) if (s[i] == key) return true;
        return false;
    };
    for (size_t i = 2U; i < 8U; ++i) {
        const uint8_t was = slot.lastState[i];
        if (was != 0U && !has(out.state, was)) add(was, false, IsConfirmableUsage(was));
    }
    for (uint32_t bit = 0U; bit < 8U; ++bit) {
        const bool is = ((out.state[0] >> bit) & 1U) != 0U;
        if (is != (((slot.lastState[0] >> bit) & 1U) != 0U)) add(static_cast<uint8_t>(224U + bit), is, true);
    }
    for (size_t i = 2U; i < 8U; ++i) {
        const uint8_t is = out.state[i];
        if (is != 0U && !has(slot.lastState, is)) add(is, true, IsConfirmableUsage(is));
    }
    return out;
}

bool NativeHidTransport::PreviousDelivered(const SlotChannel& slot) const noexcept {
    return slot.lastWriteTsc == 0ULL ||
           HasDelivered(std::atomic_ref<const uint32_t>(slot.ackView->deliveredSeq).load(std::memory_order_acquire),
                        slot.localSeqNo);
}

bool NativeHidTransport::PaceAllows(SlotChannel& slot, const EdgeSet& edges, uint64_t nowTsc) noexcept {
    if (slot.isLoopback && !slot.paceLikeLive) return true;
    const uint64_t us = tscTicksPerUs_.load(std::memory_order_relaxed);
    EdgeLedger& ledger = slot.ledger;

    if (edges.confirmable != 0U && ledger.Heard()) {
        if (ledger.Outstanding() + edges.confirmable > kMaxInFlightEdges) ledger.Expire(nowTsc, edgeLostAfterUs_ * us);
        const uint32_t after = ledger.Outstanding() + edges.confirmable;
        if (!ledger.Silent(nowTsc, silentAfterUs_ * us)) return after <= kMaxInFlightEdges;
        // Windows stopped reporting: it may be stalled with a filling queue, or be discarding these
        // edges. Keep trying slowly, and never hold back a release.
        bool anyPress = false;
        for (uint32_t i = 0; i < edges.confirmable; ++i) anyPress = anyPress || edges.edges[i].down;
        return after <= kMaxSilentEdges && (!anyPress || nowTsc - slot.lastEdgeTsc >= kSilentProbeUs * us);
    }

    // Until the first report from Windows, or a moment without one, assume reports are coming: a burst
    // straight after the device appears must not outrun a reader that has only just started.
    if (edges.confirmable != 0U && (slot.firstEdgeTsc == 0ULL || nowTsc - slot.firstEdgeTsc < silentAfterUs_ * us)) {
        return ledger.Outstanding() + edges.confirmable <= kMaxInFlightEdges;
    }

    // Nothing to steer by: spend a small burst, then a pace Windows' input thread easily keeps up with.
    const uint64_t earned = (nowTsc - slot.paceTsc) / (kTokenUs * us);
    if (earned != 0ULL) {
        slot.paceTokens = static_cast<uint32_t>((std::min<uint64_t>)(kTokenBurst, slot.paceTokens + earned));
        slot.paceTsc += earned * kTokenUs * us;
    }
    return slot.paceTokens != 0U;
}

SubmitResult NativeHidTransport::WaitForRoomLocked(
    SlotChannel& slot, const EdgeSet& edges, const SubmitWait& wait, uint64_t& nowTsc) noexcept {
    const uint64_t us = tscTicksPerUs_.load(std::memory_order_relaxed);
    const bool gentle = wait.mode == SubmitWait::Mode::Release || wait.mode == SubmitWait::Mode::Replace;
    bool acked = false;
    bool delivered = false;

    const auto ready = [&]() noexcept -> bool {
        if (slot.ring.InUse()) {
            const uint64_t t = __rdtsc();
            acked = true;
            delivered = RingHasRoomLocked(slot, t);
            return delivered && PaceAllows(slot, edges, t);
        }
        acked = slot.ackView != nullptr &&
            (std::atomic_ref<const uint32_t>(slot.ackView->caps).load(std::memory_order_acquire) & kInputAckCapDelivered) != 0U;
        const uint64_t now = nowTsc = __rdtsc();
        if (acked) {
            delivered = PreviousDelivered(slot);
        } else if (legacyOverwrite_ || (slot.isLoopback && !slot.paceLikeLive)) {
            delivered = true;
        } else {
            // This driver never says a frame arrived. Give it time, and wait for Windows if it reports.
            delivered = slot.lastWriteTsc == 0ULL || now - slot.lastWriteTsc >= kNoAckSpacingUs * us;
            if (delivered && slot.ledger.Outstanding() != 0U) {
                if (slot.ledger.Heard()) {
                    delivered = slot.ledger.Silent(now, silentAfterUs_ * us);
                    // One frame at a time here, so what is still open now was missed. Left open, it would
                    // be confirmed by the next tap of the same button and hold up every frame after it.
                    if (delivered) slot.ledger.Expire(now, 0ULL);
                } else {
                    // The first report may still be coming; the driver may not even have started reading.
                    delivered = now - slot.firstEdgeTsc >= silentAfterUs_ * us;
                }
            }
        }
        if (!delivered) return false;
        if (acked) {
            // Runs on every look at the device, so no locked instruction unless there is something to move.
            if (const uint32_t taken = slot.unacceptedEdges.load(std::memory_order_relaxed); taken != 0U) {
                slot.unacceptedEdges.store(0U, std::memory_order_relaxed);
                BumpGuarded<uint64_t>(slot.acceptedEdges, taken);
            }
            slot.unacceptedUnseen = 0U;
        }
        return gentle || legacyOverwrite_ || PaceAllows(slot, edges, now);
    };
    const auto cancelled = [&]() noexcept -> bool {
        return !gentle && (releasePending_.load(std::memory_order_acquire) != 0U ||
            (wait.discardBefore != nullptr && wait.discardBefore->load(std::memory_order_acquire) > wait.index));
    };

    if (cancelled()) return SubmitResult::Cancelled;
    for (unsigned i = 0; i < 4U; ++i) {
        if (ready()) return SubmitResult::Written;
        _mm_pause();
    }

    if (wait.mode != SubmitWait::Mode::Immediate && wait.mode != SubmitWait::Mode::Replace) {
        const uint64_t budget = us * (wait.mode == SubmitWait::Mode::Release
            ? kReleaseWaitUs : static_cast<uint64_t>(ackTimeoutUs_.load(std::memory_order_relaxed)));
        const uint64_t start = __rdtsc();
        bool nudge = slot.signalView != nullptr && slot.inputEvent != nullptr;
        for (;;) {
            for (unsigned n = 0; n < 16U; ++n) {
                if (ready()) return SubmitResult::Written;
                _mm_pause();
            }
            if (cancelled()) return SubmitResult::Cancelled;
            const uint64_t elapsed = __rdtsc() - start;
            if (elapsed >= budget) break;
            if (elapsed < kSpinBeforeParkUs * us) continue;
            if (nudge && !delivered) {
                // A parked driver may have missed the fast handoff. Wake it once without reissuing
                // the relative motion or changing the sequence number.
                nudge = false;
                if (std::atomic_ref<uint32_t>(slot.signalView->inputHandoff).load(std::memory_order_acquire) == slot.localSeqNo) {
                    (void)SetEvent(slot.inputEvent);
                }
            }
            LARGE_INTEGER due{};
            due.QuadPart = -kParkSlice100Ns;
            if (slot.waitTimer != nullptr && SetWaitableTimer(slot.waitTimer, &due, 0, nullptr, nullptr, FALSE)) {
                const HANDLE handles[2]{slot.waitTimer, slot.ackEvent};
                (void)WaitForMultipleObjects(slot.ackEvent != nullptr ? 2U : 1U, handles, FALSE, 20U);
            } else {
                (void)SwitchToThread();
            }
        }
    }

    if (acked && !delivered && !wait.inlineTry) ackTimeouts_.fetch_add(1ULL, std::memory_order_relaxed);
    if (!gentle && !legacyOverwrite_) return SubmitResult::Busy;
    if (legacyOverwrite_ && slot.isLoopback && ackWaitEnabled_.load(std::memory_order_relaxed)) return SubmitResult::Busy;

    nowTsc = __rdtsc();
    // A stop or panic release replaces the undelivered frame. With confirmation the ledger finds out
    // whether that lost anything; without it, and for keys and buttons it never covers, assume it did.
    const uint32_t replaced = slot.unacceptedEdges.exchange(0U, std::memory_order_relaxed);
    const uint32_t unseen = std::exchange(slot.unacceptedUnseen, 0U);
    if (gentle && replaced != 0U) {
        slot.lostEdges.fetch_add(slot.ledger.Heard() ? unseen : replaced, std::memory_order_relaxed);
    }
    return SubmitResult::Written;
}

NativeHidTransport::EdgeArrival NativeHidTransport::ArrivalOf(HidDeviceRole role, uint8_t code, bool down) noexcept {
    SlotChannel& slot = slots_[static_cast<size_t>(role)];
    if (!TryAcquireSpinBounded(slot.spinGuard, 64U)) return {};
    EdgeArrival out{{1ULL, 0ULL, 0ULL}, true};
    if (slot.attached.load(std::memory_order_acquire) && (!slot.isLoopback || slot.paceLikeLive)) {
        const bool acked = slot.ackView != nullptr &&
            (std::atomic_ref<const uint32_t>(slot.ackView->caps).load(std::memory_order_acquire) & kInputAckCapDelivered) != 0U;
        const uint64_t quiet = silentAfterUs_ * tscTicksPerUs_.load(std::memory_order_relaxed);
        if (acked && !PreviousDelivered(slot)) {
            out = {};
        } else if (slot.ledger.Heard() && !slot.ledger.Silent(__rdtsc(), quiet)) {
            out.report = slot.ledger.ArrivalOf(code, down);
        }
    }
    ReleaseSpin(slot.spinGuard);
    return out;
}

void NativeHidTransport::SetWindowsInput(bool on) noexcept {
    if (on) windowsBlocked_.store(false, std::memory_order_release);
    if (windowsInputOn_.exchange(on, std::memory_order_seq_cst) == on) return;
    // New reports already take the other path; a report still being written finishes before its release.
    (void)ReleaseAllNeutral();
}

SubmitResult NativeHidTransport::SubmitWindowsInput(
    mask::core::OutputBatchItem& item, const SubmitWait& wait) noexcept {
    if (item.IsKeyboard()) {
        size_t done = 0U;
        return SubmitKeyRun(&item, 1U, wait, done);
    }
    SlotChannel& slot = slots_[item.kind];
    const uint64_t giveUp = __rdtsc() + static_cast<uint64_t>(ackTimeoutUs_.load(std::memory_order_relaxed)) *
        tscTicksPerUs_.load(std::memory_order_relaxed);
    for (;;) {
        if (wait.discardBefore != nullptr && wait.discardBefore->load(std::memory_order_acquire) > wait.index) {
            return SubmitResult::Cancelled;
        }
        if (windowsBlocked_.load(std::memory_order_seq_cst)) return SubmitResult::Unavailable;
        if (!WindowsInputOn()) return SubmitResult::Cancelled; // the lane tries again through the device
        uint32_t edges = 0U;
        const bool done = windowsInput_.SendMouse(item.buttonsMask, item.dx, item.dy, item.wheel, item.pan, edges);
        slot.windowsEdges.fetch_add(edges, std::memory_order_relaxed);
        if (!WindowsInputOn()) (void)windowsInput_.ReleaseAll(); // switched off, or torn down, during the call
        if (done) {
            submittedPackets_.fetch_add(1ULL, std::memory_order_relaxed);
            submittedBatches_.fetch_add(1ULL, std::memory_order_release);
            return SubmitResult::Written;
        }
        // Windows refuses input while the lock screen or an administrator prompt is up.
        if (wait.mode == SubmitWait::Mode::Immediate || __rdtsc() >= giveUp) return SubmitResult::Busy;
        Sleep(1U);
    }
}

SubmitResult NativeHidTransport::SubmitKeyRun(
    const mask::core::OutputBatchItem* items, size_t n, const SubmitWait& wait, size_t& done) noexcept {
    if (n == 0U || windowsBlocked_.load(std::memory_order_seq_cst)) return SubmitResult::Unavailable;
    SlotChannel& slot = slots_[static_cast<size_t>(HidDeviceRole::Keyboard)];
    const bool own = items[0].Send() != mask::core::KeySend::Settings;
    const bool oneCall = items[0].Send() != mask::core::KeySend::WindowsSingle;
    std::array<WindowsInput::KeyReport, WindowsInput::kMaxRun> reports{};
    n = (std::min)(n, reports.size());
    for (size_t i = 0; i < n; ++i) {
        reports[i].modifiers = items[i].modifiersMask;
        reports[i].count = items[i].keyCount;
        for (size_t k = 0; k < reports[i].usages.size(); ++k) reports[i].usages[k] = items[i].hidKeyCodes[k];
    }
    const uint64_t giveUp = __rdtsc() + static_cast<uint64_t>(ackTimeoutUs_.load(std::memory_order_relaxed)) *
        tscTicksPerUs_.load(std::memory_order_relaxed);
    size_t next = 0U;
    for (;;) {
        if (wait.discardBefore != nullptr && wait.discardBefore->load(std::memory_order_acquire) > wait.index) {
            return SubmitResult::Cancelled;
        }
        uint32_t edges = 0U;
        const size_t took = windowsInput_.SendKeys(&reports[next], n - next, oneCall, edges);
        if (own && edges != 0U) keysViaWindows_.store(true, std::memory_order_relaxed);
        next += took;
        done += took;
        slot.windowsEdges.fetch_add(edges, std::memory_order_relaxed);
        // Switched off, or torn down, during the call.
        if (windowsBlocked_.load(std::memory_order_seq_cst) || (!own && !WindowsInputOn())) (void)windowsInput_.ReleaseAll();
        if (took != 0U) submittedPackets_.fetch_add(took, std::memory_order_relaxed);
        if (next == n) {
            submittedBatches_.fetch_add(1ULL, std::memory_order_release);
            return SubmitResult::Written;
        }
        if (took != 0U) continue;
        // Windows refuses input while the lock screen or an administrator prompt is up.
        if (wait.mode == SubmitWait::Mode::Immediate || __rdtsc() >= giveUp) return SubmitResult::Busy;
        Sleep(1U);
    }
}

void NativeHidTransport::CountLost(HidDeviceRole role, uint32_t edges) noexcept {
    slots_[static_cast<size_t>(role)].lostEdges.fetch_add(edges, std::memory_order_relaxed);
}

void NativeHidTransport::CountRejected(HidDeviceRole role) noexcept {
    slots_[static_cast<size_t>(role)].rejectedPresses.fetch_add(1ULL, std::memory_order_relaxed);
}

void NativeHidTransport::OnWindowsReportedEdge(HidDeviceRole role, uint8_t code, bool down) noexcept {
    if (role == HidDeviceRole::Gamepad) return;
    SlotChannel& slot = slots_[static_cast<size_t>(role)];
    if (slot.ringCutOpen.load(std::memory_order_relaxed)) TrySettleRing(slot);
    if (slot.attached.load(std::memory_order_acquire)) {
        (void)slot.ledger.OnObserved(code, down, __rdtsc());
    }
}

mask::core::DeliveryStats NativeHidTransport::QueryDeliveryStats() noexcept {
    mask::core::DeliveryStats out{};
    const uint64_t us = tscTicksPerUs_.load(std::memory_order_relaxed);
    // Only the views need the lifetime lock; skip them rather than wait for a device change.
    const bool viewsStable = TryAcquireSRWLockShared(&lifecycleLock_) != FALSE;
    const auto fill = [&](HidDeviceRole role, mask::core::LaneDelivery& d) noexcept {
        SlotChannel& slot = slots_[static_cast<size_t>(role)];
        const uint64_t now = __rdtsc();
        if (slot.ring.InUse()) TrySettleRing(slot);
        slot.ledger.Expire(now, edgeLostAfterUs_ * us);
        d.confirmed   = slot.ledger.Confirmed();
        d.confirmable = slot.ledger.Confirmable();
        d.inFlight    = slot.ledger.Outstanding();
        d.lost        = slot.ledger.Lost() + slot.lostEdges.load(std::memory_order_relaxed);
        d.rejected    = slot.rejectedPresses.load(std::memory_order_relaxed);
        const uint64_t viaWin = slot.windowsEdges.load(std::memory_order_relaxed);
        d.driverAccepted = slot.acceptedEdges.load(std::memory_order_relaxed) + viaWin;
        d.sent        = slot.sentEdges.load(std::memory_order_relaxed) + viaWin;
        const bool attached = slot.attached.load(std::memory_order_acquire);
        // Windows reports none of its own back, so a mix of both ways cannot be checked either.
        const bool viaWindows = WindowsInputOn() ||
            (role == HidDeviceRole::Keyboard && keysViaWindows_.load(std::memory_order_relaxed));
        d.live = viaWindows || (attached && controllersLive_.load(std::memory_order_acquire));
        d.confirmationAvailable = !viaWindows && attached && slot.ledger.Heard() && !slot.ledger.Silent(now, silentAfterUs_ * us);
        if (viewsStable && attached && slot.ackView != nullptr) {
            d.driverAckAvailable =
                (std::atomic_ref<const uint32_t>(slot.ackView->caps).load(std::memory_order_acquire) & kInputAckCapDelivered) != 0U;
            const uint32_t target = std::atomic_ref<const uint32_t>(slot.localSeqNo).load(std::memory_order_acquire);
            if (d.driverAckAvailable && HasDelivered(
                    std::atomic_ref<const uint32_t>(slot.ackView->deliveredSeq).load(std::memory_order_acquire), target)) {
                d.driverAccepted += slot.unacceptedEdges.load(std::memory_order_relaxed);
            }
        }
    };
    fill(HidDeviceRole::Mouse, out.mouse);
    fill(HidDeviceRole::Keyboard, out.keyboard);
    if (viewsStable) ReleaseSRWLockShared(&lifecycleLock_);
    return out;
}

} // namespace mask::hid
