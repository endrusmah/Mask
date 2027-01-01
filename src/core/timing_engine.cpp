#include "core/timing_engine.hpp"

#include <avrt.h>
#include <mmsystem.h>

#include <algorithm>
#include <cmath>

namespace mask::timing {

TimingEngine::TimingEngine() noexcept {
    // Allocate persistent High-Resolution Waitable Timer ONCE at construction
    waitableTimer_ = CreateWaitableTimerExW(
        nullptr,
        nullptr,
        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
        TIMER_ALL_ACCESS
    );

    // Fallback to standard synchronization timer if running on an older Windows build without high-res flag
    if (waitableTimer_ == nullptr) {
        waitableTimer_ = CreateWaitableTimerExW(
            nullptr,
            nullptr,
            0,
            TIMER_ALL_ACCESS
        );
        // Only the legacy timer needs the global 1 ms tick; the high-resolution timer does not,
        // so we avoid raising the system-wide timer frequency (saves power on every core).
        timeBeginPeriod(1);
        raisedTimerPeriod_ = true;
    }

    CalibrateTscFrequency();
}

TimingEngine::~TimingEngine() noexcept {
    RevertThreadRealtimePriority();
    if (waitableTimer_ != nullptr) {
        CloseHandle(waitableTimer_);
        waitableTimer_ = nullptr;
    }
    if (raisedTimerPeriod_) {
        timeEndPeriod(1);
    }
}

namespace {

struct ClockPair {
    uint64_t tsc{0ULL};
    uint64_t qpc{0ULL};
};

[[nodiscard]] uint64_t NowQpc() noexcept {
    LARGE_INTEGER now{};
    (void)QueryPerformanceCounter(&now);
    return static_cast<uint64_t>(now.QuadPart);
}

// Both clocks at one moment. The performance counter only moves every 100 ns, so it is read as it steps,
// and the try with the closest reads around the step wins: an interrupt in between spoils only that try.
[[nodiscard]] ClockPair ReadClockPair() noexcept {
    ClockPair best{};
    uint64_t bestGap = (std::numeric_limits<uint64_t>::max)();
    for (int i = 0; i < 16; ++i) {
        const uint64_t was = NowQpc();
        uint64_t before = 0ULL;
        uint64_t qpc = 0ULL;
        uint64_t after = 0ULL;
        do {
            before = TimingEngine::ReadTsc();
            qpc = NowQpc();
            after = TimingEngine::ReadTsc();
        } while (qpc == was);
        if (after - before < bestGap) {
            bestGap = after - before;
            best = ClockPair{before + (bestGap >> 1), qpc};
        }
    }
    return best;
}

[[nodiscard]] uint64_t MeasureTscFrequencyHz() noexcept {
    constexpr uint64_t kFallbackTscHz = 3'000'000'000ULL;
    LARGE_INTEGER freq{};
    (void)QueryPerformanceFrequency(&freq);
    const uint64_t qpcHz = freq.QuadPart > 0 ? static_cast<uint64_t>(freq.QuadPart) : 10'000'000ULL;
    // A clock that changes speed with the core needs a longer look to come near its average.
    const uint64_t span = TimingEngine::HasInvariantTsc() ? qpcHz / 200ULL : qpcHz / 20ULL;

    const ClockPair first = ReadClockPair();
    while (NowQpc() - first.qpc < span) {
        _mm_pause();
    }
    const ClockPair last = ReadClockPair();

    const uint64_t qpcDelta = last.qpc - first.qpc;
    uint64_t high = 0ULL;
    const uint64_t low = _umul128(last.tsc - first.tsc, qpcHz, &high);
    if (qpcDelta == 0ULL || high >= qpcDelta) {
        return kFallbackTscHz;
    }
    uint64_t rem = 0ULL;
    const uint64_t hz = _udiv128(high, low, qpcDelta, &rem);
    return hz != 0ULL ? hz : kFallbackTscHz;
}

} // namespace

bool TimingEngine::HasInvariantTsc() noexcept {
    int info[4]{};
    __cpuid(info, static_cast<int>(0x8000'0000U));
    if (static_cast<uint32_t>(info[0]) < 0x8000'0007U) {
        return false;
    }
    __cpuid(info, static_cast<int>(0x8000'0007U));
    return (info[3] & (1 << 8)) != 0;
}

uint64_t TimingEngine::SharedTscFrequencyHz() noexcept {
    static const uint64_t hz = MeasureTscFrequencyHz();
    return hz;
}

void TimingEngine::CalibrateTscFrequency() noexcept {
    tscFrequencyHz_ = SharedTscFrequencyHz();

    constexpr uint64_t kNsPerSec = 1'000'000'000ULL;
    nsToTscFixedQ32_ = ComputeFixedQ32Ratio(tscFrequencyHz_, kNsPerSec, 3ULL << 32);
    tscToNsFixedQ32_ = ComputeFixedQ32Ratio(kNsPerSec, tscFrequencyHz_, 1'431'655'765ULL);

    // Precompute threshold constants in TSC cycles
    sleepThresholdTsc_  = NanosecondsToTsc(1'500'000ULL); // 1.5 ms
    spinLeadTimeTsc_    = NanosecondsToTsc(1'000'000ULL); // 1.0 ms (adapts downward at runtime)
    finalStretchTsc_    = NanosecondsToTsc(200ULL);
    quietStretchTsc_    = NanosecondsToTsc(3'000ULL);
    minSleepTsc_        = NanosecondsToTsc(100'000ULL);   // don't bother sleeping for < 100 us
    lateEmaTsc_         = NanosecondsToTsc(400'000ULL);
    spinPolicyApplied_  = false;
    SetSpinPolicy(spinPolicy_);
}

void TimingEngine::SetSpinPolicy(uint32_t policy) noexcept {
    const uint32_t clamped = (policy <= 2U) ? policy : 0U;
    if (spinPolicyApplied_ && clamped == spinPolicy_) {
        return;
    }
    spinPolicy_ = clamped;
    spinPolicyApplied_ = true;
    // Other threads read the lead while they wait; the limits belong to the engine thread.
    std::atomic_ref<uint64_t> sharedLead(spinLeadTimeTsc_);
    const uint64_t lead = sharedLead.load(std::memory_order_relaxed);

    switch (clamped) {
        case 1U: // MaxPrecision
            minSpinLeadTsc_ = NanosecondsToTsc(600'000ULL);   // 600 us
            maxSpinLeadTsc_ = NanosecondsToTsc(2'500'000ULL); // 2.5 ms
            leadMarginTsc_  = NanosecondsToTsc(200'000ULL);   // 200 us safety margin
            break;

        case 2U: // Eco
            minSpinLeadTsc_ = NanosecondsToTsc(60'000ULL);    // 60 us
            maxSpinLeadTsc_ = NanosecondsToTsc(800'000ULL);   // 800 us
            leadMarginTsc_  = NanosecondsToTsc(50'000ULL);    // 50 us safety margin
            break;

        case 0U: // Auto
        default:
            minSpinLeadTsc_ = NanosecondsToTsc(150'000ULL);   // 150 us
            maxSpinLeadTsc_ = NanosecondsToTsc(2'000'000ULL); // 2.0 ms
            leadMarginTsc_  = NanosecondsToTsc(100'000ULL);   // 100 us safety margin
            break;
    }
    sharedLead.store(std::clamp<uint64_t>(lead, minSpinLeadTsc_, maxSpinLeadTsc_.load(std::memory_order_relaxed)), std::memory_order_relaxed);
}

HANDLE TimingEngine::BoostThreadToProAudio() noexcept {
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
    if (mmcss != nullptr) {
        AvSetMmThreadPriority(mmcss, AVRT_PRIORITY_CRITICAL);
    }

    const HANDLE currentThread = GetCurrentThread();
    (void)SetThreadPriority(currentThread, THREAD_PRIORITY_TIME_CRITICAL);
    SetThreadPriorityBoost(currentThread, FALSE); // Enable priority boost

    KeepCurrentThreadFullSpeed();
    return mmcss;
}

void TimingEngine::KeepCurrentThreadFullSpeed() noexcept {
    THREAD_POWER_THROTTLING_STATE powerState{};
    powerState.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    powerState.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    powerState.StateMask = 0;
    (void)SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &powerState, sizeof(powerState));
}

void TimingEngine::RevertThreadProAudio(HANDLE mmcssHandle) noexcept {
    if (mmcssHandle != nullptr) {
        AvRevertMmThreadCharacteristics(mmcssHandle);
    }
}

bool TimingEngine::BoostCurrentThreadRealtimePriority() noexcept {
    RevertThreadRealtimePriority();
    mmcssHandle_ = BoostThreadToProAudio();
    return (GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_TIME_CRITICAL);
}

void TimingEngine::RevertThreadRealtimePriority() noexcept {
    if (mmcssHandle_ != nullptr) {
        RevertThreadProAudio(mmcssHandle_);
        mmcssHandle_ = nullptr;
    }
}

uint64_t TimingEngine::WaitUntilTsc(uint64_t targetTsc) noexcept {
    uint64_t nowTsc = ReadTsc();
    if (nowTsc >= targetTsc) {
        return nowTsc;
    }

    const uint64_t remainingTsc = targetTsc - nowTsc;
    const uint64_t lead = std::atomic_ref<const uint64_t>(spinLeadTimeTsc_).load(std::memory_order_relaxed);

    // Phase A: Kernel High-Resolution Sleep if remaining > 1.5ms
    if (remainingTsc > sleepThresholdTsc_ && remainingTsc > lead && waitableTimer_ != nullptr) {
        const uint64_t sleepTsc = remainingTsc - lead;
        const uint64_t sleepNs  = TscToNanoseconds(sleepTsc);
        // SetWaitableTimer uses negative 100-nanosecond relative intervals
        const uint64_t sleep100Ns = (std::min<uint64_t>)(
            sleepNs / 100ULL,
            static_cast<uint64_t>((std::numeric_limits<LONGLONG>::max)())
        );
        const LONGLONG dueTime100Ns = -static_cast<LONGLONG>(sleep100Ns);
        if (dueTime100Ns < 0) {
            LARGE_INTEGER liDueTime{};
            liDueTime.QuadPart = dueTime100Ns;
            if (SetWaitableTimer(waitableTimer_, &liDueTime, 0, nullptr, nullptr, FALSE)) {
                // A little longer than the sleep itself, so a long wait never spins out what the timer had left.
                const uint64_t limitMs = sleepNs / 1'000'000ULL + 50ULL;
                WaitForSingleObject(waitableTimer_, static_cast<DWORD>((std::min<uint64_t>)(limitMs, 0x7FFF'FFFFULL)));
            }
        }
    }

    // Phase B: Sub-millisecond deterministic spin-wait with _mm_pause()
    nowTsc = ReadTsc();
    while (nowTsc < targetTsc) {
        RelaxUntil(targetTsc, nowTsc);
        nowTsc = ReadTsc();
    }

    return nowTsc;
}

bool TimingEngine::WaitUntilTscOrEvent(
    uint64_t targetTsc,
    HANDLE wakeEvent,
    uint64_t maxSliceNs,
    const std::atomic<uint32_t>* wakeSeq,
    uint32_t expectedWakeSeq
) noexcept {
    if (wakeSeq != nullptr && wakeSeq->load(std::memory_order_acquire) != expectedWakeSeq) {
        return false;
    }

    uint64_t nowTsc = ReadTsc();
    if (nowTsc >= targetTsc) {
        return true;
    }

    const uint64_t remainingTsc = targetTsc - nowTsc;
    const uint64_t lead = std::atomic_ref<const uint64_t>(spinLeadTimeTsc_).load(std::memory_order_relaxed);

    if (remainingTsc > lead + minSleepTsc_ && waitableTimer_ != nullptr) {
        const uint64_t wantSleepTsc = remainingTsc - lead;
        const uint64_t capTsc = NanosecondsToTsc(maxSliceNs);
        const bool capped = wantSleepTsc > capTsc;
        const uint64_t sleepTsc = capped ? capTsc : wantSleepTsc;

        const uint64_t sleep100Ns = std::clamp<uint64_t>(
            TscToNanoseconds(sleepTsc) / 100ULL,
            1ULL,
            static_cast<uint64_t>((std::numeric_limits<LONGLONG>::max)())
        );
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>(sleep100Ns);
        if (SetWaitableTimer(waitableTimer_, &due, 0, nullptr, nullptr, FALSE)) {
            const HANDLE handles[2] = { waitableTimer_, wakeEvent };
            const DWORD count = (wakeEvent != nullptr) ? 2U : 1U;
            const DWORD res = WaitForMultipleObjects(count, handles, FALSE, 100);
            if (res == WAIT_OBJECT_0 + 1) {
                CancelWaitableTimer(waitableTimer_);
                return false; // woken by new work
            }
            if (res != WAIT_OBJECT_0) {
                CancelWaitableTimer(waitableTimer_);
                return false;
            }
            const uint64_t afterTsc = ReadTsc();
            const uint64_t expected = nowTsc + sleepTsc;
            UpdateSpinLead(afterTsc > expected ? afterTsc - expected : 0ULL);
            if (wakeSeq != nullptr && wakeSeq->load(std::memory_order_acquire) != expectedWakeSeq) {
                return false;
            }
            if (capped) {
                return false; // bounded slice elapsed; let caller heartbeat & re-evaluate
            }
        }
    } else if (wakeEvent != nullptr && WaitForSingleObject(wakeEvent, 0) == WAIT_OBJECT_0) {
        return false;
    }

    nowTsc = ReadTsc();
    while (nowTsc < targetTsc) {
        if (wakeSeq != nullptr && wakeSeq->load(std::memory_order_acquire) != expectedWakeSeq) {
            return false;
        }
        RelaxUntil(targetTsc, nowTsc);
        nowTsc = ReadTsc();
    }
    if (wakeSeq != nullptr && wakeSeq->load(std::memory_order_acquire) != expectedWakeSeq) {
        return false;
    }
    return true;
}

bool TimingEngine::WaitUntilTscOrCancel(
    uint64_t targetTsc,
    HANDLE localWaitTimer,
    HANDLE wakeEvent,
    const std::atomic<uint32_t>* cancelSeq,
    uint32_t expectedSeq,
    uint64_t maxSliceNs
) noexcept {
    if (cancelSeq != nullptr && cancelSeq->load(std::memory_order_acquire) != expectedSeq) {
        return false;
    }

    uint64_t nowTsc = ReadTsc();
    if (nowTsc >= targetTsc) {
        return true;
    }

    const uint64_t remainingTsc = targetTsc - nowTsc;
    const uint64_t lead = std::atomic_ref<const uint64_t>(spinLeadTimeTsc_).load(std::memory_order_relaxed);

    if (remainingTsc > lead + minSleepTsc_ && localWaitTimer != nullptr) {
        const uint64_t wantSleepTsc = remainingTsc - lead;
        const uint64_t capTsc = NanosecondsToTsc(maxSliceNs);
        const bool capped = wantSleepTsc > capTsc;
        const uint64_t sleepTsc = capped ? capTsc : wantSleepTsc;

        const uint64_t sleep100Ns = std::clamp<uint64_t>(
            TscToNanoseconds(sleepTsc) / 100ULL,
            1ULL,
            static_cast<uint64_t>((std::numeric_limits<LONGLONG>::max)())
        );
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>(sleep100Ns);
        if (SetWaitableTimer(localWaitTimer, &due, 0, nullptr, nullptr, FALSE)) {
            const HANDLE handles[2] = { localWaitTimer, wakeEvent };
            const DWORD count = (wakeEvent != nullptr) ? 2U : 1U;
            const DWORD res = WaitForMultipleObjects(count, handles, FALSE, 100);
            if (res != WAIT_OBJECT_0) {
                CancelWaitableTimer(localWaitTimer);
                return false;
            }
            if (cancelSeq != nullptr && cancelSeq->load(std::memory_order_acquire) != expectedSeq) {
                return false;
            }
            if (capped) {
                return false;
            }
            // Slept past the target: wake earlier from now on. Only the engine thread lowers the lead again.
            const uint64_t afterTsc = ReadTsc();
            if (afterTsc > targetTsc) {
                const uint64_t needed = (std::min<uint64_t>)(
                    lead + (afterTsc - targetTsc) + leadMarginTsc_.load(std::memory_order_relaxed),
                    maxSpinLeadTsc_.load(std::memory_order_relaxed));
                std::atomic_ref<uint64_t> sharedLead(spinLeadTimeTsc_);
                if (sharedLead.load(std::memory_order_relaxed) < needed) sharedLead.store(needed, std::memory_order_relaxed);
            }
        }
    } else if (wakeEvent != nullptr && WaitForSingleObject(wakeEvent, 0) == WAIT_OBJECT_0) {
        return false;
    }

    uint32_t spinIter = 0U;
    nowTsc = ReadTsc();
    while (nowTsc < targetTsc) {
        if (cancelSeq != nullptr && cancelSeq->load(std::memory_order_acquire) != expectedSeq) {
            return false;
        }
        // The check is a system call of a few hundred nanoseconds: never start one that could end past the target.
        if (wakeEvent != nullptr && targetTsc - nowTsc > quietStretchTsc_ &&
            (cancelSeq == nullptr || (spinIter & 0xFFU) == 0U)) {
            if (WaitForSingleObject(wakeEvent, 0) == WAIT_OBJECT_0) {
                return false;
            }
        }
        ++spinIter;
        RelaxUntil(targetTsc, nowTsc);
        nowTsc = ReadTsc();
    }
    if (cancelSeq != nullptr && cancelSeq->load(std::memory_order_acquire) != expectedSeq) {
        return false;
    }
    return true;
}

void TimingEngine::RecordJitterSampleTsc(uint64_t targetTsc, uint64_t actualTsc) noexcept {
    const uint64_t deltaTsc = (actualTsc > targetTsc) ? (actualTsc - targetTsc) : 0ULL;
    const uint64_t jitterNs = TscToNanoseconds(deltaTsc);

    jitterRing_[jitterWriteIdx_ & 0xFF] = jitterNs;
    ++jitterWriteIdx_;
    if (jitterNs > maxJitterNs_) {
        maxJitterNs_ = jitterNs;
    }

    size_t bucket = 3;
    if (jitterNs < 100ULL) {
        bucket = 0;
    } else if (jitterNs < 500ULL) {
        bucket = 1;
    } else if (jitterNs < 2000ULL) {
        bucket = 2;
    }
    if (jitterHistogram_[bucket] != (std::numeric_limits<uint32_t>::max)()) {
        ++jitterHistogram_[bucket];
    }
}

void TimingEngine::GetJitterHistogram(uint32_t outBuckets[4]) const noexcept {
    if (outBuckets == nullptr) {
        return;
    }
    outBuckets[0] = jitterHistogram_[0];
    outBuckets[1] = jitterHistogram_[1];
    outBuckets[2] = jitterHistogram_[2];
    outBuckets[3] = jitterHistogram_[3];
}

void TimingEngine::ComputeJitterPercentiles(uint64_t& outP50Ns, uint64_t& outP99Ns, uint64_t& outMaxNs) const noexcept {
    const size_t validCount = (std::min<size_t>)(jitterWriteIdx_, 256ULL);
    if (validCount == 0) {
        outP50Ns = 0;
        outP99Ns = 0;
        outMaxNs = 0;
        return;
    }

    std::array<uint64_t, 256> samples{};
    for (size_t i = 0; i < validCount; ++i) {
        samples[i] = jitterRing_[i];
    }

    const size_t idx50 = (validCount * 50) / 100;
    const size_t idx99 = (std::min<size_t>)((validCount * 99) / 100, validCount - 1);

    const auto begin = samples.begin();
    const auto end   = begin + static_cast<std::ptrdiff_t>(validCount);
    const auto it99  = begin + static_cast<std::ptrdiff_t>(idx99);
    std::nth_element(begin, it99, end);
    outP99Ns = samples[idx99];

    if (idx50 < idx99) {
        const auto it50 = begin + static_cast<std::ptrdiff_t>(idx50);
        std::nth_element(begin, it50, it99);
    }
    outP50Ns = samples[idx50];
    outMaxNs = maxJitterNs_;
}

uint64_t TimingEngine::ComputeFixedQ32Ratio(uint64_t numerator, uint64_t denominator, uint64_t fallback) noexcept {
    if (denominator == 0ULL) {
        return fallback;
    }
    uint64_t high = numerator >> 32;
    uint64_t low  = numerator << 32;
    const uint64_t half = denominator >> 1;
    low += half;
    if (low < half) {
        ++high;
    }
    if (high >= denominator) {
        return fallback;
    }
    uint64_t rem = 0;
    return _udiv128(high, low, denominator, &rem);
}

void TimingEngine::UpdateSpinLead(uint64_t lateTsc) noexcept {
    // Exponential moving average (1/8) of timer oversleep; lead = 2x average + margin.
    lateEmaTsc_ = lateEmaTsc_ - (lateEmaTsc_ >> 3) + (lateTsc >> 3);
    const uint64_t nextLead = std::clamp<uint64_t>(lateEmaTsc_ * 2ULL + leadMarginTsc_.load(std::memory_order_relaxed),
        minSpinLeadTsc_, maxSpinLeadTsc_.load(std::memory_order_relaxed));
    std::atomic_ref<uint64_t>(spinLeadTimeTsc_).store(nextLead, std::memory_order_relaxed);
}

uint64_t TimingEngine::MillisecondsToTsc(double milliseconds) const noexcept {
    if (!(milliseconds > 0.0) || !std::isfinite(milliseconds)) {
        return 0ULL;
    }
    const double ns = milliseconds * 1'000'000.0;
    if (ns >= static_cast<double>((std::numeric_limits<uint64_t>::max)() / 2ULL)) {
        return NanosecondsToTsc((std::numeric_limits<uint64_t>::max)() / 2ULL);
    }
    return NanosecondsToTsc(static_cast<uint64_t>(std::llround(ns)));
}

} // namespace mask::timing
