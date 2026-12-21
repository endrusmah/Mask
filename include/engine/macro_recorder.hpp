#pragma once

// Thread-safe Live Macro & Input Transition Recorder + Post-Capture ActionNode Editing Tools
// for Mask Schema v3 (`mask::rules::ActionNode`).

#include "engine/rule_model.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace mask::recorder {

inline constexpr size_t kDefaultMaxRecordedEvents = 65536U;
inline constexpr double kDefaultTapHoldLimitMs    = 500.0;
inline constexpr double kDefaultTapDurationMs     = 15.0;
inline constexpr double kPointerCoalesceGapMs     = 16.0;
inline constexpr double kPointerSegmentMaxMs      = 120.0;

/**
 * @brief Thread-safe live recorder that captures keyboard, mouse button, wheel, and relative
 *        pointer delta transitions from input/hook threads and compiles them into a clean
 *        `std::vector<mask::rules::ActionNode>` pipeline on `StopRecording()`.
 */
class MacroRecorder {
public:
    MacroRecorder() noexcept = default;
    ~MacroRecorder() noexcept = default;

    MacroRecorder(const MacroRecorder&) = delete;
    MacroRecorder& operator=(const MacroRecorder&) = delete;

    /// Begins a new live capture session (clears any previous unconsumed transitions).
    void StartRecording(bool capturePointerDeltas = true, bool captureKeyTimings = true) noexcept;

    /// Ends the active capture session and produces a clean `ActionNode` pipeline.
    [[nodiscard]] std::vector<mask::rules::ActionNode> StopRecording();

    /// Discards the active capture session without emitting actions.
    void DiscardRecording() noexcept;

    /// Thread-safe ingestion entry point called from GameInput / LL-hook / UI threads.
    void OnInputTransition(
        uint16_t vk,
        bool isDown,
        int32_t dx,
        int32_t dy,
        int32_t wheel,
        uint64_t timestampTsc,
        double tscTicksPerMs
    ) noexcept;

    [[nodiscard]] bool IsRecording() const noexcept {
        return recording_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool CapturePointerDeltas() const noexcept {
        return capturePointerDeltas_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool CaptureKeyTimings() const noexcept {
        return captureKeyTimings_.load(std::memory_order_acquire);
    }

    [[nodiscard]] size_t CapturedEventCount() const noexcept;

    // ---------------------------------------------------------------------------------
    //  Post-Capture Editing Tools on `std::vector<mask::rules::ActionNode>`
    // ---------------------------------------------------------------------------------

    /// Snaps wait/down/up/duration ms to nearest `gridMs`, preserving `min >= 1 ms` unless originally `0`.
    static void QuantizeTimings(std::vector<mask::rules::ActionNode>& actions, uint32_t gridMs) noexcept;

    /// Removes `Wait` nodes `< minPauseMs` (unless conditional) and coalesces adjacent `PointerDelta` nodes.
    static void StripMicroPauses(std::vector<mask::rules::ActionNode>& actions, uint32_t minPauseMs);

    /// Scales wait/down/up/duration by `1 / clamp(speedFactor, 0.25f, 4.0f)` (`2.0x` halves durations).
    static void ScalePlaybackSpeed(std::vector<mask::rules::ActionNode>& actions, float speedFactor) noexcept;

    /// Verifies raw transition recording, quantization, micro-pause stripping, and speed scaling.
    [[nodiscard]] static bool RunRecorderSelfTest() noexcept;

private:
    enum class RawEventKind : uint8_t {
        Button = 0,
        Move   = 1,
        Wheel  = 2
    };

    struct RawEvent {
        RawEventKind kind{RawEventKind::Button};
        uint16_t     vk{0};
        bool         isDown{false};
        int32_t      dx{0};
        int32_t      dy{0};
        int32_t      wheel{0};
        double       timeMs{0.0};
    };

    [[nodiscard]] bool IsKeyHeldLocked(uint16_t vk) const noexcept;
    void SetKeyHeldLocked(uint16_t vk, bool held) noexcept;
    void ClearHeldKeysLocked() noexcept;

    mutable SRWLOCK              lock_ = SRWLOCK_INIT;
    std::atomic<bool>            recording_{false};
    std::atomic<bool>            capturePointerDeltas_{true};
    std::atomic<bool>            captureKeyTimings_{true};
    bool                         hasFirstTimestamp_{false};
    uint64_t                     prevTsc_{0ULL};
    double                       accumMs_{0.0};
    std::array<uint8_t, 256>     heldLowVks_{};
    std::vector<uint16_t>        heldExtendedVks_{};
    std::vector<RawEvent>        rawEvents_{};
};

// Namespace-level convenience wrappers forwarding to `MacroRecorder` static tools.
inline void QuantizeTimings(std::vector<mask::rules::ActionNode>& actions, uint32_t gridMs) noexcept {
    MacroRecorder::QuantizeTimings(actions, gridMs);
}

inline void StripMicroPauses(std::vector<mask::rules::ActionNode>& actions, uint32_t minPauseMs) {
    MacroRecorder::StripMicroPauses(actions, minPauseMs);
}

inline void ScalePlaybackSpeed(std::vector<mask::rules::ActionNode>& actions, float speedFactor) noexcept {
    MacroRecorder::ScalePlaybackSpeed(actions, speedFactor);
}

[[nodiscard]] inline bool RunRecorderSelfTest() noexcept {
    return MacroRecorder::RunRecorderSelfTest();
}

} // namespace mask::recorder
