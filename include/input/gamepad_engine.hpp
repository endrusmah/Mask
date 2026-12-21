#pragma once

// Bidirectional Gamepad <-> KBM Engine (Microsoft GameInput + 64B Native Virtual Gamepad Batch Output)
// - Gamepad -> KBM: Left stick WASD (+ radial deadzones & outer-ring sprint),
//                   Right stick / Motion Gyro -> Relative Mouse (inner/outer deadzones, gamma curve, sub-pixel accumulator),
//                   Dual-stage analog triggers (soft pull Action A / ADS, full pull Action B / Fire).
// - KBM -> Virtual Gamepad: Consumes GamepadOutput actions (SetButton / SetAxis / SetTrigger / WASD / Mouse / Arrows)
//                           and emits complete 64-byte OutputBatchItem::MakeGamepad(...) frames.
// Zero AVX2 intrinsics; lock-free/SRWLOCK-safe for hot-path polling and deterministic offline self-testing.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "core/core_contracts.hpp"
#include "input/input_pipeline.hpp"
#include "engine/rule_compiler.hpp"
#include "engine/rule_model.hpp"

#include <windows.h>
#include <GameInput.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>

namespace mask::gamepad {

struct GamepadMappingConfig {
    bool  enabled{false};

    // Gamepad -> KBM: Left Stick -> WASD + Outer-Ring Sprint
    bool     stickToWasd{false};
    float    outerSprintThreshold{0.85f};
    uint16_t wasdUpVk{'W'};
    uint16_t wasdDownVk{'S'};
    uint16_t wasdLeftVk{'A'};
    uint16_t wasdRightVk{'D'};
    uint16_t sprintVk{VK_LSHIFT};

    // Gamepad -> KBM: Right Stick / Gyro -> Relative Mouse
    bool  stickToMouse{false};
    bool  gyroToMouse{false};
    float innerDeadzone{0.08f};
    float outerDeadzone{0.95f};
    float responseGamma{1.0f};
    float stickSensX{14.0f};   // Pixels per tick/sample at normalized 1.0 deflection
    float stickSensY{14.0f};
    float gyroDeadzoneRadPerSec{0.02f};
    float gyroYawSens{24.0f};  // Pixels per (rad/s) sample normalized to reference frame
    float gyroPitchSens{24.0f};

    // Gamepad -> KBM: Dual-stage analog triggers (soft pull vs full pull)
    bool     dualStageTrigger{false};
    bool     dualStageExclusive{false}; // false = keep soft held at full pull; true = swap soft -> full
    float    triggerSoftThreshold{0.25f};
    float    triggerFullThreshold{0.85f};
    uint16_t ltSoftVk{VK_RBUTTON};
    uint16_t ltFullVk{'C'};
    uint16_t rtSoftVk{'F'};
    uint16_t rtFullVk{VK_LBUTTON};

    // Optional digital gamepad button -> VK mapping (indexed by bit 0..15 of XInput/GameInput mask)
    std::array<uint16_t, 16> buttonToVk{};

    // KBM -> Virtual Gamepad
    bool     kbmToGamepad{false};
    bool     kbmWasdToLeftStick{true};
    bool     kbmArrowsToRightStick{true};
    bool     kbmMouseToRightStick{true};
    float    kbmMouseStickScale{0.04f};
    float    kbmMouseDecayPerSample{0.65f};
    uint16_t kbmLeftTriggerVk{VK_RBUTTON};
    uint16_t kbmRightTriggerVk{VK_LBUTTON};
    uint16_t kbmButtonAVk{VK_SPACE};
    uint16_t kbmButtonBVk{'C'};
    uint16_t kbmButtonXVk{'R'};
    uint16_t kbmButtonYVk{'Q'};
    uint16_t kbmButtonLbVk{'E'};
    uint16_t kbmButtonRbVk{'G'};
};

struct GamepadInputSample {
    uint16_t buttons{0U};       // XInput/HID bitmask (see OutputBatchItem::MakeGamepad)
    float    leftTrigger{0.0f}; // [0.0, 1.0]
    float    rightTrigger{0.0f};
    float    leftStickX{0.0f};  // [-1.0, 1.0] (+X right)
    float    leftStickY{0.0f};  // [-1.0, 1.0] (+Y up)
    float    rightStickX{0.0f}; // [-1.0, 1.0] (+X right)
    float    rightStickY{0.0f}; // [-1.0, 1.0] (+Y up)
    bool     hasMotion{false};
    float    gyroYawRadPerSec{0.0f};   // + right turn (or raw GameInput axis normalized)
    float    gyroPitchRadPerSec{0.0f}; // + up pitch
    uint8_t  deviceSlot{0U};
};

class GamepadEngine {
public:
    explicit GamepadEngine(
        mask::core::EngineSharedState& sharedState,
        mask::input::InputDispatcher* dispatcher = nullptr
    ) noexcept;
    ~GamepadEngine() noexcept = default;

    GamepadEngine(const GamepadEngine&) = delete;
    GamepadEngine& operator=(const GamepadEngine&) = delete;

    void SetDispatcher(mask::input::InputDispatcher* dispatcher) noexcept;
    void SetSnapshotHolder(mask::runtime::CompiledSnapshotHolder* holder) noexcept;
    void SetCompiledSnapshot(std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> snapshot) noexcept;
    void SyncFromActiveLayer(uint64_t nowTsc = 0ULL) noexcept;

    void SetConfig(const GamepadMappingConfig& cfg) noexcept;
    [[nodiscard]] GamepadMappingConfig GetConfig() const noexcept;

    void ResetState(uint64_t nowTsc = 0ULL) noexcept;

    // Polls physical GameInput gamepads (GameInputKindGamepad + GameInputKindMotion if supported by GameInputMotionInfo),
    // skipping any synthetic virtual Mask/HIDMaestro devices.
    bool PollGamepads(uint64_t nowTsc = 0ULL) noexcept;
    bool PollGamepads(IGameInput* gameInput, uint64_t nowTsc = 0ULL) noexcept;

    // Deterministic entry point for Gamepad -> KBM translation (called by PollGamepads or tests).
    void ProcessGamepadSample(const GamepadInputSample& sample, uint64_t nowTsc = 0ULL) noexcept;

    // ---- KBM -> Virtual Gamepad Actions & State ----
    void SetButton(uint16_t buttonMask, bool pressed, uint32_t ruleIndex = 0xFFFFFFFFU) noexcept;
    void SetAxis(mask::rules::GamepadOutputTarget axisTarget, float value, uint32_t sourceId = 0U) noexcept;
    void SetTrigger(bool isRightTrigger, float value, uint32_t sourceId = 0U) noexcept;

    void ApplyCompiledGamepadAction(
        const mask::runtime::CompiledAction& action,
        bool isDown,
        uint16_t sourceVk,
        uint32_t ruleIndex = 0xFFFFFFFFU
    ) noexcept;

    void OnKbmKeyTransition(uint16_t vk, bool isDown) noexcept;
    void OnKbmMouseDelta(int32_t dx, int32_t dy) noexcept;
    void TickKbmMouseDecay() noexcept;

    // Packs the complete 64-byte OutputBatchItem::MakeGamepad frame and emits it cleanly
    // when dirty (or always if forceEmit == true). If explicitDispatcher != nullptr, dispatches directly;
    // otherwise uses the configured dispatcher_ (if any) or returns the item via outItem.
    bool FlushVirtualGamepadFrame(
        bool forceEmit = false,
        uint64_t nowTsc = 0ULL,
        mask::core::OutputBatchItem* outItem = nullptr,
        mask::input::InputDispatcher* explicitDispatcher = nullptr
    ) noexcept;

    [[nodiscard]] mask::core::OutputBatchItem BuildCurrentBatchItem(
        uint64_t nowTsc = 0ULL,
        uint32_t ruleIndex = 0xFFFFFFFFU
    ) const noexcept;

    // Converts GameInputGamepadState (+ optional GameInputMotionState) into normalized GamepadInputSample.
    [[nodiscard]] static GamepadInputSample FromGameInputReading(
        const GameInputGamepadState& gp,
        const GameInputMotionState* motion = nullptr,
        uint8_t deviceSlot = 0U
    ) noexcept;

    // Converts GameInputGamepadButtons flags to XInput-compatible 16-bit button bitmask.
    [[nodiscard]] static uint16_t ConvertGameInputButtons(uint32_t giButtons) noexcept;

    // Deterministic offline verification of Stick->WASD + Sprint, Stick/Gyro->Mouse + Gamma,
    // Dual-Stage Triggers, and KBM->Gamepad 64B OutputBatchItem packing.
    [[nodiscard]] static bool RunGamepadSelfTest() noexcept;

private:
    enum class HeldRole : uint8_t {
        WasdW = 0,
        WasdA = 1,
        WasdS = 2,
        WasdD = 3,
        Sprint = 4,
        LtSoft = 5,
        LtFull = 6,
        RtSoft = 7,
        RtFull = 8,
        BtnBase = 9 // 9..24 -> digital buttons 0..15
    };
    static constexpr size_t kNumHeldRoles = 25U;
    static constexpr size_t kMaxVirtualSources = 32U;

    struct VirtualSourceSlot {
        bool     active{false};
        uint32_t sourceId{0U};
        uint16_t buttonMask{0U};
        float    lsX{0.0f};
        float    lsY{0.0f};
        float    rsX{0.0f};
        float    rsY{0.0f};
        float    lt{0.0f};
        float    rt{0.0f};
    };

    void UpdateHeldRoleVk(HeldRole role, uint16_t vk, bool wantDown, uint64_t nowTsc) noexcept;
    void EmitKbmKey(uint16_t vk, bool isDown, uint64_t nowTsc) noexcept;
    void EmitKbmMouseDelta(int32_t dx, int32_t dy, uint64_t nowTsc) noexcept;
    void RecomputeVirtualGamepadStateLocked() noexcept;
    VirtualSourceSlot* FindOrAllocSourceSlotLocked(uint32_t sourceId) noexcept;

    mask::core::EngineSharedState&     sharedState_;
    std::atomic<mask::input::InputDispatcher*> dispatcher_{nullptr};

    mutable SRWLOCK snapLock_{};
    mask::runtime::CompiledSnapshotHolder* snapshotHolder_{nullptr};
    std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> activeSnapshot_{};
    std::atomic<uint64_t> cachedSnapshotGen_{0ULL};
    uint8_t               lastSyncedLayer_{0xFFU};

    mutable SRWLOCK      cfgLock_{};
    GamepadMappingConfig cfg_{};

    // Gamepad -> KBM hot state
    mutable SRWLOCK                    gpToKbmLock_{};
    std::array<uint16_t, kNumHeldRoles> heldRoleVk_{};
    double                             mouseAccumX_{0.0};
    double                             mouseAccumY_{0.0};
    uint64_t                           lastSampleTsc_{0ULL};

    // KBM -> Virtual Gamepad state
    mutable SRWLOCK                                virtualGpLock_{};
    std::array<VirtualSourceSlot, kMaxVirtualSources> virtualSources_{};
    float    kbmMouseStickX_{0.0f};
    float    kbmMouseStickY_{0.0f};
    uint16_t virtualButtons_{0U};
    uint8_t  virtualLt_{0U};
    uint8_t  virtualRt_{0U};
    int16_t  virtualLx_{0};
    int16_t  virtualLy_{0};
    int16_t  virtualRx_{0};
    int16_t  virtualRy_{0};
    uint32_t lastVirtualRuleIdx_{0xFFFFFFFFU};
    bool     virtualStateDirty_{false};
};

} // namespace mask::gamepad
