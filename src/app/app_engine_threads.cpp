#include "app/app.hpp"

#include <avrt.h>
#include <intrin.h>
#include <objbase.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>

namespace mask::app {

namespace {

inline constexpr uint64_t kMaxDeadlineTsc =
    static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());

struct MonitorEnumEngineCtx {
    std::array<mask::runtime::MonitorBounds, 8>* bounds{nullptr};
    size_t count{0U};
};

BOOL CALLBACK EngineMonitorEnumProc(HMONITOR hMon, HDC, LPRECT lprc, LPARAM lParam) noexcept {
    auto* ctx = reinterpret_cast<MonitorEnumEngineCtx*>(lParam);
    if (ctx == nullptr || ctx->bounds == nullptr || ctx->count >= 8U) {
        return FALSE;
    }
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    mask::runtime::MonitorBounds b{};
    if (GetMonitorInfoW(hMon, &mi)) {
        b.left   = mi.rcMonitor.left;
        b.top    = mi.rcMonitor.top;
        b.right  = mi.rcMonitor.right;
        b.bottom = mi.rcMonitor.bottom;
    } else if (lprc != nullptr) {
        b.left   = lprc->left;
        b.top    = lprc->top;
        b.right  = lprc->right;
        b.bottom = lprc->bottom;
    }
    (*ctx->bounds)[ctx->count++] = b;
    return TRUE;
}

void RefreshEngineMonitorRects(mask::runtime::ParallelRuleScheduler& scheduler) noexcept {
    std::array<mask::runtime::MonitorBounds, 8> rects{};
    MonitorEnumEngineCtx ctx{&rects, 0U};
    (void)EnumDisplayMonitors(nullptr, nullptr, EngineMonitorEnumProc, reinterpret_cast<LPARAM>(&ctx));
    if (ctx.count == 0U) {
        rects[0] = mask::runtime::MonitorBounds{
            0, 0,
            (std::max)(640, GetSystemMetrics(SM_CXSCREEN)),
            (std::max)(480, GetSystemMetrics(SM_CYSCREEN))
        };
        ctx.count = 1U;
    }
    scheduler.SetMonitorRects(rects.data(), ctx.count);
}

void EnsureWakeEventsInitialized() noexcept {
    if (mask::input::GameInputGlobalContext::engineWakeEvent == nullptr) {
        mask::input::GameInputGlobalContext::engineWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (mask::input::GameInputGlobalContext::outputWakeEvent == nullptr) {
        mask::input::GameInputGlobalContext::outputWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (mask::input::GameInputGlobalContext::watchdogWakeEvent == nullptr) {
        mask::input::GameInputGlobalContext::watchdogWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
}

} // namespace

// =====================================================================================
//  Startup Timing Precision Self-Test
// =====================================================================================

void App::RunStartupPacingSelfTest() noexcept {
    timingEngine_.SetSpinPolicy(static_cast<uint32_t>(model_.settings.spinPolicy));
    const uint64_t targetDeltaTsc = timingEngine_.NanosecondsToTsc(2'000'000ULL); // 2 ms
    const uint64_t startTsc       = timingEngine_.ReadTsc();
    const uint64_t targetTsc      = startTsc + targetDeltaTsc;
    const uint64_t actualTsc      = timingEngine_.WaitUntilTsc(targetTsc);
    timingEngine_.RecordJitterSampleTsc(targetTsc, actualTsc);
}

// =====================================================================================
//  Engine Coordinator Thread (ParallelRuleScheduler + ParallelOutputHub + Gamepad)
// =====================================================================================

// The part of an engine pass that reacts to input, run by the thread that received it. Refuses whenever the
// pass would do more than that: a stop, a new workspace, or output that is backed up and might have to wait.
bool App::RunBorrowedEnginePass() noexcept {
    if (!sharedState_.engineRunning.load(std::memory_order_acquire) ||
        sharedState_.flushAllRequested.load(std::memory_order_acquire) ||
        sharedState_.emergencyPanicTriggered.load(std::memory_order_acquire) ||
        controlEpoch_.load(std::memory_order_acquire) != engineSeenEpoch_ ||
        (sharedState_.simulateOnly.load(std::memory_order_acquire) ? 1ULL : 0ULL) != engineSeenSim_ ||
        !ruleScheduler_.CanBorrowTick() || !outputHub_.IsIdle()) return false;
    ruleScheduler_.CoordinatorTick(timingEngine_.ReadTsc(), true);
    return true;
}

void App::EngineThreadMain(bool selfTest, std::atomic<bool>* engineReadyFlag) noexcept {
    (void)SetThreadDescription(GetCurrentThread(), L"Mask engine");
    EnsureWakeEventsInitialized();

    // Match worker and output lane threads (MMCSS "Pro Audio" + TIME_CRITICAL, EcoQoS off);
    // spinPolicy only tunes spin lead/burst count, not scheduling priority.
    const HANDLE mmcss = mask::timing::TimingEngine::BoostThreadToProAudio();

    outputHub_.Start();
    ruleScheduler_.Start();
    ruleScheduler_.SetSnapshotHolder(&snapshotHolder_);
    ruleScheduler_.SetComplexSeqTriggerCallback(&App::OnTriggerComplexSeqStatic);

    RefreshEngineMonitorRects(ruleScheduler_);
    ruleScheduler_.SyncSnapshotAtTickBoundary();

    uint64_t& lastControlEpoch = engineSeenEpoch_;
    uint64_t& lastObservedSim  = engineSeenSim_;
    lastControlEpoch = controlEpoch_.load(std::memory_order_acquire);
    lastObservedSim  = sharedState_.simulateOnly.load(std::memory_order_acquire) ? 1ULL : 0ULL;
    uint32_t lastObservedSpin = sharedState_.spinPolicy.load(std::memory_order_acquire);
    bool     lastPaused       = sharedState_.automationPaused.load(std::memory_order_acquire);
    timingEngine_.SetSpinPolicy(lastObservedSpin);

    using mask::input::EngineBorrow;
    EngineBorrow::SetPass([](void* app) noexcept { return static_cast<App*>(app)->RunBorrowedEnginePass(); }, this);
    struct Parked { // the engine's pass may be borrowed while this exists
        Parked() noexcept { EngineBorrow::Park(); }
        ~Parked() { EngineBorrow::Unpark(); }
        Parked(const Parked&) = delete;
        Parked& operator=(const Parked&) = delete;
    };

    if (engineReadyFlag != nullptr) {
        engineReadyFlag->store(true, std::memory_order_release);
    }

    const HANDLE wakeEvent = mask::input::GameInputGlobalContext::engineWakeEvent;
    uint32_t lastWakeSeq = sharedState_.engineWakeSeq.load(std::memory_order_acquire);
    const auto burstTicks = timingEngine_.MicrosecondsToTsc(50ULL);
    uint64_t lastIdlePulseTsc = timingEngine_.ReadTsc();
    const uint64_t idleHeartbeatCapNs = 25'000'000ULL;

    while (sharedState_.engineRunning.load(std::memory_order_acquire)) {
        sharedState_.heartbeatCounter.fetch_add(1ULL, std::memory_order_release);
        const uint32_t wakeSeqBefore = sharedState_.engineWakeSeq.load(std::memory_order_acquire);

        // 1. Hot-swap compiled workspace snapshot & spin policy at tick boundary
        const uint64_t epochNow = controlEpoch_.load(std::memory_order_acquire);
        if (epochNow != lastControlEpoch) {
            lastControlEpoch = epochNow;
            ruleScheduler_.SyncSnapshotAtTickBoundary();
            RefreshEngineMonitorRects(ruleScheduler_);
        }

        const uint32_t spinNow = sharedState_.spinPolicy.load(std::memory_order_acquire);
        if (spinNow != lastObservedSpin) {
            lastObservedSpin = spinNow;
            timingEngine_.SetSpinPolicy(spinNow);
        }

        // Release active states safely when Stop-All requested
        if (sharedState_.flushAllRequested.exchange(false, std::memory_order_acq_rel)) {
            ruleScheduler_.AbortAllWorkers();
            outputHub_.ReleaseAllNeutral();
        }

        // Check Simulate-Only transitions cleanly
        const uint64_t simNow = sharedState_.simulateOnly.load(std::memory_order_acquire) ? 1ULL : 0ULL;
        if (simNow != lastObservedSim) {
            lastObservedSim = simNow;
            ruleScheduler_.AbortAllWorkers();
            outputHub_.ReleaseAllNeutral();
        }

        // 2. Consume input trigger queue + aux output queue & evaluate parallel workers / composite triggers
        const uint64_t nowTsc = timingEngine_.ReadTsc();
        ruleScheduler_.CoordinatorTick(nowTsc);

        const bool pausedNow = sharedState_.automationPaused.load(std::memory_order_acquire);
        if (lastPaused && !pausedNow) {
            pixelEngine_.NotifySnapshotUpdated();
            audioEngine_.NotifySnapshotUpdated();
        }
        lastPaused = pausedNow;

        // 3. Flush dirty KBM->Virtual Gamepad state through ParallelOutputHub (worker 58)
        mask::core::OutputBatchItem gpItem{};
        if (gamepadEngine_.FlushVirtualGamepadFrame(false, nowTsc, &gpItem, nullptr)) {
            const bool active = (gpItem.gpButtons != 0U || gpItem.gpLt != 0U || gpItem.gpRt != 0U ||
                                 gpItem.gpLx != 0 || gpItem.gpLy != 0 || gpItem.gpRx != 0 || gpItem.gpRy != 0);
            (void)outputHub_.SetGamepadContribution(
                mask::hid::kHubWorkerGamepad,
                static_cast<uint8_t>(mask::hid::HubPriorityTier::Normal),
                gpItem.gpButtons,
                gpItem.gpLt,
                gpItem.gpRt,
                gpItem.gpLx,
                gpItem.gpLy,
                gpItem.gpRx,
                gpItem.gpRy,
                active,
                gpItem.ruleIndex);
        }
        mask::core::OutputBatchItem directItem{};
        while (sharedState_.outputBatchQueue.try_pop(directItem)) {
            (void)outputHub_.EnqueueDirectBatchItem(directItem);
        }

        // 4. Drain runtime bridge commands (SwitchProfile, LaunchProgram, RunCommand, RadialMenu, Feedback*)
        mask::runtime::RuntimeBridgeCommand cmd{};
        while (ruleScheduler_.PopBridgeCommand(cmd)) {
            (void)seqEngine_.EnqueueCompiledBridgeCommand(cmd);
        }

        // 5. Mirror live rule mask cleanly for UI telemetry
        activeRuleMask_.store(ruleScheduler_.GetActiveRuleMask(), std::memory_order_release);

        const auto nextCoordinatorTick = ruleScheduler_.GetNextCoordinatorDeadlineTsc();
        const bool freshWake = lastWakeSeq != wakeSeqBefore;
        lastWakeSeq = wakeSeqBefore;
        // Bridge short gaps in a burst only after real activity, never on
        // periodic idle ticks or when a scheduled action has a deadline.
        if (spinNow == 1U && freshWake && nextCoordinatorTick >= kMaxDeadlineTsc) {
            const auto start = timingEngine_.ReadTsc();
            do {
                for (unsigned n = 0; n < 8; ++n) {
                    if (sharedState_.engineWakeSeq.load(std::memory_order_acquire) != wakeSeqBefore) break;
                    _mm_pause();
                }
                if (sharedState_.engineWakeSeq.load(std::memory_order_acquire) != wakeSeqBefore) break;
            } while (timingEngine_.ReadTsc() - start < burstTicks);
            if (sharedState_.engineWakeSeq.load(std::memory_order_acquire) != wakeSeqBefore) continue;
        }

        if (selfTest) {
            const auto nextDeadline = nextCoordinatorTick;
            if (nextDeadline < kMaxDeadlineTsc) {
                if (nextDeadline > nowTsc) {
                    const Parked parked;
                    (void)timingEngine_.WaitUntilTscOrEvent(
                        nextDeadline, wakeEvent, idleHeartbeatCapNs, &sharedState_.engineWakeSeq, wakeSeqBefore);
                }
            } else if (const Parked parked; sharedState_.engineWakeSeq.load(std::memory_order_acquire) == wakeSeqBefore) {
                if (wakeEvent != nullptr) {
                    (void)WaitForSingleObject(wakeEvent, 2U);
                } else {
                    Sleep(1U);
                }
            }
            continue;
        }

        // 6. High-precision wait until earliest active deadline or input wake event
        const auto nextDeadline = nextCoordinatorTick;
        const uint64_t afterWorkTsc = timingEngine_.ReadTsc();
        if (nextDeadline < kMaxDeadlineTsc) {
            lastIdlePulseTsc = afterWorkTsc;
            if (nextDeadline > afterWorkTsc) {
                const Parked waiting;
                (void)timingEngine_.WaitUntilTscOrEvent(
                    nextDeadline, wakeEvent, idleHeartbeatCapNs, &sharedState_.engineWakeSeq, wakeSeqBefore);
            }
        } else {
            if (freshWake) {
                lastIdlePulseTsc = afterWorkTsc;
            }
            const uint32_t pollUs = sharedState_.armedPollIntervalUs.load(std::memory_order_relaxed);
            const uint32_t pollMs = std::clamp<uint32_t>((pollUs + 999U) / 1000U, 1U, 20U);
            const uint64_t elapsedNs = timingEngine_.TscToNanoseconds(afterWorkTsc - lastIdlePulseTsc);
            // Paused or no rules: input, stop and panic all set the wake event, so only the watchdog's
            // heartbeat (checked every 25 ms, at least four misses) needs these ticks.
            // Keep fast polling for 100 ms after real activity; back off to 20 ms on timeouts.
            const auto* active = ruleScheduler_.GetActiveSnapshot();
            const bool parked = pausedNow || active == nullptr || active->rules.empty();
            const DWORD waitMs = parked ? 40U : (elapsedNs > 100'000'000ULL) ? 20U : static_cast<DWORD>(pollMs);
            bool woken = false;
            if (const Parked waiting; sharedState_.engineWakeSeq.load(std::memory_order_acquire) == wakeSeqBefore) {
                if (wakeEvent != nullptr) {
                    woken = (WaitForSingleObject(wakeEvent, waitMs) == WAIT_OBJECT_0);
                } else {
                    Sleep(waitMs);
                }
            } else {
                woken = true;
            }
            if (woken) {
                lastIdlePulseTsc = timingEngine_.ReadTsc();
            }
        }
    }

    EngineBorrow::SetPass(nullptr, nullptr);
    ruleScheduler_.Shutdown();
    outputHub_.Shutdown();
    mask::timing::TimingEngine::RevertThreadProAudio(mmcss);
}

// =====================================================================================
//  GameInput Capture Thread (Physical KB/Mouse + Gamepad Polling + MacroRecorder)
// =====================================================================================

void App::GameInputThreadMain(std::atomic<bool>* inputReadyFlag) noexcept {
    (void)SetThreadDescription(GetCurrentThread(), L"Mask input poll");
    EnsureWakeEventsInitialized();
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    mask::timing::TimingEngine::KeepCurrentThreadFullSpeed();

    IGameInput* gi = nullptr;
    GameInputCallbackToken token = 0ULL;

    mask::input::GameInputGlobalContext::sharedState = &sharedState_;
    mask::input::GameInputGlobalContext::perDeviceCallback.store(
        &App::OnPhysicalDeviceTransitionStatic,
        std::memory_order_release
    );

    if (SUCCEEDED(GameInputCreate(&gi)) && gi != nullptr) {
        // GameInput v2 and later sends no input at all to a process that is not in focus unless it opts in
        // (this applies to the v0 interface too). Without this, triggers stop working whenever the Mask window
        // is not the foreground window. 0x40 = GameInputEnableBackgroundInput (spelled out because older
        // Windows SDK GameInput.h headers do not define the name).
        gi->SetFocusPolicy(static_cast<GameInputFocusPolicy>(0x00000040));
        mask::input::GameInputGlobalContext::gameInputInstance.store(gi, std::memory_order_release);
        sharedState_.gameInputConnected.store(true, std::memory_order_release);
        (void)gi->RegisterReadingCallback(
            nullptr,
            GameInputKindKeyboard | GameInputKindMouse,
            0.0f,
            &sharedState_,
            &mask::input::OnGameInputReadingCallback,
            &token
        );
        mask::input::GameInputGlobalContext::readingToken.store(token, std::memory_order_release);
    }

    // Background-safe second source for physical keyboard / mouse buttons (see input_pipeline.hpp).
    mask::input::StartRawInputListener();

    if (inputReadyFlag != nullptr) {
        inputReadyFlag->store(true, std::memory_order_release);
    }

    const HANDLE pollTimer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    bool  hasLastRecCursor = false;
    POINT lastRecCursor{};

    while (sharedState_.engineRunning.load(std::memory_order_acquire)) {
        const uint64_t nowTsc = timingEngine_.ReadTsc();

        if (gi != nullptr) {
            IGameInputReading* reading = nullptr;
            if (SUCCEEDED(gi->GetCurrentReading(GameInputKindKeyboard | GameInputKindMouse, nullptr, &reading)) &&
                reading != nullptr) {
                mask::input::ProcessGameInputReading(reading);
                reading->Release();
            }
            (void)gamepadEngine_.PollGamepads(gi, nowTsc);
            gamepadEngine_.TickKbmMouseDecay();
        }

        if (recorder_.IsRecording() && model_.recorderRecordMouse) {
            POINT pt{};
            if (GetCursorPos(&pt)) {
                if (!hasLastRecCursor) {
                    lastRecCursor    = pt;
                    hasLastRecCursor = true;
                } else {
                    const int32_t dx = static_cast<int32_t>(pt.x - lastRecCursor.x);
                    const int32_t dy = static_cast<int32_t>(pt.y - lastRecCursor.y);
                    lastRecCursor = pt;
                    if (dx != 0 || dy != 0) {
                        const uint64_t ticksPerMs = timingEngine_.NanosecondsToTsc(1'000'000ULL);
                        recorder_.OnInputTransition(
                            0U, false, dx, dy, 0, nowTsc,
                            static_cast<double>((std::max<uint64_t>)(1ULL, ticksPerMs)));
                    }
                }
            }
        } else {
            hasLastRecCursor = false;
        }

        const uint32_t pollUs = sharedState_.armedPollIntervalUs.load(std::memory_order_relaxed);
        const uint32_t pollMs = std::clamp<uint32_t>((pollUs + 999U) / 1000U, 1U, 16U);
        const auto padCfg = gamepadEngine_.GetConfig();
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>(pollMs) * 10'000LL;
        if (recorder_.IsRecording() || padCfg.kbmToGamepad) {
            Sleep(pollMs); // both advance once per pass and are tuned to this rate
        } else if (!padCfg.enabled) {
            Sleep(50U);    // keys and buttons arrive by callback and Raw Input; this is only a safety net
        } else if (pollTimer != nullptr && SetWaitableTimer(pollTimer, &due, 0, nullptr, nullptr, FALSE)) {
            (void)WaitForSingleObject(pollTimer, 20U); // Sleep(1) can take 15 ms, which a stick would feel
        } else {
            Sleep(pollMs);
        }
    }

    if (pollTimer != nullptr) CloseHandle(pollTimer);
    mask::input::StopRawInputListener();

    sharedState_.gameInputConnected.store(false, std::memory_order_release);
    const GameInputCallbackToken activeTok =
        mask::input::GameInputGlobalContext::readingToken.exchange(0ULL, std::memory_order_acq_rel);
    if (gi != nullptr) {
        if (activeTok != 0ULL) {
            gi->StopCallback(activeTok);
        }
        mask::input::GameInputGlobalContext::gameInputInstance.store(nullptr, std::memory_order_release);
        gi->Release();
    }
    mask::input::GameInputGlobalContext::perDeviceCallback.store(nullptr, std::memory_order_release);
    mask::input::GameInputGlobalContext::sharedState = nullptr;

    if (SUCCEEDED(comHr)) {
        CoUninitialize();
    }
}

} // namespace mask::app
