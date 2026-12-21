// MacroRuntime chain execution: concurrency policies, chain instance stepping (loops, if/else,
// waits, Bezier pointer paths), gamepad output and runtime bridge / inspector telemetry.

#include "macro_runtime_internal.hpp"

namespace mask::runtime {

// =====================================================================================
//  Chain Execution, Concurrency Policies, Loops, Conditionals, Bezier & Bridge
// =====================================================================================

void MacroRuntime::TriggerRuleChain(
    uint32_t ruleIndex,
    uint16_t triggerVk,
    bool triggeredByHold,
    bool triggeredByAlwaysActive,
    uint8_t chordIndex,
    uint64_t /*eventTsc*/,
    uint64_t currentTsc,
    bool skipFirstAction
) noexcept {
    if (activeSnap_ == nullptr || ruleIndex >= activeSnap_->rules.size()) {
        return;
    }
    const auto& rule = activeSnap_->rules[ruleIndex];

    // Rule-level cooldown check
    if (rule.cooldownNs > 0ULL && ruleIndex < kMaxCompiledTrackedRules) {
        if (currentTsc < ruleCooldownExpireTsc_[ruleIndex]) {
            return;
        }
    }

    // Check existing active instances for this ruleIndex
    uint32_t existingMask = 0U;
    uint32_t cmask = activeChainMask_;
    while (cmask != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, cmask);
        cmask &= (cmask - 1U);
        if (chainPool_[idx].active && chainPool_[idx].ruleIndex == ruleIndex) {
            existingMask |= (1U << idx);
        }
    }

    if (existingMask != 0U) {
        switch (rule.concurrency) {
            case mask::rules::ConcurrencyPolicy::Ignore:
                return;

            case mask::rules::ConcurrencyPolicy::Restart: {
                uint32_t em = existingMask;
                while (em != 0U) {
                    unsigned long idx = 0;
                    _BitScanForward(&idx, em);
                    em &= (em - 1U);
                    StopAndReleaseChainInstance(idx);
                }
                break;
            }

            case mask::rules::ConcurrencyPolicy::Queue:
                if (ruleIndex < kMaxCompiledTrackedRules && rulePendingQueueCount_[ruleIndex] < 16U) {
                    ++rulePendingQueueCount_[ruleIndex];
                }
                return;

            case mask::rules::ConcurrencyPolicy::Cancel: {
                uint32_t em = existingMask;
                while (em != 0U) {
                    unsigned long idx = 0;
                    _BitScanForward(&idx, em);
                    em &= (em - 1U);
                    StopAndReleaseChainInstance(idx);
                }
                if (ruleIndex < kMaxCompiledTrackedRules) {
                    rulePendingQueueCount_[ruleIndex] = 0U;
                }
                return;
            }

            case mask::rules::ConcurrencyPolicy::Parallel:
                break;
        }
    }

    if (rule.cooldownNs > 0ULL && ruleIndex < kMaxCompiledTrackedRules) {
        ruleCooldownExpireTsc_[ruleIndex] = currentTsc + timingEngine_.NanosecondsToTsc(rule.cooldownNs);
    }

    LaunchChainInstance(
        ruleIndex,
        triggerVk,
        triggeredByHold,
        triggeredByAlwaysActive,
        chordIndex,
        currentTsc,
        skipFirstAction);
}

void MacroRuntime::LaunchChainInstance(
    uint32_t ruleIndex,
    uint16_t triggerVk,
    bool triggeredByHold,
    bool triggeredByAlwaysActive,
    uint8_t chordIndex,
    uint64_t currentTsc,
    bool skipFirstAction
) noexcept {
    if (activeSnap_ == nullptr || ruleIndex >= activeSnap_->rules.size()) {
        return;
    }
    const uint32_t freeMask = ~activeChainMask_;
    if (freeMask == 0U) {
        return;
    }
    unsigned long slotIdx = 0;
    _BitScanForward(&slotIdx, freeMask);
    if (slotIdx >= kMaxConcurrentChains) {
        return;
    }

    const auto& rule = activeSnap_->rules[ruleIndex];
    if (rule.feedback == mask::rules::FeedbackMode::AudioTick) {
        EmitBridgeCommand(RuntimeBridgeKind::FeedbackAudio, rule, CompiledAction{}, kInvalidIndex);
    } else if (rule.feedback == mask::rules::FeedbackMode::Toast) {
        EmitBridgeCommand(RuntimeBridgeKind::FeedbackToast, rule, CompiledAction{}, kInvalidIndex);
    }

    auto& inst = chainPool_[slotIdx];
    inst = ChainInstance{};
    inst.active                  = true;
    inst.phase                   = ChainPhase::Idle;
    inst.ruleIndex               = ruleIndex;
    inst.pc                      = rule.firstActionIdx + (skipFirstAction ? 1U : 0U);
    inst.triggerVk               = triggerVk;
    inst.triggerMode             = rule.triggerMode;
    inst.triggeredByHold         = triggeredByHold;
    inst.triggeredByAlwaysActive = triggeredByAlwaysActive;
    inst.chordIndex              = chordIndex;
    inst.nextDeadlineTsc         = currentTsc;
    inst.previousTargetTsc       = kNoDeadline;
    activeChainMask_ |= (1U << slotIdx);

    BeginActionStep(inst, kNoDeadline, currentTsc);
}

void MacroRuntime::AdvanceChainInstance(size_t idx, uint64_t currentTsc) noexcept {
    if (idx >= kMaxConcurrentChains || activeSnap_ == nullptr) {
        return;
    }
    auto& inst = chainPool_[idx];
    if (!inst.active || inst.ruleIndex >= activeSnap_->rules.size()) {
        StopAndReleaseChainInstance(idx);
        return;
    }
    const auto& rule = activeSnap_->rules[inst.ruleIndex];
    const uint32_t ruleEnd = rule.firstActionIdx + rule.actionCount;

    switch (inst.phase) {
        case ChainPhase::ActionDwell: {
            if (inst.activePulseVk != 0U) {
                dispatcher_.DispatchKeyTransition(inst.activePulseVk, false);
                inst.activePulseVk = 0U;
            }
            const auto& act = activeSnap_->actions[inst.pc];
            const uint64_t upTsc = ApplyJitterAndSpeedTsc(
                act.upNs,
                rule.speedScale,
                static_cast<mask::rules::JitterMode>(act.effectiveJitterMode),
                act.effectiveJitterPct);
            inst.phase           = ChainPhase::ActionRecovery;
            inst.nextDeadlineTsc = NextDeadline(inst.nextDeadlineTsc, currentTsc, upTsc);
            return;
        }

        case ChainPhase::ActionRecovery:
            ++inst.pc;
            BeginActionStep(inst, inst.nextDeadlineTsc, currentTsc);
            return;

        case ChainPhase::RepeatDwell: {
            if (inst.activePulseVk != 0U) {
                dispatcher_.DispatchKeyTransition(inst.activePulseVk, false);
                inst.activePulseVk = 0U;
            }
            const auto& act = activeSnap_->actions[inst.pc];
            const uint64_t upTsc = ApplyJitterAndSpeedTsc(
                act.upNs,
                rule.speedScale,
                static_cast<mask::rules::JitterMode>(act.effectiveJitterMode),
                act.effectiveJitterPct);
            inst.phase           = ChainPhase::RepeatRecovery;
            inst.nextDeadlineTsc = NextDeadline(inst.nextDeadlineTsc, currentTsc, upTsc);
            return;
        }

        case ChainPhase::RepeatRecovery: {
            const auto& act = activeSnap_->actions[inst.pc];
            bool keepRepeating = true;
            if (act.repeatCount > 0U) {
                if (inst.repeatRemaining > 1U) {
                    --inst.repeatRemaining;
                } else {
                    inst.repeatRemaining = 0U;
                    keepRepeating = false;
                }
            }
            if (!keepRepeating) {
                ++inst.pc;
                BeginActionStep(inst, inst.nextDeadlineTsc, currentTsc);
                return;
            }
            if (act.vkCode != 0U) {
                if (mask::input::InputDispatcher::IsMouseVirtualKey(act.vkCode)) {
                    dispatcher_.DispatchMouseButtonTransition(act.vkCode, true, act.deltaX, act.deltaY);
                } else {
                    dispatcher_.DispatchKeyTransition(act.vkCode, true);
                    if (act.deltaX != 0 || act.deltaY != 0) {
                        dispatcher_.DispatchMouseMoveUncoalesced(act.deltaX, act.deltaY);
                    }
                }
                if (!mask::input::InputDispatcher::IsWheelVirtualKey(act.vkCode)) {
                    inst.activePulseVk = act.vkCode;
                }
            } else if (act.deltaX != 0 || act.deltaY != 0) {
                dispatcher_.DispatchMouseMoveUncoalesced(act.deltaX, act.deltaY);
            }
            const uint64_t downTsc = ApplyJitterAndSpeedTsc(
                act.downNs,
                rule.speedScale,
                static_cast<mask::rules::JitterMode>(act.effectiveJitterMode),
                act.effectiveJitterPct);
            inst.phase           = ChainPhase::RepeatDwell;
            inst.nextDeadlineTsc = NextDeadline(inst.nextDeadlineTsc, currentTsc, downTsc);
            return;
        }

        case ChainPhase::PointerBezier: {
            const auto& act = activeSnap_->actions[inst.pc];
            StepBezierPointerAction(inst, act, currentTsc);
            return;
        }

        case ChainPhase::PointerFixedWait:
        case ChainPhase::WaitTimer:
            ++inst.pc;
            BeginActionStep(inst, inst.nextDeadlineTsc, currentTsc);
            return;

        case ChainPhase::WaitCondition: {
            const auto& act = activeSnap_->actions[inst.pc];
            const bool condMet = (act.conditionIndex != kInvalidIndex)
                ? EvaluateCompiledCondition(act.conditionIndex, currentTsc)
                : true;
            const bool timedOut = (inst.waitTimeoutTsc < kNoDeadline) && (currentTsc >= inst.waitTimeoutTsc);
            if (condMet || timedOut) {
                ++inst.pc;
                BeginActionStep(inst, currentTsc, currentTsc);
            } else {
                inst.nextDeadlineTsc = currentTsc + timingEngine_.NanosecondsToTsc(2'000'000ULL);
            }
            return;
        }

        case ChainPhase::HoldingUntilRelease:
            // Stays active until trigger releases or AbortAllActiveSlots runs
            return;

        default:
            if (inst.pc >= ruleEnd) {
                StopAndReleaseChainInstance(idx);
            } else {
                BeginActionStep(inst, currentTsc, currentTsc);
            }
            return;
    }
}

void MacroRuntime::BeginActionStep(
    ChainInstance& inst,
    uint64_t previousTargetTsc,
    uint64_t currentTsc
) noexcept {
    if (activeSnap_ == nullptr || inst.ruleIndex >= activeSnap_->rules.size()) {
        return;
    }
    const auto& rule = activeSnap_->rules[inst.ruleIndex];
    const uint32_t ruleEnd = rule.firstActionIdx + rule.actionCount;

    for (size_t immediateCount = 0U; immediateCount < kMaxImmediateStepsPerTick; ++immediateCount) {
        if (inst.pc >= ruleEnd) {
            if (inst.triggeredByHold &&
                (inst.heldVkBits[0] | inst.heldVkBits[1] | inst.heldVkBits[2] | inst.heldVkBits[3] |
                 inst.heldMomentaryLayerMask | inst.heldGamepadButtons | inst.heldGamepadTargetsMask) != 0ULL) {
                inst.phase           = ChainPhase::HoldingUntilRelease;
                inst.nextDeadlineTsc = kNoDeadline;
                return;
            }
            const uint32_t finishedRuleIdx = inst.ruleIndex;
            const uint16_t trigVk = inst.triggerVk;
            const size_t poolIdx = static_cast<size_t>(&inst - chainPool_.data());
            StopAndReleaseChainInstance(poolIdx);

            // Launch queued follow-up if ConcurrencyPolicy::Queue had pending count
            if (finishedRuleIdx < kMaxCompiledTrackedRules && rulePendingQueueCount_[finishedRuleIdx] > 0U) {
                --rulePendingQueueCount_[finishedRuleIdx];
                LaunchChainInstance(finishedRuleIdx, trigVk, false, false, 0xFFU, currentTsc, false);
            }
            return;
        }

        const auto& act = activeSnap_->actions[inst.pc];
        if (act.telemetrySlot != mask::core::kNoTelemetrySlot) {
            sharedState_.graphTelemetry.Stamp(act.telemetrySlot, currentTsc);
        }
        switch (act.kind) {
            case mask::rules::ActionNodeKind::KeyAction: {
                const auto mode = static_cast<mask::rules::KeyActionMode>(act.subMode);
                if (mode == mask::rules::KeyActionMode::Tap) {
                    if (act.vkCode != 0U) {
                        dispatcher_.DispatchKeyTransition(act.vkCode, true);
                        if (!mask::input::InputDispatcher::IsWheelVirtualKey(act.vkCode)) {
                            inst.activePulseVk = act.vkCode;
                        }
                    }
                    const uint64_t downTsc = ApplyJitterAndSpeedTsc(
                        act.downNs,
                        rule.speedScale,
                        static_cast<mask::rules::JitterMode>(act.effectiveJitterMode),
                        act.effectiveJitterPct);
                    inst.phase           = ChainPhase::ActionDwell;
                    inst.nextDeadlineTsc = NextDeadline(previousTargetTsc, currentTsc, downTsc);
                    return;
                }
                if (mode == mask::rules::KeyActionMode::HoldWhileHeld) {
                    if (act.vkCode != 0U) {
                        dispatcher_.DispatchKeyTransition(act.vkCode, true);
                        if (!mask::input::InputDispatcher::IsWheelVirtualKey(act.vkCode)) {
                            const uint16_t b = static_cast<uint16_t>(act.vkCode & 0xFFU);
                            inst.heldVkBits[b >> 6U] |= (1ULL << (b & 63U));
                        }
                    }
                    ++inst.pc;
                    break;
                }
                if (mode == mask::rules::KeyActionMode::DownOnly) {
                    if (act.vkCode != 0U) {
                        dispatcher_.DispatchKeyTransition(act.vkCode, true);
                    }
                    ++inst.pc;
                    break;
                }
                if (mode == mask::rules::KeyActionMode::UpOnly) {
                    if (act.vkCode != 0U) {
                        dispatcher_.DispatchKeyTransition(act.vkCode, false);
                        const uint16_t b = static_cast<uint16_t>(act.vkCode & 0xFFU);
                        inst.heldVkBits[b >> 6U] &= ~(1ULL << (b & 63U));
                    }
                    ++inst.pc;
                    break;
                }
                ++inst.pc;
                break;
            }

            case mask::rules::ActionNodeKind::RepeatOutput: {
                inst.repeatRemaining = act.repeatCount;
                if (act.vkCode != 0U) {
                    if (mask::input::InputDispatcher::IsMouseVirtualKey(act.vkCode)) {
                        dispatcher_.DispatchMouseButtonTransition(act.vkCode, true, act.deltaX, act.deltaY);
                    } else {
                        dispatcher_.DispatchKeyTransition(act.vkCode, true);
                        if (act.deltaX != 0 || act.deltaY != 0) {
                            dispatcher_.DispatchMouseMoveUncoalesced(act.deltaX, act.deltaY);
                        }
                    }
                    if (!mask::input::InputDispatcher::IsWheelVirtualKey(act.vkCode)) {
                        inst.activePulseVk = act.vkCode;
                    }
                } else if (act.deltaX != 0 || act.deltaY != 0) {
                    dispatcher_.DispatchMouseMoveUncoalesced(act.deltaX, act.deltaY);
                }
                const uint64_t downTsc = ApplyJitterAndSpeedTsc(
                    act.downNs,
                    rule.speedScale,
                    static_cast<mask::rules::JitterMode>(act.effectiveJitterMode),
                    act.effectiveJitterPct);
                inst.phase           = ChainPhase::RepeatDwell;
                inst.nextDeadlineTsc = NextDeadline(previousTargetTsc, currentTsc, downTsc);
                return;
            }

            case mask::rules::ActionNodeKind::PointerDelta: {
                const auto pmode = static_cast<mask::rules::PointerDeltaMode>(act.subMode);
                const uint64_t durTsc = ApplyJitterAndSpeedTsc(
                    act.durationNs,
                    rule.speedScale,
                    mask::rules::JitterMode::Exact,
                    0U);
                if (pmode == mask::rules::PointerDeltaMode::RelativeBezier) {
                    const mask::rules::Point2f* pts = (act.curvePointCount > 0U &&
                        act.curvePointStart + act.curvePointCount <= activeSnap_->curvePoints.size())
                        ? (activeSnap_->curvePoints.data() + act.curvePointStart)
                        : nullptr;
                    const Point2d p0 = EvalDeCasteljau(pts, act.curvePointCount, 0.0);
                    inst.prevCurveX  = p0.x;
                    inst.prevCurveY  = p0.y;
                    inst.fracAccumX  = 0.0;
                    inst.fracAccumY  = 0.0;

                    auto sampleVar = [this](float maxPx) noexcept -> double {
                        if (maxPx <= 0.0f) return 0.0;
                        const double u = static_cast<double>(NextRandomU64() >> 11) * (1.0 / 9007199254740992.0);
                        return (u * 2.0 - 1.0) * static_cast<double>(maxPx);
                    };
                    inst.varOffsetX        = sampleVar(act.variancePx[0]);
                    inst.varOffsetY        = sampleVar(act.variancePx[1]);
                    inst.actionStartTsc    = currentTsc;
                    inst.actionDurationTsc = durTsc;
                    inst.phase             = ChainPhase::PointerBezier;
                    if (durTsc == 0ULL) {
                        StepBezierPointerAction(inst, act, currentTsc);
                        // StepBezierPointerAction advances pc when done; continue loop
                        break;
                    }
                    StepBezierPointerAction(inst, act, currentTsc);
                    if (inst.phase == ChainPhase::PointerBezier) {
                        return;
                    }
                    break;
                }
                if (pmode == mask::rules::PointerDeltaMode::AbsoluteMove) {
                    dispatcher_.DispatchAbsoluteCursorMove(act.deltaX, act.deltaY);
                } else if (pmode == mask::rules::PointerDeltaMode::Scroll) {
                    dispatcher_.DispatchScrollWheel(act.auxParamA, act.auxParamB);
                }
                if (durTsc > 0ULL) {
                    inst.phase           = ChainPhase::PointerFixedWait;
                    inst.nextDeadlineTsc = NextDeadline(previousTargetTsc, currentTsc, durTsc);
                    return;
                }
                ++inst.pc;
                break;
            }

            case mask::rules::ActionNodeKind::Wait: {
                if (act.flagA) {
                    const bool condMet = (act.conditionIndex != kInvalidIndex)
                        ? EvaluateCompiledCondition(act.conditionIndex, currentTsc)
                        : true;
                    if (condMet) {
                        ++inst.pc;
                        break;
                    }
                    inst.phase = ChainPhase::WaitCondition;
                    inst.waitTimeoutTsc = (act.auxParamA > 0)
                        ? (currentTsc + timingEngine_.NanosecondsToTsc(static_cast<uint64_t>(act.auxParamA) * 1'000'000ULL))
                        : kNoDeadline;
                    inst.nextDeadlineTsc = currentTsc + timingEngine_.NanosecondsToTsc(2'000'000ULL);
                    return;
                }
                const uint64_t waitTsc = ApplyJitterAndSpeedTsc(
                    act.durationNs,
                    rule.speedScale,
                    static_cast<mask::rules::JitterMode>(act.effectiveJitterMode),
                    act.effectiveJitterPct);
                if (waitTsc == 0ULL) {
                    ++inst.pc;
                    break;
                }
                inst.phase           = ChainPhase::WaitTimer;
                inst.nextDeadlineTsc = NextDeadline(previousTargetTsc, currentTsc, waitTsc);
                return;
            }

            case mask::rules::ActionNodeKind::LoopStart: {
                bool enter = true;
                if (act.flagA && inst.triggerVk != 0U && !IsPhysicallyHeld(inst.triggerVk)) {
                    enter = false;
                }
                if (enter && act.flagB && act.conditionIndex != kInvalidIndex) {
                    enter = EvaluateCompiledCondition(act.conditionIndex, currentTsc);
                }
                if (!enter || inst.loopDepth >= kMaxLoopDepth) {
                    const uint32_t endIdx = (act.jumpTargetA != kInvalidIndex) ? act.jumpTargetA : ruleEnd;
                    inst.pc = (endIdx < ruleEnd) ? (endIdx + 1U) : ruleEnd;
                    break;
                }
                auto& frame = inst.loopStack[inst.loopDepth++];
                frame.loopStartActionIdx  = inst.pc;
                frame.remainingIterations = act.repeatCount;
                frame.infinite            = (act.repeatCount == 0U);
                frame.whileHeld           = act.flagA;
                frame.hasWhileCondition   = act.flagB;
                frame.whileConditionIdx   = act.conditionIndex;
                ++inst.pc;
                break;
            }

            case mask::rules::ActionNodeKind::LoopEnd: {
                if (inst.loopDepth == 0U) {
                    ++inst.pc;
                    break;
                }
                auto& frame = inst.loopStack[inst.loopDepth - 1U];
                bool cont = true;
                if (frame.whileHeld && inst.triggerVk != 0U && !IsPhysicallyHeld(inst.triggerVk)) {
                    cont = false;
                }
                if (cont && frame.hasWhileCondition && frame.whileConditionIdx != kInvalidIndex) {
                    cont = EvaluateCompiledCondition(frame.whileConditionIdx, currentTsc);
                }
                if (cont && !frame.infinite) {
                    if (frame.remainingIterations > 1U) {
                        --frame.remainingIterations;
                    } else {
                        cont = false;
                    }
                }
                if (cont) {
                    inst.pc = frame.loopStartActionIdx + 1U;
                } else {
                    --inst.loopDepth;
                    ++inst.pc;
                }
                break;
            }

            case mask::rules::ActionNodeKind::IfCheck: {
                const bool condTrue = (act.conditionIndex != kInvalidIndex)
                    ? EvaluateCompiledCondition(act.conditionIndex, currentTsc)
                    : false;
                if (condTrue) {
                    ++inst.pc;
                } else {
                    const uint32_t target = (act.jumpTargetA != kInvalidIndex) ? act.jumpTargetA : ruleEnd;
                    inst.pc = (target < ruleEnd) ? (target + 1U) : ruleEnd;
                }
                break;
            }

            case mask::rules::ActionNodeKind::ElseBranch: {
                const uint32_t target = (act.jumpTargetA != kInvalidIndex) ? act.jumpTargetA : ruleEnd;
                inst.pc = (target < ruleEnd) ? (target + 1U) : ruleEnd;
                break;
            }

            case mask::rules::ActionNodeKind::EndIf:
                ++inst.pc;
                break;

            case mask::rules::ActionNodeKind::LayerAction: {
                const auto lmode = static_cast<mask::rules::LayerActionMode>(act.subMode);
                const uint8_t target = act.targetLayer;
                if (target < mask::core::kMaxLayers) {
                    const uint32_t bit = 1U << target;
                    switch (lmode) {
                        case mask::rules::LayerActionMode::Momentary:
                            AcquireMomentaryLayer(inst, target);
                            break;
                        case mask::rules::LayerActionMode::Toggle:
                            toggleLayerMask_ ^= bit;
                            RecomputeLayerStackMask();
                            break;
                        case mask::rules::LayerActionMode::OneShot:
                            oneShotLayerMask_       |= bit;
                            oneShotArmedOnThisDown_  = true;
                            oneShotTriggerVk_        = inst.triggerVk;
                            RecomputeLayerStackMask();
                            break;
                        case mask::rules::LayerActionMode::Set:
                            setLayerMask_ = (target == 0U) ? 1U : (bit | 1U);
                            RecomputeLayerStackMask();
                            break;
                    }
                }
                ++inst.pc;
                break;
            }

            case mask::rules::ActionNodeKind::SetVar: {
                const auto op = static_cast<mask::rules::SetVarOp>(act.subMode);
                if (act.varSlot < kMaxVarSlots) {
                    int64_t& v = vars_[act.varSlot];
                    switch (op) {
                        case mask::rules::SetVarOp::Set:    v = act.varValueInt; break;
                        case mask::rules::SetVarOp::Inc:    v += act.varValueInt; break;
                        case mask::rules::SetVarOp::Dec:    v -= act.varValueInt; break;
                        case mask::rules::SetVarOp::Toggle: v = (v == 0LL) ? 1LL : 0LL; break;
                    }
                    if (act.isBuiltinUnlockedVar) {
                        sharedState_.remapUnlocked.store(v != 0LL, std::memory_order_release);
                    }
                } else if (act.isBuiltinUnlockedVar) {
                    const bool cur = sharedState_.remapUnlocked.load(std::memory_order_relaxed);
                    bool nextVal = cur;
                    if (op == mask::rules::SetVarOp::Set) nextVal = (act.varValueInt != 0LL);
                    else if (op == mask::rules::SetVarOp::Toggle) nextVal = !cur;
                    sharedState_.remapUnlocked.store(nextVal, std::memory_order_release);
                }
                ++inst.pc;
                break;
            }

            case mask::rules::ActionNodeKind::StartCooldown: {
                if (act.cooldownSlot < kMaxCooldownSlots) {
                    const uint64_t durTsc = timingEngine_.NanosecondsToTsc(act.durationNs);
                    cooldownExpireTsc_[act.cooldownSlot] = currentTsc + durTsc;
                }
                ++inst.pc;
                break;
            }

            case mask::rules::ActionNodeKind::GamepadOutput: {
                ApplyGamepadAction(&inst, act, currentTsc);
                ++inst.pc;
                break;
            }

            case mask::rules::ActionNodeKind::RadialMenu: {
                sharedState_.radialMenuVisible.store(true, std::memory_order_release);
                EmitBridgeCommand(RuntimeBridgeKind::RadialMenu, rule, act, inst.pc);
                ++inst.pc;
                break;
            }

            case mask::rules::ActionNodeKind::WarpToMonitor: {
                if (act.auxParamA >= 0 && static_cast<size_t>(act.auxParamA) < monitorCount_) {
                    const auto& m = monitors_[static_cast<size_t>(act.auxParamA)];
                    const int32_t cx = m.left + (m.right - m.left) / 2;
                    const int32_t cy = m.top + (m.bottom - m.top) / 2;
                    dispatcher_.DispatchAbsoluteCursorMove(cx, cy);
                }
                EmitBridgeCommand(RuntimeBridgeKind::WarpToMonitor, rule, act, inst.pc);
                ++inst.pc;
                break;
            }

            case mask::rules::ActionNodeKind::SwitchProfile:
                EmitBridgeCommand(RuntimeBridgeKind::SwitchProfile, rule, act, inst.pc);
                ++inst.pc;
                break;

            case mask::rules::ActionNodeKind::LaunchProgram:
                EmitBridgeCommand(RuntimeBridgeKind::LaunchProgram, rule, act, inst.pc);
                ++inst.pc;
                break;

            case mask::rules::ActionNodeKind::RunCommand:
                EmitBridgeCommand(RuntimeBridgeKind::RunCommand, rule, act, inst.pc);
                ++inst.pc;
                break;

            case mask::rules::ActionNodeKind::StopFlow: {
                // This single-threaded runtime ends the current chain for every scope; the
                // ParallelRuleScheduler (live engine) also honours EntireFlow / AllFlows.
                StopAndReleaseChainInstance(static_cast<size_t>(&inst - chainPool_.data()));
                return;
            }
        }
        previousTargetTsc = currentTsc;
    }

    // Immediate step budget reached for this tick: yield cleanly to next tick
    inst.phase           = ChainPhase::WaitTimer;
    inst.nextDeadlineTsc = currentTsc;
}

void MacroRuntime::StepBezierPointerAction(
    ChainInstance& inst,
    const CompiledAction& act,
    uint64_t currentTsc
) noexcept {
    const mask::rules::Point2f* pts = (act.curvePointCount > 0U &&
        act.curvePointStart + act.curvePointCount <= activeSnap_->curvePoints.size())
        ? (activeSnap_->curvePoints.data() + act.curvePointStart)
        : nullptr;

    double u = 1.0;
    if (inst.actionDurationTsc > 0ULL) {
        const uint64_t elapsed = (currentTsc >= inst.actionStartTsc) ? (currentTsc - inst.actionStartTsc) : 0ULL;
        u = static_cast<double>(elapsed) / static_cast<double>(inst.actionDurationTsc);
        if (u > 1.0) {
            u = 1.0;
        }
    }
    const bool done = (u >= 1.0);

    double t = u;
    if (!done && act.smoothing > 0.0f) {
        const double smooth = u * u * (3.0 - 2.0 * u);
        t = u + (smooth - u) * static_cast<double>(act.smoothing);
    }

    const Point2d curvePt = EvalDeCasteljau(pts, act.curvePointCount, t);
    const double curX = curvePt.x + t * inst.varOffsetX;
    const double curY = curvePt.y + t * inst.varOffsetY;

    const double rawDx = (curX - inst.prevCurveX) + inst.fracAccumX;
    const double rawDy = (curY - inst.prevCurveY) + inst.fracAccumY;

    const int32_t emitDx = done ? static_cast<int32_t>(std::llround(rawDx)) : static_cast<int32_t>(std::trunc(rawDx));
    const int32_t emitDy = done ? static_cast<int32_t>(std::llround(rawDy)) : static_cast<int32_t>(std::trunc(rawDy));

    inst.fracAccumX = rawDx - static_cast<double>(emitDx);
    inst.fracAccumY = rawDy - static_cast<double>(emitDy);
    inst.prevCurveX = curX;
    inst.prevCurveY = curY;

    if (emitDx != 0 || emitDy != 0) {
        dispatcher_.DispatchMouseMoveUncoalesced(emitDx, emitDy);
    }

    if (done) {
        ++inst.pc;
        inst.phase = ChainPhase::Idle;
        if (inst.actionDurationTsc > 0ULL) {
            BeginActionStep(inst, currentTsc, currentTsc);
        }
    } else {
        const uint64_t minStep = timingEngine_.NanosecondsToTsc(500'000ULL);
        const uint64_t maxStep = timingEngine_.NanosecondsToTsc(2'000'000ULL);
        const uint64_t stepTsc = std::clamp<uint64_t>(inst.actionDurationTsc / 16ULL, minStep, maxStep);
        const uint64_t endTsc  = inst.actionStartTsc + inst.actionDurationTsc;
        const uint64_t nextTsc = currentTsc + stepTsc;
        inst.phase           = ChainPhase::PointerBezier;
        inst.nextDeadlineTsc = (nextTsc < endTsc) ? nextTsc : endTsc;
    }
}

void MacroRuntime::ApplyGamepadAction(
    ChainInstance* inst,
    const CompiledAction& act,
    uint64_t currentTsc
) noexcept {
    const auto target = static_cast<mask::rules::GamepadOutputTarget>(act.subMode);
    const uint16_t btnMask = static_cast<uint16_t>(act.auxParamA & 0xFFFF);

    switch (target) {
        case mask::rules::GamepadOutputTarget::Button:
            if (act.floatVal >= 0.0f) {
                gpButtons_ |= btnMask;
            } else {
                gpButtons_ &= static_cast<uint16_t>(~btnMask);
            }
            if (inst != nullptr && act.flagA) {
                inst->heldGamepadButtons     |= btnMask;
                inst->heldGamepadTargetsMask |= 1U;
            }
            break;
        case mask::rules::GamepadOutputTarget::LeftStickX:
            gpLx_ = FloatAxisToInt16(act.floatVal);
            if (inst != nullptr && act.flagA) inst->heldGamepadTargetsMask |= (1U << 1);
            break;
        case mask::rules::GamepadOutputTarget::LeftStickY:
            gpLy_ = FloatAxisToInt16(act.floatVal);
            if (inst != nullptr && act.flagA) inst->heldGamepadTargetsMask |= (1U << 2);
            break;
        case mask::rules::GamepadOutputTarget::RightStickX:
            gpRx_ = FloatAxisToInt16(act.floatVal);
            if (inst != nullptr && act.flagA) inst->heldGamepadTargetsMask |= (1U << 3);
            break;
        case mask::rules::GamepadOutputTarget::RightStickY:
            gpRy_ = FloatAxisToInt16(act.floatVal);
            if (inst != nullptr && act.flagA) inst->heldGamepadTargetsMask |= (1U << 4);
            break;
        case mask::rules::GamepadOutputTarget::LeftTrigger:
            gpLt_ = FloatTriggerToUint8(act.floatVal);
            if (inst != nullptr && act.flagA) inst->heldGamepadTargetsMask |= (1U << 5);
            break;
        case mask::rules::GamepadOutputTarget::RightTrigger:
            gpRt_ = FloatTriggerToUint8(act.floatVal);
            if (inst != nullptr && act.flagA) inst->heldGamepadTargetsMask |= (1U << 6);
            break;
    }

    PushGamepadReport(sharedState_.simulateOnly.load(std::memory_order_relaxed));

    if (!act.flagA && act.durationNs > 0ULL) {
        const uint64_t relTsc = currentTsc + timingEngine_.NanosecondsToTsc(act.durationNs);
        for (auto& gtr : gamepadTimedReleases_) {
            if (!gtr.active) {
                gtr.active             = true;
                gtr.target             = target;
                gtr.buttonMask         = btnMask;
                gtr.releaseDeadlineTsc = relTsc;
                break;
            }
        }
    }
}

void MacroRuntime::ProcessTimedGamepadReleases(uint64_t currentTsc) noexcept {
    bool changed = false;
    for (auto& gtr : gamepadTimedReleases_) {
        if (!gtr.active || currentTsc < gtr.releaseDeadlineTsc) {
            continue;
        }
        switch (gtr.target) {
            case mask::rules::GamepadOutputTarget::Button:
                gpButtons_ &= static_cast<uint16_t>(~gtr.buttonMask);
                break;
            case mask::rules::GamepadOutputTarget::LeftStickX:   gpLx_ = 0; break;
            case mask::rules::GamepadOutputTarget::LeftStickY:   gpLy_ = 0; break;
            case mask::rules::GamepadOutputTarget::RightStickX:  gpRx_ = 0; break;
            case mask::rules::GamepadOutputTarget::RightStickY:  gpRy_ = 0; break;
            case mask::rules::GamepadOutputTarget::LeftTrigger:  gpLt_ = 0; break;
            case mask::rules::GamepadOutputTarget::RightTrigger: gpRt_ = 0; break;
        }
        gtr.active = false;
        changed = true;
    }
    if (changed) {
        PushGamepadReport(sharedState_.simulateOnly.load(std::memory_order_relaxed));
    }
}

void MacroRuntime::PushGamepadReport(bool simulated) noexcept {
    if (dispatcher_.IsBatchQueueMode()) {
        const auto item = mask::core::OutputBatchItem::MakeGamepad(
            gpButtons_, gpLt_, gpRt_, gpLx_, gpLy_, gpRx_, gpRy_,
            timingEngine_.ReadTsc(), 0ULL, -1, 0U, simulated);
        if (sharedState_.outputBatchQueue.try_push(item)) {
            if (dispatcher_.GetAutoWake()) {
                mask::input::WakeOutput();
            }
        } else {
            mask::input::WakeOutput();
        }
    } else if (!simulated) {
        (void)mask::bridge::HIDMaestroHost::Instance().SubmitGamepadHardware(
            gpButtons_, gpLt_, gpRt_, gpLx_, gpLy_, gpRx_, gpRy_);
    }
}

void MacroRuntime::EmitBridgeCommand(
    RuntimeBridgeKind kind,
    const CompiledRule& rule,
    const CompiledAction& act,
    uint32_t actionIdx
) noexcept {
    RuntimeBridgeCommand cmd{};
    cmd.kind            = kind;
    cmd.untrustedImport = act.flagA;
    cmd.ruleIndex       = rule.ruleIndex;
    cmd.actionIndex     = actionIdx;
    cmd.monitorIdx      = act.auxParamA;
    cmd.snapshotGen     = (activeSnap_ != nullptr) ? activeSnap_->generation : 0ULL;
    cmd.profileIdRef    = act.profileIdRef;
    cmd.resourceIndex   = (kind == RuntimeBridgeKind::RadialMenu) ? act.radialMenuIndex : act.commandIndex;

    (void)bridgeQueue_.try_push(cmd);
    if (const auto cb = bridgeCallback_.load(std::memory_order_acquire)) {
        cb(cmd);
    }
}

void MacroRuntime::PushInspectorTelemetry(
    uint16_t rawVk,
    bool isDown,
    int32_t matchedRuleIdx,
    uint64_t eventTsc,
    uint64_t currentTsc,
    uint8_t outputKind,
    const char* summaryAscii
) noexcept {
    if (!sharedState_.inspectorEnabled.load(std::memory_order_acquire)) {
        return;
    }
    mask::core::InspectorEvent ev{};
    ev.timestampTsc   = currentTsc;
    ev.matchedRuleIdx = matchedRuleIdx;
    ev.rawVk          = rawVk;
    ev.isDown         = isDown;
    ev.activeLayer    = GetHighestActiveLayer();
    ev.outputKind     = outputKind;
    ev.simulated      = sharedState_.simulateOnly.load(std::memory_order_relaxed);
    if (eventTsc > 0ULL && currentTsc >= eventTsc) {
        ev.latencyUs = static_cast<float>(timingEngine_.TscToNanoseconds(currentTsc - eventTsc)) / 1000.0f;
    }
    if (activeSnap_ != nullptr && matchedRuleIdx >= 0 &&
        static_cast<uint32_t>(matchedRuleIdx) < activeSnap_->rules.size()) {
        const auto nameSv = activeSnap_->GetString(activeSnap_->rules[static_cast<size_t>(matchedRuleIdx)].nameRef);
        if (!nameSv.empty()) {
            char buf[48]{};
            const size_t n = (std::min<size_t>)(47U, nameSv.size());
            std::memcpy(buf, nameSv.data(), n);
            buf[n] = '\0';
            ev.SetSummaryAscii(buf);
            sharedState_.TryPushInspectorEvent(ev);
            return;
        }
    }
    ev.SetSummaryAscii(summaryAscii);
    sharedState_.TryPushInspectorEvent(ev);
}

} // namespace mask::runtime
