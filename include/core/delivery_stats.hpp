#pragma once

// What happened to the presses and releases Mask sent, and how carefully they are sent.
// Plain snapshot types shared by the transport (writer) and the UI (reader).

#include <cstdint>

namespace mask::core {

enum class RegistrationMode : uint8_t {
    EveryClick = 0, // confirmed delivery, edges never merged, the user's timing untouched
    FrameSafe  = 1  // also keeps every press and gap long enough for once-per-frame readers
};

inline constexpr uint8_t kFrameSafeDefaultMs = 20U; // longer than one frame at 60 fps
inline constexpr uint8_t kFrameSafeMaxMs     = 100U;

// Every count is in edges: a press and its release are two.
struct LaneDelivery {
    uint64_t sent{0};           // written to the virtual device
    uint64_t confirmable{0};    // of those, edges Windows can report back while it is listening
    uint64_t driverAccepted{0}; // of `sent`, taken by the Windows HID class
    uint64_t confirmed{0};      // of `confirmable`, seen coming back from Windows
    uint64_t lost{0};           // known not to have arrived
    uint64_t rejected{0};       // presses refused before anything was sent
    uint32_t inFlight{0};       // confirmable, neither confirmed nor lost yet
    bool     confirmationAvailable{false};
    bool     driverAckAvailable{false};
    bool     live{false};
};

struct DeliveryStats {
    LaneDelivery mouse{};
    LaneDelivery keyboard{};
};

} // namespace mask::core
