#pragma once

#include "core/core_contracts.hpp"
#include "input/input_pipeline.hpp"
#include "hid/hidmaestro_bridge.hpp"

#include <windows.h>
#include <cstdint>
#include <atomic>
#include <thread>

namespace mask::safety {

/**
 * @brief Crash-Proof Native C++ Anti-Lockout Watchdog for HIDMaestro v2.1.0 + Microsoft GameInput.
 *
 * Runs on its own high-priority thread, independent of the engine, and guarantees that no synthetic key or
 * button is ever left held down:
 *
 *   1. Panic chord (L-Ctrl + R-Ctrl + Esc): the input thread signals this thread, which reacts immediately.
 *   2. Engine stall: if the engine heartbeat stops advancing for `watchdogTimeoutMs` (clamped 100..5000, default 400 ms).
 *   3. Process crash / console close / shutdown: neutral reports (`ReleaseAllNeutral`), then virtual controllers
 *      are torn down natively (`EmergencyTeardownHardware(false)` — zero .NET).
 */
class Watchdog {
public:
    using SafeStopCallback   = void (*)(mask::core::SafeStopReason reason) noexcept;
    using AuxCleanupCallback = void (*)() noexcept;

    static constexpr uint32_t kMinTimeoutMs     = 100U;
    static constexpr uint32_t kMaxTimeoutMs     = 5000U;
    static constexpr uint32_t kDefaultTimeoutMs = 400U;

    [[nodiscard]] static constexpr uint32_t ClampTimeoutMs(uint32_t ms) noexcept {
        if (ms < kMinTimeoutMs) return kMinTimeoutMs;
        if (ms > kMaxTimeoutMs) return kMaxTimeoutMs;
        return ms;
    }

    explicit Watchdog(
        mask::core::EngineSharedState& sharedState,
        SafeStopCallback onSafeStop = nullptr,
        uint32_t watchdogTimeoutMs = kDefaultTimeoutMs
    ) noexcept;
    ~Watchdog() noexcept;

    Watchdog(const Watchdog&) = delete;
    Watchdog& operator=(const Watchdog&) = delete;

    void SetAuxCleanupCallback(AuxCleanupCallback cb) noexcept;
    void SetTimeoutMs(uint32_t timeoutMs) noexcept;
    [[nodiscard]] uint32_t GetTimeoutMs() const noexcept {
        return watchdogTimeoutMs_.load(std::memory_order_acquire);
    }

    void Start();
    void Stop(bool tearDownVirtualControllers = false) noexcept;

    void SafeStop(mask::core::SafeStopReason reason) noexcept;
    void ExecuteEmergencyRecovery(bool tearDownVirtualControllers = false) noexcept;
    void ReleaseAllSyntheticHeldInputs() noexcept;
    void ClearVirtualEchoTokens() noexcept;

    [[nodiscard]] static bool RunWatchdogSelfTest() noexcept;

private:
    static constexpr DWORD kTickMs = 25; // heartbeat sampling period

    static std::atomic<Watchdog*> s_activeWatchdogInstance;

    static LONG WINAPI UnhandledSehCrashFilter(EXCEPTION_POINTERS* exceptionInfo) noexcept;
    static BOOL WINAPI ConsoleCtrlFailSafeHandler(DWORD ctrlType) noexcept;
    static void InstallCrashAndConsoleFailSafeHandlers() noexcept;

    void WatchdogThreadMain() noexcept;

    mask::core::EngineSharedState&  sharedState_;
    SafeStopCallback                onSafeStop_{nullptr};
    std::atomic<AuxCleanupCallback> auxCleanupCallback_{nullptr};
    std::atomic<uint32_t>           watchdogTimeoutMs_{kDefaultTimeoutMs};
    std::atomic<bool>               watchdogRunning_{false};
    std::thread                     workerThread_{};
};

} // namespace mask::safety
