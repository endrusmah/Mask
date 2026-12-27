#pragma once

// Private to src/engine/parallel_output_*.cpp (not part of the public include/ API).
// FIFO pair marker and bit helpers shared by the ParallelOutputHub parts.

#include "engine/parallel_output_hub.hpp"

#include <intrin.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>

namespace mask::hid::output_hub_internal {

// Private FIFO marker. Never passed through to HID or the inspector.
inline constexpr uint8_t kPairStart = 0x08U;
// Stop/panic frame: skips spacing and simulation, and may replace an undelivered frame.
inline constexpr uint8_t kNeutral   = 0x10U;
static_assert(((kPairStart | kNeutral) & (mask::core::kOutputFlagTransition | mask::core::kOutputFlagSimulated |
                            mask::core::kOutputFlagRequireAck)) == 0);

[[nodiscard]] inline uint32_t FirstSetBitIndex64(uint64_t mask) noexcept {
    unsigned long idx = 0;
    return _BitScanForward64(&idx, mask) ? static_cast<uint32_t>(idx) : 64U;
}

} // namespace mask::hid::output_hub_internal
