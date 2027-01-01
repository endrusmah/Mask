#pragma once

#include "core/core_contracts.hpp"
#include "core/handoff_test_hook.hpp"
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

using mask::core::KeySend;

// Lane entries only releases may use, so a full lane can refuse presses but never strands one held.
inline constexpr size_t  kHubReleaseReserve     = 512U;
// How far timed and repeating rules may run ahead of the device, in edges.
inline constexpr uint64_t kHubPacedBacklog      = 8U;

// Every control an item can hold down: mouse buttons, HID key usages + modifiers, or pad buttons.
using LaneControls = std::array<uint64_t, 5>;

enum class HubSubmit : uint8_t {
    Ok      = 0,
    Full    = 1, // no room in the lane, or six keys already down; nothing was sent or changed
    Refused = 2  // not a usable key, or a higher-priority owner blocks it
};

enum class HubPriorityTier : uint8_t {
    Low      = 0,
    Normal   = 1,
    High     = 2,
    Realtime = 3
};

/**
 * @brief Parallel Output Hub (Mouse / Keyboard / Keyboard through Windows / Gamepad) with MMCSS "Pro Audio"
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

    // Every device lane is parked with nothing queued: no call below will have to wait for room.
    [[nodiscard]] bool IsIdle() const noexcept {
        for (const DeviceLane* lane : {&mouseLane_, &kbLane_, &winKeyLane_, &gamepadLane_}) {
            if (!lane->laneWaiting.load(std::memory_order_acquire) || !lane->fifo.empty()) return false;
        }
        return true;
    }

    // Room to spare in every lane: a call from the engine thread will not have to wait.
    [[nodiscard]] bool HasSlack() const noexcept {
        for (const DeviceLane* lane : {&mouseLane_, &kbLane_, &winKeyLane_, &gamepadLane_}) {
            if (lane->fifo.size_approx() > kHubLaneFifoCapacity / 2U) return false;
        }
        return true;
    }

    // ---- Priority-Tiered Per-Worker Compositor --------------------------------------
    // Only for zero-duration taps. A held key still uses the tier compositor.
    [[nodiscard]] uint64_t PendingEdges(uint16_t vk, KeySend send = KeySend::Settings) const noexcept;

    // Try* tell "full, try again" from "never", so a caller that can wait loses nothing. The bool
    // versions below count a refused press in DeliveryStats::rejected.
    [[nodiscard]] HubSubmit TryTapInstant(
        uint8_t worker, uint8_t tier, uint16_t vk, int32_t ruleIdx, KeySend send = KeySend::Settings) noexcept;
    [[nodiscard]] HubSubmit TryKeyDown(
        uint8_t workerId, uint8_t tier, uint16_t vk, int32_t ruleIdx = -1, uint64_t benchToken = 0ULL,
        KeySend send = KeySend::Settings) noexcept;
    static void CountRejectedPress(uint16_t vk) noexcept;
    bool TapInstant(
        uint8_t worker, uint8_t tier, uint16_t vk, int32_t ruleIdx, KeySend send = KeySend::Settings) noexcept;
    // `send` only matters for the press that puts a keyboard key down: every later change of that key,
    // its release included, goes the same way. Mouse buttons follow the setting.
    bool SetKeyDown(
        uint8_t workerId,
        uint8_t tier,
        uint16_t vk,
        int32_t ruleIdx = -1,
        uint64_t benchToken = 0ULL,
        KeySend send = KeySend::Settings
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
    friend struct mask::core::HandoffProbe;
    friend class RegistrationRig; // simulated slow device tests (registration_rig.cpp)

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
        // Who may send: the lane thread, except while it is parked. Then the thread that makes an item may
        // borrow the lane and send it itself, instead of waiting for the lane thread to wake.
        std::atomic_flag  draining{};
        alignas(mask::core::kCacheLineSize) std::atomic<uint64_t> completedCount{0ULL};
        // Items before this position are dropped unsent. Set by stop/panic, read while waiting.
        alignas(mask::core::kCacheLineSize) std::atomic<uint64_t> discardBefore{0ULL};

        // A stop is waiting for this lane's guard: whoever holds it must not sit on a full lane.
        std::atomic<bool> stopWaiting{false};

        // Holder of `draining` only
        alignas(mask::core::kCacheLineSize) HANDLE waitTimer{nullptr};
        uint64_t popped{0ULL};
        uint64_t stallSinceTsc{0ULL};     // first refusal since the last frame that went out
        bool     stalled{false};          // the device stopped taking reports; do not wait for it
        bool     resyncPending{false};    // the device missed `resync`, the last state it should be in
        bool     pairSuppressed{false};
        bool     inPair{false};
        mask::core::OutputBatchItem resync{};
        LaneControls                downBits{};    // controls now down on the device
        LaneControls                askedBits{};   // controls down after the last item taken, sent or not
        std::array<uint64_t, 264>   changeTsc{};   // when each last changed on the device
        std::array<uint64_t, 264>   changeEnqTsc{};// when the rule asked for that change
    };

    static void AcquireSpin(std::atomic_flag& flag) noexcept;
    static void ReleaseSpin(std::atomic_flag& flag) noexcept;
    [[nodiscard]] static uint8_t ClampTier(uint8_t tier) noexcept;
    [[nodiscard]] static uint8_t HighestOwnerTier(const uint64_t tierBits[kNumPriorityTiers]) noexcept;

    void NotifyLaneLocked(DeviceLane& lane, HANDLE wakeEvent, uint64_t count) noexcept;
    // Takes `guard` once the lane has room for `need` items; waits outside the guard. False = guard not held.
    [[nodiscard]] bool AcquireWithRoom(
        std::atomic_flag& guard, DeviceLane& lane, HANDLE wakeEvent, size_t need, bool release, uint8_t workerId) noexcept;
    uint64_t stallGiveUpUs_{2'000'000ULL}; // device silent this long = its backlog is lost (shorter in tests)
    [[nodiscard]] static KeySend ResolveSend(KeySend send) noexcept; // never Settings
    [[nodiscard]] bool ViaWindows(uint16_t vk) const noexcept { return sendOf_[vk & 0xFFU] >= KeySend::Windows; }
    [[nodiscard]] DeviceLane& KeyLane(uint16_t vk) noexcept { return ViaWindows(vk) ? winKeyLane_ : kbLane_; }
    [[nodiscard]] HANDLE KeyWake(uint16_t vk) const noexcept { return ViaWindows(vk) ? winKeyWakeEvent_ : kbWakeEvent_; }
    // Takes kbGuard_ once both keyboard lanes have room.
    [[nodiscard]] bool AcquireKeysWithRoom(size_t need, bool release, uint8_t workerId) noexcept;
    [[nodiscard]] bool KeyboardFull(uint16_t extraVk) const noexcept;
    void StartDiscardLocked(DeviceLane& lane) noexcept;
    // With mayWait false it returns false when the item cannot go out this instant.
    [[nodiscard]] bool WaitForEdgeSpacing(
        DeviceLane& lane, const mask::core::OutputBatchItem& item, const LaneControls& now, uint64_t index, bool mayWait = true) noexcept;
    [[nodiscard]] size_t SendDirectLocked(DeviceLane& lane, const mask::core::OutputBatchItem* items, size_t n) noexcept;
    [[nodiscard]] bool SendNow(DeviceLane& lane, const mask::core::OutputBatchItem& next) noexcept;
    void NoteWritten(uint64_t benchToken) noexcept;
    [[nodiscard]] uint64_t EdgeDueTsc(
        const DeviceLane& lane, const mask::core::OutputBatchItem& item, const LaneControls& now, uint64_t& base, uint8_t& code, bool& wasDown) const noexcept;
    void NoteEdges(DeviceLane& lane, const LaneControls& now, uint64_t askedTsc, uint64_t changedTsc = 0ULL) noexcept;
    [[nodiscard]] static uint32_t TakeAskedEdges(DeviceLane& lane, const LaneControls& now) noexcept;
    // The key changes that share one report: at most one step per key, six keys and eight modifiers.
    struct JoinedKeys {
        struct Step { LaneControls controls; uint64_t askedTsc; };
        std::array<Step, 14> steps; // the first is the item itself; left unset for anything but keys
        size_t               count{1U};
        uint32_t             edges{0U}; // added since the item's own
    };
    void JoinWaiting(
        DeviceLane& lane, mask::core::OutputBatchItem& item, JoinedKeys& keys, bool dryRun, bool simOnly) noexcept;
    void RetryResync(DeviceLane& lane) noexcept;
    [[nodiscard]] bool PushToLaneLocked(
        DeviceLane& lane,
        HANDLE wakeEvent,
        const mask::core::OutputBatchItem& item
    ) noexcept;

    // What the keyboard `vk` goes out on should hold down now.
    [[nodiscard]] mask::core::OutputBatchItem BuildKeyboardBatchItemLocked(
        uint16_t vk,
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
    HANDLE winKeyWakeEvent_{nullptr};
    HANDLE gamepadWakeEvent_{nullptr};

    std::thread mouseThread_{};
    std::thread keyboardThread_{};
    std::thread winKeyThread_{};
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
    std::array<KeySend, 256> sendOf_{}; // how each key went down (Device, Windows or WindowsSingle)

    // Gamepad-guarded state
    std::array<GamepadContribution, kMaxHubWorkers> gamepadSlots_{};
    bool gamepadPreviouslyActive_{false};

    // Isolated per-device SPSC lanes
    DeviceLane mouseLane_{};
    DeviceLane kbLane_{};
    DeviceLane winKeyLane_{}; // keys that go through Windows, so neither way waits for the other
    DeviceLane gamepadLane_{};
};

} // namespace mask::hid
