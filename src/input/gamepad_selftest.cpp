// GamepadEngine offline self-test (deadzone, stick-to-WASD, gyro, dual-stage, virtual pack).
// Split from gamepad_engine.cpp: test-only code, kept out of the runtime part.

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
