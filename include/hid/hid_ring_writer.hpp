#pragma once

// Mask's end of the frame queue in hid_ring_contract.hpp: makes the section, writes frames, and keeps what
// it needs to know about each frame until the driver is done with it. Not thread-safe: the caller holds
// the slot's lock. Knows nothing about edges or pacing (see native_hid_ring.cpp).

#include "hid/hid_ring_contract.hpp"

#include <windows.h>
#include <array>
#include <atomic>
#include <cstdint>

namespace mask::hid {

class HidRingWriter {
public:
    // One place stays free for a stop, which must always find room.
    static constexpr uint32_t kRoom = HM_RING_SLOTS - 1U;

    // What the transport remembers about a frame on its way.
    struct Sent {
        uint64_t tsc{0};
        uint32_t frameSeq{0};
        uint32_t edges{0};
        uint32_t unseen{0};             // of those, the ones Windows never reports back
        std::array<uint8_t, 8> state{}; // buttons / modifiers+keys in this frame
        bool     overtakes{false};      // a stop: everything before it is dropped
        // The changes Windows is expected to report, as entered in the edge ledger.
        struct Change { uint8_t code; bool down; };
        uint32_t confirmable{0};
        std::array<Change, 32> changed; // only the first `confirmable` are set
    };

    HidRingWriter() noexcept = default;
    ~HidRingWriter() noexcept { Close(); }
    HidRingWriter(const HidRingWriter&) = delete;
    HidRingWriter& operator=(const HidRingWriter&) = delete;

    // `name` null: a private section (tests). A section an earlier run left with the driver is continued.
    // `firstPosition` only matters for a new section.
    bool Open(const wchar_t* name, uint32_t firstPosition = 0U) noexcept;
    // The same on an existing mapping, which it closes later.
    bool OpenOn(HANDLE mapping, uint32_t firstPosition = 0U) noexcept;
    void Close() noexcept;

    [[nodiscard]] bool Offered() const noexcept { return ring_ != nullptr; }
    // Frames go through the ring now. Readable from any thread.
    [[nodiscard]] bool InUse() const noexcept { return inUse_.load(std::memory_order_relaxed); }
    void SetInUse(bool on) noexcept;

    // The driver takes frames from this session.
    [[nodiscard]] bool ReaderHere() const noexcept {
        return Load(ring_->readerSession) == session_ && Load(ring_->session) == session_;
    }
    // Another run of Mask has taken the section over.
    [[nodiscard]] bool Superseded() const noexcept {
        const uint32_t s = Load(ring_->session);
        return s != session_ && s != 0U;
    }

    // To be filled in completely before Publish.
    [[nodiscard]] Sent& Next() noexcept { return sent_[next_ % HM_RING_SLOTS]; }
    // Writes one frame. True when the driver sleeps and has to be signalled.
    [[nodiscard]] bool Publish(const uint8_t* payload, uint32_t size) noexcept;
    // Whatever is still on its way is not to be delivered any more.
    void DropPending() noexcept;
    // Starts over, behind everything written so far. The driver has to join again.
    void NewSession() noexcept;

    // Frames written and, as far as this side has looked, not settled.
    [[nodiscard]] uint32_t Pending() const noexcept { return next_ - settled_; }
    [[nodiscard]] const Sent& Oldest() const noexcept { return sent_[settled_ % HM_RING_SLOTS]; }
    [[nodiscard]] const Sent& Newest() const noexcept { return sent_[(next_ - 1U) % HM_RING_SLOTS]; }
    // How many of those the driver is done with by now.
    [[nodiscard]] uint32_t Finished() const noexcept;
    // How many it has taken, confirmed or not. For the end of a session, when no confirmation will come.
    [[nodiscard]] uint32_t Taken() const noexcept;
    // Settles the oldest one. `skipped`: it never went to Windows.
    const Sent& Settle(bool& skipped) noexcept;

    [[nodiscard]] HmRingShared* View() noexcept { return ring_; }

private:
    static uint32_t Load(uint32_t& v) noexcept { return std::atomic_ref<uint32_t>(v).load(std::memory_order_acquire); }
    static void Store(uint32_t& v, uint32_t x) noexcept { std::atomic_ref<uint32_t>(v).store(x, std::memory_order_release); }

    HmRingShared*     ring_{nullptr};
    HANDLE            mapping_{nullptr};
    uint32_t          session_{0};
    uint32_t          next_{0};
    uint32_t          settled_{0};
    std::atomic<bool> inUse_{false};
    std::array<Sent, HM_RING_SLOTS> sent_{};
};

} // namespace mask::hid
