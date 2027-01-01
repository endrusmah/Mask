#pragma once

#include "core/core_contracts.hpp"

#include <windows.h>
#include <intrin.h>

#include <atomic>
#include <cstdint>
#include <cstddef>
#include <array>
#include <limits>

namespace mask::timing {

/**
 * @brief Deterministic Sub-Microsecond Timing Engine.
 * Calibrates hardware invariant TSC against QPC, manages a persistent high-resolution kernel waitable timer,
 * boosts thread scheduling priority via MMCSS ("Pro Audio"), and provides hybrid sleep + _mm_pause() spin-waiting.
 */
class alignas(mask::core::kCacheLineSize) TimingEngine {
public:
    TimingEngine() noexcept;
    ~TimingEngine() noexcept;

    TimingEngine(const TimingEngine&) = delete;
    TimingEngine& operator=(const TimingEngine&) = delete;

    /**
     * @brief Reads the hardware Time Stamp Counter (__rdtsc)
     * and compiler read/write barriers so /O2 cannot hoist reads across kernel waits.
     */
    [[nodiscard]] static __forceinline uint64_t ReadTsc() noexcept {
        _ReadWriteBarrier();
        const uint64_t tsc = __rdtsc(); // not serializing: a few ns of reordering is far below every deadline
        _ReadWriteBarrier();
        return tsc;
    }

    /**
     * @brief The TSC frequency, measured against QueryPerformanceCounter over 5 ms by the first caller and then
     * shared, so every part of the engine converts time the same way. The first call spins: never make it
     * from a real-time thread (constructing any TimingEngine does it).
     */
    [[nodiscard]] static uint64_t SharedTscFrequencyHz() noexcept;
    /// False only on very old CPUs, whose TSC changes speed with the core; timing is then approximate.
    [[nodiscard]] static bool HasInvariantTsc() noexcept;

    /**
     * @brief Computes the Q32.32 multipliers for integer conversions from the shared frequency.
     */
    void CalibrateTscFrequency() noexcept;

    /**
     * @brief Sets the hybrid sleep-to-spin pacing policy at runtime.
     *  - 0 = Auto         (adaptive EMA: minSpinLead = 150us, maxSpinLead = 2.0ms)
     *  - 1 = MaxPrecision (minSpinLead = 600us, maxSpinLead = 2.5ms, spinLead >= 600us)
     *  - 2 = Eco          (minSpinLead = 60us,  maxSpinLead = 800us)
     */
    void SetSpinPolicy(uint32_t policy) noexcept;

    [[nodiscard]] uint32_t GetSpinPolicy() const noexcept {
        return spinPolicy_;
    }

    /**
     * @brief Boosts the calling thread to MMCSS "Pro Audio" and THREAD_PRIORITY_TIME_CRITICAL,
     * disabling dynamic priority decay and Windows 11 EcoQoS power throttling.
     */
    [[nodiscard]] static HANDLE BoostThreadToProAudio() noexcept;
    static void RevertThreadProAudio(HANDLE mmcssHandle) noexcept;

    /**
     * @brief Opts the calling thread out of Windows' power saving (EcoQoS), which may otherwise slow the threads
     * of an app whose window is minimized or covered, as Mask's is during a game. Costs nothing while idle.
     */
    static void KeepCurrentThreadFullSpeed() noexcept;

    bool BoostCurrentThreadRealtimePriority() noexcept;
    void RevertThreadRealtimePriority() noexcept;

    [[nodiscard]] __forceinline uint64_t NanosecondsToTsc(uint64_t nanoseconds) const noexcept {
        return MulShiftQ32(nanoseconds, nsToTscFixedQ32_);
    }

    [[nodiscard]] __forceinline uint64_t MicrosecondsToTsc(uint64_t microseconds) const noexcept {
        return NanosecondsToTsc(microseconds * 1'000ULL);
    }

    [[nodiscard]] uint64_t MillisecondsToTsc(double milliseconds) const noexcept;

    [[nodiscard]] __forceinline uint64_t TscToNanoseconds(uint64_t tscCycles) const noexcept {
        return MulShiftQ32(tscCycles, tscToNsFixedQ32_);
    }

    [[nodiscard]] __forceinline double TscToMicroseconds(uint64_t tscCycles) const noexcept {
        return static_cast<double>(TscToNanoseconds(tscCycles)) / 1000.0;
    }

    [[nodiscard]] __forceinline double TscToMilliseconds(uint64_t tscCycles) const noexcept {
        return static_cast<double>(TscToNanoseconds(tscCycles)) / 1'000'000.0;
    }

    [[nodiscard]] __forceinline uint64_t GetTscFrequencyHz() const noexcept {
        return tscFrequencyHz_;
    }

    /**
     * @brief Hybrid Wait-Free Pacing until targetTsc.
     */
    uint64_t WaitUntilTsc(uint64_t targetTsc) noexcept;

    /**
     * @brief Event-aware hybrid wait used by the engine loop.
     * @return true if targetTsc was reached, false if woken early (caller should re-run its loop).
     */
    bool WaitUntilTscOrEvent(
        uint64_t targetTsc,
        HANDLE wakeEvent,
        uint64_t maxSliceNs = 25'000'000ULL,
        const std::atomic<uint32_t>* wakeSeq = nullptr,
        uint32_t expectedWakeSeq = 0U
    ) noexcept;

    /**
     * @brief Thread-safe interruptible hybrid wait using a caller-owned waitable timer.
     * @return true ONLY if targetTsc was reached cleanly with cancelSeq unchanged; false if aborted/woken/sliced.
     */
    [[nodiscard]] bool WaitUntilTscOrCancel(
        uint64_t targetTsc,
        HANDLE localWaitTimer,
        HANDLE wakeEvent,
        const std::atomic<uint32_t>* cancelSeq,
        uint32_t expectedSeq,
        uint64_t maxSliceNs = 25'000'000ULL
    ) noexcept;

    /**
     * @brief Records a dispatch jitter sample (actualTsc - targetTsc) into a fixed 256-sample ring buffer
     * and 4-bucket latency histogram (<100ns, 100-500ns, 500-2000ns, >=2000ns) without heap allocations.
     */
    void RecordJitterSampleTsc(uint64_t targetTsc, uint64_t actualTsc) noexcept;

    void GetJitterHistogram(uint32_t outBuckets[4]) const noexcept;
    void ComputeJitterPercentiles(uint64_t& outP50Ns, uint64_t& outP99Ns, uint64_t& outMaxNs) const noexcept;

private:
    [[nodiscard]] static __forceinline uint64_t MulShiftQ32(uint64_t value, uint64_t fixedQ32) noexcept {
        uint64_t high = 0;
        uint64_t low  = _umul128(value, fixedQ32, &high);
        low += 0x8000'0000ULL;
        if (low < 0x8000'0000ULL) {
            ++high;
        }
        if ((high >> 32) != 0ULL) [[unlikely]] {
            return (std::numeric_limits<uint64_t>::max)();
        }
        return (high << 32) | (low >> 32);
    }

    // Eases off the core between looks at the clock, except in the last stretch, where a pause (about 20 ns)
    // would be most of the error.
    __forceinline void RelaxUntil(uint64_t targetTsc, uint64_t nowTsc) const noexcept {
        if (targetTsc - nowTsc > finalStretchTsc_) {
            _mm_pause();
        }
    }

    [[nodiscard]] static uint64_t ComputeFixedQ32Ratio(uint64_t numerator, uint64_t denominator, uint64_t fallback) noexcept;
    void UpdateSpinLead(uint64_t lateTsc) noexcept;

    HANDLE   waitableTimer_{nullptr};
    bool     raisedTimerPeriod_{false};
    bool     spinPolicyApplied_{false};
    uint32_t spinPolicy_{0};
    uint64_t minSpinLeadTsc_{450'000ULL};
    // Set by the engine thread, read by every thread that waits.
    std::atomic<uint64_t> maxSpinLeadTsc_{6'000'000ULL};
    std::atomic<uint64_t> leadMarginTsc_{300'000ULL};
    uint64_t finalStretchTsc_{600ULL};
    uint64_t quietStretchTsc_{9'000ULL};
    uint64_t minSleepTsc_{300'000ULL};
    uint64_t lateEmaTsc_{1'200'000ULL};
    HANDLE   mmcssHandle_{nullptr};
    uint64_t tscFrequencyHz_{3'000'000'000ULL};
    uint64_t nsToTscFixedQ32_{3ULL << 32};
    uint64_t tscToNsFixedQ32_{1'431'655'765ULL};
    uint64_t sleepThresholdTsc_{4'500'000ULL};
    uint64_t spinLeadTimeTsc_{3'000'000ULL};

    // Pre-allocated jitter telemetry ring buffer (256 samples) and 4-bucket histogram
    std::array<uint64_t, 256> jitterRing_{};
    std::array<uint32_t, 4>   jitterHistogram_{};
    size_t   jitterWriteIdx_{0};
    uint64_t maxJitterNs_{0};
};

} // namespace mask::timing
