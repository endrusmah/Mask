// NativeHidTransport over the frame queue: when a driver takes frames from the ring (hid_ring_contract.hpp),
// up to 63 wait in it instead of one, so a burst does not stop for an acknowledgement per frame. Every
// limit of the one-frame path still applies: edges in flight, pacing, no resend, every loss counted.
// With today's driver nobody joins the ring and none of this runs, apart from one check per frame.

#include "native_hid_internal.hpp"

namespace mask::hid {

using namespace hid_internal;

namespace {

constexpr uint64_t kSettleAfterUs = 100ULL; // look at the driver's progress at least this often while writing

} // namespace

void NativeHidTransport::OpenRingLocked(SlotChannel& slot, size_t roleIdx) noexcept {
    // The Xbox companion reads the pad's frames from the one-frame section, and a pad only ever wants
    // its newest state: no queue there.
    if (roleIdx >= static_cast<size_t>(HidDeviceRole::Gamepad)) return;
    wchar_t name[64]{};
    std::swprintf(name, std::size(name), L"%ls%d", HM_RING_SECTION_NAME, slot.info.transportIdx);
    (void)slot.ring.Open(name); // without it the one-frame section carries everything
}

// The driver is ready for ring frames: move over, once it has the last frame of the one-frame section.
bool NativeHidTransport::EnterRingLocked(SlotChannel& slot) noexcept {
    if (!slot.ring.ReaderHere()) return false;
    if (slot.lastWriteTsc != 0ULL) {
        if (slot.ackView == nullptr ||
            (std::atomic_ref<const uint32_t>(slot.ackView->caps).load(std::memory_order_acquire) & kInputAckCapDelivered) == 0U ||
            !PreviousDelivered(slot)) return false;
    }
    slot.acceptedEdges.fetch_add(slot.unacceptedEdges.exchange(0U, std::memory_order_relaxed), std::memory_order_relaxed);
    slot.unacceptedUnseen = 0U;
    // A device that restarts reads the one-frame section first. Empty, it reads no frame there; left
    // alone, it would press again whatever that old frame held down.
    HIDMaestroSharedInput* const shm = slot.inputView;
    if (std::atomic_ref<uint32_t>(shm->seqNo).load(std::memory_order_relaxed) != 0U) {
        std::atomic_ref<uint32_t>(shm->seqNo).store(1U, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_release);
        shm->dataSize = 0;
        shm->extendedReportSize = 0;
        std::atomic_ref<uint32_t>(shm->seqNo).store(0U, std::memory_order_release);
    }
    slot.deviceState = slot.lastState;
    slot.ringRewound = false;
    slot.ringDropping = false;
    slot.ring.SetInUse(true);
    return true;
}

// Back to the one-frame section. Frames still on their way are given up: they stay unsent even if the
// driver returns, and are counted.
void NativeHidTransport::LeaveRingLocked(SlotChannel& slot) noexcept {
    SettleRingLocked(slot, true);
    if (slot.ring.Pending() != 0U) {
        while (slot.ring.Pending() != 0U) {
            bool skipped = false;
            LoseRingFrameLocked(slot, slot.ring.Settle(skipped));
        }
        if (slot.ring.Superseded()) slot.ring.Close(); else slot.ring.NewSession();
    } else if (slot.ring.Superseded()) {
        slot.ring.Close();
    } else if (!slot.ring.ReaderHere()) {
        // The driver may have written this session off with its program: offer it a new one.
        slot.ring.NewSession();
    }
    slot.ring.SetInUse(false);
    slot.lastState = slot.deviceState;
    slot.ringCutOpen.store(false, std::memory_order_relaxed);
    slot.ringDropping = false;
    slot.lastWriteTsc = 0ULL; // nothing in the one-frame section is waiting to be read
}

void NativeHidTransport::LoseRingFrameLocked(SlotChannel& slot, const HidRingWriter::Sent& f) noexcept {
    // The ledger counts the edges it follows, whether or not it has already given them up for lost.
    const bool followed = !slot.isLoopback || slot.paceLikeLive;
    if (followed) slot.ledger.Discard(f.frameSeq);
    slot.lostEdges.fetch_add(followed ? f.unseen : f.edges, std::memory_order_relaxed);
}

// Books every frame the driver is done with: taken by Windows' HID class, or passed over after a stop.
// `closing`: taken is enough. Whether such a frame arrived is then for Windows' own reports to say.
void NativeHidTransport::SettleRingLocked(SlotChannel& slot, bool closing) noexcept {
    HidRingWriter& ring = slot.ring;
    uint32_t accepted = 0U;
    for (uint32_t n = closing ? ring.Taken() : ring.Finished(); n != 0U; --n) {
        bool skipped = false;
        const HidRingWriter::Sent& f = ring.Settle(skipped);
        if (skipped) {
            LoseRingFrameLocked(slot, f);
            slot.ringRewound = true;
            continue;
        }
        accepted += f.edges;
        if (slot.ringRewound && f.edges != 0U) {
            // Written after frames that never went out, so it may let go of a key Windows never saw go
            // down. Windows will not report that, and waiting for it would hold up later presses.
            const size_t roleIdx = static_cast<size_t>(&slot - slots_.data());
            for (uint32_t i = 0; i < f.confirmable; ++i) {
                if (HoldsControl(roleIdx, slot.deviceState, f.changed[i].code) != f.changed[i].down) continue;
                if (slot.ledger.Withdraw(f.changed[i].code, f.changed[i].down, f.frameSeq)) {
                    --accepted;
                    slot.sentEdges.fetch_sub(1ULL, std::memory_order_relaxed);
                }
            }
        }
        slot.ringRewound = false;
        slot.deviceState = f.state;
        if (f.overtakes) slot.ringCutOpen.store(ring.Pending() != 0U && ring.Newest().overtakes, std::memory_order_relaxed);
    }
    if (accepted != 0U) slot.acceptedEdges.fetch_add(accepted, std::memory_order_relaxed);
    if (ring.Pending() == 0U) {
        if (slot.ringRewound) slot.lastState = slot.deviceState;
        slot.ringRewound = false;
        slot.ringDropping = false;
        slot.ringCutOpen.store(false, std::memory_order_relaxed);
    }
}

// The ring's part of WaitForRoomLocked: whether the next frame may be written now.
bool NativeHidTransport::RingHasRoomLocked(SlotChannel& slot, uint64_t nowTsc) noexcept {
    HidRingWriter& ring = slot.ring;
    const uint64_t us = tscTicksPerUs_.load(std::memory_order_relaxed);
    if (!ring.ReaderHere()) {
        // The device restarts, or is gone. Its replacement goes on with what waits here, unless that has
        // become too old to be wanted.
        SettleRingLocked(slot);
        if (ring.Pending() == 0U || ring.Superseded() || nowTsc - ring.Oldest().tsc > ringStaleUs_ * us) LeaveRingLocked(slot);
        return false;
    }
    if (ring.Pending() == 0U) return true;
    const auto age = [&]() noexcept { return nowTsc > ring.Oldest().tsc ? nowTsc - ring.Oldest().tsc : 0ULL; };
    // Otherwise the books can wait until after the frame: reading them costs a cache miss per old frame.
    if (ring.Pending() >= HidRingWriter::kRoom || slot.ringDropping || age() > ringStaleUs_ * us) {
        SettleRingLocked(slot);
        if (ring.Pending() == 0U) return true;
    }
    if (slot.ringDropping) return false;
    if (age() > ringStaleUs_ * us) {
        // Clicks that arrive seconds late are worse than lost ones: drop them, count them, and write
        // nothing more until the driver is back, so the next frame starts from the state it is in.
        slot.ringDropping = true;
        ring.DropPending();
        return false;
    }
    return ring.Pending() < HidRingWriter::kRoom;
}

// False: this frame belongs in the one-frame section.
bool NativeHidTransport::WriteRingFrameLocked(
    SlotChannel& slot, EdgeSet& edges, const uint8_t* ext, int32_t extLen, const SubmitWait& wait, SubmitResult& result) noexcept {
    HidRingWriter& ring = slot.ring;
    const size_t roleIdx = static_cast<size_t>(&slot - slots_.data());
    const bool fits = ext != nullptr && extLen > 0;
    if (!ring.InUse() && (!fits || !EnterRingLocked(slot))) return false;

    if (!fits) {
        // Some other kind of report (a raw one): only once the ring is empty, to keep the order.
        SettleRingLocked(slot);
        result = SubmitResult::Busy;
        if (ring.Pending() != 0U) return true;
        LeaveRingLocked(slot);
        return false;
    }

    const bool stop = wait.mode == SubmitWait::Mode::Release;
    if (stop) {
        SettleRingLocked(slot);
        if (!ring.ReaderHere()) {
            LeaveRingLocked(slot);
            edges = DiffEdges(slot, roleIdx, ext, extLen, nullptr, 0);
            return false;
        }
        // A stop that is already the last thing in the ring needs no second one. This is also why one
        // free place is enough, however often a stop is repeated at a driver that hangs.
        if (edges.total == 0U && ring.Pending() != 0U && ring.Newest().overtakes) {
            result = SubmitResult::Written;
            return true;
        }
    } else {
        const auto before = slot.lastState;
        result = WaitForRoomLocked(slot, edges, wait);
        if (!ring.InUse()) {
            edges = DiffEdges(slot, roleIdx, ext, extLen, nullptr, 0);
            return false;
        }
        if (result != SubmitResult::Written) return true;
        if (slot.lastState != before) edges = DiffEdges(slot, roleIdx, ext, extLen, nullptr, 0); // old frames were dropped
    }

    const uint32_t previous = slot.localSeqNo;
    const uint32_t seq = NextEvenSeq(previous + 1U);
    if (seq < previous) [[unlikely]] slot.tagEpoch = NextTagEpoch(slot.tagEpoch, roleIdx);
    slot.reportTag.store((static_cast<uint64_t>(slot.tagEpoch) << 32) | seq, std::memory_order_release);

    const uint64_t now = __rdtsc();
    slot.lastWriteTsc = now;
    if (slot.paceTokens != 0U && (edges.confirmable == 0U || !slot.ledger.Heard())) --slot.paceTokens;
    HidRingWriter::Sent& about = ring.Next();
    about.confirmable = 0U;
    about.tsc = now;
    about.frameSeq = seq;
    about.edges = edges.total;
    about.unseen = edges.total - edges.confirmable;
    const bool overtakes = about.overtakes = stop && ring.Pending() != 0U;
    about.state = edges.total != 0U ? edges.state : slot.lastState;
    if (edges.total != 0U) {
        slot.lastEdgeTsc = now;
        // Before the frame is visible, so a report from Windows always finds its entry.
        if (edges.confirmable != 0U && (!slot.isLoopback || slot.paceLikeLive)) {
            if (slot.firstEdgeTsc == 0ULL) slot.firstEdgeTsc = now;
            for (uint32_t i = 0; i < edges.confirmable; ++i) {
                slot.ledger.OnSent(edges.edges[i].code, edges.edges[i].down, seq, now);
            }
            about.confirmable = edges.confirmable;
            for (uint32_t i = 0; i < edges.confirmable; ++i) about.changed[i] = {edges.edges[i].code, edges.edges[i].down};
        }
        slot.lastState = edges.state;
        slot.sentEdges.store(slot.sentEdges.load(std::memory_order_relaxed) + edges.total, std::memory_order_relaxed);
    }
    if (overtakes) slot.ringCutOpen.store(true, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(slot.localSeqNo).store(seq, std::memory_order_release);
    if (ring.Publish(ext, static_cast<uint32_t>(extLen)) && slot.inputEvent != nullptr) (void)SetEvent(slot.inputEvent);

    if (now - ring.Oldest().tsc > kSettleAfterUs * tscTicksPerUs_.load(std::memory_order_relaxed)) SettleRingLocked(slot);

    submittedPackets_.fetch_add(1ULL, std::memory_order_release);
    result = SubmitResult::Written;
    return true;
}

bool NativeHidTransport::HoldsControl(size_t roleIdx, const std::array<uint8_t, 8>& state, uint8_t code) noexcept {
    if (roleIdx == static_cast<size_t>(HidDeviceRole::Mouse)) return code < 16U && ((state[code / 8U] >> (code % 8U)) & 1U) != 0U;
    if (code >= 224U) return code < 232U && ((state[0] >> (code - 224U)) & 1U) != 0U;
    return code != 0U && std::find(state.begin() + 2, state.end(), code) != state.end();
}

// For threads other than the writer: brings the books up to date if the slot is free right now.
void NativeHidTransport::TrySettleRing(SlotChannel& slot) noexcept {
    if (!TryAcquireSpinBounded(slot.spinGuard, 64U)) return; // the writer is at it
    if (slot.attached.load(std::memory_order_acquire) && slot.ring.InUse()) SettleRingLocked(slot);
    ReleaseSpin(slot.spinGuard);
}

} // namespace mask::hid
