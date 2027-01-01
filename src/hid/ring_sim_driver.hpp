#pragma once

// A simulated virtual-device driver and HID class for the frame queue. Test and bench code only. The
// driver side makes the same calls in the same places as the patch in third_party/hidmaestro_ring does
// in driver.c: one lock, a worker that sleeps on the input event, parked reads, one frame per read.

#include "../../third_party/hidmaestro_ring/hm_ring_reader.h"
#include "hid/native_hid_transport.hpp"

#include <windows.h>
#include <atomic>
#include <functional>
#include <thread>

namespace mask::hid {

class RingSimDriver {
public:
    struct Hooks {
        // HID class has this report. Called in delivery order, under the driver's lock.
        std::function<void(const uint8_t* payload, uint32_t size, uint32_t frameSeq)> report;
        // The last report is confirmed: goes to the acknowledgement section.
        std::function<void(uint32_t frameSeq)> acknowledge;
        // Before HID class asks for its nth report (from 1): a slow or stalled reader waits in here.
        std::function<void(uint64_t n)> beforeRead;
    };

    // `oneFrame`: the section used before a ring is joined and between two sessions, or null.
    RingSimDriver(HmRingShared* ring, HANDLE inputEvent, Hooks hooks, uint32_t reads = 2U, HIDMaestroSharedInput* oneFrame = nullptr)
        : ring_(ring), event_(inputEvent), hooks_(std::move(hooks)), reads_(reads), oneFrame_(oneFrame) {}
    ~RingSimDriver() { Stop(true); }
    RingSimDriver(const RingSimDriver&) = delete;
    RingSimDriver& operator=(const RingSimDriver&) = delete;

    void Start() {
        if (worker_.joinable()) return;
        stop_.store(false);
        parked_ = 0U;
        idle_.store(reads_);
        // The real driver reads the one-frame section again when it starts, delivers that frame a second time and
        // so confirms it. Here it is only confirmed.
        if (old_.seqNo == 0U || ackSeq_ != old_.seqNo) ackPending_ = false;
        (void)HmRingAttach(&reader_, ring_, sizeof(HmRingShared));
        worker_ = std::thread([this] { WorkerMain(); });
        class_ = std::thread([this] { ClassMain(); });
    }

    // The device goes. Not `clean`: its host process died, so nothing was tidied up.
    void Stop(bool clean) {
        if (!worker_.joinable()) return;
        stop_.store(true);
        (void)SetEvent(event_);
        worker_.join();
        class_.join();
        AcquireSRWLockExclusive(&lock_);
        if (clean) HmRingDetach(&reader_);
        ReleaseSRWLockExclusive(&lock_);
    }

    // The program's pipe closed.
    void OwnerGone() {
        AcquireSRWLockExclusive(&lock_);
        HmRingForget(&reader_);
        ReleaseSRWLockExclusive(&lock_);
    }

    [[nodiscard]] uint64_t Wakes() const noexcept { return wakes_.load(); }

private:
    bool TakeLocked() {
        uint8_t report[HM_RING_PAYLOAD];
        uint32_t size = 0U;
        uint32_t seq = 0U;
        if (oldPending_) { // the one-frame section goes first, as in TakeReportLocked
            oldPending_ = false;
            size = static_cast<uint32_t>(old_.extendedReportSize);
            std::memcpy(report, old_.extendedReportData, size);
            seq = old_.seqNo;
        } else if (!HmRingTake(&reader_, report, &size, &seq)) {
            return false;
        }
        ackPending_ = true;
        ackSeq_ = seq;
        if (hooks_.report) hooks_.report(report, size, seq);
        return true;
    }

    // ProcessSharedInput: a new, complete frame of the one-frame section waits for the next read.
    void ReadOneFrameLocked() {
        if (oneFrame_ == nullptr) return;
        const uint32_t seq = std::atomic_ref<uint32_t>(oneFrame_->seqNo).load(std::memory_order_acquire);
        if (seq == 0U || (seq & 1U) != 0U || seq == old_.seqNo) return;
        HIDMaestroSharedInput copy;
        std::memcpy(&copy, oneFrame_, sizeof(copy));
        std::atomic_thread_fence(std::memory_order_acquire);
        if (std::atomic_ref<uint32_t>(oneFrame_->seqNo).load(std::memory_order_relaxed) != seq) return; // its signal follows
        if (copy.extendedReportSize <= 0 || copy.extendedReportSize > static_cast<int32_t>(sizeof(copy.extendedReportData))) return;
        old_ = copy;
        old_.seqNo = seq;
        oldPending_ = true;
    }

    // Asked with the lock held before a read may stay parked.
    bool WaitingLocked() { return oldPending_ || HmRingArm(&reader_) != 0; }

    void DeliverParked(bool waiting) {
        while (waiting) {
            AcquireSRWLockExclusive(&lock_);
            if (parked_ == 0U) { // the next read looks for itself
                ReleaseSRWLockExclusive(&lock_);
                return;
            }
            if (TakeLocked()) {
                --parked_;
                idle_.fetch_add(1U, std::memory_order_release);
            }
            waiting = WaitingLocked();
            ReleaseSRWLockExclusive(&lock_);
        }
    }

    void ReadReport() {
        AcquireSRWLockExclusive(&lock_);
        if (ackPending_) {
            ackPending_ = false;
            if (hooks_.acknowledge) hooks_.acknowledge(ackSeq_);
            HmRingDelivered(&reader_);
        }
        const bool served = TakeLocked();
        ReleaseSRWLockExclusive(&lock_);
        if (served) {
            idle_.fetch_add(1U, std::memory_order_release);
            return;
        }
        AcquireSRWLockExclusive(&lock_);
        ++parked_;
        const bool waiting = WaitingLocked();
        ReleaseSRWLockExclusive(&lock_);
        DeliverParked(waiting);
    }

    void WorkerMain() {
        (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        while (!stop_.load(std::memory_order_acquire)) {
            AcquireSRWLockExclusive(&lock_);
            (void)HmRingAdopt(&reader_);
            ReadOneFrameLocked();
            const bool waiting = WaitingLocked();
            ReleaseSRWLockExclusive(&lock_);
            DeliverParked(waiting);
            if (stop_.load(std::memory_order_acquire)) break;
            (void)WaitForSingleObject(event_, 20U); // 500 ms in the driver
            wakes_.fetch_add(1U, std::memory_order_relaxed);
        }
    }

    void ClassMain() {
        (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        while (!stop_.load(std::memory_order_acquire)) {
            if (idle_.load(std::memory_order_acquire) == 0U) {
                _mm_pause();
                continue;
            }
            idle_.fetch_sub(1U, std::memory_order_relaxed);
            ++asked_;
            if (hooks_.beforeRead) hooks_.beforeRead(asked_);
            if (stop_.load(std::memory_order_acquire)) break;
            ReadReport();
        }
    }

    HmRingShared* ring_;
    HANDLE event_;
    Hooks hooks_;
    uint32_t reads_;
    HIDMaestroSharedInput* oneFrame_;
    HIDMaestroSharedInput old_{}; // kept over a restart, unlike the driver, so the tests can count each frame once
    bool oldPending_{false};
    HmRingReader reader_{};
    SRWLOCK lock_ = SRWLOCK_INIT;
    uint32_t parked_{0};
    std::atomic<uint32_t> idle_{0};
    bool ackPending_{false};
    uint32_t ackSeq_{0};
    uint64_t asked_{0};
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> wakes_{0};
    std::thread worker_{};
    std::thread class_{};
};

} // namespace mask::hid
