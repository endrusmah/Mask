#pragma once

// WindowsInput: the experimental "send input through Windows" path, and the only place Mask calls SendInput.
// Off unless the user turns it on. It takes the same full-state reports as the virtual devices and sends
// Windows only what changed, all of one report in one call.

#include <windows.h>
#include <array>
#include <atomic>
#include <cstdint>

namespace mask::hid {

class WindowsInput {
public:
    using SendFn = UINT(WINAPI*)(UINT, LPINPUT, int);

    explicit WindowsInput(SendFn send = &::SendInput) noexcept : send_(send) {}

    // True once Windows has taken every change. False if some are left: calling again with the same report
    // sends only those. `edges` grows by the key or button changes Windows took.
    [[nodiscard]] bool SendKeyboard(uint8_t modifiers, const uint8_t* usages, size_t count, uint32_t& edges) noexcept;
    // Motion that was sent is taken out of the arguments, so a retry never repeats it.
    [[nodiscard]] bool SendMouse(
        uint32_t buttons, int32_t& dx, int32_t& dy, int32_t& wheel, int32_t& pan, uint32_t& edges) noexcept;

    // Lets go of everything still down. Safe from any thread, also when another one is stuck in a call.
    bool ReleaseAll() noexcept;

    // HID usage to set 1 scan code; 0x100 marks an extended key, 0 an unknown one.
    [[nodiscard]] static uint16_t ScanOf(uint8_t usage) noexcept;

    [[nodiscard]] static bool RunSelfTest() noexcept;

private:
    static constexpr size_t kMaxKeyEvents = 32U;

    [[nodiscard]] static INPUT KeyEvent(uint8_t usage, bool down) noexcept;
    [[nodiscard]] static INPUT ButtonEvent(uint32_t button, bool down) noexcept;
    [[nodiscard]] static bool LockBounded(SRWLOCK& lock) noexcept;

    SendFn                               send_;
    SRWLOCK                              keyLock_ = SRWLOCK_INIT;
    SRWLOCK                              mouseLock_ = SRWLOCK_INIT;
    std::array<std::atomic<uint64_t>, 4> keysDown_{}; // by HID usage; modifiers are 0xE0..0xE7
    std::atomic<uint32_t>                buttonsDown_{0};
};

} // namespace mask::hid
