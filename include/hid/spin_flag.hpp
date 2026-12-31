#pragma once

// The one spin lock used by the output hub, the transport and the edge ledger. Everything it guards
// normally takes well under a microsecond.

#include <windows.h>

#include <atomic>
#include <intrin.h>

namespace mask::hid {

// Waits on a plain read, so waiters share the cache line instead of pulling it away from the holder, and
// gives up its time slice now and then: the holder may be a thread waiting for this very core.
__declspec(noinline) inline void SpinAcquireContended(std::atomic_flag& flag) noexcept {
    for (;;) {
        for (unsigned i = 0; i < 64U && flag.test(std::memory_order_relaxed); ++i) _mm_pause();
        if (!flag.test(std::memory_order_relaxed)) {
            if (!flag.test_and_set(std::memory_order_acquire)) return;
        } else {
            (void)SwitchToThread();
        }
    }
}

// Acquire pairs with the holder's release: everything it wrote under the lock is visible here.
__forceinline void SpinAcquire(std::atomic_flag& flag) noexcept {
    if (flag.test_and_set(std::memory_order_acquire)) [[unlikely]] SpinAcquireContended(flag);
}

// One locked instruction when free; none while someone else holds it.
[[nodiscard]] __forceinline bool SpinTryAcquire(std::atomic_flag& flag, unsigned maxSpins) noexcept {
    for (unsigned i = 0;; ++i) {
        if (!flag.test(std::memory_order_relaxed) && !flag.test_and_set(std::memory_order_acquire)) return true;
        if (i + 1U >= maxSpins) return false;
        if ((i & 63U) == 63U) (void)SwitchToThread();
        else _mm_pause();
    }
}

__forceinline void SpinRelease(std::atomic_flag& flag) noexcept {
    flag.clear(std::memory_order_release);
}

} // namespace mask::hid
