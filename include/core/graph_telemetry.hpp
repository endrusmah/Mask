#pragma once

// Lock-free execution telemetry written by the real-time engine and read by the UI to drive
// node header flashes and white signal pulses along wires.
//
// Writers (engine threads) do one relaxed store per executed compiled action. Readers (UI thread)
// poll at frame rate. Slots are assigned by the graph compiler: every graph node that compiles to
// at least one runtime instruction owns one slot (see GraphCompileResult::nodeTelemetrySlot).
// Slot 0 is reserved as "no slot" so a zero-initialized compiled action never stamps anything real.

#include <array>
#include <atomic>
#include <cstdint>

namespace mask::core {

inline constexpr uint32_t kGraphTelemetrySlots = 1024U;
inline constexpr uint16_t kNoTelemetrySlot     = 0U;

struct alignas(128) GraphTelemetry {
    /// TSC timestamp of the most recent execution of each slot (0 = never executed).
    std::array<std::atomic<uint64_t>, kGraphTelemetrySlots> lastExecTsc{};
    /// Monotonic execution counter per slot (wraps; the UI only compares for change).
    std::array<std::atomic<uint32_t>, kGraphTelemetrySlots> execCount{};
    /// Total trigger activations since engine start (drives "TRIGGERS ACTIVATED").
    alignas(128) std::atomic<uint64_t> triggerActivations{0ULL};
    /// Number of currently running flow instances (drives "RUN STATE: EXECUTING").
    std::atomic<uint32_t> activeInstances{0U};

    void Stamp(uint16_t slot, uint64_t tsc) noexcept {
        if (slot == kNoTelemetrySlot || slot >= kGraphTelemetrySlots) {
            return;
        }
        lastExecTsc[slot].store(tsc, std::memory_order_relaxed);
        execCount[slot].fetch_add(1U, std::memory_order_relaxed);
    }

    void Reset() noexcept {
        for (auto& v : lastExecTsc) { v.store(0ULL, std::memory_order_relaxed); }
        for (auto& v : execCount) { v.store(0U, std::memory_order_relaxed); }
        triggerActivations.store(0ULL, std::memory_order_relaxed);
        activeInstances.store(0U, std::memory_order_relaxed);
    }
};

} // namespace mask::core
