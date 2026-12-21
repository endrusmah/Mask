#pragma once

#include "core/core_contracts.hpp"
#include "hid/hidmaestro_bridge.hpp"
#include "input/input_pipeline.hpp"
#include "hid/native_hid_transport.hpp"
#include "core/timing_engine.hpp"

#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>

namespace mask::hid {

inline constexpr size_t  kMaxHubWorkers         = 64U;
inline constexpr size_t  kNumPriorityTiers      = 4U;
inline constexpr size_t  kHubLaneFifoCapacity   = 4096U;

inline constexpr uint8_t kHubWorkerLegacyCoord  = 56U;
inline constexpr uint8_t kHubWorkerRemapAux     = 57U;
inline constexpr uint8_t kHubWorkerGamepad      = 58U;
inline constexpr uint8_t kHubWorkerBench        = 59U;

inline constexpr uint8_t kHubUnheldTier         = 0xFFU;

enum class HubPriorityTier : uint8_t {
    Low      = 0,
    Normal   = 1,
    High     = 2,
    Realtime = 3
};

/**
 * @brief 3-Lane Parallel Output Hub (Mouse / Keyboard / Gamepad) with MMCSS "Pro Audio"
 *        dedicated device threads, adaptive HID ack pacing, and priority-tiered 64-worker
 *        ownership bitmask compositing.
 */
class alignas(mask::core::kCacheLineSize) ParallelOutputHub {
public:
    ParallelOutputHub(
        mask::core::EngineSharedState& sharedState,
        mask::timing::TimingEngine& timingEngine
    ) noexcept;
    ~ParallelOutputHub() noexcept;

    ParallelOutputHub(const ParallelOutputHub&) = delete;
    ParallelOutputHub& operator=(const ParallelOutputHub&) = delete;
    ParallelOutputHub(ParallelOutputHub&&) = delete;
    ParallelOutputHub& operator=(ParallelOutputHub&&) = delete;

    // ---- Lifecycle ------------------------------------------------------------------
    void Start() noexcept;
    void Shutdown() noexcept;

    [[nodiscard]] bool IsRunning() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

    // ---- Priority-Tiered Per-Worker Compositor --------------------------------------
    // Only for zero-duration taps. A held key still uses the tier compositor.
    [[nodiscard]] uint64_t PendingEdges(uint16_t vk) const noexcept;
    bool TapInstant(uint8_t worker, uint8_t tier, uint16_t vk, int32_t ruleIdx) noexcept;
    bool SetKeyDown(
        uint8_t workerId,
        uint8_t tier,
        uint16_t vk,
        int32_t ruleIdx = -1,
        uint64_t benchToken = 0ULL
    ) noexcept;

    bool SetKeyUp(
        uint8_t workerId,
        uint8_t tier,
        uint16_t vk,
        int32_t ruleIdx = -1,
        uint64_t benchToken = 0ULL
    ) noexcept;

    bool SetMouseDelta(
        uint8_t workerId,
        uint8_t tier,
        int32_t dx,
        int32_t dy,
        int32_t wheel = 0,
        int32_t pan = 0,
        int32_t ruleIdx = -1,
        uint64_t benchToken = 0ULL
    ) noexcept;

    void SetExclusiveMouseLock(
        uint8_t workerId,
        uint8_t tier,
        bool locked
    ) noexcept;

    bool SetAbsoluteCursorMove(
        uint8_t workerId,
        uint8_t tier,
        int32_t screenX,
        int32_t screenY,
        int32_t ruleIdx = -1
    ) noexcept;

    bool SetSeamlessSwap(
        uint8_t workerId,
        uint8_t tier,
        uint16_t releaseVk,
        uint16_t pressVk,
        int32_t ruleIdx = -1
    ) noexcept;

    bool SetGamepadContribution(
        uint8_t workerId,
        uint8_t tier,
        uint16_t buttons,
        uint8_t lt,
        uint8_t rt,
        int16_t lx,
        int16_t ly,
        int16_t rx,
        int16_t ry,
        bool active,
        int32_t ruleIdx = -1
    ) noexcept;

    void ReleaseAllOwnedByWorker(uint8_t workerId) noexcept;
    void ReleaseAllNeutral() noexcept;
    static void ReleaseActiveHubNeutral() noexcept;

    bool EnqueueDirectBatchItem(const mask::core::OutputBatchItem& item) noexcept;
    bool FlushAndDrainForTest(uint32_t timeoutMs = 500U) noexcept;

    // ---- Self-Test ------------------------------------------------------------------
    [[nodiscard]] static bool RunParallelOutputSelfTest() noexcept;

private:
    struct GamepadContribution {
        bool     active{false};
        uint8_t  tier{0};
        uint16_t buttons{0};
        uint8_t  lt{0};
        uint8_t  rt{0};
        int16_t  lx{0};
        int16_t  ly{0};
        int16_t  rx{0};
        int16_t  ry{0};
    };

    struct alignas(mask::core::kCacheLineSize) DeviceLane {
        mask::core::SPSCQueue<mask::core::OutputBatchItem, kHubLaneFifoCapacity> fifo{};
        alignas(mask::core::kCacheLineSize) std::atomic<uint64_t> enqueuedCount{0ULL};
        std::atomic<bool> laneWaiting{false};
        alignas(mask::core::kCacheLineSize) std::atomic<uint64_t> completedCount{0ULL};
    };

    static void AcquireSpin(std::atomic_flag& flag) noexcept;
    static void ReleaseSpin(std::atomic_flag& flag) noexcept;
    [[nodiscard]] static uint8_t ClampTier(uint8_t tier) noexcept;
    [[nodiscard]] static uint8_t HighestOwnerTier(const uint64_t tierBits[kNumPriorityTiers]) noexcept;

    void NotifyLaneLocked(DeviceLane& lane, HANDLE wakeEvent, uint64_t count) noexcept;
    [[nodiscard]] bool PushToLaneLocked(
        DeviceLane& lane,
        HANDLE wakeEvent,
        const mask::core::OutputBatchItem& item
    ) noexcept;

    [[nodiscard]] mask::core::OutputBatchItem BuildKeyboardBatchItemLocked(
        const uint64_t excludeMask[4],
        uint64_t nowTsc,
        uint64_t benchToken,
        int32_t ruleIdx,
        bool isSim
    ) const noexcept;

    [[nodiscard]] mask::core::OutputBatchItem BuildGamepadMergedItemLocked(
        uint64_t nowTsc,
        int32_t ruleIdx,
        bool isSim,
        bool& outAnyActive
    ) const noexcept;

    void PushInspectorEvent(const mask::core::OutputBatchItem& item) const noexcept;
    void LaneThreadMain(DeviceLane& lane, HANDLE wakeEvent) noexcept;
    bool DrainLaneItem(DeviceLane& lane) noexcept;

    static constexpr std::array<uint16_t, 256> kVkToHidAndMod =
        mask::input::detail::BuildVkToHidAndModTable();

    static std::atomic<ParallelOutputHub*> s_activeHub_;

    mask::core::EngineSharedState& sharedState_;
    mask::timing::TimingEngine&    timingEngine_;

    std::atomic<bool> running_{false};

    HANDLE mouseWakeEvent_{nullptr};
    HANDLE kbWakeEvent_{nullptr};
    HANDLE gamepadWakeEvent_{nullptr};

    std::thread mouseThread_{};
    std::thread keyboardThread_{};
    std::thread gamepadThread_{};

    alignas(mask::core::kCacheLineSize) std::atomic_flag mouseGuard_   = ATOMIC_FLAG_INIT;
    alignas(mask::core::kCacheLineSize) std::atomic_flag kbGuard_      = ATOMIC_FLAG_INIT;
    alignas(mask::core::kCacheLineSize) std::atomic_flag gamepadGuard_ = ATOMIC_FLAG_INIT;

    // Compositor ownership state (per-VK partitioned strictly by IsMouseVirtualKey(vk))
    uint64_t tierOwners_[256][kNumPriorityTiers]{};
    std::array<uint8_t, 256> activeTier_{};

    // Mouse-guarded state
    uint64_t mouseLockOwners_[kNumPriorityTiers]{};
    uint32_t activeMouseButtons_{0U};

    // Keyboard-guarded state
    uint64_t heldKbVkBits_[4]{};

    // Gamepad-guarded state
    std::array<GamepadContribution, kMaxHubWorkers> gamepadSlots_{};
    bool gamepadPreviouslyActive_{false};

    // Isolated per-device SPSC lanes
    DeviceLane mouseLane_{};
    DeviceLane kbLane_{};
    DeviceLane gamepadLane_{};
};

} // namespace mask::hid
