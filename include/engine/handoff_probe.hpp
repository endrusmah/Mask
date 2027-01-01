#pragma once

// Tools shared by the handoff self-tests: a stand-in for the driver and Windows that records every edge it is
// given, and ways to stop one of Mask's threads at a bad moment. Test code only.

#include "core/handoff_test_hook.hpp"
#include "engine/parallel_output_hub.hpp"
#include "engine/parallel_rule_scheduler.hpp"
#include "hid/native_hid_transport.hpp"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

namespace mask::core {

struct HandoffProbe {
    using Hub = mask::hid::ParallelOutputHub;
    using Scheduler = mask::runtime::ParallelRuleScheduler;

    static auto& Slot(size_t i) noexcept { return mask::hid::NativeHidTransport::Instance().slots_[i]; }
    static HANDLE WorkerThread(Scheduler& s, size_t i) noexcept { return s.workers_[i].thread.native_handle(); }
    static bool WorkerHolds(const Scheduler& s, size_t i) noexcept { return s.workers_[i].atRest.load() != Scheduler::AtRest::No; }
    static HANDLE LaneThread(Hub& h, size_t i) noexcept {
        std::thread* const all[4]{&h.mouseThread_, &h.keyboardThread_, &h.winKeyThread_, &h.gamepadThread_};
        return all[i & 3U]->native_handle();
    }
    // Fills the lane of keys sent through Windows with items marked as simulated, and keeps its thread from
    // taking them, so nothing can reach a real app.
    static bool BlockWindowsLane(Hub& h) noexcept {
        while (h.winKeyLane_.draining.test_and_set(std::memory_order_acquire)) Sleep(0U);
        OutputBatchItem item = OutputBatchItem::MakeKeyboard(0U, nullptr, 0U, 0ULL, 0ULL, -1, 0U, true);
        while (h.winKeyLane_.fifo.has_room(mask::hid::kHubReleaseReserve)) {
            if (!h.winKeyLane_.fifo.try_push(item)) return false;
            h.winKeyLane_.enqueuedCount.fetch_add(1U);
        }
        return true;
    }
    static void UnblockWindowsLane(Hub& h) noexcept {
        h.winKeyLane_.draining.clear(std::memory_order_release);
        (void)SetEvent(h.winKeyWakeEvent_);
    }
};

} // namespace mask::core

namespace mask::runtime {

// One of Mask's threads, held wherever it happens to be. Between freezing and thawing, call nothing that
// takes a process-wide lock (no allocation, no printing): the frozen thread may hold it.
class FrozenThread {
public:
    explicit FrozenThread(HANDLE thread) noexcept : thread_(thread) {
        frozen_ = SuspendThread(thread_) != static_cast<DWORD>(-1);
        CONTEXT c{};
        c.ContextFlags = CONTEXT_CONTROL;
        if (frozen_) (void)GetThreadContext(thread_, &c); // returns only once the thread has really stopped
    }
    ~FrozenThread() { Thaw(); }
    FrozenThread(const FrozenThread&) = delete;
    FrozenThread& operator=(const FrozenThread&) = delete;
    void Thaw() noexcept {
        if (std::exchange(frozen_, false)) (void)ResumeThread(thread_);
    }

private:
    HANDLE thread_{nullptr};
    bool   frozen_{false};
};

// Takes every mouse and keyboard report as the driver would, acknowledges it, and reports each edge back as
// Windows would. The transport paces itself as on the real device, so nothing is overwritten unseen.
class HandoffDevice {
public:
    static constexpr uint16_t kKeyBase = 0x100U; // keys are kKeyBase + HID usage, mouse buttons 0..4
    struct Edge {
        uint64_t tsc{0ULL};
        uint16_t code{0U};
        bool     down{false};
    };

    HandoffDevice() : edges_(kCapacity) {}
    ~HandoffDevice() { Stop(); }
    HandoffDevice(const HandoffDevice&) = delete;
    HandoffDevice& operator=(const HandoffDevice&) = delete;

    [[nodiscard]] bool Start();
    void Stop();
    void Forget() noexcept { count_.store(0U); wheel_.store(0); } // only while nothing is being sent

    [[nodiscard]] size_t Count() const noexcept { return count_.load(std::memory_order_acquire); }
    [[nodiscard]] Edge At(size_t i) const noexcept { return edges_[i]; }
    [[nodiscard]] int32_t Wheel() const noexcept { return wheel_.load(); }
    [[nodiscard]] uint32_t Edges(uint16_t code, bool down) const noexcept;
    [[nodiscard]] bool AllUp() const noexcept;
    [[nodiscard]] bool WaitForCount(size_t count, uint32_t timeoutMs) const noexcept;
    [[nodiscard]] static uint16_t CodeOf(uint16_t vk) noexcept;

private:
    static constexpr size_t kCapacity = 1U << 18U;
    void Main() noexcept;

    std::vector<Edge>     edges_;
    std::atomic<size_t>   count_{0U};
    std::atomic<int32_t>  wheel_{0};
    std::atomic<bool>     stop_{false};
    std::thread           thread_{};
};

// Random pauses in the threads given, for as long as it exists; with MASK_HANDOFF_HOOKS also at every
// handoff point.
class HandoffChaos {
public:
    explicit HandoffChaos(std::vector<HANDLE> threads);
    ~HandoffChaos();
    HandoffChaos(const HandoffChaos&) = delete;
    HandoffChaos& operator=(const HandoffChaos&) = delete;

private:
    std::vector<HANDLE> threads_;
    std::atomic<bool>   stop_{false};
    std::thread         thread_{};
};

// Busy wait, to the microsecond.
void HandoffSpinUs(uint32_t us) noexcept;
[[nodiscard]] double HandoffUsSince(uint64_t tsc) noexcept;

// Scheduler and output hub alone; the borrowed engine pass is tested in app_handoff_selftest.cpp.
[[nodiscard]] bool RunHandoffSelfTest();

} // namespace mask::runtime
