#pragma once

// How the HIDMaestro 2.1.0 driver's worker waits for a frame, for tests: it counts itself as waiting, takes a
// frame handed over without a signal, and otherwise sleeps until the input event. Like the real one it does
// not look at the section again by itself, so a wakeup Mask forgets shows up as a frame that never arrives.

#include "hid/native_hid_transport.hpp"

namespace mask::hid {

class SimulatedDriverGate {
public:
    SimulatedDriverGate(HANDLE inputEvent, HIDMaestroSharedSignal& signal) noexcept
        : stop_(CreateEventW(nullptr, TRUE, FALSE, nullptr)), input_(inputEvent), signal_(signal) {
        signal_.layout = 1;
        std::atomic_ref<uint32_t>(signal_.driverCaps).store(kSignalCapInputWaiters, std::memory_order_release);
    }
    ~SimulatedDriverGate() { if (stop_ != nullptr) CloseHandle(stop_); }
    SimulatedDriverGate(const SimulatedDriverGate&) = delete;
    SimulatedDriverGate& operator=(const SimulatedDriverGate&) = delete;

    // A signal section the transport can own: it unmaps and closes both when the slot closes.
    [[nodiscard]] static HIDMaestroSharedSignal* MapSection(HANDLE& mapping) noexcept {
        mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(HIDMaestroSharedSignal), nullptr);
        if (mapping == nullptr) return nullptr;
        auto* view = static_cast<HIDMaestroSharedSignal*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(HIDMaestroSharedSignal)));
        if (view == nullptr) {
            CloseHandle(mapping);
            mapping = nullptr;
        }
        return view;
    }

    void Stop() noexcept { (void)SetEvent(stop_); }

    // Returns true when the section should be read, false once stopped.
    [[nodiscard]] bool Wait() noexcept {
        std::atomic_ref<int32_t> waiters(signal_.inputWaiters);
        std::atomic_ref<uint32_t> handoff(signal_.inputHandoff);
        for (;;) {
            // Both are full barriers, as the driver's interlocked calls are: Mask stores its frame and then
            // reads the count, the driver raises the count and then takes the handoff, so one sees the other.
            (void)waiters.fetch_add(1, std::memory_order_seq_cst);
            const uint32_t taken = handoff.exchange(0U, std::memory_order_seq_cst);
            const bool pending = taken != 0U && (taken & 1U) == 0U; // odd: Mask had not decided yet and will signal
            if (pending) (void)waiters.fetch_sub(1, std::memory_order_seq_cst);
            const HANDLE handles[2]{stop_, input_};
            const DWORD rc = WaitForMultipleObjects(2U, handles, FALSE, pending ? 0U : 500U);
            if (!pending) (void)waiters.fetch_sub(1, std::memory_order_seq_cst);
            if (rc == WAIT_OBJECT_0 || rc == WAIT_FAILED) return false;
            if (pending) handedOver_.fetch_add(1ULL, std::memory_order_relaxed);
            if (pending || rc == WAIT_OBJECT_0 + 1U) return true;
        }
    }

    [[nodiscard]] uint64_t HandedOver() const noexcept { return handedOver_.load(std::memory_order_relaxed); }

private:
    HANDLE stop_{nullptr};
    HANDLE input_{nullptr};
    HIDMaestroSharedSignal& signal_;
    std::atomic<uint64_t> handedOver_{0};
};

} // namespace mask::hid
