// ParallelRuleScheduler worker pool: parked worker threads, phase-locked waits and the
// compiled action interpreter (ExecuteRuleOnWorker / Bezier), plus worker cancellation.
// This is the real-time hot path: no allocation, no blocking locks.

#include "parallel_rule_scheduler_internal.hpp"

#include <bit>

namespace mask::runtime {

// =====================================================================================
//  Worker Pool & Phase-Locked Execution
// =====================================================================================

void ParallelRuleScheduler::WorkerThreadLoop(size_t slotIdx) noexcept {
    (void)SetThreadDescription(GetCurrentThread(), L"Mask rule worker");
    auto& slot = workers_[slotIdx];
    uint32_t seenCmdGen = 0U;
    bool justWorked = false;
    const uint64_t lingerTsc = timingEngine_.MicrosecondsToTsc(50ULL);
    // Boosted for good: a sleeping thread costs nothing, while boosting it after a trigger arrived
    // roughly doubled the time to the first click after a pause.
    const HANDLE mmcss = mask::timing::TimingEngine::BoostThreadToProAudio();

    while (!slot.stopRequested.load(std::memory_order_acquire)) {
        const uint32_t curCmdGen = slot.commandGen.load(std::memory_order_acquire);
        if (curCmdGen == seenCmdGen) {
            if (slot.wakeEvent != nullptr) {
                // Right after a job, max precision looks for the next one a moment longer: a launch that comes in
                // time needs no wake. Once only, so an idle worker still sleeps.
                if (std::exchange(justWorked, false) && sharedState_.spinPolicy.load(std::memory_order_relaxed) == 1U) {
                    const uint64_t start = mask::timing::TimingEngine::ReadTsc();
                    while (slot.commandGen.load(std::memory_order_acquire) == seenCmdGen &&
                           !slot.stopRequested.load(std::memory_order_relaxed) &&
                           mask::timing::TimingEngine::ReadTsc() - start < lingerTsc) {
                        _mm_pause();
                    }
                    continue;
                }
                // Say so, then look again. WakeWorkers publishes the job, then looks at `parked`. With both
                // sides seq_cst at least one sees the other, so no job is left waiting.
                slot.parked.store(true, std::memory_order_seq_cst);
                if (slot.commandGen.load(std::memory_order_seq_cst) == seenCmdGen &&
                    !slot.stopRequested.load(std::memory_order_acquire)) {
                    (void)WaitForSingleObject(slot.wakeEvent, INFINITE);
                }
                slot.parked.store(false, std::memory_order_relaxed);
            } else {
                Sleep(1U);
            }
            continue;
        }

        seenCmdGen = curCmdGen;

        const std::shared_ptr<const CompiledRuleSnapshot> snap = std::move(slot.jobSnapshot);
        const uint32_t ruleIdx     = slot.jobRuleIndex;
        const uint16_t trigVk      = slot.jobTriggerVk;
        bool byHold                = slot.jobTriggeredByHold;
        bool byAlways              = slot.jobTriggeredByAlwaysActive;
        bool skipFirst             = slot.jobSkipFirstAction;
        uint64_t firstPressTsc     = slot.jobFirstPressTsc;
        uint64_t launchTsc         = slot.jobLaunchTsc;
        const uint32_t myCancelGen = slot.jobExpectedCancelGen;

        if (snap != nullptr && !slot.stopRequested.load(std::memory_order_acquire)) {
            sharedState_.graphTelemetry.activeInstances.fetch_add(1U, std::memory_order_relaxed);
            for (;;) {
                ExecuteRuleOnWorker(
                    slotIdx,
                    *snap,
                    ruleIdx,
                    trigVk,
                    byHold,
                    byAlways,
                    skipFirst,
                    std::exchange(firstPressTsc, 0ULL),
                    launchTsc,
                    myCancelGen
                );

                outputHub_.ReleaseAllOwnedByWorker(static_cast<uint8_t>(slotIdx));
                slot.exclusiveMouseLockHeld = false;
                ReleaseMomentaryLayers(slot.momentaryLayerMask);

                const uint64_t pendingBit = 1ULL << (ruleIdx & 63U);
                const bool cancelled = slot.stopRequested.load(std::memory_order_acquire) ||
                                       (slot.cancelGen.load(std::memory_order_acquire) != myCancelGen);
                slot.assignedRuleIndex.store(kInvalidIndex, std::memory_order_seq_cst); // before looking for a queued run
                if (!cancelled &&
                    ruleIdx < kMaxCompiledTrackedRules &&
                    (rulePendingBits_[ruleIdx >> 6U].load(std::memory_order_seq_cst) & pendingBit) != 0ULL &&
                    (rulePendingBits_[ruleIdx >> 6U].fetch_and(~pendingBit, std::memory_order_acq_rel) & pendingBit) != 0ULL) {
                    if (!sharedState_.automationPaused.load(std::memory_order_acquire) &&
                        !TriggersSuppressed() &&
                        snap->generation == cachedSnapshotGen_.load(std::memory_order_acquire)) {
                        byHold    = false;
                        byAlways  = false;
                        skipFirst = false;
                        launchTsc = mask::timing::TimingEngine::ReadTsc();
                        slot.assignedRuleIndex.store(ruleIdx, std::memory_order_seq_cst);
                        continue;
                    }
                }
                break;
            }
            sharedState_.graphTelemetry.activeInstances.fetch_sub(1U, std::memory_order_relaxed);
        } else {
            outputHub_.ReleaseAllOwnedByWorker(static_cast<uint8_t>(slotIdx));
            slot.exclusiveMouseLockHeld = false;
            ReleaseMomentaryLayers(slot.momentaryLayerMask);
        }

        mask::core::AtHandoff(mask::core::HandoffPoint::WorkerLeaving);
        FreeWorkerSlot(slotIdx);
        justWorked = true;
    }

    mask::timing::TimingEngine::RevertThreadProAudio(mmcss);
}

// The last thing anybody does with a job: the slot may be given a new one from here on.
void ParallelRuleScheduler::FreeWorkerSlot(size_t slotIdx) noexcept {
    auto& slot = workers_[slotIdx];
    slot.assignedRuleIndex.store(kInvalidIndex, std::memory_order_release);
    slot.assignedSourceRuleIndex.store(kInvalidIndex, std::memory_order_release);
    slot.assignedTriggerVk.store(0U, std::memory_order_release);
    slot.assignedChordIndex.store(0xFFU, std::memory_order_release);
    slot.assignedTriggeredByHold.store(false, std::memory_order_release);
    slot.assignedTriggeredByAlwaysActive.store(false, std::memory_order_release);
    busyWorkers_.fetch_and(~(1U << slotIdx), std::memory_order_release);
}

// seq_cst here and in CancelWorkerSlot: the worker says it rests and then reads cancelGen, the other thread
// bumps cancelGen and then asks whether it rests. On the way out the worker takes the promise back first and
// reads cancelGen after that, so a release sent on its behalf is never followed by a press from it.
void ParallelRuleScheduler::SetAtRest(WorkerSlot& slot) noexcept {
    const bool more = slot.leftKeysDown || slot.exclusiveMouseLockHeld || slot.momentaryLayerMask != 0U;
    slot.atRest.store(more ? AtRest::Outputs : AtRest::Fully, std::memory_order_seq_cst);
}

bool ParallelRuleScheduler::WaitPhaseLocked(
    WorkerSlot& slot,
    uint64_t targetTsc,
    uint32_t expectedCancelGen
) const noexcept {
    const auto cancelled = [&]() noexcept {
        return slot.stopRequested.load(std::memory_order_acquire) ||
               slot.cancelGen.load(std::memory_order_seq_cst) != expectedCancelGen;
    };
    if (!cancelled() && mask::timing::TimingEngine::ReadTsc() >= targetTsc) {
        return true;
    }
    SetAtRest(slot);
    const auto wakeUp = [&]() noexcept {
        slot.atRest.store(AtRest::No, std::memory_order_seq_cst);
        return !cancelled();
    };
    for (;;) {
        if (cancelled()) {
            return wakeUp();
        }
        if (mask::timing::TimingEngine::ReadTsc() >= targetTsc) {
            return wakeUp();
        }
        if (timingEngine_.WaitUntilTscOrCancel(
                targetTsc,
                slot.waitTimer,
                slot.wakeEvent,
                &slot.cancelGen,
                expectedCancelGen)) {
            return wakeUp();
        }
    }
}

void ParallelRuleScheduler::ExecuteRuleOnWorker(
    size_t slotIdx,
    const CompiledRuleSnapshot& snap,
    uint32_t ruleIndex,
    uint16_t triggerVk,
    bool triggeredByHold,
    bool triggeredByAlwaysActive,
    bool skipFirstAction,
    uint64_t firstPressTsc,
    uint64_t launchTsc,
    uint32_t myCancelGen
) noexcept {
    if (ruleIndex >= snap.rules.size()) {
        return;
    }
    auto& slot = workers_[slotIdx];
    slot.leftKeysDown = false;
    const auto& rule = snap.rules[ruleIndex];
    const uint8_t workerId   = static_cast<uint8_t>(slotIdx);
    const uint8_t tier       = static_cast<uint8_t>(rule.priority);
    const int32_t ruleIdxInt = static_cast<int32_t>(ruleIndex);
    const uint32_t ruleEnd   = rule.firstActionIdx + rule.actionCount;

    const uint64_t runawayClampTsc = timingEngine_.NanosecondsToTsc(50'000'000ULL);
    const uint64_t catchUpTsc = timingEngine_.NanosecondsToTsc(200'000ULL);
    uint64_t nextTargetTsc = launchTsc;
    // `beganTsc`: when the step began, if that was before this thread got to it.
    auto advancePhaseLocked = [&](uint64_t stepTsc, uint64_t beganTsc = 0ULL) noexcept -> bool {
        if (slot.stopRequested.load(std::memory_order_acquire) ||
            slot.cancelGen.load(std::memory_order_acquire) != myCancelGen) {
            return false;
        }
        if (stepTsc == 0ULL) {
            return true;
        }
        const uint64_t nowTsc = beganTsc != 0ULL ? beganTsc : mask::timing::TimingEngine::ReadTsc();
        if (nowTsc > nextTargetTsc && (nowTsc - nextTargetTsc) > runawayClampTsc) {
            nextTargetTsc = nowTsc;
        }
        nextTargetTsc += stepTsc;
        // Make up for lost time a little per step. Taking it all back at once would turn the next presses
        // into ones far too short for the target to notice.
        const uint64_t shortest = nowTsc + stepTsc - (std::min)(stepTsc / 16ULL, catchUpTsc);
        return WaitPhaseLocked(slot, (std::max)(nextTargetTsc, shortest), myCancelGen);
    };

    if (rule.exclusiveMouseLock) {
        outputHub_.SetExclusiveMouseLock(workerId, tier, true);
        slot.exclusiveMouseLockHeld = true;
    }

    uint32_t pc = rule.firstActionIdx + (skipFirstAction ? 1U : 0U);
    std::array<CompiledLoopFrame, kMaxLoopDepth> loopStack{};
    uint8_t loopDepth = 0U;
    bool heldAnyKey     = false;
    bool heldAnyGamepad = false;

    auto isCancelled = [&]() noexcept -> bool {
        return slot.stopRequested.load(std::memory_order_acquire) ||
               slot.cancelGen.load(std::memory_order_seq_cst) != myCancelGen; // seq_cst: see SetAtRest
    };

    const auto instantTap = [](const CompiledAction& a) noexcept { return IsInstantTap(a); };
    // Timed and repeating output never runs more than a few edges ahead of the device: otherwise a slow
    // device keeps clicking long after the rule stopped. Waits outside the compositor lock.
    using mask::core::KeySend;
    auto waitForBacklog = [&](uint16_t vk, uint64_t limit, bool checkHold, KeySend send) noexcept {
        const uint64_t nap = timingEngine_.MicrosecondsToTsc(200ULL);
        const uint64_t start = mask::timing::TimingEngine::ReadTsc();
        for (unsigned spins = 0; outputHub_.PendingEdges(vk, send) + 2ULL > limit; ++spins) {
            if (isCancelled() || !outputHub_.IsRunning()) return false;
            if (checkHold && !IsPhysicallyHeld(triggerVk)) return false;
            if ((spins & 63U) != 63U) {
                _mm_pause();
            } else {
                const uint64_t now = mask::timing::TimingEngine::ReadTsc();
                if (now - start > nap && !WaitPhaseLocked(slot, now + nap, myCancelGen)) return false;
            }
        }
        return true;
    };
    // Keeps offering a press the lane cannot take yet. Gives up (counted as refused) after a second,
    // for example when six other keys stay down. Returns false only when the rule should stop.
    auto offer = [&](uint16_t vk, auto&& attempt) noexcept {
        const uint64_t start = mask::timing::TimingEngine::ReadTsc();
        while (attempt() == mask::hid::HubSubmit::Full) {
            if (isCancelled() || !outputHub_.IsRunning()) return false;
            const uint64_t now = mask::timing::TimingEngine::ReadTsc();
            if (now - start > timingEngine_.MicrosecondsToTsc(1'000'000ULL)) {
                mask::hid::ParallelOutputHub::CountRejectedPress(vk);
                return true;
            }
            if (!WaitPhaseLocked(slot, now + timingEngine_.MicrosecondsToTsc(500ULL), myCancelGen)) return false;
        }
        return true;
    };
    auto press = [&](uint8_t owner, uint16_t vk, KeySend send) noexcept {
        return offer(vk, [&]() noexcept { return outputHub_.TryKeyDown(owner, tier, vk, ruleIdxInt, 0ULL, send); });
    };
    auto pacedPress = [&](uint16_t vk, KeySend send) noexcept {
        return waitForBacklog(vk, mask::hid::kHubPacedBacklog, false, send) && press(workerId, vk, send);
    };
    auto tapOnce = [&](uint16_t vk, KeySend send) noexcept {
        return offer(vk, [&]() noexcept { return outputHub_.TryTapInstant(workerId, tier, vk, ruleIdxInt, send); });
    };
    auto repeatInstant = [&](uint16_t vk, uint32_t count, bool checkHold, KeySend send) noexcept {
        const bool forever = !count;
        const uint64_t limit = (forever || checkHold || rule.releaseToAbort) ? mask::hid::kHubPacedBacklog : 128ULL;
        // Recheck the shared depth only after using up this worker's local allowance.
        uint64_t allowance = 0;
        do {
            if (!allowance) {
                if (!waitForBacklog(vk, limit, checkHold, send)) return false;
                const auto pending = outputHub_.PendingEdges(vk, send);
                allowance = pending + 2 <= limit ? (limit - pending) / 2 : 1;
            }
            --allowance;
            if (isCancelled()) return false;
            if (checkHold && !IsPhysicallyHeld(triggerVk)) return true;
            if (!tapOnce(vk, send)) return false;
        } while (forever || --count);
        return true;
    };

    // Keys a "press" step left down. They outlive a flow that finishes, but not one that is stopped half
    // way: its own "release" step will never run.
    std::array<uint64_t, 4> leftDown{};
    const auto letGo = [&]() noexcept {
        if (!isCancelled()) return;
        for (size_t w = 0; w < leftDown.size(); ++w) {
            for (uint64_t bits = leftDown[w]; bits != 0ULL; bits &= bits - 1ULL) {
                const auto vk = static_cast<uint16_t>((w << 6U) | static_cast<size_t>(std::countr_zero(bits)));
                (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, tier, vk, ruleIdxInt);
            }
        }
    };
    struct AtExit { // the loop below returns from many places
        const decltype(letGo)& run;
        ~AtExit() { run(); }
    } const atExit{letGo};

    // Counts what a loop pass did that takes time or reaches the device. A pass that did nothing but check
    // something would spin a core for no gain, so it naps instead.
    uint64_t work = 0ULL;
    std::array<uint64_t, kMaxLoopDepth> passStart{};
    const auto isDown = [&](uint16_t vk) noexcept {
        return sharedState_.syntheticHeldState[vk & 0xFFU].load(std::memory_order_acquire) != 0U;
    };
    const auto napBetweenChecks = [&]() noexcept {
        LARGE_INTEGER due{};
        due.QuadPart = -5'000LL; // 500 us: far below a screen frame
        if (slot.waitTimer != nullptr && slot.wakeEvent != nullptr &&
            SetWaitableTimer(slot.waitTimer, &due, 0, nullptr, nullptr, FALSE)) {
            const HANDLE handles[2]{slot.wakeEvent, slot.waitTimer};
            (void)WaitForMultipleObjects(2U, handles, FALSE, 20U);
        } else {
            (void)SwitchToThread();
        }
    };

    bool stoppedByFlow = false;
    auto& graphTelemetry = sharedState_.graphTelemetry;

    while (pc < ruleEnd && !isCancelled()) {
        const auto& act = snap.actions[pc];
        if (act.telemetrySlot != mask::core::kNoTelemetrySlot) {
            graphTelemetry.Stamp(act.telemetrySlot, mask::timing::TimingEngine::ReadTsc());
        }

        switch (act.kind) {
            case mask::rules::ActionNodeKind::IfCheck:
            case mask::rules::ActionNodeKind::ElseBranch:
            case mask::rules::ActionNodeKind::EndIf:
            case mask::rules::ActionNodeKind::LoopStart:
            case mask::rules::ActionNodeKind::LoopEnd:
            case mask::rules::ActionNodeKind::SetVar:
            case mask::rules::ActionNodeKind::LayerAction:
                break;
            case mask::rules::ActionNodeKind::KeyAction: {
                // Pressing what is down already, or letting go of what is up, changes nothing.
                const auto mode = static_cast<mask::rules::KeyActionMode>(act.subMode);
                if (mode == mask::rules::KeyActionMode::Tap ||
                    isDown(act.vkCode) == (mode == mask::rules::KeyActionMode::UpOnly)) ++work;
                break;
            }
            default:
                ++work;
                break;
        }

        switch (act.kind) {
            case mask::rules::ActionNodeKind::KeyAction: {
                const auto mode = static_cast<mask::rules::KeyActionMode>(act.subMode);
                const uint64_t pressedTsc = std::exchange(firstPressTsc, 0ULL);
                const bool pressed = pressedTsc != 0ULL; // only ever set for the first step
                if (mode == mask::rules::KeyActionMode::Tap) {
                    if (instantTap(act)) {
                        if (!pressed && !tapOnce(act.vkCode, act.send)) return;
                        ++pc;
                        break;
                    }
                    if (act.vkCode != 0U && !pressed && !pacedPress(act.vkCode, act.send)) {
                        return;
                    }
                    const uint64_t downTsc = ApplyJitterAndSpeedTsc(
                        act.downNs,
                        rule.speedScale,
                        static_cast<mask::rules::JitterMode>(act.effectiveJitterMode),
                        act.effectiveJitterPct,
                        slot.prngState);
                    if (!advancePhaseLocked(downTsc, pressedTsc)) {
                        return;
                    }
                    if (act.vkCode != 0U && !mask::input::InputDispatcher::IsWheelVirtualKey(act.vkCode)) {
                        (void)outputHub_.SetKeyUp(workerId, tier, act.vkCode, ruleIdxInt);
                    }
                    const uint64_t upTsc = ApplyJitterAndSpeedTsc(
                        act.upNs,
                        rule.speedScale,
                        static_cast<mask::rules::JitterMode>(act.effectiveJitterMode),
                        act.effectiveJitterPct,
                        slot.prngState);
                    if (!advancePhaseLocked(upTsc)) {
                        return;
                    }
                } else if (mode == mask::rules::KeyActionMode::HoldWhileHeld) {
                    if (act.vkCode != 0U) {
                        if (!pressed && !press(workerId, act.vkCode, act.send)) {
                            return;
                        }
                        if (!mask::input::InputDispatcher::IsWheelVirtualKey(act.vkCode)) {
                            heldAnyKey = true;
                        }
                    }
                } else if (mode == mask::rules::KeyActionMode::DownOnly) {
                    if (act.vkCode != 0U) {
                        // Paced like a tap, or a loop of presses and releases would run far ahead of the device.
                        if (!isDown(act.vkCode) && !waitForBacklog(act.vkCode, mask::hid::kHubPacedBacklog, false, act.send)) return;
                        leftDown[(act.vkCode & 0xFFU) >> 6U] |= 1ULL << (act.vkCode & 63U);
                        slot.leftKeysDown = true;
                        if (!press(kCoordinatorWorkerId, act.vkCode, act.send)) {
                            return;
                        }
                    }
                } else if (mode == mask::rules::KeyActionMode::UpOnly) {
                    if (act.vkCode != 0U) {
                        (void)outputHub_.SetKeyUp(workerId, tier, act.vkCode, ruleIdxInt);
                        (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, tier, act.vkCode, ruleIdxInt);
                        leftDown[(act.vkCode & 0xFFU) >> 6U] &= ~(1ULL << (act.vkCode & 63U));
                    }
                }
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::RepeatOutput: {
                uint32_t remaining = act.repeatCount;
                const bool infinite = (act.repeatCount == 0U);
                if (instantTap(act) && !act.deltaX && !act.deltaY) {
                    const bool checkHold = infinite && triggeredByHold && !triggeredByAlwaysActive &&
                        rule.triggerMode == mask::rules::TriggerMode::Hold && triggerVk;
                    if (!repeatInstant(act.vkCode, remaining, checkHold, act.send) || (checkHold && !IsPhysicallyHeld(triggerVk))) return;
                    ++pc;
                    break;
                }
                // Convert exact pulse timings once per repeat train. Randomized
                // timing stays per edge to preserve the PRNG stream.
                const auto jitter = static_cast<mask::rules::JitterMode>(act.effectiveJitterMode);
                const bool exact = !act.effectiveJitterPct || jitter == mask::rules::JitterMode::Exact;
                auto ticks = [&](uint64_t ns) {
                    return ApplyJitterAndSpeedTsc(ns, rule.speedScale, jitter, act.effectiveJitterPct, slot.prngState);
                };
                const auto fixedDown = exact ? ticks(act.downNs) : 0ULL;
                const auto fixedUp = exact ? ticks(act.upNs) : 0ULL;
                for (;;) {
                    if (isCancelled()) {
                        return;
                    }
                    if (infinite && triggeredByHold && !triggeredByAlwaysActive &&
                        rule.triggerMode == mask::rules::TriggerMode::Hold &&
                        triggerVk != 0U && !IsPhysicallyHeld(triggerVk)) {
                        return;
                    }
                    if (act.vkCode != 0U && !pacedPress(act.vkCode, act.send)) {
                        return;
                    }
                    if (act.deltaX != 0 || act.deltaY != 0) {
                        (void)outputHub_.SetMouseDelta(workerId, tier, act.deltaX, act.deltaY, 0, 0, ruleIdxInt);
                    }

                    const auto downTsc = exact ? fixedDown : ticks(act.downNs);
                    if (!advancePhaseLocked(downTsc)) {
                        return;
                    }

                    if (act.vkCode != 0U && !mask::input::InputDispatcher::IsWheelVirtualKey(act.vkCode)) {
                        (void)outputHub_.SetKeyUp(workerId, tier, act.vkCode, ruleIdxInt);
                    }

                    const auto upTsc = exact ? fixedUp : ticks(act.upNs);
                    if (!advancePhaseLocked(upTsc)) {
                        return;
                    }

                    if (!infinite) {
                        if (remaining <= 1U) {
                            break;
                        }
                        --remaining;
                    }
                }
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::PointerDelta: {
                const auto pmode = static_cast<mask::rules::PointerDeltaMode>(act.subMode);
                const uint64_t durTsc = ApplyJitterAndSpeedTsc(
                    act.durationNs,
                    rule.speedScale,
                    mask::rules::JitterMode::Exact,
                    0U,
                    slot.prngState);
                if (pmode == mask::rules::PointerDeltaMode::RelativeBezier) {
                    if (!ExecuteBezierOnWorker(slotIdx, snap, rule, act, nextTargetTsc, myCancelGen)) {
                        return;
                    }
                } else if (pmode == mask::rules::PointerDeltaMode::AbsoluteMove) {
                    (void)outputHub_.SetAbsoluteCursorMove(workerId, tier, act.deltaX, act.deltaY, ruleIdxInt);
                    if (!advancePhaseLocked(durTsc)) {
                        return;
                    }
                } else if (pmode == mask::rules::PointerDeltaMode::Scroll) {
                    (void)outputHub_.SetMouseDelta(workerId, tier, 0, 0, act.auxParamA, act.auxParamB, ruleIdxInt);
                    if (!advancePhaseLocked(durTsc)) {
                        return;
                    }
                }
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::Wait: {
                if (act.flagA) {
                    const uint64_t startWaitTsc = mask::timing::TimingEngine::ReadTsc();
                    const uint64_t timeoutTsc = (act.auxParamA > 0)
                        ? (startWaitTsc + timingEngine_.NanosecondsToTsc(static_cast<uint64_t>(act.auxParamA) * 1'000'000ULL))
                        : kNoDeadline;
                    const uint64_t pollStepTsc = timingEngine_.NanosecondsToTsc(1'000'000ULL);
                    for (;;) {
                        if (isCancelled()) {
                            return;
                        }
                        const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
                        const bool condMet = (act.conditionIndex != kInvalidIndex)
                            ? EvaluateCompiledCondition(snap, act.conditionIndex, nowTsc, slot.prngState)
                            : true;
                        if (condMet || (timeoutTsc < kNoDeadline && nowTsc >= timeoutTsc)) {
                            nextTargetTsc = nowTsc;
                            break;
                        }
                        if (!advancePhaseLocked(pollStepTsc)) {
                            return;
                        }
                    }
                } else {
                    const uint64_t waitTsc = ApplyJitterAndSpeedTsc(
                        act.durationNs,
                        rule.speedScale,
                        static_cast<mask::rules::JitterMode>(act.effectiveJitterMode),
                        act.effectiveJitterPct,
                        slot.prngState);
                    if (!advancePhaseLocked(waitTsc)) {
                        return;
                    }
                }
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::LoopStart: {
                const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
                bool enter = true;
                if (act.flagA && triggerVk != 0U && !IsPhysicallyHeld(triggerVk)) {
                    enter = false;
                }
                if (enter && act.flagB && act.conditionIndex != kInvalidIndex) {
                    enter = EvaluateCompiledCondition(snap, act.conditionIndex, nowTsc, slot.prngState);
                }
                if (!enter || loopDepth >= kMaxLoopDepth) {
                    const uint32_t endIdx = (act.jumpTargetA != kInvalidIndex) ? act.jumpTargetA : ruleEnd;
                    pc = (endIdx < ruleEnd) ? (endIdx + 1U) : ruleEnd;
                } else {
                    // Collapse a pure one-tap loop. Conditional and nested
                    // bodies retain the interpreter's control-flow checks.
                    if (!act.flagB && pc + 2U < ruleEnd && act.jumpTargetA == pc + 2U &&
                        snap.actions[pc + 2U].kind == mask::rules::ActionNodeKind::LoopEnd) {
                        const auto& tap = snap.actions[pc + 1U];
                        if (tap.kind == mask::rules::ActionNodeKind::KeyAction &&
                            tap.subMode == static_cast<uint8_t>(mask::rules::KeyActionMode::Tap) &&
                            instantTap(tap)) {
                            if (tap.telemetrySlot != mask::core::kNoTelemetrySlot) {
                                graphTelemetry.Stamp(tap.telemetrySlot, mask::timing::TimingEngine::ReadTsc());
                            }
                            if (!repeatInstant(tap.vkCode, act.repeatCount, act.flagA && triggerVk, tap.send)) return;
                            pc += 3U;
                            break;
                        }
                    }
                    passStart[loopDepth] = work;
                    auto& frame = loopStack[loopDepth++];
                    frame.loopStartActionIdx  = pc;
                    frame.remainingIterations = act.repeatCount;
                    frame.infinite            = (act.repeatCount == 0U);
                    frame.whileHeld           = act.flagA;
                    frame.hasWhileCondition   = act.flagB;
                    frame.whileConditionIdx   = act.conditionIndex;
                    ++pc;
                }
                break;
            }

            case mask::rules::ActionNodeKind::LoopEnd: {
                if (loopDepth == 0U) {
                    ++pc;
                    break;
                }
                auto& frame = loopStack[loopDepth - 1U];
                const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
                bool cont = !isCancelled();
                if (cont && frame.whileHeld && triggerVk != 0U && !IsPhysicallyHeld(triggerVk)) {
                    cont = false;
                }
                if (cont && frame.hasWhileCondition && frame.whileConditionIdx != kInvalidIndex) {
                    cont = EvaluateCompiledCondition(snap, frame.whileConditionIdx, nowTsc, slot.prngState);
                }
                if (cont && !frame.infinite) {
                    if (frame.remainingIterations > 1U) {
                        --frame.remainingIterations;
                    } else {
                        cont = false;
                    }
                }
                if (cont) {
                    if ((frame.infinite || frame.whileHeld || frame.hasWhileCondition) && passStart[loopDepth - 1U] == work) {
                        napBetweenChecks();
                        ++work; // an outer loop has had its rest too
                    }
                    passStart[loopDepth - 1U] = work;
                    pc = frame.loopStartActionIdx + 1U;
                } else {
                    --loopDepth;
                    ++pc;
                }
                break;
            }

            case mask::rules::ActionNodeKind::IfCheck: {
                const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
                const bool condTrue = (act.conditionIndex != kInvalidIndex)
                    ? EvaluateCompiledCondition(snap, act.conditionIndex, nowTsc, slot.prngState)
                    : false;
                if (condTrue) {
                    ++pc;
                } else {
                    const uint32_t target = (act.jumpTargetA != kInvalidIndex) ? act.jumpTargetA : ruleEnd;
                    pc = (target < ruleEnd) ? (target + 1U) : ruleEnd;
                }
                break;
            }

            case mask::rules::ActionNodeKind::ElseBranch: {
                const uint32_t target = (act.jumpTargetA != kInvalidIndex) ? act.jumpTargetA : ruleEnd;
                pc = (target < ruleEnd) ? (target + 1U) : ruleEnd;
                break;
            }

            case mask::rules::ActionNodeKind::EndIf:
                ++pc;
                break;

            case mask::rules::ActionNodeKind::LayerAction: {
                const auto lmode = static_cast<mask::rules::LayerActionMode>(act.subMode);
                const uint8_t target = act.targetLayer;
                if (target < mask::core::kMaxLayers) {
                    switch (lmode) {
                        case mask::rules::LayerActionMode::Momentary:
                            AcquireMomentaryLayer(slot.momentaryLayerMask, target);
                            break;
                        case mask::rules::LayerActionMode::Toggle:
                            ToggleLayerBit(target);
                            break;
                        case mask::rules::LayerActionMode::OneShot:
                            ArmOneShotLayer(target, triggerVk);
                            break;
                        case mask::rules::LayerActionMode::Set:
                            SetBaseLayer(target);
                            break;
                    }
                }
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::SetVar: {
                const auto op = static_cast<mask::rules::SetVarOp>(act.subMode);
                if (act.varSlot < kMaxVarSlots) {
                    auto& atom = vars_[act.varSlot];
                    int64_t newVal = 0LL;
                    switch (op) {
                        case mask::rules::SetVarOp::Set:
                            newVal = act.varValueInt;
                            atom.store(newVal, std::memory_order_release);
                            break;
                        case mask::rules::SetVarOp::Inc:
                            newVal = atom.fetch_add(act.varValueInt, std::memory_order_acq_rel) + act.varValueInt;
                            break;
                        case mask::rules::SetVarOp::Dec:
                            newVal = atom.fetch_sub(act.varValueInt, std::memory_order_acq_rel) - act.varValueInt;
                            break;
                        case mask::rules::SetVarOp::Toggle: {
                            int64_t expected = atom.load(std::memory_order_acquire);
                            do {
                                newVal = (expected == 0LL) ? 1LL : 0LL;
                            } while (!atom.compare_exchange_weak(
                                expected, newVal, std::memory_order_acq_rel, std::memory_order_acquire));
                            break;
                        }
                    }
                    if (act.isBuiltinUnlockedVar) {
                        sharedState_.remapUnlocked.store(newVal != 0LL, std::memory_order_release);
                    }
                } else if (act.isBuiltinUnlockedVar) {
                    if (op == mask::rules::SetVarOp::Set) {
                        sharedState_.remapUnlocked.store(act.varValueInt != 0LL, std::memory_order_release);
                    } else if (op == mask::rules::SetVarOp::Toggle) {
                        const bool cur = sharedState_.remapUnlocked.load(std::memory_order_acquire);
                        sharedState_.remapUnlocked.store(!cur, std::memory_order_release);
                    }
                }
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::StartCooldown: {
                if (act.cooldownSlot < kMaxCooldownSlots) {
                    const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
                    const uint64_t durTsc = timingEngine_.NanosecondsToTsc(act.durationNs);
                    cooldownExpireTsc_[act.cooldownSlot].store(nowTsc + durTsc, std::memory_order_release);
                }
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::GamepadOutput: {
                const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
                ApplyGamepadAction(workerId, tier, act, nowTsc, heldAnyGamepad);
                if (!act.flagA && act.durationNs > 0ULL) {
                    const uint64_t durTsc = timingEngine_.NanosecondsToTsc(act.durationNs);
                    if (!advancePhaseLocked(durTsc)) {
                        return;
                    }
                    (void)outputHub_.SetGamepadContribution(
                        workerId, tier, 0U, 0U, 0U, 0, 0, 0, 0, false, ruleIdxInt);
                }
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::RadialMenu: {
                sharedState_.radialMenuVisible.store(true, std::memory_order_release);
                EmitBridgeCommand(snap, RuntimeBridgeKind::RadialMenu, rule, act, pc);
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::WarpToMonitor: {
                MonitorBounds bounds{};
                bool validMon = false;
                AcquireSRWLockShared(&monitorLock_);
                if (act.auxParamA >= 0 && static_cast<size_t>(act.auxParamA) < monitorCount_) {
                    bounds = monitors_[static_cast<size_t>(act.auxParamA)];
                    validMon = true;
                }
                ReleaseSRWLockShared(&monitorLock_);
                if (validMon) {
                    const int32_t cx = bounds.left + (bounds.right - bounds.left) / 2;
                    const int32_t cy = bounds.top + (bounds.bottom - bounds.top) / 2;
                    (void)outputHub_.SetAbsoluteCursorMove(workerId, tier, cx, cy, ruleIdxInt);
                }
                EmitBridgeCommand(snap, RuntimeBridgeKind::WarpToMonitor, rule, act, pc);
                ++pc;
                break;
            }

            case mask::rules::ActionNodeKind::SwitchProfile:
                EmitBridgeCommand(snap, RuntimeBridgeKind::SwitchProfile, rule, act, pc);
                ++pc;
                break;

            case mask::rules::ActionNodeKind::LaunchProgram:
                EmitBridgeCommand(snap, RuntimeBridgeKind::LaunchProgram, rule, act, pc);
                ++pc;
                break;

            case mask::rules::ActionNodeKind::RunCommand:
                EmitBridgeCommand(snap, RuntimeBridgeKind::RunCommand, rule, act, pc);
                ++pc;
                break;

            case mask::rules::ActionNodeKind::StopFlow: {
                const auto scope = static_cast<mask::rules::StopScope>(act.subMode);
                if (scope != mask::rules::StopScope::ThisRun) {
                    ForEachBusyWorker([&](size_t i, const WorkerSlot& w) noexcept {
                        if (i == slotIdx) {
                            return;
                        }
                        if (scope == mask::rules::StopScope::EntireFlow) {
                            const auto* other = snap.GetRule(w.assignedRuleIndex.load(std::memory_order_acquire));
                            if (other == nullptr || rule.flowGroupId == 0U || other->flowGroupId != rule.flowGroupId) {
                                return;
                            }
                        }
                        CancelWorkerSlot(i);
                    });
                }
                stoppedByFlow = true;
                pc = ruleEnd;
                break;
            }
        }
    }

    // Hold-until-release: park at 0% CPU until cancelled on key release / condition fall / abort
    if (!stoppedByFlow &&
        !isCancelled() &&
        triggeredByHold &&
        (heldAnyKey || heldAnyGamepad || slot.momentaryLayerMask != 0U || slot.exclusiveMouseLockHeld)) {
        mask::core::AtHandoff(mask::core::HandoffPoint::WorkerHolding);
        SetAtRest(slot);
        while (!isCancelled()) {
            if (slot.wakeEvent != nullptr) {
                (void)WaitForSingleObject(slot.wakeEvent, INFINITE);
            } else {
                Sleep(1U);
            }
        }
        slot.atRest.store(AtRest::No, std::memory_order_release); // cancelled: nothing follows but cleaning up
    }
}

bool ParallelRuleScheduler::ExecuteBezierOnWorker(
    size_t slotIdx,
    const CompiledRuleSnapshot& snap,
    const CompiledRule& rule,
    const CompiledAction& act,
    uint64_t& nextTargetTsc,
    uint32_t myCancelGen
) noexcept {
    auto& slot = workers_[slotIdx];
    const uint8_t workerId   = static_cast<uint8_t>(slotIdx);
    const uint8_t tier       = static_cast<uint8_t>(rule.priority);
    const int32_t ruleIdxInt = static_cast<int32_t>(rule.ruleIndex);

    const mask::rules::Point2f* pts = (act.curvePointCount > 0U &&
        act.curvePointStart + act.curvePointCount <= snap.curvePoints.size())
        ? (snap.curvePoints.data() + act.curvePointStart)
        : nullptr;

    const Point2d p0 = EvalDeCasteljau(pts, act.curvePointCount, 0.0);
    double prevCurveX = p0.x;
    double prevCurveY = p0.y;
    double fracAccumX = 0.0;
    double fracAccumY = 0.0;

    auto sampleVar = [&](float maxPx) noexcept -> double {
        if (maxPx <= 0.0f) return 0.0;
        const double u = static_cast<double>(NextRandomU64(slot.prngState) >> 11ULL) * (1.0 / 9007199254740992.0);
        return (u * 2.0 - 1.0) * static_cast<double>(maxPx);
    };
    const double varOffsetX = sampleVar(act.variancePx[0]);
    const double varOffsetY = sampleVar(act.variancePx[1]);

    const uint64_t durTsc = ApplyJitterAndSpeedTsc(
        act.durationNs,
        rule.speedScale,
        mask::rules::JitterMode::Exact,
        0U,
        slot.prngState);

    if (durTsc == 0ULL) {
        const Point2d pEnd = EvalDeCasteljau(pts, act.curvePointCount, 1.0);
        const double curX = pEnd.x + varOffsetX;
        const double curY = pEnd.y + varOffsetY;
        const int32_t emitDx = static_cast<int32_t>(std::llround(curX - prevCurveX));
        const int32_t emitDy = static_cast<int32_t>(std::llround(curY - prevCurveY));
        if (emitDx != 0 || emitDy != 0) {
            (void)outputHub_.SetMouseDelta(workerId, tier, emitDx, emitDy, 0, 0, ruleIdxInt);
        }
        return true;
    }

    const uint64_t runawayClampTsc = timingEngine_.NanosecondsToTsc(50'000'000ULL);
    const uint64_t nowAnchor = mask::timing::TimingEngine::ReadTsc();
    if (nowAnchor > nextTargetTsc && (nowAnchor - nextTargetTsc) > runawayClampTsc) {
        nextTargetTsc = nowAnchor;
    }

    const uint64_t startTsc = nextTargetTsc;
    const uint64_t endTsc   = startTsc + durTsc;
    const uint64_t minStep  = timingEngine_.NanosecondsToTsc(500'000ULL);
    const uint64_t maxStep  = timingEngine_.NanosecondsToTsc(2'000'000ULL);
    const uint64_t stepTsc  = std::clamp<uint64_t>(durTsc / 16ULL, minStep, maxStep);

    while (nextTargetTsc < endTsc) {
        if (slot.stopRequested.load(std::memory_order_acquire) ||
            slot.cancelGen.load(std::memory_order_acquire) != myCancelGen) {
            return false;
        }
        const uint64_t nextSlice = nextTargetTsc + stepTsc;
        nextTargetTsc = (nextSlice < endTsc) ? nextSlice : endTsc;
        if (!WaitPhaseLocked(slot, nextTargetTsc, myCancelGen)) {
            return false;
        }

        const bool done = (nextTargetTsc >= endTsc);
        double u = done ? 1.0 : (static_cast<double>(nextTargetTsc - startTsc) / static_cast<double>(durTsc));
        if (u > 1.0) u = 1.0;

        double t = u;
        if (!done && act.smoothing > 0.0f) {
            const double smooth = u * u * (3.0 - 2.0 * u);
            t = u + (smooth - u) * static_cast<double>(act.smoothing);
        }

        const Point2d curvePt = EvalDeCasteljau(pts, act.curvePointCount, t);
        const double curX = curvePt.x + t * varOffsetX;
        const double curY = curvePt.y + t * varOffsetY;

        const double rawDx = (curX - prevCurveX) + fracAccumX;
        const double rawDy = (curY - prevCurveY) + fracAccumY;

        const int32_t emitDx = done ? static_cast<int32_t>(std::llround(rawDx)) : static_cast<int32_t>(std::trunc(rawDx));
        const int32_t emitDy = done ? static_cast<int32_t>(std::llround(rawDy)) : static_cast<int32_t>(std::trunc(rawDy));

        fracAccumX = rawDx - static_cast<double>(emitDx);
        fracAccumY = rawDy - static_cast<double>(emitDy);
        prevCurveX = curX;
        prevCurveY = curY;

        if (emitDx != 0 || emitDy != 0) {
            (void)outputHub_.SetMouseDelta(workerId, tier, emitDx, emitDy, 0, 0, ruleIdxInt);
        }
    }

    return true;
}

void ParallelRuleScheduler::CancelWorkerSlot(size_t slotIdx, bool letGoHere) noexcept {
    if (slotIdx >= kMaxParallelWorkers) {
        return;
    }
    auto& w = workers_[slotIdx];
    w.cancelGen.fetch_add(1U, std::memory_order_seq_cst);
    mask::core::AtHandoff(mask::core::HandoffPoint::SlotCancelled);
    if (w.holdsAlone.load(std::memory_order_seq_cst) && w.holdsAlone.exchange(false, std::memory_order_acq_rel)) {
        EndHoldAlone(slotIdx, letGoHere);
        return;
    }
    // Let go from here, without waiting for the worker to wake. It then finds nothing left to release.
    const auto rest = letGoHere ? w.atRest.load(std::memory_order_seq_cst) : AtRest::No;
    if (rest != AtRest::No && outputHub_.HasSlack()) {
        outputHub_.ReleaseAllOwnedByWorker(static_cast<uint8_t>(slotIdx));
        if (rest == AtRest::Fully) {
            // The run is over for everyone else. The worker only has to notice and free the slot.
            w.assignedRuleIndex.store(kInvalidIndex, std::memory_order_release);
            w.assignedSourceRuleIndex.store(kInvalidIndex, std::memory_order_release);
            w.assignedTriggerVk.store(0U, std::memory_order_release);
        }
    }
    if (letGoHere) {
        cancelledToWake_ |= 1U << slotIdx;
    } else if (w.wakeEvent != nullptr) {
        (void)SetEvent(w.wakeEvent);
    }
}

void ParallelRuleScheduler::EndHoldAlone(size_t slotIdx, bool launching) noexcept {
    auto& w = workers_[slotIdx];
    sharedState_.graphTelemetry.activeInstances.fetch_sub(1U, std::memory_order_relaxed);
    if (outputHub_.HasSlack()) {
        (void)outputHub_.SetKeyUp(
            static_cast<uint8_t>(slotIdx), w.jobPriorityTier, w.jobHoldVk, static_cast<int32_t>(w.jobRuleIndex));
        FreeWorkerSlot(slotIdx);
        return;
    }
    // Output is backed up, and a refused key-up would leave the key down for good. A job without a snapshot makes
    // the worker let go: it can wait for room, and counts what it cannot deliver. The slot stays busy until then.
    w.commandGen.fetch_add(1U, std::memory_order_release);
    if (launching) {
        launchedToWake_ |= 1U << slotIdx;
    } else if (w.wakeEvent != nullptr) {
        (void)SetEvent(w.wakeEvent);
    }
}

void ParallelRuleScheduler::WakeWorkers() noexcept {
    const uint32_t cancelled = std::exchange(cancelledToWake_, 0U);
    const uint32_t launched = std::exchange(launchedToWake_, 0U) & ~cancelled;
    if ((cancelled | launched) == 0U) {
        return;
    }
    // The jobs above were published with plain stores: order them before the look at `parked`.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    for (uint32_t left = cancelled | launched; left != 0U; left &= left - 1U) {
        const auto& w = workers_[static_cast<size_t>(std::countr_zero(left))];
        // A cancelled worker may be in any of its waits, so it always gets the event.
        const bool needed = (cancelled & left & (~left + 1U)) != 0U || w.parked.load(std::memory_order_relaxed);
        if (needed && w.wakeEvent != nullptr) {
            (void)SetEvent(w.wakeEvent);
        }
    }
}

void ParallelRuleScheduler::CancelWorkersForRule(uint32_t ruleIndex, bool onlyHoldOrReleaseToAbort) noexcept {
    ForEachBusyWorker([&](size_t i, const WorkerSlot& w) noexcept {
        if (w.assignedRuleIndex.load(std::memory_order_acquire) != ruleIndex) {
            return;
        }
        if (onlyHoldOrReleaseToAbort) {
            const bool byHold = w.assignedTriggeredByHold.load(std::memory_order_acquire);
            const auto* r = (activeSnap_ != nullptr) ? activeSnap_->GetRule(ruleIndex) : nullptr;
            const bool relAbort = (r != nullptr && r->releaseToAbort);
            if (!byHold && !relAbort) {
                return;
            }
        }
        CancelWorkerSlot(i, true);
    });
}

void ParallelRuleScheduler::CancelWorkersForTriggerVk(uint16_t vk) noexcept {
    if (vk == 0U || activeSnap_ == nullptr) {
        return;
    }
    ForEachBusyWorker([&](size_t i, const WorkerSlot& w) noexcept {
        if (w.assignedTriggerVk.load(std::memory_order_acquire) != vk ||
            w.assignedTriggeredByAlwaysActive.load(std::memory_order_acquire)) {
            return;
        }
        const uint32_t rIdx = w.assignedRuleIndex.load(std::memory_order_acquire);
        const auto* r = activeSnap_->GetRule(rIdx);
        const bool byHold = w.assignedTriggeredByHold.load(std::memory_order_acquire);
        // A toggled flow ends at the next press, never when the key comes up.
        const bool abortOnRel = byHold || (r != nullptr && r->releaseToAbort &&
                                           r->triggerMode != mask::rules::TriggerMode::Toggle);
        if (abortOnRel) {
            CancelWorkerSlot(i, true);
        }
    });
}

void ParallelRuleScheduler::CancelWorkersForChord(uint8_t chordIdx) noexcept {
    ForEachBusyWorker([&](size_t i, const WorkerSlot& w) noexcept {
        if (w.assignedChordIndex.load(std::memory_order_acquire) == chordIdx &&
            w.assignedTriggeredByHold.load(std::memory_order_acquire)) {
            CancelWorkerSlot(i, true);
        }
    });
}

uint32_t ParallelRuleScheduler::CountActiveWorkersForRule(uint32_t ruleIndex) const noexcept {
    uint32_t cnt = 0U;
    ForEachBusyWorker([&](size_t, const WorkerSlot& w) noexcept {
        if (w.assignedRuleIndex.load(std::memory_order_seq_cst) == ruleIndex) {
            ++cnt;
        }
    });
    return cnt;
}

} // namespace mask::runtime
