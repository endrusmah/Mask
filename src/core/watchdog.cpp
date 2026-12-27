#include "core/watchdog.hpp"
#include "engine/parallel_output_hub.hpp"

namespace mask::safety {

std::atomic<Watchdog*> Watchdog::s_activeWatchdogInstance{nullptr};

Watchdog::Watchdog(
    mask::core::EngineSharedState& sharedState,
    SafeStopCallback onSafeStop,
    uint32_t watchdogTimeoutMs
) noexcept
    : sharedState_(sharedState)
    , onSafeStop_(onSafeStop)
    , watchdogTimeoutMs_(ClampTimeoutMs(watchdogTimeoutMs)) {
    s_activeWatchdogInstance.store(this, std::memory_order_release);
    InstallCrashAndConsoleFailSafeHandlers();
}

Watchdog::~Watchdog() noexcept {
    Stop(false);
    Watchdog* expected = this;
    (void)s_activeWatchdogInstance.compare_exchange_strong(
        expected, nullptr, std::memory_order_acq_rel, std::memory_order_relaxed);
}

void Watchdog::SetAuxCleanupCallback(AuxCleanupCallback cb) noexcept {
    auxCleanupCallback_.store(cb, std::memory_order_release);
}

void Watchdog::SetTimeoutMs(uint32_t timeoutMs) noexcept {
    watchdogTimeoutMs_.store(ClampTimeoutMs(timeoutMs), std::memory_order_release);
}

void Watchdog::Start() {
    if (watchdogRunning_.load(std::memory_order_acquire)) {
        return;
    }
    watchdogRunning_.store(true, std::memory_order_release);
    workerThread_ = std::thread([this]() { WatchdogThreadMain(); });
}

void Watchdog::Stop(bool tearDownVirtualControllers) noexcept {
    const bool wasRunning = watchdogRunning_.exchange(false, std::memory_order_acq_rel);
    mask::input::WakeWatchdog();
    if (workerThread_.joinable()) {
        workerThread_.join();
    }
    if (wasRunning) {
        ReleaseAllSyntheticHeldInputs();
        ClearVirtualEchoTokens();
        if (tearDownVirtualControllers) {
            mask::bridge::HIDMaestroHost::Instance().EmergencyTeardownHardware(false);
        }
    }
}

void Watchdog::SafeStop(mask::core::SafeStopReason reason) noexcept {
    sharedState_.automationPaused.store(true, std::memory_order_release);
    sharedState_.flushAllRequested.store(true, std::memory_order_release);
    sharedState_.safeStopReason.store(static_cast<uint8_t>(reason), std::memory_order_release);
    if (const AuxCleanupCallback cleanup = auxCleanupCallback_.load(std::memory_order_acquire)) {
        cleanup();
    }
    ReleaseAllSyntheticHeldInputs();
    mask::input::WakeEngine();
    if (onSafeStop_ != nullptr) {
        onSafeStop_(reason);
    }
}

void Watchdog::ExecuteEmergencyRecovery(bool tearDownVirtualControllers) noexcept {
    IGameInput* gi = mask::input::GameInputGlobalContext::gameInputInstance.load(std::memory_order_acquire);
    const GameInputCallbackToken tok = mask::input::GameInputGlobalContext::readingToken.exchange(0, std::memory_order_acq_rel);
    if (gi != nullptr && tok != 0) {
        gi->StopCallback(tok);
    }

    if (const AuxCleanupCallback cleanup = auxCleanupCallback_.load(std::memory_order_acquire)) {
        cleanup();
    }

    ReleaseAllSyntheticHeldInputs();

    if (tearDownVirtualControllers) {
        mask::bridge::HIDMaestroHost::Instance().EmergencyTeardownHardware(false);
    }
}

void Watchdog::ReleaseAllSyntheticHeldInputs() noexcept {
    mask::hid::ParallelOutputHub::ReleaseActiveHubNeutral();

    for (uint16_t vk = 0; vk < 256; ++vk) {
        if (sharedState_.syntheticHeldState[vk].exchange(0U, std::memory_order_acq_rel) != 0U) {
            mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, vk, false);
        }
    }
    for (auto& w : sharedState_.syntheticKeyBits) {
        w.store(0ULL, std::memory_order_release);
    }
    sharedState_.activeMouseButtonMask.store(0U, std::memory_order_release);
    sharedState_.activeKeyModifierMask.store(0U, std::memory_order_release);

    // 100% native C++ driver-level neutralizer fallback (zero .NET).
    mask::bridge::HIDMaestroHost::Instance().ReleaseAllNeutralHardware();
}

void Watchdog::ClearVirtualEchoTokens() noexcept {
    mask::input::InputDispatcher::ClearVirtualEchoTokens(sharedState_);
}

LONG WINAPI Watchdog::UnhandledSehCrashFilter(EXCEPTION_POINTERS* /*exceptionInfo*/) noexcept {
    if (auto* wd = s_activeWatchdogInstance.load(std::memory_order_acquire)) {
        wd->ExecuteEmergencyRecovery(true);
    } else {
        mask::bridge::HIDMaestroHost::Instance().EmergencyTeardownHardware(false);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

BOOL WINAPI Watchdog::ConsoleCtrlFailSafeHandler(DWORD ctrlType) noexcept {
    switch (ctrlType) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            if (auto* wd = s_activeWatchdogInstance.load(std::memory_order_acquire)) {
                wd->sharedState_.engineRunning.store(false, std::memory_order_release);
                mask::input::WakeEngine();
                wd->ExecuteEmergencyRecovery(true);
            } else {
                mask::bridge::HIDMaestroHost::Instance().EmergencyTeardownHardware(false);
            }
            return FALSE;
        default:
            return FALSE;
    }
}

void Watchdog::InstallCrashAndConsoleFailSafeHandlers() noexcept {
    SetUnhandledExceptionFilter(UnhandledSehCrashFilter);
    SetConsoleCtrlHandler(ConsoleCtrlFailSafeHandler, TRUE);
}

void Watchdog::WatchdogThreadMain() noexcept {
    (void)SetThreadDescription(GetCurrentThread(), L"Mask watchdog");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    const HANDLE wakeEvent = mask::input::GameInputGlobalContext::watchdogWakeEvent;

    uint64_t lastHeartbeat = sharedState_.heartbeatCounter.load(std::memory_order_acquire);
    DWORD    silentTicks   = 0;
    bool     stallReported = false;

    while (watchdogRunning_.load(std::memory_order_acquire) &&
           sharedState_.engineRunning.load(std::memory_order_acquire)) {

        bool fullTick = true;
        if (wakeEvent != nullptr) {
            fullTick = (WaitForSingleObject(wakeEvent, kTickMs) == WAIT_TIMEOUT);
        } else {
            Sleep(kTickMs);
        }

        // 1. Physical Emergency Panic Chord (L-Ctrl + R-Ctrl + Esc)
        if (sharedState_.emergencyPanicTriggered.exchange(false, std::memory_order_acq_rel)) {
            SafeStop(mask::core::SafeStopReason::PanicChord);
            continue;
        }

        // 2. Real-Time Engine Heartbeat Progression against configurable timeoutMs (100..5000 ms)
        const uint64_t currentHeartbeat = sharedState_.heartbeatCounter.load(std::memory_order_acquire);
        if (currentHeartbeat != lastHeartbeat) {
            lastHeartbeat = currentHeartbeat;
            silentTicks   = 0;
            stallReported = false;
        } else if (currentHeartbeat > 0 && fullTick) {
            ++silentTicks;
            const DWORD timeoutMs = static_cast<DWORD>(watchdogTimeoutMs_.load(std::memory_order_acquire));
            if (!stallReported && silentTicks * kTickMs >= timeoutMs) {
                stallReported = true;
                SafeStop(mask::core::SafeStopReason::EngineStall);
            }
        }
    }
}

bool Watchdog::RunWatchdogSelfTest() noexcept {
    if (ClampTimeoutMs(10U) != kMinTimeoutMs ||
        ClampTimeoutMs(9999U) != kMaxTimeoutMs ||
        ClampTimeoutMs(400U) != 400U) {
        return false;
    }

    auto& transport = mask::hid::NativeHidTransport::Instance();
    if (!transport.InitializeLoopbackBench(false)) {
        return false;
    }

    mask::core::EngineSharedState state{};
    state.engineRunning.store(true, std::memory_order_release);
    state.heartbeatCounter.store(1ULL, std::memory_order_release);
    state.syntheticHeldState['A'].store(1U, std::memory_order_release);
    state.activeMouseButtonMask.store(mask::bridge::hm::MouseBtn_Left, std::memory_order_release);

    static std::atomic<uint32_t> s_stopCount{0U};
    static std::atomic<uint8_t>  s_lastReason{0U};
    s_stopCount.store(0U, std::memory_order_release);
    s_lastReason.store(0U, std::memory_order_release);

    auto onStop = [](mask::core::SafeStopReason r) noexcept {
        s_lastReason.store(static_cast<uint8_t>(r), std::memory_order_release);
        s_stopCount.fetch_add(1U, std::memory_order_acq_rel);
    };

    Watchdog wd(state, onStop, 50U); // clamps to 100 ms
    if (wd.GetTimeoutMs() != 100U) {
        return false;
    }
    wd.SetTimeoutMs(9000U);
    if (wd.GetTimeoutMs() != 5000U) {
        return false;
    }
    wd.SetTimeoutMs(100U);

    wd.Start();

    // 1. Wait up to 350 ms for stall detection at 100 ms timeout
    for (int i = 0; i < 35; ++i) {
        if (s_stopCount.load(std::memory_order_acquire) >= 1U) {
            break;
        }
        Sleep(10);
    }
    if (s_stopCount.load(std::memory_order_acquire) < 1U ||
        s_lastReason.load(std::memory_order_acquire) != static_cast<uint8_t>(mask::core::SafeStopReason::EngineStall) ||
        !state.automationPaused.load(std::memory_order_acquire) ||
        state.syntheticHeldState['A'].load(std::memory_order_acquire) != 0U ||
        state.activeMouseButtonMask.load(std::memory_order_acquire) != 0U) {
        state.engineRunning.store(false, std::memory_order_release);
        wd.Stop(false);
        transport.Shutdown(false);
        return false;
    }

    // 2. Panic chord verification
    state.automationPaused.store(false, std::memory_order_release);
    state.syntheticHeldState['W'].store(1U, std::memory_order_release);
    state.emergencyPanicTriggered.store(true, std::memory_order_release);
    for (int i = 0; i < 20; ++i) {
        if (s_stopCount.load(std::memory_order_acquire) >= 2U) {
            break;
        }
        Sleep(10);
    }
    const bool panicOk = (s_stopCount.load(std::memory_order_acquire) >= 2U) &&
                         (s_lastReason.load(std::memory_order_acquire) == static_cast<uint8_t>(mask::core::SafeStopReason::PanicChord)) &&
                         state.automationPaused.load(std::memory_order_acquire) &&
                         (state.syntheticHeldState['W'].load(std::memory_order_acquire) == 0U);

    state.engineRunning.store(false, std::memory_order_release);
    wd.Stop(true);
    transport.Shutdown(false);
    return panicOk;
}

} // namespace mask::safety
