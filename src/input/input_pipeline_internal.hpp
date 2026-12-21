#pragma once

// Private to src/input/input_pipeline.cpp and input_dispatcher.cpp (not public API).
// Bit helper shared by the GameInput source and the InputDispatcher.

#include "input/input_pipeline.hpp"

#include <cstdint>

namespace mask::input::pipeline_internal {

[[nodiscard]] inline uint32_t FirstSetBitIndex64(uint64_t mask) noexcept {
    unsigned long idx = 0;
    return _BitScanForward64(&idx, mask) ? static_cast<uint32_t>(idx) : 64U;
}

} // namespace mask::input::pipeline_internal
