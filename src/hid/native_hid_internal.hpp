#pragma once

// Private to src/hid/native_hid_*.cpp (not part of the public include/ API).
// Small lock guards and delivery-tag helpers shared by the transport parts.

#include "hid/native_hid_transport.hpp"

#include <intrin.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <limits>
#include <thread>

namespace mask::hid::hid_internal {

struct SrwSharedLock {
    SRWLOCK& lock;
    explicit SrwSharedLock(SRWLOCK& l) noexcept : lock(l) { AcquireSRWLockShared(&lock); }
    ~SrwSharedLock() noexcept { ReleaseSRWLockShared(&lock); }
    SrwSharedLock(const SrwSharedLock&) = delete;
    SrwSharedLock& operator=(const SrwSharedLock&) = delete;
};

inline constexpr uint32_t NextTagEpoch(uint32_t epoch, size_t lane) noexcept {
    return (static_cast<uint32_t>(lane + 1U) << 30U) | ((epoch + 1U) & 0x3fffffffU);
}

// Zero is reserved for "no delivery", including just before wrap.
inline constexpr bool HasDelivered(uint32_t delivered, uint32_t target) noexcept {
    return delivered != 0U && static_cast<int32_t>(delivered - target) >= 0;
}


} // namespace mask::hid::hid_internal
