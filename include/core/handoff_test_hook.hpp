#pragma once

// Places where one thread hands work to another. The handoff self-test can stretch each of them, which turns
// a race that hits once a week into one that hits every run. Only in a build configured with
// -DMASK_HANDOFF_HOOKS=ON; otherwise AtHandoff is empty and leaves no code behind.

#include <atomic>
#include <cstdint>

namespace mask::core {

struct HandoffProbe; // the self-test's way into private state (src/engine/handoff_probe.hpp)

enum class HandoffPoint : uint8_t {
    EngineParked,   // may be borrowed, has not looked for new work yet
    WakeCounted,    // new work is announced, the engine not yet told
    BorrowTaken,    // about to run the engine's pass on another thread
    LaneReleased,   // lane thread gave up its queue, not yet marked as waiting
    LaneParked,     // marked as waiting, has not looked at its queue yet
    LaneWoke,       // still marked as waiting
    InlineTaken,    // a producer has the lane
    InlineDone,     // it found the queue empty and still has the lane
    FirstPressSent, // the worker has not been told
    WorkerHolding,  // nothing left to do but hold, not yet marked so
    WorkerLeaving,  // looked for a queued run, still marked busy
    SlotCancelled,  // cancelled, not yet asked whether it only holds
    Count
};

#if defined(MASK_HANDOFF_HOOKS)
inline std::atomic<void (*)(HandoffPoint) noexcept> g_handoffHook{nullptr};
inline void AtHandoff(HandoffPoint p) noexcept {
    if (auto* const hook = g_handoffHook.load(std::memory_order_acquire)) hook(p);
}
#else
constexpr void AtHandoff(HandoffPoint) noexcept {}
#endif

} // namespace mask::core
