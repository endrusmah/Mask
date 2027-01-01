// `--probe-delivery`: measures, on the real virtual keyboard and mouse, where the time goes between Mask's
// write and an app seeing the key. Sends only F24 and one-count mouse moves that cancel out, never a click.
// `--probe-delivery-sim` runs the same code on the loopback device with a pretend driver and reader whose
// delays are known, and checks the answer.

#include "app/app.hpp"
#include "engine/simulated_driver_gate.hpp"
#include "hid/native_hid_transport.hpp"
#include "input/input_pipeline.hpp"

#include <tlhelp32.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace mask::hid {

namespace {

constexpr uint8_t  kF24Usage      = 115U;
constexpr uint32_t kPerGap        = 100U;  // samples per device and pause length: 300 per device
constexpr uint32_t kBlock         = 10U;   // the pause lengths take turns in blocks, so drift hits all alike
constexpr uint64_t kArriveUs      = 60'000ULL;
constexpr uint64_t kHookExtraUs   = 2'000ULL;
constexpr ULONGLONG kTimeLimitMs  = 45'000ULL;
constexpr uint32_t kGiveUpAfter   = 10U;   // missing in a row: nobody is listening
constexpr std::array<uint32_t, 3> kGapUs{0U, 2'000U, 15'000U};

enum Stage : size_t { kSignal, kAwake, kFinished, kAcked, kApp, kHook, kStages };
constexpr std::array<const char*, kStages> kStageNames{
    "Mask finished signalling", "Driver thread awake", "Driver thread done with it",
    "Windows asked for the next one", "App sees it (Raw Input)", "Low-level hook sees it"};

enum class Refusal { None, OtherMask, NotAdministrator, NoDriver };

[[nodiscard]] constexpr Refusal WhyNot(bool otherMask, bool elevated, bool driver) noexcept {
    return otherMask ? Refusal::OtherMask : !elevated ? Refusal::NotAdministrator
         : !driver ? Refusal::NoDriver : Refusal::None;
}
static_assert(WhyNot(true, true, true) == Refusal::OtherMask && WhyNot(false, false, true) == Refusal::NotAdministrator &&
              WhyNot(false, true, false) == Refusal::NoDriver && WhyNot(false, true, true) == Refusal::None);

// What the listeners write for the sample now under way. One change is expected at a time.
struct alignas(64) Board {
    std::atomic<uint32_t> want{0};      // 0 = none, else Want()
    std::atomic<uint64_t> appTsc{0};
    std::atomic<uint64_t> hookTsc{0};
    std::atomic<uint32_t> otherMouse{0}; // moves of a real mouse; the hook cannot tell them from ours
};
Board              g_board;
std::atomic<bool>  g_stop{false};
std::atomic<bool>  g_done{false};
std::atomic<HANDLE> g_ownKeyboard{nullptr};
std::atomic<HANDLE> g_ownMouse{nullptr};

[[nodiscard]] constexpr uint32_t Want(bool mouse, bool first) noexcept { return 1U + (mouse ? 2U : 0U) + (first ? 1U : 0U); }

void Mark(std::atomic<uint64_t>& at, uint32_t what, uint64_t tsc) noexcept {
    uint64_t none = 0ULL;
    if (g_board.want.load(std::memory_order_acquire) == what) (void)at.compare_exchange_strong(none, tsc, std::memory_order_release);
}

void OnRaw(const RAWINPUT& raw, bool ours, uint64_t tsc) noexcept {
    if (raw.header.dwType == RIM_TYPEKEYBOARD) {
        const RAWKEYBOARD& kb = raw.data.keyboard;
        const bool down = (kb.Flags & RI_KEY_BREAK) == 0U;
        if (ours && kb.VKey == VK_F24) {
            Mark(g_board.appTsc, Want(false, down), tsc);
            // As in the app: the transport paces itself by what Windows reports back.
            NativeHidTransport::Instance().OnWindowsReportedEdge(HidDeviceRole::Keyboard, kF24Usage, down);
        } else if (!ours && down && kb.VKey == VK_ESCAPE) {
            g_stop.store(true, std::memory_order_release); // also covers left Ctrl + right Ctrl + Escape
        }
    } else if (raw.header.dwType == RIM_TYPEMOUSE) {
        const RAWMOUSE& m = raw.data.mouse;
        if (!ours) {
            g_board.otherMouse.fetch_add(1U, std::memory_order_release);
        } else if (m.lLastY == 0 && (m.lLastX == 1 || m.lLastX == -1)) {
            Mark(g_board.appTsc, Want(true, m.lLastX == 1), tsc);
        }
    }
}

void OnKeyHook(const KBDLLHOOKSTRUCT& k, uint64_t tsc) noexcept {
    if ((k.flags & LLKHF_INJECTED) != 0U) return;
    if (k.vkCode == VK_F24) Mark(g_board.hookTsc, Want(false, (k.flags & LLKHF_UP) == 0U), tsc);
    if (k.vkCode == VK_ESCAPE) g_stop.store(true, std::memory_order_release);
}

void OnMouseHook(const MSLLHOOKSTRUCT& m, uint64_t tsc) noexcept {
    if ((m.flags & LLMHF_INJECTED) != 0U) return;
    const uint32_t want = g_board.want.load(std::memory_order_acquire);
    if (want >= Want(true, false)) Mark(g_board.hookTsc, want, tsc);
}

LRESULT CALLBACK KeyHookProc(int code, WPARAM wp, LPARAM lp) noexcept {
    const uint64_t tsc = mask::timing::TimingEngine::ReadTsc();
    if (code == HC_ACTION) OnKeyHook(*reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp), tsc);
    return CallNextHookEx(nullptr, code, wp, lp);
}
LRESULT CALLBACK MouseHookProc(int code, WPARAM wp, LPARAM lp) noexcept {
    const uint64_t tsc = mask::timing::TimingEngine::ReadTsc();
    if (code == HC_ACTION && wp == WM_MOUSEMOVE) OnMouseHook(*reinterpret_cast<const MSLLHOOKSTRUCT*>(lp), tsc);
    return CallNextHookEx(nullptr, code, wp, lp);
}

[[nodiscard]] bool IsOurs(const RAWINPUTHEADER& h) noexcept {
    auto& known = h.dwType == RIM_TYPEMOUSE ? g_ownMouse : g_ownKeyboard;
    if (h.hDevice != nullptr && known.load(std::memory_order_relaxed) == h.hDevice) return true;
    if (!mask::input::IsOwnVirtualDevice(h.hDevice)) return false;
    known.store(h.hDevice, std::memory_order_relaxed);
    return true;
}

// One boosted thread with a message queue: the Raw Input window, or the two hooks. They are apart because
// Windows waits for a hook to answer, which must not hold up the reading of WM_INPUT.
class Listener {
public:
    ~Listener() { Stop(); }
    [[nodiscard]] bool Start(bool hooks) {
        ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (ready_ == nullptr) return false;
        thread_ = std::thread([this, hooks]() noexcept { Main(hooks); });
        (void)WaitForSingleObject(ready_, 5'000U);
        return ok_.load(std::memory_order_acquire);
    }
    void Stop() noexcept {
        if (thread_.joinable()) {
            (void)PostThreadMessageW(id_.load(std::memory_order_acquire), WM_QUIT, 0, 0);
            thread_.join();
        }
        if (ready_ != nullptr) CloseHandle(ready_);
        ready_ = nullptr;
    }

private:
    void Main(bool hooks) noexcept {
        MSG msg{};
        (void)PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE); // creates the queue Stop() posts to
        id_.store(GetCurrentThreadId(), std::memory_order_release);
        const HANDLE boost = mask::timing::TimingEngine::BoostThreadToProAudio();
        HWND window = nullptr;
        HHOOK keyHook = nullptr;
        HHOOK mouseHook = nullptr;
        RAWINPUTDEVICE devices[2]{{0x01U, 0x06U, RIDEV_INPUTSINK, nullptr}, {0x01U, 0x02U, RIDEV_INPUTSINK, nullptr}};
        bool ok = false;
        if (hooks) {
            keyHook = SetWindowsHookExW(WH_KEYBOARD_LL, &KeyHookProc, nullptr, 0U);
            mouseHook = SetWindowsHookExW(WH_MOUSE_LL, &MouseHookProc, nullptr, 0U);
            ok = keyHook != nullptr && mouseHook != nullptr;
        } else {
            window = CreateWindowExW(0U, L"STATIC", L"", 0U, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
            for (auto& d : devices) d.hwndTarget = window;
            ok = window != nullptr && RegisterRawInputDevices(devices, 2U, sizeof(RAWINPUTDEVICE)) != FALSE;
        }
        ok_.store(ok, std::memory_order_release);
        (void)SetEvent(ready_);
        while (ok && GetMessageW(&msg, nullptr, 0U, 0U) > 0) {
            if (msg.message == WM_INPUT) {
                const uint64_t tsc = mask::timing::TimingEngine::ReadTsc();
                RAWINPUT raw{};
                UINT size = sizeof(raw);
                if (GetRawInputData(reinterpret_cast<HRAWINPUT>(msg.lParam), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) !=
                    static_cast<UINT>(-1)) {
                    OnRaw(raw, IsOurs(raw.header), tsc);
                }
            }
            (void)DispatchMessageW(&msg);
        }
        if (keyHook != nullptr) (void)UnhookWindowsHookEx(keyHook);
        if (mouseHook != nullptr) (void)UnhookWindowsHookEx(mouseHook);
        if (window != nullptr) {
            for (auto& d : devices) { d.dwFlags = RIDEV_REMOVE; d.hwndTarget = nullptr; }
            (void)RegisterRawInputDevices(devices, 2U, sizeof(RAWINPUTDEVICE));
            (void)DestroyWindow(window);
        }
        mask::timing::TimingEngine::RevertThreadProAudio(boost);
    }

    std::thread thread_{};
    HANDLE ready_{nullptr};
    std::atomic<DWORD> id_{0};
    std::atomic<bool> ok_{false};
};

// Closing the console or Ctrl+C: finish the sample, let go of everything, then go.
BOOL WINAPI OnConsoleClose(DWORD) noexcept {
    g_stop.store(true, std::memory_order_release);
    for (int i = 0; i < 450 && !g_done.load(std::memory_order_acquire); ++i) Sleep(10U);
    return TRUE;
}

LONG WINAPI OnCrash(EXCEPTION_POINTERS*) noexcept {
    NativeHidTransport::Instance().EmergencyTeardown(false);
    return EXCEPTION_EXECUTE_HANDLER;
}

[[nodiscard]] bool OtherMaskRunning() noexcept {
    if (FindWindowW(mask::app::kWindowClass, nullptr) != nullptr) return true;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0U);
    if (snap == INVALID_HANDLE_VALUE) return true; // cannot tell, so do not risk taking its devices away
    bool found = false;
    PROCESSENTRY32W p{};
    p.dwSize = sizeof(p);
    for (BOOL more = Process32FirstW(snap, &p); more && !found; more = Process32NextW(snap, &p)) {
        // By how the name starts: a copy under another name still holds the devices.
        found = p.th32ProcessID != GetCurrentProcessId() &&
            (_wcsnicmp(p.szExeFile, L"MaskEngine", 10U) == 0 || _wcsicmp(p.szExeFile, L"MaskHidProvisioner.exe") == 0);
    }
    CloseHandle(snap);
    return found;
}

} // namespace

class DeliveryProbe {
public:
    explicit DeliveryProbe(bool simulated) : simulated_(simulated) {}

    [[nodiscard]] int Run() {
        Say("Mask delivery probe%s\n\n", simulated_ ? " (simulated: nothing real is sent or measured)" : "");
        const bool ok = simulated_ ? RunSimulated() : RunLive();
        Save();
        return ok ? 0 : 1;
    }

private:
    struct Result {
        std::array<std::array<std::vector<double>, kStages>, kGapUs.size()> us{};
        uint32_t sent{0};
        uint32_t refused{0};      // the driver still held the frame before: nothing was sent
        uint32_t lostApp{0};
        uint32_t noHook{0};
        uint32_t hookMixed{0};    // the real mouse moved: whose move the hook saw is unknown
        uint32_t noAck{0};
        uint32_t noSignal{0};     // the driver's thread was awake already
        bool     seen{false};     // Windows reported the device at least once
        bool     gaveUp{false};
    };

    void Say(const char* format, ...) {
        char line[512]{};
        va_list args;
        va_start(args, format);
        (void)vsnprintf(line, sizeof(line), format, args);
        va_end(args);
        std::fputs(line, stdout);
        text_ += line;
    }

    void Save() {
        wchar_t path[MAX_PATH]{};
        const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (n == 0U || n >= MAX_PATH) return;
        std::wstring file(path, n);
        file.resize(file.find_last_of(L'\\') + 1U);
        file += simulated_ ? L"delivery-probe-simulated.txt" : L"delivery-probe.txt";
        FILE* f = nullptr;
        if (_wfopen_s(&f, file.c_str(), L"w") == 0 && f != nullptr) {
            (void)std::fputs(text_.c_str(), f);
            (void)std::fclose(f);
            std::printf("\nSaved to %ls\n", file.c_str());
        } else {
            std::printf("\nCould not write %ls\n", file.c_str());
        }
    }

    [[nodiscard]] bool Stopping() noexcept {
        if (!simulated_ && (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) g_stop.store(true, std::memory_order_release);
        return g_stop.load(std::memory_order_acquire) || GetTickCount64() >= deadline_;
    }

    [[nodiscard]] double Us(uint64_t from, uint64_t to) const noexcept {
        return to > from ? static_cast<double>(to - from) * 1e6 / static_cast<double>(timing_.GetTscFrequencyHz()) : 0.0;
    }

    void Rest(uint32_t us) noexcept {
        if (us == 0U) return;
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>(us) * 10LL;
        // Asleep the whole time: a spinning thread would keep the PC from resting.
        if (timer_ != nullptr && SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) (void)WaitForSingleObject(timer_, 100U);
        else Sleep(us / 1'000U);
    }

    // `first`: F24 down or one count right; otherwise F24 up or one count left.
    [[nodiscard]] static bool Send(bool mouse, bool first) noexcept {
        auto& t = NativeHidTransport::Instance();
        if (mouse) return t.SubmitMouse(0U, first ? 1 : -1, 0);
        const uint8_t key = kF24Usage;
        return t.SubmitKeyboard(0U, &key, first ? 1 : 0);
    }

    [[nodiscard]] bool SendOrRetry(bool mouse, bool first, Result& r) noexcept {
        for (int i = 0; i < 5; ++i) {
            if (Send(mouse, first)) {
                away_ = first;
                return true;
            }
            ++r.refused;
        }
        return false;
    }

    // The virtual device needs a moment before Windows listens to it.
    void WarmUp(bool mouse, Result& r) noexcept {
        const ULONGLONG until = GetTickCount64() + 8'000ULL;
        while (!r.seen && !Stopping() && GetTickCount64() < until) {
            for (const bool first : {true, false}) {
                if (!first && !away_) continue; // nothing to undo
                Arm(Want(mouse, first));
                if (!SendOrRetry(mouse, first, r)) continue;
                for (int i = 0; i < 50 && g_board.appTsc.load(std::memory_order_acquire) == 0ULL; ++i) Sleep(1U);
                r.seen = g_board.appTsc.load(std::memory_order_acquire) != 0ULL;
            }
        }
        g_board.want.store(0U, std::memory_order_release);
        Sleep(50U);
    }

    static void Arm(uint32_t want) noexcept {
        g_board.want.store(0U, std::memory_order_seq_cst);
        g_board.appTsc.store(0ULL, std::memory_order_relaxed);
        g_board.hookTsc.store(0ULL, std::memory_order_relaxed);
        g_board.want.store(want, std::memory_order_seq_cst);
    }

    [[nodiscard]] Result Measure(bool mouse) {
        using mask::timing::TimingEngine;
        Result r{};
        for (auto& gap : r.us) for (auto& stage : gap) stage.reserve(kPerGap);
        WarmUp(mouse, r);
        if (!r.seen) {
            if (away_) (void)SendOrRetry(mouse, false, r);
            away_ = false;
            return r;
        }
        const auto& slot = NativeHidTransport::Instance().slots_[static_cast<size_t>(mouse ? HidDeviceRole::Mouse : HidDeviceRole::Keyboard)];
        const uint64_t arriveTsc = timing_.MicrosecondsToTsc(kArriveUs);
        const uint64_t hookTsc = timing_.MicrosecondsToTsc(kHookExtraUs);
        const bool gated = slot.signalView != nullptr &&
            (std::atomic_ref<uint32_t>(slot.signalView->driverCaps).load(std::memory_order_acquire) & kSignalCapInputWaiters) != 0U;
        const bool acks = slot.ackView != nullptr &&
            (std::atomic_ref<const uint32_t>(slot.ackView->caps).load(std::memory_order_acquire) & kInputAckCapDelivered) != 0U;
        uint32_t missingInARow = 0U;
        std::vector<double>* hookList = nullptr; // where the last hook time went, until the real mouse is ruled out
        uint32_t otherMouse = 0U;
        const auto dropMixedHook = [&]() noexcept {
            if (mouse && hookList != nullptr && g_board.otherMouse.load(std::memory_order_acquire) != otherMouse) {
                hookList->pop_back();
                ++r.hookMixed;
            }
            hookList = nullptr;
        };
        for (uint32_t i = 0; i < kPerGap * kGapUs.size() && !Stopping(); ++i) {
            const size_t gap = (i / kBlock) % kGapUs.size();
            const bool first = !away_;
            // Uneven, so the samples do not all land on the same point of Windows' own timer.
            Rest(kGapUs[gap] == 0U ? 0U : kGapUs[gap] + (i % 7U) * 90U);
            dropMixedHook(); // its raw report may have come after the sample ended
            otherMouse = g_board.otherMouse.load(std::memory_order_acquire);
            Arm(Want(mouse, first));
            const bool asleep = gated && std::atomic_ref<int32_t>(slot.signalView->inputWaiters).load(std::memory_order_acquire) > 0;
            if (!SendOrRetry(mouse, first, r)) continue;
            std::array<uint64_t, kStages> at{};
            at[kSignal] = TimingEngine::ReadTsc();
            // This thread is the only writer, so both stay as they are until the next Send.
            const uint64_t written = slot.lastWriteTsc;
            const uint32_t seq = slot.localSeqNo;
            ++r.sent;
            if (gated && !asleep) ++r.noSignal;
            uint64_t now = at[kSignal];
            for (;;) {
                if (asleep) {
                    // The driver counts itself out as it wakes and in again before it sleeps.
                    const int32_t waiting = std::atomic_ref<int32_t>(slot.signalView->inputWaiters).load(std::memory_order_acquire);
                    now = TimingEngine::ReadTsc();
                    if (at[kAwake] == 0ULL && waiting <= 0) at[kAwake] = now;
                    else if (at[kAwake] != 0ULL && at[kFinished] == 0ULL && waiting > 0) at[kFinished] = now;
                }
                if (acks && at[kAcked] == 0ULL) {
                    const uint32_t have = std::atomic_ref<const uint32_t>(slot.ackView->deliveredSeq).load(std::memory_order_acquire);
                    if (have != 0U && static_cast<int32_t>(have - seq) >= 0) at[kAcked] = TimingEngine::ReadTsc();
                }
                at[kApp] = g_board.appTsc.load(std::memory_order_acquire);
                at[kHook] = g_board.hookTsc.load(std::memory_order_acquire);
                const bool arrived = at[kApp] != 0ULL && (!acks || at[kAcked] != 0ULL);
                if (arrived && at[kHook] != 0ULL) break;
                now = TimingEngine::ReadTsc();
                if (now - written > arriveTsc || (arrived && now - written > hookTsc && now - at[kApp] > hookTsc)) break;
                _mm_pause();
            }
            g_board.want.store(0U, std::memory_order_release);
            for (size_t s = 0; s < kStages; ++s) if (at[s] != 0ULL) r.us[gap][s].push_back(Us(written, at[s]));
            if (at[kHook] != 0ULL) hookList = &r.us[gap][kHook]; else ++r.noHook;
            if (acks && at[kAcked] == 0ULL) ++r.noAck;
            missingInARow = at[kApp] != 0ULL ? 0U : missingInARow + 1U;
            if (at[kApp] == 0ULL) {
                ++r.lostApp;
                if (missingInARow >= kGiveUpAfter) { r.gaveUp = true; break; }
            }
        }
        Sleep(2U);
        dropMixedHook();
        // A stop in between leaves F24 down or the pointer one step off.
        if (away_) (void)SendOrRetry(mouse, false, r);
        away_ = false;
        return r;
    }

    void Print(const char* name, const Result& r) {
        if (!r.seen) {
            Say("%s: %s\n\n", name, g_stop.load() ? "stopped before it began." :
                "Windows never reported anything from the virtual device, so there is nothing to measure.");
            return;
        }
        Say("%s: %u reports\n", name, r.sent);
        Say("%-32s| %-23s| %-23s| %-23s\n", "Microseconds after the write", "busy (no pause)", "rested 2 ms", "rested 15 ms");
        Say("%-32s| %7s%7s%7s  | %7s%7s%7s  | %7s%7s%7s\n", "", "median", "p90", "p99", "median", "p90", "p99", "median", "p90", "p99");
        for (size_t s = 0; s < kStages; ++s) {
            Say("%-32s", kStageNames[s]);
            for (const auto& gap : r.us) {
                std::vector<double> v = gap[s];
                if (v.empty()) { Say("| %7s%7s%7s  ", "-", "-", "-"); continue; }
                std::sort(v.begin(), v.end());
                const auto p = [&v](double q) { return v[static_cast<size_t>(q * static_cast<double>(v.size() - 1U))]; };
                Say("| %7.1f%7.1f%7.1f  ", p(0.5), p(0.9), p(0.99));
            }
            Say("\n");
        }
        Say("Never reached the app: %u. Not seen by the hook: %u. Not acknowledged: %u. Tries the driver was not ready for: %u.\n",
            r.lostApp, r.noHook, r.noAck, r.refused);
        Say("Driver already awake, so no wakeup was needed: %u.", r.noSignal);
        if (r.hookMixed != 0U) Say(" Hook times left out because the real mouse moved: %u.", r.hookMixed);
        Say("\n%s\n", r.gaveUp ? "Stopped early: several in a row never arrived.\n" : "");
    }

    [[nodiscard]] bool RunLive() {
        const Refusal why = WhyNot(OtherMaskRunning(), NativeHidTransport::IsProcessElevated(), NativeHidTransport::IsUmdf2DriverInstalled());
        if (why != Refusal::None) {
            Say("%s\n", why == Refusal::OtherMask
                    ? "Mask is already running. Close it first (also in the tray), because both would use the same virtual devices."
                : why == Refusal::NotAdministrator
                    ? "This needs administrator rights. Open a terminal with \"Run as administrator\" and start it from there."
                    : "The virtual keyboard and mouse driver is not installed. Start Mask once as administrator, then try again.");
            return false;
        }
        // Held to the end, so a Mask started meanwhile does not take the devices away.
        const HANDLE single = CreateMutexW(nullptr, FALSE, mask::app::kMutexName);
        const bool taken = single == nullptr || GetLastError() == ERROR_ALREADY_EXISTS;
        bool ok = false;
        if (taken) {
            Say("Mask is already running. Close it first.\n");
        } else {
            (void)SetConsoleCtrlHandler(&OnConsoleClose, TRUE);
            const auto previous = SetUnhandledExceptionFilter(&OnCrash);
            Say("Presses F24 and nudges the pointer by one step and back. No clicks. Takes well under a minute.\n"
                "Press Escape to stop. Leave the mouse alone for the best numbers.\n\n");
            ok = RunOnDevices();
            NativeHidTransport::Instance().Shutdown(false); // sends "nothing pressed" first, then removes the devices
            (void)SetUnhandledExceptionFilter(previous);
        }
        if (single != nullptr) CloseHandle(single);
        return ok;
    }

    [[nodiscard]] bool RunOnDevices() {
        auto& t = NativeHidTransport::Instance();
        // Without the devices this can fall back to a loopback; that would measure nothing.
        if (!t.InitializeLiveHardware() || !t.AreControllersLive() || t.IsLoopbackActive() || t.WindowsInputOn()) {
            Say("The virtual keyboard and mouse could not be started: %ls\n", t.GetLastStatusMessage());
            return false;
        }
        Listener app;
        Listener hooks;
        if (!app.Start(false) || !hooks.Start(true)) {
            Say("Windows did not let Mask listen for input, so nothing was sent.\n");
            return false;
        }
        const bool ok = MeasureBoth();
        const auto bell = [](int32_t idx) -> const char* {
            wchar_t key[64]{};
            (void)swprintf_s(key, L"SOFTWARE\\HIDMaestro\\Controller%d", idx);
            DWORD value = 0U;
            DWORD size = sizeof(value);
            const LSTATUS rc = RegGetValueW(HKEY_LOCAL_MACHINE, key, L"AckSignal", RRF_RT_REG_DWORD, nullptr, &value, &size);
            return rc != ERROR_SUCCESS ? "yes (not set)" : value == 0U ? "no" : "yes";
        };
        Say("The driver also signals each acknowledgement: keyboard %s, mouse %s.\n",
            bell(t.slots_[1].info.transportIdx), bell(t.slots_[0].info.transportIdx));
        return ok;
    }

    [[nodiscard]] bool MeasureBoth() {
        deadline_ = GetTickCount64() + kTimeLimitMs;
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        const HANDLE boost = mask::timing::TimingEngine::BoostThreadToProAudio();
        keyboard_ = Measure(false);
        mouse_ = Measure(true);
        (void)NativeHidTransport::Instance().ReleaseAllNeutral();
        mask::timing::TimingEngine::RevertThreadProAudio(boost);
        (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
        if (timer_ != nullptr) CloseHandle(timer_);
        timer_ = nullptr;
        Print("Keyboard", keyboard_);
        Print("Mouse", mouse_);
        if (g_stop.load(std::memory_order_acquire)) Say("Stopped on request; the numbers cover what was sent until then.\n");
        Say("The wakeup and hand-over times are seen from outside, so they can read a little late. The hook runs\n"
            "beside the app window here, as it does in Mask, and can add to the app's time.\n");
        return keyboard_.seen && mouse_.seen && !keyboard_.gaveUp && !mouse_.gaveUp;
    }

    // ---- Simulation ----------------------------------------------------------------------------------

    static constexpr uint32_t kSimDriverUs = 30U; // wake to acknowledgement
    static constexpr uint32_t kSimAppUs    = 40U; // acknowledgement to the app
    static constexpr uint32_t kSimHookUs   = 25U; // app to hook
    static constexpr uint32_t kSimLoseEach = 97U; // this many reports apart, one never reaches the app

    void SimSpin(uint32_t us) const noexcept {
        const uint64_t until = mask::timing::TimingEngine::ReadTsc() + timing_.MicrosecondsToTsc(us);
        while (mask::timing::TimingEngine::ReadTsc() < until) _mm_pause();
    }

    // Driver, Windows and reader in one: known delays, through the same parsing as real events.
    void SimulatedReader(bool mouse, SimulatedDriverGate& gate) noexcept {
        auto& slot = NativeHidTransport::Instance().slots_[mouse ? 0U : 1U];
        const HANDLE boost = mask::timing::TimingEngine::BoostThreadToProAudio();
        uint32_t reports = 0U;
        uint32_t last = 0U;
        bool wasDown = false;
        while (gate.Wait()) {
            uint32_t seq = 0U;
            std::array<uint8_t, 8> report{};
            do {
                seq = std::atomic_ref<uint32_t>(slot.inputView->seqNo).load(std::memory_order_acquire);
                std::memcpy(report.data(), slot.inputView->extendedReportData, report.size());
                std::atomic_thread_fence(std::memory_order_acquire);
            } while ((seq & 1U) != 0U || std::atomic_ref<uint32_t>(slot.inputView->seqNo).load(std::memory_order_relaxed) != seq);
            if (seq == last) continue;
            last = seq;
            SimSpin(kSimDriverUs);
            auto& ack = *const_cast<HIDMaestroSharedAck*>(slot.ackView);
            std::atomic_ref<uint32_t>(ack.deliveredSeq).store(seq, std::memory_order_release);
            SimSpin(kSimAppUs);
            RAWINPUT raw{};
            const bool down = report[2] == kF24Usage;
            if (mouse) {
                raw.header.dwType = RIM_TYPEMOUSE;
                raw.data.mouse.lLastX = static_cast<int16_t>(report[2] | (report[3] << 8U));
                simClicks_ = simClicks_ || report[0] != 0U || report[1] != 0U;
                simNet_ += raw.data.mouse.lLastX;
                if (raw.data.mouse.lLastX == 0) continue; // the release at the end
            } else {
                raw.header.dwType = RIM_TYPEKEYBOARD;
                raw.data.keyboard.VKey = VK_F24;
                raw.data.keyboard.Flags = down ? RI_KEY_MAKE : RI_KEY_BREAK;
                for (size_t i = 0; i < report.size(); ++i) simOtherKeys_ = simOtherKeys_ || (report[i] != 0U && (i != 2U || !down));
                simDown_ = down;
                if (down == wasDown) continue;
                wasDown = down;
            }
            const uint64_t tsc = mask::timing::TimingEngine::ReadTsc();
            if (++reports % kSimLoseEach == 0U) { ++simLost_[mouse ? 0U : 1U]; continue; }
            // A real device of the same kind must not count as ours. For the mouse that also makes the hook time
            // useless, so only now and then.
            if (!mouse || reports % 10U == 0U) OnRaw(raw, false, tsc);
            OnRaw(raw, true, tsc);
            SimSpin(kSimHookUs);
            const uint64_t hooked = mask::timing::TimingEngine::ReadTsc();
            if (mouse) {
                OnMouseHook(MSLLHOOKSTRUCT{}, hooked);
            } else {
                KBDLLHOOKSTRUCT k{};
                k.vkCode = VK_F24;
                k.flags = LLKHF_INJECTED | (down ? 0U : LLKHF_UP);
                OnKeyHook(k, hooked - 1ULL); // someone's injected F24 must not count
                k.flags = down ? 0U : LLKHF_UP;
                OnKeyHook(k, hooked);
            }
        }
        mask::timing::TimingEngine::RevertThreadProAudio(boost);
    }

    [[nodiscard]] bool RunSimulated() {
        auto& t = NativeHidTransport::Instance();
        if (!t.InitializeLoopbackBench(true)) {
            Say("FAILED: no loopback device.\n");
            return false;
        }
        {
            // The real window opens and closes; its events are not used here.
            Listener window;
            if (!window.Start(false)) { Say("FAILED: the Raw Input window did not open.\n"); return false; }
        }
        g_stop.store(false);
        std::array<std::unique_ptr<SimulatedDriverGate>, 2> gates{};
        for (size_t i = 0; i < gates.size(); ++i) {
            auto& slot = t.slots_[i];
            HANDLE mapping = nullptr;
            HIDMaestroSharedSignal* const view = SimulatedDriverGate::MapSection(mapping);
            if (view == nullptr) { t.Shutdown(false); return false; }
            slot.signalMapping = mapping;
            slot.signalView = view;
            slot.paceLikeLive = true;
            gates[i] = std::make_unique<SimulatedDriverGate>(slot.inputEvent, *view);
        }
        std::thread mouse([&]() noexcept { SimulatedReader(true, *gates[0]); });
        std::thread keyboard([&]() noexcept { SimulatedReader(false, *gates[1]); });
        const bool finished = MeasureBoth();
        Sleep(20U);
        for (auto& g : gates) g->Stop();
        mouse.join();
        keyboard.join();
        t.Shutdown(false);
        const bool ok = finished && CheckSimulation();
        Say("%s\n", ok ? "Simulation passed: known delays and losses were measured as they were." : "FAILED");
        return ok;
    }

    [[nodiscard]] bool CheckSimulation() {
        bool ok = true;
        const auto expect = [&](bool good, const char* what) { if (!good) { Say("Wrong: %s\n", what); ok = false; } };
        expect(!simClicks_ && !simOtherKeys_, "something other than F24 and plain moves was sent");
        expect(simNet_ == 0 && !simDown_, "the pointer or F24 did not end where it began");
        for (size_t d = 0; d < 2U; ++d) {
            const Result& r = d == 0U ? mouse_ : keyboard_;
            expect(r.sent == kPerGap * kGapUs.size(), "number of reports");
            expect(simLost_[d] != 0U && r.lostApp == simLost_[d], "lost reports");
            for (const auto& gap : r.us) {
                const auto median = [&gap](size_t s) {
                    std::vector<double> v = gap[s];
                    if (v.empty()) return -1.0;
                    std::nth_element(v.begin(), v.begin() + static_cast<ptrdiff_t>(v.size() / 2U), v.end());
                    return v[v.size() / 2U];
                };
                const auto close = [](double got, double want) { return got > want - 3.0 && got < want + 10.0; };
                expect(median(kAwake) > 0.0 && median(kSignal) > 0.0, "signal or wake time missing");
                expect(close(median(kAcked) - median(kAwake), kSimDriverUs), "driver time");
                expect(close(median(kApp) - median(kAcked), kSimAppUs), "app time");
                expect(close(median(kHook) - median(kApp), kSimHookUs), "hook time");
            }
        }
        expect(mouse_.hookMixed != 0U && mouse_.hookMixed < 60U && keyboard_.hookMixed == 0U, "moves of the real mouse");
        return ok;
    }

    const bool simulated_;
    mask::timing::TimingEngine timing_{};
    std::string text_{};
    ULONGLONG deadline_{0};
    HANDLE timer_{nullptr};
    bool away_{false}; // F24 is down, or the pointer is one step to the right
    Result keyboard_{};
    Result mouse_{};
    std::array<std::atomic<uint32_t>, 2> simLost_{};
    std::atomic<bool> simClicks_{false};
    std::atomic<bool> simOtherKeys_{false};
    std::atomic<bool> simDown_{false};
    std::atomic<int32_t> simNet_{0};
};

} // namespace mask::hid

namespace mask::app {

int RunDeliveryProbe(bool simulated) noexcept {
    int rc = 1;
    try {
        mask::hid::DeliveryProbe probe(simulated);
        rc = probe.Run();
    } catch (...) {
        mask::hid::NativeHidTransport::Instance().EmergencyTeardown(false);
        std::printf("FAILED: out of memory.\n");
    }
    mask::hid::g_done.store(true, std::memory_order_release);
    return rc;
}

} // namespace mask::app
