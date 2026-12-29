// WindowsInput: turns full-state reports into SendInput calls, only where the user picked that.

#include "hid/windows_input.hpp"

#include "hid/hidmaestro_bridge.hpp"

#include <algorithm>
#include <bit>
#include <vector>

namespace mask::hid {

namespace {

constexpr uint16_t kExt = 0x100U;
constexpr uint8_t  kUsagePause = 0x48U;
constexpr uint8_t  kFirstModifier = 0xE0U;
constexpr uint32_t kButtonCount = 5U;

constexpr std::array<uint16_t, 256> BuildScanTable() noexcept {
    std::array<uint16_t, 256> t{};
    // Letters A..Z, digits 1..0, Enter to Slash, CapsLock, F1..F12 (usages 0x04..0x45).
    constexpr uint8_t kMain[] = {
        0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32, 0x31, 0x18, 0x19, 0x10, 0x13,
        0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B,
        0x1C, 0x01, 0x0E, 0x0F, 0x39, 0x0C, 0x0D, 0x1A, 0x1B, 0x2B, 0x2B, 0x27, 0x28, 0x29, 0x33, 0x34, 0x35, 0x3A,
        0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x40, 0x41, 0x42, 0x43, 0x44, 0x57, 0x58};
    for (size_t i = 0; i < std::size(kMain); ++i) t[0x04U + i] = kMain[i];
    // PrintScreen, ScrollLock, Pause, Insert, Home, PageUp, Delete, End, PageDown, arrows, NumLock, keypad.
    constexpr uint16_t kNav[] = {
        kExt | 0x37, 0x46, 0x45, kExt | 0x52, kExt | 0x47, kExt | 0x49, kExt | 0x53, kExt | 0x4F, kExt | 0x51,
        kExt | 0x4D, kExt | 0x4B, kExt | 0x50, kExt | 0x48, kExt | 0x45, kExt | 0x35, 0x37, 0x4A, 0x4E, kExt | 0x1C,
        0x4F, 0x50, 0x51, 0x4B, 0x4C, 0x4D, 0x47, 0x48, 0x49, 0x52, 0x53, 0x56, kExt | 0x5D};
    for (size_t i = 0; i < std::size(kNav); ++i) t[0x46U + i] = kNav[i];
    for (uint8_t i = 0; i < 11U; ++i) t[0x68U + i] = static_cast<uint16_t>(0x64U + i); // F13..F23
    t[0x73] = 0x76;                                                                    // F24
    t[0x7F] = kExt | 0x20;                                                             // mute, volume up, down
    t[0x80] = kExt | 0x30;
    t[0x81] = kExt | 0x2E;
    constexpr uint16_t kMods[] = {0x1D, 0x2A, 0x38, kExt | 0x5B, kExt | 0x1D, 0x36, kExt | 0x38, kExt | 0x5C};
    for (size_t i = 0; i < std::size(kMods); ++i) t[kFirstModifier + i] = kMods[i];
    return t;
}

constexpr std::array<uint16_t, 256> kScan = BuildScanTable();

} // namespace

uint16_t WindowsInput::ScanOf(uint8_t usage) noexcept { return kScan[usage]; }

INPUT WindowsInput::KeyEvent(uint8_t usage, bool down) noexcept {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    const uint16_t scan = kScan[usage];
    in.ki.wScan = scan & 0xFFU;
    in.ki.dwFlags = down ? 0U : static_cast<DWORD>(KEYEVENTF_KEYUP);
    if (usage == kUsagePause) {
        in.ki.wVk = VK_PAUSE; // its scan code alone reads as NumLock
    } else {
        in.ki.dwFlags |= KEYEVENTF_SCANCODE | ((scan & kExt) != 0U ? KEYEVENTF_EXTENDEDKEY : 0U);
    }
    return in;
}

INPUT WindowsInput::ButtonEvent(uint32_t button, bool down) noexcept {
    constexpr DWORD kDown[kButtonCount] = {
        MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XDOWN};
    constexpr DWORD kUp[kButtonCount] = {
        MOUSEEVENTF_LEFTUP, MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_MIDDLEUP, MOUSEEVENTF_XUP, MOUSEEVENTF_XUP};
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = down ? kDown[button] : kUp[button];
    if (button >= 3U) in.mi.mouseData = button == 3U ? XBUTTON1 : XBUTTON2;
    return in;
}

bool WindowsInput::SendKeyboard(uint8_t modifiers, const uint8_t* usages, size_t count, uint32_t& edges) noexcept {
    KeyReport r{};
    r.modifiers = modifiers;
    r.count = static_cast<uint8_t>((std::min)(count, r.usages.size()));
    for (size_t i = 0; i < r.count; ++i) r.usages[i] = usages[i];
    return SendKeys(&r, 1U, true, edges) == 1U;
}

size_t WindowsInput::SendKeys(const KeyReport* reports, size_t n, bool oneCall, uint32_t& edges) noexcept {
    AcquireSRWLockExclusive(&keyLock_);
    std::array<INPUT, kMaxKeyEvents>   in{};
    std::array<uint8_t, kMaxKeyEvents> code{};
    std::array<UINT, kMaxRun>          endOf{}; // events up to and including each report
    std::array<uint64_t, 4>            have{};
    for (size_t w = 0; w < have.size(); ++w) have[w] = keysDown_[w].load(std::memory_order_relaxed);

    UINT   count = 0U;
    size_t taken = 0U; // reports that fit
    for (; taken < (std::min)(n, kMaxRun); ++taken) {
        const KeyReport& r = reports[taken];
        std::array<uint64_t, 4> want{};
        want[3] = static_cast<uint64_t>(r.modifiers) << 32U;
        for (size_t i = 0; i < (std::min<size_t>)(r.count, r.usages.size()); ++i) {
            const uint8_t u = r.usages[i];
            if (kScan[u] != 0U) want[u >> 6U] |= 1ULL << (u & 63U);
        }
        size_t changes = 0U;
        for (size_t w = 0; w < want.size(); ++w) changes += static_cast<size_t>(std::popcount(want[w] ^ have[w]));
        if (taken != 0U && count + changes > kMaxKeyEvents) break;
        // Keys up, modifiers up, modifiers down, keys down: a shortcut never loses or gains a modifier.
        const auto add = [&](bool mods, bool down) noexcept {
            for (size_t w = 0; w < want.size(); ++w) {
                const uint64_t modMask = w == 3U ? 0xFFULL << 32U : 0ULL;
                uint64_t diff = (down ? want[w] & ~have[w] : have[w] & ~want[w]) & (mods ? modMask : ~modMask);
                for (; diff != 0ULL && count < kMaxKeyEvents; diff &= diff - 1ULL) {
                    code[count] = static_cast<uint8_t>(w * 64U + static_cast<size_t>(std::countr_zero(diff)));
                    in[count] = KeyEvent(code[count], down);
                    ++count;
                }
            }
        };
        add(false, false);
        add(true, false);
        add(true, true);
        add(false, true);
        have = want;
        endOf[taken] = count;
    }

    UINT sent = 0U;
    if (oneCall) {
        if (count != 0U) sent = (std::min)(send_(count, in.data(), sizeof(INPUT)), count);
    } else {
        while (sent < count && send_(1U, &in[sent], sizeof(INPUT)) == 1U) ++sent;
    }
    for (UINT i = 0; i < sent; ++i) {
        const uint64_t bit = 1ULL << (code[i] & 63U);
        if ((in[i].ki.dwFlags & KEYEVENTF_KEYUP) != 0U) {
            keysDown_[code[i] >> 6U].fetch_and(~bit, std::memory_order_release);
        } else {
            keysDown_[code[i] >> 6U].fetch_or(bit, std::memory_order_release);
        }
    }
    ReleaseSRWLockExclusive(&keyLock_);
    edges += sent;
    size_t whole = 0U;
    while (whole < taken && endOf[whole] <= sent) ++whole;
    return whole;
}

bool WindowsInput::SendMouse(
    uint32_t buttons, int32_t& dx, int32_t& dy, int32_t& wheel, int32_t& pan, uint32_t& edges) noexcept {
    AcquireSRWLockExclusive(&mouseLock_);
    std::array<INPUT, kButtonCount + 3U> in{};
    UINT n = 0U;
    const auto motion = [&](DWORD flags, int32_t x, int32_t y, int32_t data) noexcept {
        INPUT& e = in[n++];
        e.type = INPUT_MOUSE;
        e.mi.dx = x;
        e.mi.dy = y;
        e.mi.mouseData = static_cast<DWORD>(data);
        e.mi.dwFlags = flags;
    };
    if (dx != 0 || dy != 0) motion(MOUSEEVENTF_MOVE | MOUSEEVENTF_MOVE_NOCOALESCE, dx, dy, 0);
    const uint32_t have = buttonsDown_.load(std::memory_order_relaxed);
    for (uint32_t b = 0; b < kButtonCount; ++b) {
        if ((((buttons ^ have) >> b) & 1U) != 0U) in[n++] = ButtonEvent(b, ((buttons >> b) & 1U) != 0U);
    }
    if (wheel != 0) motion(MOUSEEVENTF_WHEEL, 0, 0, wheel * WHEEL_DELTA);
    if (pan != 0) motion(MOUSEEVENTF_HWHEEL, 0, 0, pan * WHEEL_DELTA);

    const UINT sent = n != 0U ? (std::min)(send_(n, in.data(), sizeof(INPUT)), n) : 0U;
    for (UINT i = 0; i < sent; ++i) {
        const DWORD f = in[i].mi.dwFlags;
        if ((f & MOUSEEVENTF_MOVE) != 0U) {
            dx = dy = 0;
        } else if ((f & MOUSEEVENTF_WHEEL) != 0U) {
            wheel = 0;
        } else if ((f & MOUSEEVENTF_HWHEEL) != 0U) {
            pan = 0;
        } else {
            for (uint32_t b = 0; b < kButtonCount; ++b) {
                const INPUT down = ButtonEvent(b, true);
                const INPUT up = ButtonEvent(b, false);
                if (in[i].mi.mouseData != down.mi.mouseData) continue;
                if (f == down.mi.dwFlags) buttonsDown_.fetch_or(1U << b, std::memory_order_release);
                if (f == up.mi.dwFlags) buttonsDown_.fetch_and(~(1U << b), std::memory_order_release);
            }
            ++edges;
        }
    }
    ReleaseSRWLockExclusive(&mouseLock_);
    return sent == n;
}

// A caller may own the input hook that the thread in SendInput is waiting for, so never wait for long.
bool WindowsInput::LockBounded(SRWLOCK& lock) noexcept {
    for (int i = 0; i < 20; ++i) {
        if (TryAcquireSRWLockExclusive(&lock)) return true;
        Sleep(1U);
    }
    return false;
}

bool WindowsInput::ReleaseAll() noexcept {
    bool ok = true;
    const auto keysHeld = [&]() noexcept {
        return std::any_of(keysDown_.begin(), keysDown_.end(),
                           [](const auto& w) { return w.load(std::memory_order_acquire) != 0ULL; });
    };
    // Without the lock the state stays marked as down, so a later release repeats it. A second key-up is harmless.
    const bool keyLocked = LockBounded(keyLock_);
    if (keysHeld()) {
        for (size_t w = 0; w < keysDown_.size(); ++w) {
            for (uint64_t bits = keysDown_[w].load(std::memory_order_acquire); bits != 0ULL; bits &= bits - 1ULL) {
                INPUT up = KeyEvent(static_cast<uint8_t>(w * 64U + static_cast<size_t>(std::countr_zero(bits))), false);
                if (send_(1U, &up, sizeof(INPUT)) != 1U) {
                    ok = false;
                } else if (keyLocked) {
                    keysDown_[w].fetch_and(~(bits & (~bits + 1ULL)), std::memory_order_release);
                }
            }
        }
    }
    if (keyLocked) ReleaseSRWLockExclusive(&keyLock_);

    const bool mouseLocked = LockBounded(mouseLock_);
    for (uint32_t b = 0; b < kButtonCount; ++b) {
        if (((buttonsDown_.load(std::memory_order_acquire) >> b) & 1U) == 0U) continue;
        INPUT up = ButtonEvent(b, false);
        if (send_(1U, &up, sizeof(INPUT)) != 1U) {
            ok = false;
        } else if (mouseLocked) {
            buttonsDown_.fetch_and(~(1U << b), std::memory_order_release);
        }
    }
    if (mouseLocked) ReleaseSRWLockExclusive(&mouseLock_);
    return ok && keyLocked && mouseLocked;
}

// Uses a stand-in for SendInput: nothing reaches the desktop.
bool WindowsInput::RunSelfTest() noexcept {
    static std::vector<INPUT> got;
    static UINT accept = 0U; // how many events the next calls take
    static int calls = 0;
    got.clear();
    accept = 1000U;
    calls = 0;
    WindowsInput w([](UINT n, LPINPUT in, int) -> UINT {
        ++calls;
        const UINT take = (std::min)(n, accept);
        got.insert(got.end(), in, in + take);
        return take;
    });

    // Every key Mask can send has a scan code, and no two share one.
    for (uint16_t vk = 0; vk < 256U; ++vk) {
        const uint8_t u = mask::bridge::hm::VkToHMKey(vk);
        if (u == 0U) continue;
        if (ScanOf(u) == 0U) return false;
        for (uint16_t other = 0; other < 256U; ++other) {
            const uint8_t o = mask::bridge::hm::VkToHMKey(other);
            if (o != 0U && o != u && ScanOf(o) == ScanOf(u)) return false;
        }
    }

    const auto key = [](size_t i, uint16_t scan, bool down) {
        return i < got.size() && got[i].type == INPUT_KEYBOARD && got[i].ki.wScan == scan &&
               ((got[i].ki.dwFlags & KEYEVENTF_KEYUP) == 0U) == down;
    };
    uint32_t edges = 0U;
    const uint8_t f = 0x09U;
    const uint8_t two[2] = {0x09U, 0x04U};

    // One call per report, only changes, and modifiers wrap the key.
    if (!w.SendKeyboard(0x02U, &f, 1U, edges) || calls != 1 || got.size() != 2U || !key(0, 0x2A, true) || !key(1, 0x21, true)) return false;
    if (!w.SendKeyboard(0x02U, &f, 1U, edges) || calls != 1) return false;
    if (!w.SendKeyboard(0U, nullptr, 0U, edges) || calls != 2 || !key(2, 0x21, false) || !key(3, 0x2A, false) || edges != 4U) return false;

    // A refused or half-taken call: the retry sends exactly what is left.
    got.clear();
    accept = 0U;
    if (w.SendKeyboard(0U, two, 2U, edges) || !got.empty()) return false;
    accept = 1U;
    if (w.SendKeyboard(0U, two, 2U, edges) || got.size() != 1U) return false;
    if (!w.SendKeyboard(0U, two, 2U, edges) || got.size() != 2U || got[0].ki.wScan == got[1].ki.wScan || edges != 6U) return false;

    // Several reports: every change in order, in one call or one call each, and a half-taken run goes on
    // from where Windows stopped. A tap keeps both its edges.
    if (!w.ReleaseAll()) return false;
    const KeyReport tap[4] = {{0U, 1U, {f}}, {}, {0U, 1U, {0x04U}}, {}};
    for (const bool oneCall : {true, false}) {
        got.clear();
        calls = 0;
        accept = 1000U;
        if (w.SendKeys(tap, 4U, oneCall, edges) != 4U || calls != (oneCall ? 1 : 4) || got.size() != 4U ||
            !key(0, 0x21, true) || !key(1, 0x21, false) || !key(2, 0x1E, true) || !key(3, 0x1E, false)) return false;
    }
    got.clear();
    accept = 3U;
    if (w.SendKeys(tap, 4U, true, edges) != 3U) return false;
    accept = 1000U;
    if (w.SendKeys(tap + 3, 1U, true, edges) != 1U || got.size() != 4U || !key(3, 0x1E, false)) return false;
    got.clear();
    if (!w.SendKeyboard(0U, two, 2U, edges)) return false;
    edges = 6U;
    accept = 1U;

    // Mouse: motion is never repeated, buttons go down once, side buttons are told apart.
    got.clear();
    int32_t dx = 5, dy = -3, wheel = 1, pan = 0;
    if (w.SendMouse(0x11U, dx, dy, wheel, pan, edges) || dx != 0 || dy != 0 || wheel != 1 || got.size() != 1U) return false;
    accept = 1000U;
    if (!w.SendMouse(0x11U, dx, dy, wheel, pan, edges) || wheel != 0 || got.size() != 4U || edges != 8U ||
        got[1].mi.dwFlags != MOUSEEVENTF_LEFTDOWN || got[2].mi.dwFlags != MOUSEEVENTF_XDOWN ||
        got[2].mi.mouseData != XBUTTON2 || got[3].mi.mouseData != static_cast<DWORD>(WHEEL_DELTA)) return false;

    // Stop: a refused release stays owed, the next one lets go of everything, and then there is nothing left.
    got.clear();
    accept = 0U;
    if (w.ReleaseAll()) return false;
    accept = 1000U;
    if (!w.ReleaseAll() || got.size() != 4U) return false;
    calls = 0;
    return w.ReleaseAll() && calls == 0;
}

} // namespace mask::hid
