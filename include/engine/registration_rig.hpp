#pragma once

// Offline proof that presses arrive: drives the real output hub and transport against a simulated
// driver and a simulated Windows input queue that can be slow, stall, overflow or go silent.

#include <cstdint>

namespace mask::hid {

struct RegistrationBenchResult {
    uint64_t sent{0};     // edges asked for
    uint64_t received{0}; // edges the simulated Windows reader saw
    uint64_t lost{0};     // edges Mask itself reported as lost
    double   seconds{0.0};
};

// Assertions for mouse and keyboard, each repeated with the old "time out, then overwrite" policy to
// show the scenario really loses edges without the new one.
[[nodiscard]] bool RunRegistrationSelfTest() noexcept;

// `keyboard` picks the lane, `oldPolicy` the pre-confirmation transport.
[[nodiscard]] RegistrationBenchResult RunRegistrationBench(bool keyboard, bool oldPolicy, uint32_t taps) noexcept;

} // namespace mask::hid
