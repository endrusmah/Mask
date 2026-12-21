#pragma once

#include "core/core_contracts.hpp"
#include "hid/native_hid_transport.hpp"

#include <windows.h>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace mask::bridge {

/**
 * @brief HIDMaestro v2.1.0 HMKey (USB HID Usage Page 0x07) & HMKeyModifiers definitions.
 */
namespace hm {

enum HMKeyModifiers : uint8_t {
    Mod_None         = 0,
    Mod_LeftControl  = 1 << 0,
    Mod_LeftShift    = 1 << 1,
    Mod_LeftAlt      = 1 << 2,
    Mod_LeftGui      = 1 << 3,
    Mod_RightControl = 1 << 4,
    Mod_RightShift   = 1 << 5,
    Mod_RightAlt     = 1 << 6,
    Mod_RightGui     = 1 << 7
};

enum HMMouseButtons : uint32_t {
    MouseBtn_None    = 0,
    MouseBtn_Left    = 1U << 0,
    MouseBtn_Right   = 1U << 1,
    MouseBtn_Middle  = 1U << 2,
    MouseBtn_Back    = 1U << 3,
    MouseBtn_Forward = 1U << 4,
    MouseBtn_Button6 = 1U << 5,
    MouseBtn_Button7 = 1U << 6,
    MouseBtn_Button8 = 1U << 7
};

/**
 * @brief Converts a Win32 Virtual-Key code (0..255) to a HIDMaestro v2.1.0 `HMKey` (USB HID Usage Page 0x07 byte).
 */
[[nodiscard]] constexpr uint8_t VkToHMKey(uint16_t vk) noexcept {
    const uint8_t c = static_cast<uint8_t>(vk & 0xFFU);
    if (c >= 'A' && c <= 'Z') {
        return static_cast<uint8_t>(4 + (c - 'A')); // HMKey.A = 4 .. HMKey.Z = 29
    }
    if (c >= '1' && c <= '9') {
        return static_cast<uint8_t>(30 + (c - '1')); // HMKey.D1 = 30 .. HMKey.D9 = 38
    }
    if (c == '0') {
        return 39; // HMKey.D0 = 39
    }
    if (c >= VK_F1 && c <= VK_F12) {
        return static_cast<uint8_t>(58 + (c - VK_F1)); // HMKey.F1 = 58 .. HMKey.F12 = 69
    }
    if (c >= VK_F13 && c <= VK_F24) {
        return static_cast<uint8_t>(104 + (c - VK_F13)); // HMKey.F13 = 104 .. HMKey.F24 = 115
    }

    switch (c) {
        case VK_RETURN:     return 40;  // Enter
        case VK_ESCAPE:     return 41;  // Escape
        case VK_BACK:       return 42;  // Backspace
        case VK_TAB:        return 43;  // Tab
        case VK_SPACE:      return 44;  // Space
        case VK_OEM_MINUS:  return 45;  // Minus
        case VK_OEM_PLUS:   return 46;  // Equals
        case VK_OEM_4:      return 47;  // LeftBracket
        case VK_OEM_6:      return 48;  // RightBracket
        case VK_OEM_5:      return 49;  // Backslash
        case VK_OEM_1:      return 51;  // Semicolon
        case VK_OEM_7:      return 52;  // Apostrophe
        case VK_OEM_3:      return 53;  // Grave
        case VK_OEM_COMMA:  return 54;  // Comma
        case VK_OEM_PERIOD: return 55;  // Period
        case VK_OEM_2:      return 56;  // Slash
        case VK_CAPITAL:    return 57;  // CapsLock
        case VK_SNAPSHOT:   return 70;  // PrintScreen
        case VK_SCROLL:     return 71;  // ScrollLock
        case VK_PAUSE:      return 72;  // Pause
        case VK_INSERT:     return 73;  // Insert
        case VK_HOME:       return 74;  // Home
        case VK_PRIOR:      return 75;  // PageUp
        case VK_DELETE:     return 76;  // Delete
        case VK_END:        return 77;  // End
        case VK_NEXT:       return 78;  // PageDown
        case VK_RIGHT:      return 79;  // Right
        case VK_LEFT:       return 80;  // Left
        case VK_DOWN:       return 81;  // Down
        case VK_UP:         return 82;  // Up
        case VK_NUMLOCK:    return 83;  // NumLock
        case VK_DIVIDE:     return 84;  // KeypadDivide
        case VK_MULTIPLY:   return 85;  // KeypadMultiply
        case VK_SUBTRACT:   return 86;  // KeypadMinus
        case VK_ADD:        return 87;  // KeypadPlus
        case VK_NUMPAD1:    return 89;  // Keypad1
        case VK_NUMPAD2:    return 90;  // Keypad2
        case VK_NUMPAD3:    return 91;  // Keypad3
        case VK_NUMPAD4:    return 92;  // Keypad4
        case VK_NUMPAD5:    return 93;  // Keypad5
        case VK_NUMPAD6:    return 94;  // Keypad6
        case VK_NUMPAD7:    return 95;  // Keypad7
        case VK_NUMPAD8:    return 96;  // Keypad8
        case VK_NUMPAD9:    return 97;  // Keypad9
        case VK_NUMPAD0:    return 98;  // Keypad0
        case VK_DECIMAL:    return 99;  // KeypadPeriod
        case VK_APPS:       return 101; // Application
        case VK_VOLUME_MUTE:return 127; // Mute
        case VK_VOLUME_UP:  return 128; // VolumeUp
        case VK_VOLUME_DOWN:return 129; // VolumeDown
        case VK_CONTROL:
        case VK_LCONTROL:   return 224; // LeftControl
        case VK_SHIFT:
        case VK_LSHIFT:     return 225; // LeftShift
        case VK_MENU:
        case VK_LMENU:      return 226; // LeftAlt
        case VK_LWIN:       return 227; // LeftGui
        case VK_RCONTROL:   return 228; // RightControl
        case VK_RSHIFT:     return 229; // RightShift
        case VK_RMENU:      return 230; // RightAlt
        case VK_RWIN:       return 231; // RightGui
        default:            return 0;   // HMKey.None
    }
}

/**
 * @brief Returns the `HMKeyModifiers` bit if `vk` is a modifier key, or 0 if it is a regular key.
 */
[[nodiscard]] constexpr uint8_t VkToHMModifierBit(uint16_t vk) noexcept {
    switch (vk & 0xFFU) {
        case VK_CONTROL:
        case VK_LCONTROL: return Mod_LeftControl;
        case VK_SHIFT:
        case VK_LSHIFT:   return Mod_LeftShift;
        case VK_MENU:
        case VK_LMENU:    return Mod_LeftAlt;
        case VK_LWIN:     return Mod_LeftGui;
        case VK_RCONTROL: return Mod_RightControl;
        case VK_RSHIFT:   return Mod_RightShift;
        case VK_RMENU:    return Mod_RightAlt;
        case VK_RWIN:     return Mod_RightGui;
        default:          return Mod_None;
    }
}

/**
 * @brief Returns the `HMMouseButtons` bitmask for a mouse Virtual-Key code.
 */
[[nodiscard]] constexpr uint32_t VkToHMMouseButtonBit(uint16_t vk) noexcept {
    switch (vk & 0xFFU) {
        case VK_LBUTTON:  return MouseBtn_Left;
        case VK_RBUTTON:  return MouseBtn_Right;
        case VK_MBUTTON:  return MouseBtn_Middle;
        case VK_XBUTTON1: return MouseBtn_Back;
        case VK_XBUTTON2: return MouseBtn_Forward;
        default:          return MouseBtn_None;
    }
}

} // namespace hm

/**
 * @brief 100% Native C++23 UMDF2 HID Facade delegating directly to `mask::hid::NativeHidTransport`.
 * Zero CoreCLR, zero hostfxr, zero mscoree, zero SendInput on the hot path.
 */
class HIDMaestroHost {
public:
    static HIDMaestroHost& Instance() noexcept;

    bool LoadAndInitialize(
        const wchar_t* mouseProfileId = L"logitech-g502-hero",
        const wchar_t* keyboardProfileId = L"keychron-q6",
        const wchar_t* gamepadProfileId = nullptr
    ) noexcept;

    [[nodiscard]] __forceinline bool SubmitMouseHardware(
        uint32_t buttonsMask,
        int32_t dx,
        int32_t dy,
        int32_t wheel = 0,
        int32_t pan = 0
    ) noexcept {
        return mask::hid::NativeHidTransport::Instance().SubmitMouse(buttonsMask, dx, dy, wheel, pan);
    }

    [[nodiscard]] __forceinline bool SubmitKeyboardHardware(
        uint8_t modifiersMask,
        const uint8_t* hidKeyCodes,
        int32_t keyCount
    ) noexcept {
        return mask::hid::NativeHidTransport::Instance().SubmitKeyboard(modifiersMask, hidKeyCodes, keyCount);
    }

    [[nodiscard]] __forceinline bool SubmitGamepadHardware(
        uint16_t buttons,
        uint8_t lt,
        uint8_t rt,
        int16_t lx,
        int16_t ly,
        int16_t rx,
        int16_t ry,
        uint8_t hat = 0xFFU
    ) noexcept {
        const mask::hid::NativeGamepadReport rpt{ buttons, lt, rt, lx, ly, rx, ry, hat, 0U };
        return mask::hid::NativeHidTransport::Instance().SubmitGamepad(rpt);
    }

    [[nodiscard]] __forceinline bool SubmitBatchHardware(
        const mask::core::OutputBatchItem* items,
        int32_t count,
        bool dryRun = false,
        bool simulateOnly = false
    ) noexcept {
        return mask::hid::NativeHidTransport::Instance().SubmitBatchAllOk(items, count, dryRun, simulateOnly);
    }

    void ReleaseAllNeutralHardware() noexcept;
    void EmergencyTeardownHardware(bool sweepEverything) noexcept;

    void QueryDriverTelemetry(
        bool& outControllersLive,
        bool& outProcessElevated,
        bool& outDriverInstalled,
        int32_t& outMouseTransportIdx,
        int32_t& outKbTransportIdx,
        bool& outDeliversEveryReport,
        bool& outReleasesOnExit,
        uint8_t& outKeyboardLeds
    ) const noexcept;

    [[nodiscard]] const wchar_t* GetLastStatusMessage() const noexcept {
        return mask::hid::NativeHidTransport::Instance().GetLastStatusMessage();
    }

    [[nodiscard]] const wchar_t* GetActiveMouseProfileId() const noexcept {
        return mask::hid::NativeHidTransport::Instance().GetActiveMouseProfileId();
    }

    [[nodiscard]] const wchar_t* GetActiveKeyboardProfileId() const noexcept {
        return mask::hid::NativeHidTransport::Instance().GetActiveKeyboardProfileId();
    }

    [[nodiscard]] const wchar_t* GetActiveGamepadProfileId() const noexcept {
        return mask::hid::NativeHidTransport::Instance().GetActiveGamepadProfileId();
    }

    void GetActiveVirtualHardwareIds(
        uint16_t& outMouseVid,
        uint16_t& outMousePid,
        uint16_t& outKbVid,
        uint16_t& outKbPid
    ) const noexcept;

    void SetSimulateOnly(bool simulateOnly) noexcept {
        mask::hid::NativeHidTransport::Instance().SetSimulateOnly(simulateOnly);
    }

    [[nodiscard]] bool IsSimulateOnly() const noexcept {
        return mask::hid::NativeHidTransport::Instance().IsSimulateOnly();
    }

    [[nodiscard]] static uint64_t SubmittedPackets() noexcept {
        return mask::hid::NativeHidTransport::Instance().SubmittedPackets();
    }

    [[nodiscard]] static uint64_t SubmittedBatches() noexcept {
        return mask::hid::NativeHidTransport::Instance().SubmittedBatches();
    }

    [[nodiscard]] bool AreControllersLive() const noexcept {
        return mask::hid::NativeHidTransport::Instance().AreControllersLive();
    }

    [[nodiscard]] bool IsHostLoaded() const noexcept {
        return mask::hid::NativeHidTransport::Instance().IsInitialized();
    }

    [[nodiscard]] mask::hid::NativeHidTransport& Transport() noexcept {
        return mask::hid::NativeHidTransport::Instance();
    }

private:
    HIDMaestroHost() noexcept = default;
    ~HIDMaestroHost() noexcept = default;
};

} // namespace mask::bridge
