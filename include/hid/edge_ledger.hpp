#pragma once

// Matches the button/key edges sent through one virtual device with the edges Windows reports back
// from that same device. Fixed storage, no allocation; both sides hold a very short spin guard.

#include <array>
#include <atomic>
#include <cstdint>
#include <intrin.h>

namespace mask::hid {

class EdgeLedger {
public:
    static constexpr uint32_t kCapacity = 256U;

    // `repeatFloorTsc`: Windows starts repeating a held key no sooner than this after its press. 0 for a
    // device whose controls never repeat.
    void Reset(uint64_t repeatFloorTsc) noexcept;

    // Writer side. `seq` is the frame that carries the edge (even, wraps past 0 to 2).
    void OnSent(uint8_t code, bool down, uint32_t seq, uint64_t nowTsc) noexcept;

    // Windows side. Returns false for an edge nothing was waiting for (such as a typematic repeat).
    bool OnObserved(uint8_t code, bool down, uint64_t nowTsc) noexcept;

    // The frame `seq` was dropped on purpose before the driver delivered it: its edges are lost, now.
    void Discard(uint32_t seq) noexcept;
    // The frame arrived, but this edge in it changed nothing, so Windows will never report it.
    bool Withdraw(uint8_t code, bool down, uint32_t seq) noexcept;

    struct Arrival {
        uint64_t tsc{0};      // last report of this change; 0 while one is on its way, 1 if never reported
        uint64_t usualTsc{0}; // how long a report normally takes
        uint64_t lateTsc{0};  // longer than this is out of the ordinary; 0 until anything was measured
    };
    [[nodiscard]] Arrival ArrivalOf(uint8_t code, bool down) noexcept;
    // Edges still unconfirmed after `maxAgeTsc` are counted as lost, or forgotten if Windows has never
    // reported anything from this device (then nothing is listening, which says nothing about loss).
    void Expire(uint64_t nowTsc, uint64_t maxAgeTsc) noexcept;

    [[nodiscard]] uint32_t Outstanding() const noexcept { return outstanding_.load(std::memory_order_acquire); }
    [[nodiscard]] bool     Heard() const noexcept { return heard_.load(std::memory_order_acquire); }
    [[nodiscard]] uint64_t Confirmable() const noexcept { return confirmable_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t Confirmed() const noexcept { return confirmed_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t Lost() const noexcept { return lost_.load(std::memory_order_relaxed); }

    // True while edges are waiting and Windows has reported nothing for `quietTsc`.
    [[nodiscard]] bool Silent(uint64_t nowTsc, uint64_t quietTsc) const noexcept;

    [[nodiscard]] static bool RunEdgeLedgerSelfTest() noexcept;

private:
    struct Entry {
        uint64_t tsc{0};
        uint32_t seq{0};
        uint8_t  code{0};
        bool     down{false};
        bool     open{false};
    };

    class Guard {
    public:
        explicit Guard(std::atomic_flag& f) noexcept : flag_(f) {
            while (flag_.test_and_set(std::memory_order_acquire)) _mm_pause();
        }
        ~Guard() noexcept { flag_.clear(std::memory_order_release); }
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
    private:
        std::atomic_flag& flag_;
    };

    void CloseLocked(Entry& e) noexcept;
    void LoseLocked(Entry& e, bool mayStillArrive) noexcept;
    void GiveUpLocked(Entry& e) noexcept;
    void TrimLocked() noexcept;
    void MeasureLocked(uint64_t delayTsc) noexcept;

    alignas(64) std::atomic_flag guard_ = ATOMIC_FLAG_INIT;
    uint64_t repeatFloorTsc_{0};
    uint64_t usualTsc_{0};  // running mean of the report delay, and of its deviation
    uint64_t spreadTsc_{0};
    bool     deaf_{false}; // gave up on an edge and has heard nothing since
    uint32_t head_{0};
    uint32_t tail_{0};
    std::array<Entry, kCapacity> ring_{};
    std::array<uint16_t, 512>    late_{};  // [code * 2 + down]: expired edges that may still turn up
    std::array<bool, 256>        osDown_{};

    alignas(64) std::atomic<uint32_t> outstanding_{0};
    std::atomic<bool>     heard_{false};
    std::array<uint64_t, 512> arrivedTsc_{}; // by code * 2 + down
    std::atomic<uint64_t> quietSinceTsc_{0}; // last report from Windows, or the first edge after an empty ledger
    std::atomic<uint64_t> confirmable_{0};
    std::atomic<uint64_t> confirmed_{0};
    std::atomic<uint64_t> lost_{0};
};

} // namespace mask::hid
