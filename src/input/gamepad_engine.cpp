#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "input/gamepad_engine.hpp"

#include <intrin.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

namespace mask::gamepad {

namespace {

[[nodiscard]] constexpr float ClampFloat(float v, float lo, float hi) noexcept {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

[[nodiscard]] inline uint8_t ComputeHighestLayer(const mask::core::EngineSharedState& state) noexcept {
    uint32_t mask = state.activeLayerMask.load(std::memory_order_acquire) | 1U;
    const uint8_t legacy = state.activeRemapLayer.load(std::memory_order_acquire);
    if (legacy < mask::core::kMaxLayers) {
        mask |= (1U << legacy);
    }
    unsigned long highest = 0;
    if (mask != 0U && _BitScanReverse(&highest, mask)) {
        return static_cast<uint8_t>(highest);
    }
    return 0U;
}

[[nodiscard]] inline int16_t NormFloatToAxisS16(float v) noexcept {
    const float clamped = ClampFloat(v, -1.0f, 1.0f);
    if (clamped >= 0.0f) {
        const long scaled = std::lround(static_cast<double>(clamped) * 32767.0);
        return static_cast<int16_t>(std::clamp(scaled, 0L, 32767L));
    }
    const long scaled = std::lround(static_cast<double>(clamped) * 32768.0);
    return static_cast<int16_t>(std::clamp(scaled, -32768L, 0L));
}

[[nodiscard]] inline uint8_t NormFloatToTriggerU8(float v) noexcept {
    const float clamped = ClampFloat(v, 0.0f, 1.0f);
    const long scaled = std::lround(static_cast<double>(clamped) * 255.0);
    return static_cast<uint8_t>(std::clamp(scaled, 0L, 255L));
}

[[nodiscard]] constexpr uint8_t MapDeviceIdToSlot(const APP_LOCAL_DEVICE_ID& id) noexcept {
    uint32_t h = 2166136261U;
    for (size_t i = 0U; i < sizeof(id.value); ++i) {
        h ^= static_cast<uint32_t>(id.value[i]);
        h *= 16777619U;
    }
    return static_cast<uint8_t>(h & 0x0FU);
}

constexpr uint32_t kRuleSourceTag   = 0x10000000U;
constexpr uint32_t kKbmVkSourceTag  = 0x20000000U;
constexpr uint32_t kManualButtonTag = 0x30000000U;

} // namespace

GamepadEngine::GamepadEngine(
    mask::core::EngineSharedState& sharedState,
    mask::input::InputDispatcher* dispatcher
) noexcept
    : sharedState_(sharedState)
    , dispatcher_(dispatcher) {
    InitializeSRWLock(&snapLock_);
    InitializeSRWLock(&cfgLock_);
    InitializeSRWLock(&gpToKbmLock_);
    InitializeSRWLock(&virtualGpLock_);
}

void GamepadEngine::SetDispatcher(mask::input::InputDispatcher* dispatcher) noexcept {
    dispatcher_.store(dispatcher, std::memory_order_release);
}

void GamepadEngine::SetSnapshotHolder(mask::runtime::CompiledSnapshotHolder* holder) noexcept {
    std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> acquired;
    uint64_t newGen = 0ULL;
    if (holder != nullptr) {
        newGen   = holder->PublishedGeneration();
        acquired = holder->AcquireSnapshot();
    }
    AcquireSRWLockExclusive(&snapLock_);
    snapshotHolder_ = holder;
    activeSnapshot_ = std::move(acquired);
    lastSyncedLayer_ = 0xFFU;
    ReleaseSRWLockExclusive(&snapLock_);
    cachedSnapshotGen_.store(newGen, std::memory_order_release);
    SyncFromActiveLayer(0ULL);
}

void GamepadEngine::SetCompiledSnapshot(std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> snapshot) noexcept {
    const uint64_t newGen = snapshot ? snapshot->generation : 0ULL;
    AcquireSRWLockExclusive(&snapLock_);
    snapshotHolder_  = nullptr;
    activeSnapshot_  = std::move(snapshot);
    lastSyncedLayer_ = 0xFFU;
    ReleaseSRWLockExclusive(&snapLock_);
    cachedSnapshotGen_.store(newGen, std::memory_order_release);
    SyncFromActiveLayer(0ULL);
}

void GamepadEngine::SyncFromActiveLayer(uint64_t nowTsc) noexcept {
    mask::runtime::CompiledSnapshotHolder* holder = nullptr;
    AcquireSRWLockShared(&snapLock_);
    holder = snapshotHolder_;
    ReleaseSRWLockShared(&snapLock_);

    bool genChanged = false;
    if (holder != nullptr) {
        const uint64_t pubGen = holder->PublishedGeneration();
        if (pubGen != cachedSnapshotGen_.load(std::memory_order_acquire)) {
            auto acquired = holder->AcquireSnapshot();
            AcquireSRWLockExclusive(&snapLock_);
            if (snapshotHolder_ == holder) {
                activeSnapshot_  = std::move(acquired);
                lastSyncedLayer_ = 0xFFU;
                cachedSnapshotGen_.store(pubGen, std::memory_order_release);
                genChanged = true;
            }
            ReleaseSRWLockExclusive(&snapLock_);
        }
    }

    const uint8_t highestLayer = ComputeHighestLayer(sharedState_);

    std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> snap;
    bool needSync = genChanged;
    AcquireSRWLockShared(&snapLock_);
    snap = activeSnapshot_;
    if (snap != nullptr && lastSyncedLayer_ != highestLayer) {
        needSync = true;
    }
    ReleaseSRWLockShared(&snapLock_);

    if (!snap || !needSync) {
        return;
    }

    AcquireSRWLockExclusive(&snapLock_);
    lastSyncedLayer_ = highestLayer;
    ReleaseSRWLockExclusive(&snapLock_);

    const auto& prof = snap->GetLayerGamepadProfile(highestLayer);
    bool wasEnabled  = false;
    AcquireSRWLockExclusive(&cfgLock_);
    wasEnabled                = cfg_.enabled;
    cfg_.enabled              = prof.enabled;
    cfg_.stickToWasd          = prof.stickToWasd;
    cfg_.outerSprintThreshold = ClampFloat(prof.outerSprintThreshold, 0.15f, 1.0f);
    cfg_.stickToMouse         = prof.stickToMouse;
    cfg_.gyroToMouse          = prof.gyroToMouse;
    cfg_.innerDeadzone        = ClampFloat(prof.innerDeadzone, 0.0f, 0.90f);
    cfg_.outerDeadzone        = ClampFloat(prof.outerDeadzone, cfg_.innerDeadzone + 0.02f, 1.0f);
    cfg_.responseGamma        = ClampFloat(prof.responseGamma, 0.1f, 8.0f);
    cfg_.dualStageTrigger     = prof.dualStageTrigger;
    cfg_.kbmToGamepad         = prof.kbmToGamepad;
    ReleaseSRWLockExclusive(&cfgLock_);

    if ((wasEnabled && !prof.enabled) || genChanged) {
        ResetState(nowTsc);
    } else {
        AcquireSRWLockExclusive(&gpToKbmLock_);
        mouseAccumX_ = 0.0;
        mouseAccumY_ = 0.0;
        ReleaseSRWLockExclusive(&gpToKbmLock_);
    }
}

void GamepadEngine::SetConfig(const GamepadMappingConfig& cfg) noexcept {
    bool wasEnabled = false;
    AcquireSRWLockExclusive(&cfgLock_);
    wasEnabled = cfg_.enabled;
    cfg_       = cfg;
    cfg_.innerDeadzone        = ClampFloat(cfg_.innerDeadzone, 0.0f, 0.90f);
    cfg_.outerDeadzone        = ClampFloat(cfg_.outerDeadzone, cfg_.innerDeadzone + 0.02f, 1.0f);
    cfg_.outerSprintThreshold = ClampFloat(cfg_.outerSprintThreshold, 0.15f, 1.0f);
    cfg_.responseGamma        = ClampFloat(cfg_.responseGamma, 0.1f, 8.0f);
    cfg_.triggerSoftThreshold = ClampFloat(cfg_.triggerSoftThreshold, 0.01f, 0.94f);
    cfg_.triggerFullThreshold = ClampFloat(cfg_.triggerFullThreshold, cfg_.triggerSoftThreshold + 0.04f, 1.0f);
    ReleaseSRWLockExclusive(&cfgLock_);

    if (wasEnabled && !cfg.enabled) {
        ResetState(0ULL);
    }
}

GamepadMappingConfig GamepadEngine::GetConfig() const noexcept {
    AcquireSRWLockShared(&cfgLock_);
    const GamepadMappingConfig copy = cfg_;
    ReleaseSRWLockShared(&cfgLock_);
    return copy;
}

void GamepadEngine::ResetState(uint64_t nowTsc) noexcept {
    if (nowTsc == 0ULL) {
        unsigned int aux = 0;
        nowTsc = __rdtscp(&aux);
    }

    std::array<uint16_t, kNumHeldRoles> toRelease{};
    AcquireSRWLockExclusive(&gpToKbmLock_);
    toRelease      = heldRoleVk_;
    heldRoleVk_    = {};
    mouseAccumX_   = 0.0;
    mouseAccumY_   = 0.0;
    lastSampleTsc_ = 0ULL;
    ReleaseSRWLockExclusive(&gpToKbmLock_);

    for (const uint16_t vk : toRelease) {
        if (vk != 0U) {
            EmitKbmKey(vk, false, nowTsc);
        }
    }

    bool hadVirtualNonZero = false;
    AcquireSRWLockExclusive(&virtualGpLock_);
    hadVirtualNonZero = (virtualButtons_ != 0U || virtualLt_ != 0U || virtualRt_ != 0U ||
                         virtualLx_ != 0 || virtualLy_ != 0 || virtualRx_ != 0 || virtualRy_ != 0);
    virtualSources_    = {};
    kbmMouseStickX_    = 0.0f;
    kbmMouseStickY_    = 0.0f;
    virtualButtons_    = 0U;
    virtualLt_         = 0U;
    virtualRt_         = 0U;
    virtualLx_         = 0;
    virtualLy_         = 0;
    virtualRx_         = 0;
    virtualRy_         = 0;
    lastVirtualRuleIdx_ = 0xFFFFFFFFU;
    virtualStateDirty_ = hadVirtualNonZero;
    ReleaseSRWLockExclusive(&virtualGpLock_);

    if (hadVirtualNonZero && dispatcher_.load(std::memory_order_acquire) != nullptr) {
        (void)FlushVirtualGamepadFrame(false, nowTsc, nullptr, nullptr);
    }
}

uint16_t GamepadEngine::ConvertGameInputButtons(uint32_t giButtons) noexcept {
    uint16_t out = 0U;
    if ((giButtons & GameInputGamepadDPadUp) != 0U)          out |= 0x0001U;
    if ((giButtons & GameInputGamepadDPadDown) != 0U)        out |= 0x0002U;
    if ((giButtons & GameInputGamepadDPadLeft) != 0U)        out |= 0x0004U;
    if ((giButtons & GameInputGamepadDPadRight) != 0U)       out |= 0x0008U;
    if ((giButtons & GameInputGamepadMenu) != 0U)            out |= 0x0010U;
    if ((giButtons & GameInputGamepadView) != 0U)            out |= 0x0020U;
    if ((giButtons & GameInputGamepadLeftThumbstick) != 0U)  out |= 0x0040U;
    if ((giButtons & GameInputGamepadRightThumbstick) != 0U) out |= 0x0080U;
    if ((giButtons & GameInputGamepadLeftShoulder) != 0U)    out |= 0x0100U;
    if ((giButtons & GameInputGamepadRightShoulder) != 0U)   out |= 0x0200U;
    if ((giButtons & GameInputGamepadA) != 0U)               out |= 0x1000U;
    if ((giButtons & GameInputGamepadB) != 0U)               out |= 0x2000U;
    if ((giButtons & GameInputGamepadX) != 0U)               out |= 0x4000U;
    if ((giButtons & GameInputGamepadY) != 0U)               out |= 0x8000U;
    return out;
}

GamepadInputSample GamepadEngine::FromGameInputReading(
    const GameInputGamepadState& gp,
    const GameInputMotionState* motion,
    uint8_t deviceSlot
) noexcept {
    GamepadInputSample s{};
    s.buttons      = ConvertGameInputButtons(static_cast<uint32_t>(gp.buttons));
    s.leftTrigger  = std::isfinite(gp.leftTrigger)  ? ClampFloat(gp.leftTrigger, 0.0f, 1.0f)  : 0.0f;
    s.rightTrigger = std::isfinite(gp.rightTrigger) ? ClampFloat(gp.rightTrigger, 0.0f, 1.0f) : 0.0f;
    s.leftStickX   = std::isfinite(gp.leftThumbstickX)  ? ClampFloat(gp.leftThumbstickX, -1.0f, 1.0f)  : 0.0f;
    s.leftStickY   = std::isfinite(gp.leftThumbstickY)  ? ClampFloat(gp.leftThumbstickY, -1.0f, 1.0f)  : 0.0f;
    s.rightStickX  = std::isfinite(gp.rightThumbstickX) ? ClampFloat(gp.rightThumbstickX, -1.0f, 1.0f) : 0.0f;
    s.rightStickY  = std::isfinite(gp.rightThumbstickY) ? ClampFloat(gp.rightThumbstickY, -1.0f, 1.0f) : 0.0f;
    s.deviceSlot   = deviceSlot & 0x0FU;
    if (motion != nullptr) {
        s.hasMotion = true;
        // GameInput motion coordinate system: +X right, +Y up -> turning controller right gives negative Y angularVelocity;
        // pitching controller nose-up gives positive X angularVelocity.
        s.gyroYawRadPerSec   = std::isfinite(motion->angularVelocityY) ? -motion->angularVelocityY : 0.0f;
        s.gyroPitchRadPerSec = std::isfinite(motion->angularVelocityX) ?  motion->angularVelocityX : 0.0f;
    }
    return s;
}

bool GamepadEngine::PollGamepads(uint64_t nowTsc) noexcept {
    IGameInput* gi = mask::input::GameInputGlobalContext::gameInputInstance.load(std::memory_order_acquire);
    if (gi == nullptr) {
        return false;
    }
    return PollGamepads(gi, nowTsc);
}

bool GamepadEngine::PollGamepads(IGameInput* gameInput, uint64_t nowTsc) noexcept {
    if (gameInput == nullptr) {
        return false;
    }

    SyncFromActiveLayer(nowTsc);
    const GamepadMappingConfig cfg = GetConfig();
    if (!cfg.enabled) {
        return false;
    }

    IGameInputReading* reading = nullptr;
    if (FAILED(gameInput->GetCurrentReading(GameInputKindGamepad, nullptr, &reading)) || reading == nullptr) {
        return false;
    }

    IGameInputDevice* dev = nullptr;
    reading->GetDevice(&dev);
    if (dev != nullptr) {
        if (mask::input::IsSyntheticVirtualDevice(dev)) {
            dev->Release();
            reading->Release();
            return false;
        }
    }

    bool supportsMotion = false;
    uint8_t slot        = 0U;
    if (dev != nullptr) {
        const GameInputDeviceInfo* devInfo = dev->GetDeviceInfo();
        if (devInfo != nullptr) {
            slot = MapDeviceIdToSlot(devInfo->deviceId);
            supportsMotion =
                ((devInfo->supportedInput & GameInputKindMotion) != 0) &&
                (devInfo->motionInfo != nullptr) &&
                (devInfo->motionInfo->maxAngularVelocity > 0.0f);
        }
    }

    GameInputGamepadState gpState{};
    const bool gotGp = reading->GetGamepadState(&gpState);
    GameInputMotionState motionState{};
    bool gotMotion = false;
    if (gotGp && supportsMotion && cfg.gyroToMouse) {
        gotMotion = reading->GetMotionState(&motionState);
    }

    if (dev != nullptr) {
        dev->Release();
    }
    reading->Release();

    if (!gotGp) {
        return false;
    }

    if (nowTsc == 0ULL) {
        unsigned int aux = 0;
        nowTsc = __rdtscp(&aux);
    }

    const GamepadInputSample sample = FromGameInputReading(gpState, gotMotion ? &motionState : nullptr, slot);
    ProcessGamepadSample(sample, nowTsc);
    return true;
}

void GamepadEngine::ProcessGamepadSample(const GamepadInputSample& sample, uint64_t nowTsc) noexcept {
    SyncFromActiveLayer(nowTsc);

    if (nowTsc == 0ULL) {
        unsigned int aux = 0;
        nowTsc = __rdtscp(&aux);
    }

    const GamepadMappingConfig cfg = GetConfig();
    if (!cfg.enabled) {
        ResetState(nowTsc);
        return;
    }

    // 1. Left Stick -> WASD + Outer-Ring Sprint
    bool wantW = false;
    bool wantA = false;
    bool wantS = false;
    bool wantD = false;
    bool wantSprint = false;

    if (cfg.stickToWasd) {
        const float lx = ClampFloat(sample.leftStickX, -1.0f, 1.0f);
        const float ly = ClampFloat(sample.leftStickY, -1.0f, 1.0f);
        const float lsMag = std::hypot(lx, ly);
        if (lsMag > cfg.innerDeadzone) {
            const float span = std::max(0.02f, cfg.outerDeadzone - cfg.innerDeadzone);
            const float normMag = ClampFloat((lsMag - cfg.innerDeadzone) / span, 0.0f, 1.0f);
            const float scale = (lsMag > 1e-5f) ? (normMag / lsMag) : 0.0f;
            const float nx = lx * scale;
            const float ny = ly * scale;
            constexpr float kDirThreshold = 0.35f;
            wantW = (ny >= kDirThreshold);
            wantS = (ny <= -kDirThreshold);
            wantD = (nx >= kDirThreshold);
            wantA = (nx <= -kDirThreshold);
            wantSprint = (lsMag >= cfg.outerSprintThreshold) && (cfg.sprintVk != 0U);
        }
    }

    UpdateHeldRoleVk(HeldRole::WasdW, cfg.wasdUpVk, wantW, nowTsc);
    UpdateHeldRoleVk(HeldRole::WasdA, cfg.wasdLeftVk, wantA, nowTsc);
    UpdateHeldRoleVk(HeldRole::WasdS, cfg.wasdDownVk, wantS, nowTsc);
    UpdateHeldRoleVk(HeldRole::WasdD, cfg.wasdRightVk, wantD, nowTsc);
    UpdateHeldRoleVk(HeldRole::Sprint, cfg.sprintVk, wantSprint, nowTsc);

    // 2. Right Stick & Gyro -> Relative Mouse (inner/outer deadzones + responseGamma + sub-pixel accumulator)
    int32_t outDx = 0;
    int32_t outDy = 0;
    AcquireSRWLockExclusive(&gpToKbmLock_);
    if (!cfg.stickToMouse && !cfg.gyroToMouse) {
        mouseAccumX_ = 0.0;
        mouseAccumY_ = 0.0;
    } else {
        double floatDx = 0.0;
        double floatDy = 0.0;

        if (cfg.stickToMouse) {
            const float rx = ClampFloat(sample.rightStickX, -1.0f, 1.0f);
            const float ry = ClampFloat(sample.rightStickY, -1.0f, 1.0f);
            const float rsMag = std::hypot(rx, ry);
            if (rsMag > cfg.innerDeadzone) {
                const float span = std::max(0.02f, cfg.outerDeadzone - cfg.innerDeadzone);
                const float normMag = ClampFloat((rsMag - cfg.innerDeadzone) / span, 0.0f, 1.0f);
                const double curved = std::pow(
                    static_cast<double>(normMag),
                    static_cast<double>(cfg.responseGamma));
                const double ux = static_cast<double>(rx) / static_cast<double>(rsMag);
                const double uy = static_cast<double>(ry) / static_cast<double>(rsMag);
                floatDx += ux * curved * static_cast<double>(cfg.stickSensX);
                floatDy += (-uy) * curved * static_cast<double>(cfg.stickSensY);
            }
        }

        if (cfg.gyroToMouse && sample.hasMotion) {
            const float yaw   = std::isfinite(sample.gyroYawRadPerSec) ? sample.gyroYawRadPerSec : 0.0f;
            const float pitch = std::isfinite(sample.gyroPitchRadPerSec) ? sample.gyroPitchRadPerSec : 0.0f;
            const float gMag  = std::hypot(yaw, pitch);
            if (gMag > cfg.gyroDeadzoneRadPerSec) {
                const double gScale = static_cast<double>(gMag - cfg.gyroDeadzoneRadPerSec) /
                                      static_cast<double>(gMag);
                floatDx += static_cast<double>(yaw) * gScale * static_cast<double>(cfg.gyroYawSens);
                floatDy += static_cast<double>(-pitch) * gScale * static_cast<double>(cfg.gyroPitchSens);
            }
        }

        const double totalX = floatDx + mouseAccumX_;
        const double totalY = floatDy + mouseAccumY_;
        outDx = static_cast<int32_t>(std::trunc(totalX));
        outDy = static_cast<int32_t>(std::trunc(totalY));
        mouseAccumX_ = totalX - static_cast<double>(outDx);
        mouseAccumY_ = totalY - static_cast<double>(outDy);
    }
    lastSampleTsc_ = nowTsc;
    ReleaseSRWLockExclusive(&gpToKbmLock_);

    if (outDx != 0 || outDy != 0) {
        EmitKbmMouseDelta(outDx, outDy, nowTsc);
    }

    // 3. Dual-stage analog triggers (Soft pull -> Action A / Full pull -> Action B)
    const float lt = ClampFloat(sample.leftTrigger, 0.0f, 1.0f);
    const float rt = ClampFloat(sample.rightTrigger, 0.0f, 1.0f);
    const bool wantLtFull = cfg.dualStageTrigger && (lt >= cfg.triggerFullThreshold);
    const bool wantLtSoft = cfg.dualStageTrigger && (lt >= cfg.triggerSoftThreshold) &&
                            (!cfg.dualStageExclusive || !wantLtFull);
    const bool wantRtFull = cfg.dualStageTrigger && (rt >= cfg.triggerFullThreshold);
    const bool wantRtSoft = cfg.dualStageTrigger && (rt >= cfg.triggerSoftThreshold) &&
                            (!cfg.dualStageExclusive || !wantRtFull);

    // Release soft before pressing full if exclusive (clean ordering); otherwise press/release normally.
    UpdateHeldRoleVk(HeldRole::LtSoft, cfg.ltSoftVk, wantLtSoft, nowTsc);
    UpdateHeldRoleVk(HeldRole::LtFull, cfg.ltFullVk, wantLtFull, nowTsc);
    UpdateHeldRoleVk(HeldRole::RtSoft, cfg.rtSoftVk, wantRtSoft, nowTsc);
    UpdateHeldRoleVk(HeldRole::RtFull, cfg.rtFullVk, wantRtFull, nowTsc);

    // 4. Optional digital button -> VK mapping
    for (size_t bit = 0U; bit < 16U; ++bit) {
        const auto role = static_cast<HeldRole>(static_cast<size_t>(HeldRole::BtnBase) + bit);
        const uint16_t vk = cfg.buttonToVk[bit];
        const bool down = (vk != 0U) && ((sample.buttons & (1U << bit)) != 0U);
        UpdateHeldRoleVk(role, vk, down, nowTsc);
    }

    if (sharedState_.inspectorEnabled.load(std::memory_order_acquire) && sample.buttons != 0U) {
        mask::core::InspectorEvent ev{};
        ev.timestampTsc   = nowTsc;
        ev.matchedRuleIdx = -1;
        ev.rawVk          = 0U;
        ev.isDown         = true;
        ev.activeLayer    = ComputeHighestLayer(sharedState_);
        ev.deviceSlot     = sample.deviceSlot;
        ev.outputKind     = static_cast<uint8_t>(mask::core::OutputBatchKind::Gamepad);
        ev.simulated      = sharedState_.simulateOnly.load(std::memory_order_acquire);
        ev.batchCount     = 1U;
        ev.SetSummary(L"GamepadInput");
        sharedState_.TryPushInspectorEvent(ev);
    }
}

void GamepadEngine::UpdateHeldRoleVk(HeldRole role, uint16_t vk, bool wantDown, uint64_t nowTsc) noexcept {
    const size_t idx = static_cast<size_t>(role);
    if (idx >= kNumHeldRoles) {
        return;
    }
    const uint16_t normalizedVk = static_cast<uint16_t>(vk & 0xFFU);
    uint16_t releaseVk = 0U;
    uint16_t pressVk   = 0U;

    AcquireSRWLockExclusive(&gpToKbmLock_);
    const uint16_t curVk = heldRoleVk_[idx];
    const uint16_t targetVk = (wantDown && normalizedVk != 0U) ? normalizedVk : 0U;
    if (curVk != targetVk) {
        if (curVk != 0U) {
            bool stillHeldInOtherRole = false;
            for (size_t i = 0U; i < kNumHeldRoles; ++i) {
                if (i != idx && heldRoleVk_[i] == curVk) {
                    stillHeldInOtherRole = true;
                    break;
                }
            }
            if (!stillHeldInOtherRole) {
                releaseVk = curVk;
            }
        }
        heldRoleVk_[idx] = targetVk;
        if (targetVk != 0U) {
            bool alreadyHeldInOtherRole = false;
            for (size_t i = 0U; i < kNumHeldRoles; ++i) {
                if (i != idx && heldRoleVk_[i] == targetVk) {
                    alreadyHeldInOtherRole = true;
                    break;
                }
            }
            if (!alreadyHeldInOtherRole) {
                pressVk = targetVk;
            }
        }
    }
    ReleaseSRWLockExclusive(&gpToKbmLock_);

    if (releaseVk != 0U) {
        EmitKbmKey(releaseVk, false, nowTsc);
    }
    if (pressVk != 0U) {
        EmitKbmKey(pressVk, true, nowTsc);
    }
}

void GamepadEngine::EmitKbmKey(uint16_t vk, bool isDown, uint64_t nowTsc) noexcept {
    const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
    if (b == 0U) {
        return;
    }
    if (mask::input::InputDispatcher* disp = dispatcher_.load(std::memory_order_acquire)) {
        (void)disp->DispatchKeyTransition(b, isDown);
        disp->FlushBatchWake();
        return;
    }
    mask::core::AuxOutputCommand cmd{};
    cmd.timestampTsc = nowTsc;
    cmd.vk           = b;
    cmd.kind         = static_cast<uint8_t>(isDown ? mask::core::AuxActionKind::KeyDown : mask::core::AuxActionKind::KeyUp);
    if (sharedState_.auxOutputQueue.try_push(cmd)) {
        mask::input::WakeEngine();
    }
}

void GamepadEngine::EmitKbmMouseDelta(int32_t dx, int32_t dy, uint64_t nowTsc) noexcept {
    if (dx == 0 && dy == 0) {
        return;
    }
    if (mask::input::InputDispatcher* disp = dispatcher_.load(std::memory_order_acquire)) {
        (void)disp->DispatchMouseMoveUncoalesced(dx, dy);
        disp->FlushBatchWake();
        return;
    }
    mask::core::AuxOutputCommand cmd{};
    cmd.timestampTsc = nowTsc;
    cmd.vk           = 0U;
    cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::MouseMoveRel);
    cmd.argX         = dx;
    cmd.argY         = dy;
    if (sharedState_.auxOutputQueue.try_push(cmd)) {
        mask::input::WakeEngine();
    }
}

GamepadEngine::VirtualSourceSlot* GamepadEngine::FindOrAllocSourceSlotLocked(uint32_t sourceId) noexcept {
    for (auto& slot : virtualSources_) {
        if (slot.active && slot.sourceId == sourceId) {
            return &slot;
        }
    }
    for (auto& slot : virtualSources_) {
        if (!slot.active) {
            slot          = VirtualSourceSlot{};
            slot.active   = true;
            slot.sourceId = sourceId;
            return &slot;
        }
    }
    return nullptr;
}

void GamepadEngine::RecomputeVirtualGamepadStateLocked() noexcept {
    uint32_t buttons = 0U;
    float lsX = 0.0f;
    float lsY = 0.0f;
    float rsX = kbmMouseStickX_;
    float rsY = kbmMouseStickY_;
    float lt  = 0.0f;
    float rt  = 0.0f;

    for (auto& slot : virtualSources_) {
        if (!slot.active) {
            continue;
        }
        buttons |= slot.buttonMask;
        lsX += slot.lsX;
        lsY += slot.lsY;
        rsX += slot.rsX;
        rsY += slot.rsY;
        lt   = std::max(lt, slot.lt);
        rt   = std::max(rt, slot.rt);

        if (slot.buttonMask == 0U &&
            slot.lsX == 0.0f && slot.lsY == 0.0f &&
            slot.rsX == 0.0f && slot.rsY == 0.0f &&
            slot.lt == 0.0f && slot.rt == 0.0f) {
            slot.active = false;
        }
    }

    const uint16_t newBtn = static_cast<uint16_t>(buttons & 0xFFFFU);
    const uint8_t  newLt  = NormFloatToTriggerU8(lt);
    const uint8_t  newRt  = NormFloatToTriggerU8(rt);
    const int16_t  newLx  = NormFloatToAxisS16(lsX);
    const int16_t  newLy  = NormFloatToAxisS16(lsY);
    const int16_t  newRx  = NormFloatToAxisS16(rsX);
    const int16_t  newRy  = NormFloatToAxisS16(rsY);

    if (newBtn != virtualButtons_ ||
        newLt != virtualLt_ || newRt != virtualRt_ ||
        newLx != virtualLx_ || newLy != virtualLy_ ||
        newRx != virtualRx_ || newRy != virtualRy_) {
        virtualButtons_    = newBtn;
        virtualLt_         = newLt;
        virtualRt_         = newRt;
        virtualLx_         = newLx;
        virtualLy_         = newLy;
        virtualRx_         = newRx;
        virtualRy_         = newRy;
        virtualStateDirty_ = true;
    }
}

void GamepadEngine::SetButton(uint16_t buttonMask, bool pressed, uint32_t ruleIndex) noexcept {
    if (buttonMask == 0U) {
        return;
    }
    const uint32_t srcId = kManualButtonTag | (ruleIndex & 0x0FFFFFFFU);
    AcquireSRWLockExclusive(&virtualGpLock_);
    if (VirtualSourceSlot* slot = FindOrAllocSourceSlotLocked(srcId)) {
        if (pressed) {
            slot->buttonMask |= buttonMask;
        } else {
            slot->buttonMask &= ~buttonMask;
        }
    }
    lastVirtualRuleIdx_ = ruleIndex;
    RecomputeVirtualGamepadStateLocked();
    ReleaseSRWLockExclusive(&virtualGpLock_);
}

void GamepadEngine::SetAxis(mask::rules::GamepadOutputTarget axisTarget, float value, uint32_t sourceId) noexcept {
    const float clamped = ClampFloat(value, -1.0f, 1.0f);
    AcquireSRWLockExclusive(&virtualGpLock_);
    if (VirtualSourceSlot* slot = FindOrAllocSourceSlotLocked(sourceId)) {
        switch (axisTarget) {
        case mask::rules::GamepadOutputTarget::LeftStickX:  slot->lsX = clamped; break;
        case mask::rules::GamepadOutputTarget::LeftStickY:  slot->lsY = clamped; break;
        case mask::rules::GamepadOutputTarget::RightStickX: slot->rsX = clamped; break;
        case mask::rules::GamepadOutputTarget::RightStickY: slot->rsY = clamped; break;
        default: break;
        }
    }
    RecomputeVirtualGamepadStateLocked();
    ReleaseSRWLockExclusive(&virtualGpLock_);
}

void GamepadEngine::SetTrigger(bool isRightTrigger, float value, uint32_t sourceId) noexcept {
    const float clamped = ClampFloat(value, 0.0f, 1.0f);
    AcquireSRWLockExclusive(&virtualGpLock_);
    if (VirtualSourceSlot* slot = FindOrAllocSourceSlotLocked(sourceId)) {
        if (isRightTrigger) {
            slot->rt = clamped;
        } else {
            slot->lt = clamped;
        }
    }
    RecomputeVirtualGamepadStateLocked();
    ReleaseSRWLockExclusive(&virtualGpLock_);
}

void GamepadEngine::ApplyCompiledGamepadAction(
    const mask::runtime::CompiledAction& action,
    bool isDown,
    uint16_t sourceVk,
    uint32_t ruleIndex
) noexcept {
    if (action.kind != mask::rules::ActionNodeKind::GamepadOutput) {
        return;
    }
    const auto target = static_cast<mask::rules::GamepadOutputTarget>(action.subMode);
    const uint32_t sourceId = kRuleSourceTag | ((ruleIndex & 0xFFFFU) << 8) | (sourceVk & 0xFFU);

    AcquireSRWLockExclusive(&virtualGpLock_);
    if (VirtualSourceSlot* slot = FindOrAllocSourceSlotLocked(sourceId)) {
        const uint16_t btnMask = static_cast<uint16_t>(action.auxParamA & 0xFFFF);
        const float val = std::isfinite(action.floatVal) ? action.floatVal : 0.0f;
        switch (target) {
        case mask::rules::GamepadOutputTarget::Button:
            if (isDown) {
                slot->buttonMask |= btnMask;
            } else {
                slot->buttonMask &= ~btnMask;
            }
            break;
        case mask::rules::GamepadOutputTarget::LeftStickX:
            slot->lsX = isDown ? ClampFloat(val, -1.0f, 1.0f) : 0.0f;
            break;
        case mask::rules::GamepadOutputTarget::LeftStickY:
            slot->lsY = isDown ? ClampFloat(val, -1.0f, 1.0f) : 0.0f;
            break;
        case mask::rules::GamepadOutputTarget::RightStickX:
            slot->rsX = isDown ? ClampFloat(val, -1.0f, 1.0f) : 0.0f;
            break;
        case mask::rules::GamepadOutputTarget::RightStickY:
            slot->rsY = isDown ? ClampFloat(val, -1.0f, 1.0f) : 0.0f;
            break;
        case mask::rules::GamepadOutputTarget::LeftTrigger:
            slot->lt = isDown ? ClampFloat(val, 0.0f, 1.0f) : 0.0f;
            break;
        case mask::rules::GamepadOutputTarget::RightTrigger:
            slot->rt = isDown ? ClampFloat(val, 0.0f, 1.0f) : 0.0f;
            break;
        default:
            break;
        }
    }
    lastVirtualRuleIdx_ = ruleIndex;
    RecomputeVirtualGamepadStateLocked();
    ReleaseSRWLockExclusive(&virtualGpLock_);
}

void GamepadEngine::OnKbmKeyTransition(uint16_t vk, bool isDown) noexcept {
    const GamepadMappingConfig cfg = GetConfig();
    if (!cfg.enabled || !cfg.kbmToGamepad) {
        return;
    }
    const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
    if (b == 0U) {
        return;
    }
    const uint32_t srcId = kKbmVkSourceTag | b;

    if (cfg.kbmWasdToLeftStick) {
        if (b == (cfg.wasdUpVk & 0xFFU))    { SetAxis(mask::rules::GamepadOutputTarget::LeftStickY, isDown ?  1.0f : 0.0f, srcId); return; }
        if (b == (cfg.wasdDownVk & 0xFFU))  { SetAxis(mask::rules::GamepadOutputTarget::LeftStickY, isDown ? -1.0f : 0.0f, srcId); return; }
        if (b == (cfg.wasdLeftVk & 0xFFU))  { SetAxis(mask::rules::GamepadOutputTarget::LeftStickX, isDown ? -1.0f : 0.0f, srcId); return; }
        if (b == (cfg.wasdRightVk & 0xFFU)) { SetAxis(mask::rules::GamepadOutputTarget::LeftStickX, isDown ?  1.0f : 0.0f, srcId); return; }
    }
    if (cfg.kbmArrowsToRightStick) {
        if (b == VK_UP)    { SetAxis(mask::rules::GamepadOutputTarget::RightStickY, isDown ?  1.0f : 0.0f, srcId); return; }
        if (b == VK_DOWN)  { SetAxis(mask::rules::GamepadOutputTarget::RightStickY, isDown ? -1.0f : 0.0f, srcId); return; }
        if (b == VK_LEFT)  { SetAxis(mask::rules::GamepadOutputTarget::RightStickX, isDown ? -1.0f : 0.0f, srcId); return; }
        if (b == VK_RIGHT) { SetAxis(mask::rules::GamepadOutputTarget::RightStickX, isDown ?  1.0f : 0.0f, srcId); return; }
    }
    if (b == (cfg.kbmLeftTriggerVk & 0xFFU) && cfg.kbmLeftTriggerVk != 0U) {
        SetTrigger(false, isDown ? 1.0f : 0.0f, srcId);
        return;
    }
    if (b == (cfg.kbmRightTriggerVk & 0xFFU) && cfg.kbmRightTriggerVk != 0U) {
        SetTrigger(true, isDown ? 1.0f : 0.0f, srcId);
        return;
    }

    uint16_t btnMask = 0U;
    if (b == (cfg.kbmButtonAVk & 0xFFU))       btnMask = 0x1000U;
    else if (b == (cfg.kbmButtonBVk & 0xFFU))  btnMask = 0x2000U;
    else if (b == (cfg.kbmButtonXVk & 0xFFU))  btnMask = 0x4000U;
    else if (b == (cfg.kbmButtonYVk & 0xFFU))  btnMask = 0x8000U;
    else if (b == (cfg.kbmButtonLbVk & 0xFFU)) btnMask = 0x0100U;
    else if (b == (cfg.kbmButtonRbVk & 0xFFU)) btnMask = 0x0200U;

    if (btnMask != 0U) {
        SetButton(btnMask, isDown, b);
    }
}

void GamepadEngine::OnKbmMouseDelta(int32_t dx, int32_t dy) noexcept {
    const GamepadMappingConfig cfg = GetConfig();
    if (!cfg.enabled || !cfg.kbmToGamepad || !cfg.kbmMouseToRightStick) {
        return;
    }
    AcquireSRWLockExclusive(&virtualGpLock_);
    kbmMouseStickX_ = ClampFloat(static_cast<float>(dx) * cfg.kbmMouseStickScale, -1.0f, 1.0f);
    kbmMouseStickY_ = ClampFloat(static_cast<float>(-dy) * cfg.kbmMouseStickScale, -1.0f, 1.0f);
    RecomputeVirtualGamepadStateLocked();
    ReleaseSRWLockExclusive(&virtualGpLock_);
}

void GamepadEngine::TickKbmMouseDecay() noexcept {
    const GamepadMappingConfig cfg = GetConfig();
    AcquireSRWLockExclusive(&virtualGpLock_);
    if (kbmMouseStickX_ != 0.0f || kbmMouseStickY_ != 0.0f) {
        kbmMouseStickX_ *= cfg.kbmMouseDecayPerSample;
        kbmMouseStickY_ *= cfg.kbmMouseDecayPerSample;
        if (std::fabs(kbmMouseStickX_) < 0.005f) kbmMouseStickX_ = 0.0f;
        if (std::fabs(kbmMouseStickY_) < 0.005f) kbmMouseStickY_ = 0.0f;
        RecomputeVirtualGamepadStateLocked();
    }
    ReleaseSRWLockExclusive(&virtualGpLock_);
}

mask::core::OutputBatchItem GamepadEngine::BuildCurrentBatchItem(
    uint64_t nowTsc,
    uint32_t ruleIndex
) const noexcept {
    if (nowTsc == 0ULL) {
        unsigned int aux = 0;
        nowTsc = __rdtscp(&aux);
    }
    AcquireSRWLockShared(&virtualGpLock_);
    const uint16_t btn = virtualButtons_;
    const uint8_t  lt  = virtualLt_;
    const uint8_t  rt  = virtualRt_;
    const int16_t  lx  = virtualLx_;
    const int16_t  ly  = virtualLy_;
    const int16_t  rx  = virtualRx_;
    const int16_t  ry  = virtualRy_;
    const uint32_t rIdx = (ruleIndex != 0xFFFFFFFFU) ? ruleIndex : lastVirtualRuleIdx_;
    ReleaseSRWLockShared(&virtualGpLock_);

    const bool sim = sharedState_.simulateOnly.load(std::memory_order_acquire);
    return mask::core::OutputBatchItem::MakeGamepad(
        btn, lt, rt, lx, ly, rx, ry, nowTsc, 0ULL, rIdx, 0U, sim);
}

bool GamepadEngine::FlushVirtualGamepadFrame(
    bool forceEmit,
    uint64_t nowTsc,
    mask::core::OutputBatchItem* outItem,
    mask::input::InputDispatcher* explicitDispatcher
) noexcept {
    if (nowTsc == 0ULL) {
        unsigned int aux = 0;
        nowTsc = __rdtscp(&aux);
    }

    uint16_t btn = 0U;
    uint8_t  lt  = 0U;
    uint8_t  rt  = 0U;
    int16_t  lx  = 0;
    int16_t  ly  = 0;
    int16_t  rx  = 0;
    int16_t  ry  = 0;
    uint32_t rIdx = 0xFFFFFFFFU;
    bool wasDirty = false;

    AcquireSRWLockExclusive(&virtualGpLock_);
    wasDirty = virtualStateDirty_;
    if (wasDirty || forceEmit) {
        btn  = virtualButtons_;
        lt   = virtualLt_;
        rt   = virtualRt_;
        lx   = virtualLx_;
        ly   = virtualLy_;
        rx   = virtualRx_;
        ry   = virtualRy_;
        rIdx = lastVirtualRuleIdx_;
        virtualStateDirty_ = false;
    }
    ReleaseSRWLockExclusive(&virtualGpLock_);

    if (!wasDirty && !forceEmit) {
        return false;
    }

    const bool sim = sharedState_.simulateOnly.load(std::memory_order_acquire);
    const mask::core::OutputBatchItem item = mask::core::OutputBatchItem::MakeGamepad(
        btn, lt, rt, lx, ly, rx, ry, nowTsc, 0ULL, rIdx, 0U, sim);
    if (outItem != nullptr) {
        *outItem = item;
    }

    mask::input::InputDispatcher* disp =
        (explicitDispatcher != nullptr) ? explicitDispatcher : dispatcher_.load(std::memory_order_acquire);
    if (disp != nullptr) {
        const int32_t signedRule = (rIdx == 0xFFFFFFFFU) ? -1 : static_cast<int32_t>(rIdx);
        const bool ok = disp->DispatchGamepadState(btn, lt, rt, lx, ly, rx, ry, signedRule, 0U);
        disp->FlushBatchWake();
        return ok;
    }
    return true;
}

bool GamepadEngine::RunGamepadSelfTest() noexcept {
    std::unique_ptr<mask::core::EngineSharedState> state(new (std::nothrow) mask::core::EngineSharedState());
    if (!state) {
        return false;
    }
    state->simulateOnly.store(true, std::memory_order_release);

    mask::input::InputDispatcher dispatcher(*state, true);
    GamepadEngine gp(*state, &dispatcher);

    auto drainBatch = [&](std::array<mask::core::OutputBatchItem, 64>& out) noexcept -> size_t {
        size_t n = 0U;
        mask::core::OutputBatchItem it{};
        while (n < out.size() && state->outputBatchQueue.try_pop(it)) {
            out[n++] = it;
        }
        return n;
    };

    auto isKeyDownInState = [&](uint16_t vk) noexcept -> bool {
        return state->syntheticHeldState[vk & 0xFFU].load(std::memory_order_acquire) != 0U;
    };

    std::array<mask::core::OutputBatchItem, 64> items{};

    // ---- Case 1: Left Stick -> WASD + radial deadzone + outer-ring sprint ----
    {
        GamepadMappingConfig cfg{};
        cfg.enabled              = true;
        cfg.stickToWasd          = true;
        cfg.innerDeadzone        = 0.15f;
        cfg.outerDeadzone        = 0.95f;
        cfg.outerSprintThreshold = 0.85f;
        gp.SetConfig(cfg);

        // Inside deadzone -> nothing pressed
        GamepadInputSample s{};
        s.leftStickX = 0.10f;
        s.leftStickY = 0.05f;
        gp.ProcessGamepadSample(s, 1'000'000ULL);
        if (drainBatch(items) != 0U) return false;
        if (isKeyDownInState('W') || isKeyDownInState('D') || isKeyDownInState(VK_LSHIFT)) return false;

        // Mid push right -> 'D' pressed, sprint NOT active
        s.leftStickX = 0.55f;
        s.leftStickY = 0.0f;
        gp.ProcessGamepadSample(s, 2'000'000ULL);
        (void)drainBatch(items);
        if (!isKeyDownInState('D') || isKeyDownInState('W') || isKeyDownInState(VK_LSHIFT)) return false;

        // Outer-ring diagonal push -> 'W' + 'D' + Sprint (VK_LSHIFT) active!
        s.leftStickX = 0.70f;
        s.leftStickY = 0.70f; // mag ~0.99 >= 0.85
        gp.ProcessGamepadSample(s, 3'000'000ULL);
        (void)drainBatch(items);
        if (!isKeyDownInState('W') || !isKeyDownInState('D') || !isKeyDownInState(VK_LSHIFT)) return false;

        // Pull back into deadzone -> cleanly releases W, D, and LSHIFT
        s.leftStickX = 0.0f;
        s.leftStickY = 0.0f;
        gp.ProcessGamepadSample(s, 4'000'000ULL);
        (void)drainBatch(items);
        if (isKeyDownInState('W') || isKeyDownInState('D') || isKeyDownInState(VK_LSHIFT)) return false;
    }

    // ---- Case 2: Right Stick -> Relative Mouse (deadzone, gamma curve, sub-pixel accumulator) ----
    gp.ResetState(4'500'000ULL);
    (void)drainBatch(items);
    {
        GamepadMappingConfig cfg{};
        cfg.enabled       = true;
        cfg.stickToMouse  = true;
        cfg.innerDeadzone = 0.10f;
        cfg.outerDeadzone = 0.90f;
        cfg.responseGamma = 2.0f; // Quadratic response curve
        cfg.stickSensX    = 10.0f;
        cfg.stickSensY    = 10.0f;
        gp.SetConfig(cfg);

        // Inside deadzone -> 0 delta
        GamepadInputSample s{};
        s.rightStickX = 0.08f;
        s.rightStickY = -0.05f;
        gp.ProcessGamepadSample(s, 5'000'000ULL);
        if (drainBatch(items) != 0U) return false;

        // Small deflection: raw=0.30 -> norm=(0.30-0.10)/0.80 = 0.25 -> gamma 2.0 => 0.0625 * 10 = 0.625 px/sample
        // Call 1 -> trunc(0.625) = 0, rem = 0.625; Call 2 -> trunc(1.25) = 1, rem = 0.25!
        s.rightStickX = 0.30f;
        s.rightStickY = 0.0f;
        gp.ProcessGamepadSample(s, 6'000'000ULL);
        if (drainBatch(items) != 0U) return false;

        gp.ProcessGamepadSample(s, 7'000'000ULL);
        const size_t n2 = drainBatch(items);
        if (n2 != 1U || items[0].Kind() != mask::core::OutputBatchKind::Mouse || items[0].dx != 1 || items[0].dy != 0) {
            return false;
        }

        // Full deflection (+Y up on stick -> negative screen dy!) with gamma check
        s.rightStickX = 0.0f;
        s.rightStickY = 0.90f; // norm=1.0 -> 1.0^2 * 10 = 10 -> dy = -10
        gp.ProcessGamepadSample(s, 8'000'000ULL);
        const size_t n3 = drainBatch(items);
        if (n3 != 1U || items[0].dy != -10) {
            return false;
        }
    }

    // ---- Case 3: Gyro -> Mouse (deadzone + pitch/yaw mapping + sub-pixel accumulator) ----
    gp.ResetState(8'500'000ULL);
    (void)drainBatch(items);
    {
        GamepadMappingConfig cfg{};
        cfg.enabled              = true;
        cfg.gyroToMouse          = true;
        cfg.gyroDeadzoneRadPerSec = 0.10f;
        cfg.gyroYawSens          = 1.0f;
        cfg.gyroPitchSens        = 1.0f;
        gp.SetConfig(cfg);

        GamepadInputSample s{};
        s.hasMotion          = true;
        s.gyroYawRadPerSec   = 0.05f;
        s.gyroPitchRadPerSec = 0.0f;
        gp.ProcessGamepadSample(s, 9'000'000ULL);
        if (drainBatch(items) != 0U) return false; // Below deadzone

        s.gyroYawRadPerSec   = 0.70f; // (0.70 - 0.10) = 0.60 -> call1=0 (0.60), call2=1 (1.20)
        gp.ProcessGamepadSample(s, 10'000'000ULL);
        if (drainBatch(items) != 0U) return false;
        gp.ProcessGamepadSample(s, 11'000'000ULL);
        const size_t ng = drainBatch(items);
        if (ng != 1U || items[0].dx != 1 || items[0].dy != 0) return false;
    }

    // ---- Case 4: Dual-stage analog triggers (progressive & exclusive modes) ----
    gp.ResetState(11'500'000ULL);
    (void)drainBatch(items);
    {
        GamepadMappingConfig cfg{};
        cfg.enabled              = true;
        cfg.dualStageTrigger     = true;
        cfg.dualStageExclusive   = true;
        cfg.triggerSoftThreshold = 0.25f;
        cfg.triggerFullThreshold = 0.85f;
        cfg.ltSoftVk             = 'J';
        cfg.ltFullVk             = 'K';
        cfg.rtSoftVk             = 'U';
        cfg.rtFullVk             = 'I';
        gp.SetConfig(cfg);

        GamepadInputSample s{};
        s.leftTrigger  = 0.40f; // soft stage
        s.rightTrigger = 0.15f; // below soft
        gp.ProcessGamepadSample(s, 12'000'000ULL);
        (void)drainBatch(items);
        if (!isKeyDownInState('J') || isKeyDownInState('K') || isKeyDownInState('U') || isKeyDownInState('I')) {
            return false;
        }

        s.leftTrigger  = 0.90f; // exclusive switch -> J up, K down
        s.rightTrigger = 0.50f; // soft U down
        gp.ProcessGamepadSample(s, 13'000'000ULL);
        (void)drainBatch(items);
        if (isKeyDownInState('J') || !isKeyDownInState('K') || !isKeyDownInState('U') || isKeyDownInState('I')) {
            return false;
        }

        s.leftTrigger  = 0.0f;
        s.rightTrigger = 0.0f;
        gp.ProcessGamepadSample(s, 14'000'000ULL);
        (void)drainBatch(items);
        if (isKeyDownInState('K') || isKeyDownInState('U')) return false;
    }

    // ---- Case 5: KBM -> Virtual Gamepad state packing into 64B OutputBatchItem ----
    gp.ResetState(19'000'000ULL);
    (void)drainBatch(items);
    {
        GamepadMappingConfig cfg{};
        cfg.enabled      = true;
        cfg.kbmToGamepad = true;
        gp.SetConfig(cfg);

        gp.OnKbmKeyTransition('W', true);         // LS Y = +32767
        gp.OnKbmKeyTransition('D', true);         // LS X = +32767
        gp.OnKbmKeyTransition(VK_SPACE, true);    // Button A (0x1000)
        gp.OnKbmKeyTransition(VK_LBUTTON, true);  // RT = 255
        gp.SetAxis(mask::rules::GamepadOutputTarget::RightStickX, -0.5f, 777U);

        mask::core::OutputBatchItem outGp{};
        if (!gp.FlushVirtualGamepadFrame(false, 20'000'000ULL, &outGp)) return false;
        const size_t nGp = drainBatch(items);
        if (nGp != 1U) return false;

        const auto& pkt = items[0];
        if (pkt.Kind() != mask::core::OutputBatchKind::Gamepad || !pkt.IsSimulated()) return false;
        if (pkt.gpLx != 32767 || pkt.gpLy != 32767 || pkt.gpRt != 255 ||
            (pkt.gpButtons & 0x1000U) == 0U || pkt.gpRx >= -16000 || pkt.gpRx <= -17000) {
            return false;
        }

        uint8_t xinputPayload[12]{};
        pkt.FillGamepadXInputPayload12(xinputPayload);
        if (xinputPayload[3] != 255U) return false; // RT byte check

        gp.ResetState(21'000'000ULL);
        const size_t nReset = drainBatch(items);
        if (nReset != 1U || items[0].Kind() != mask::core::OutputBatchKind::Gamepad ||
            items[0].gpButtons != 0U || items[0].gpLx != 0 || items[0].gpLy != 0 || items[0].gpRt != 0U) {
            return false;
        }
    }

    return true;
}

} // namespace mask::gamepad
