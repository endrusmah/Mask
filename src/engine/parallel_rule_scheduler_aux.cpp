// ParallelRuleScheduler side outputs: gamepad contributions, aux timed releases, the legacy
// 64-slot arena fallback, runtime bridge commands and inspector telemetry.

#include "parallel_rule_scheduler_internal.hpp"

namespace mask::runtime {

// =====================================================================================
//  Gamepad, Aux Commands & Legacy 64-Slot Fallback
// =====================================================================================

void ParallelRuleScheduler::ApplyGamepadAction(
    uint8_t workerId,
    uint8_t priorityTier,
    const CompiledAction& act,
    uint64_t /*currentTsc*/,
    bool& inOutHeldGamepad
) noexcept {
    const auto target = static_cast<mask::rules::GamepadOutputTarget>(act.subMode);
    const uint16_t btnMask = static_cast<uint16_t>(act.auxParamA & 0xFFFF);

    uint16_t buttons = 0U;
    uint8_t  lt      = 0U;
    uint8_t  rt      = 0U;
    int16_t  lx      = 0;
    int16_t  ly      = 0;
    int16_t  rx      = 0;
    int16_t  ry      = 0;

    switch (target) {
        case mask::rules::GamepadOutputTarget::Button:
            buttons = (act.floatVal >= 0.0f) ? btnMask : uint16_t{0};
            break;
        case mask::rules::GamepadOutputTarget::LeftStickX:   lx = FloatAxisToInt16(act.floatVal); break;
        case mask::rules::GamepadOutputTarget::LeftStickY:   ly = FloatAxisToInt16(act.floatVal); break;
        case mask::rules::GamepadOutputTarget::RightStickX:  rx = FloatAxisToInt16(act.floatVal); break;
        case mask::rules::GamepadOutputTarget::RightStickY:  ry = FloatAxisToInt16(act.floatVal); break;
        case mask::rules::GamepadOutputTarget::LeftTrigger:  lt = FloatTriggerToUint8(act.floatVal); break;
        case mask::rules::GamepadOutputTarget::RightTrigger: rt = FloatTriggerToUint8(act.floatVal); break;
    }

    (void)outputHub_.SetGamepadContribution(
        workerId,
        priorityTier,
        buttons,
        lt,
        rt,
        lx,
        ly,
        rx,
        ry,
        true,
        -1);
    if (act.flagA) {
        inOutHeldGamepad = true;
    }
}

void ParallelRuleScheduler::ProcessTimedGamepadReleases(uint64_t currentTsc) noexcept {
    for (auto& gtr : gamepadTimedReleases_) {
        if (!gtr.active || currentTsc < gtr.releaseDeadlineTsc) {
            continue;
        }
        (void)outputHub_.SetGamepadContribution(
            kCoordinatorWorkerId, 1U, 0U, 0U, 0U, 0, 0, 0, 0, false, -1);
        gtr.active = false;
    }
}

void ParallelRuleScheduler::ExecuteAuxOutputCommand(const mask::core::AuxOutputCommand& cmd, uint64_t currentTsc) noexcept {
    switch (static_cast<mask::core::AuxActionKind>(cmd.kind)) {
        case mask::core::AuxActionKind::KeyDown:
            if (cmd.vk != 0U) {
                (void)outputHub_.SetKeyDown(kCoordinatorWorkerId, 1U, cmd.vk, -1, 0ULL, cmd.send);
            }
            break;

        case mask::core::AuxActionKind::KeyUp:
            if (cmd.vk != 0U) {
                CancelAuxTimedReleaseForVk(cmd.vk);
                (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, 1U, cmd.vk);
            }
            break;

        case mask::core::AuxActionKind::KeyClick:
            if (cmd.vk != 0U) {
                (void)outputHub_.SetKeyDown(kCoordinatorWorkerId, 1U, cmd.vk);
                if (!mask::input::InputDispatcher::IsWheelVirtualKey(cmd.vk)) {
                    const uint32_t holdMs = (cmd.holdMs != 0U) ? cmd.holdMs : 15U;
                    const uint64_t holdTsc = timingEngine_.NanosecondsToTsc(
                        static_cast<uint64_t>(holdMs) * 1'000'000ULL);
                    ScheduleAuxTimedRelease(cmd.vk, currentTsc + holdTsc);
                }
            }
            break;

        case mask::core::AuxActionKind::MouseMoveRel:
            (void)outputHub_.SetMouseDelta(kCoordinatorWorkerId, 1U, cmd.argX, cmd.argY);
            break;

        case mask::core::AuxActionKind::MouseMoveAbs:
            (void)outputHub_.SetAbsoluteCursorMove(kCoordinatorWorkerId, 1U, cmd.argX, cmd.argY);
            break;

        case mask::core::AuxActionKind::MouseScroll:
            (void)outputHub_.SetMouseDelta(kCoordinatorWorkerId, 1U, 0, 0, cmd.argX, cmd.argY);
            break;

        case mask::core::AuxActionKind::SetLayer: {
            const uint8_t layer = (cmd.auxIndex < mask::core::kMaxLayers)
                ? cmd.auxIndex
                : static_cast<uint8_t>(mask::core::kMaxLayers - 1U);
            SetBaseLayer(layer);
            break;
        }

        case mask::core::AuxActionKind::ToggleUnlock: {
            const bool cur = sharedState_.remapUnlocked.load(std::memory_order_relaxed);
            sharedState_.remapUnlocked.store(!cur, std::memory_order_release);
            break;
        }

        case mask::core::AuxActionKind::TriggerMacroSlot:
            TriggerLegacyMacroSlot(cmd.auxIndex, currentTsc);
            break;

        case mask::core::AuxActionKind::TriggerComplexSeq:
            if (const ComplexSeqTriggerCallback cb = complexSeqTriggerCallback_.load(std::memory_order_acquire)) {
                cb(cmd.auxIndex);
            }
            break;

        default:
            break;
    }
}

bool ParallelRuleScheduler::HasActiveAuxTimedReleaseForVk(uint16_t vk) const noexcept {
    if (vk == 0U) {
        return false;
    }
    uint32_t active = auxTimedActiveMask_;
    while (active != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, active);
        active &= (active - 1U);
        if (auxTimedReleases_[idx].active && auxTimedReleases_[idx].vk == vk) {
            return true;
        }
    }
    return false;
}

void ParallelRuleScheduler::ScheduleAuxTimedRelease(
    uint16_t vk,
    uint64_t releaseDeadlineTsc,
    uint8_t priorityTier
) noexcept {
    uint32_t active = auxTimedActiveMask_;
    while (active != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, active);
        active &= (active - 1U);
        if (auxTimedReleases_[idx].vk == vk) {
            if (auxTimedReleases_[idx].active &&
                auxTimedReleases_[idx].priorityTier != priorityTier &&
                vk != 0U) {
                (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, auxTimedReleases_[idx].priorityTier, vk);
            }
            auxTimedReleases_[idx].releaseDeadlineTsc = releaseDeadlineTsc;
            auxTimedReleases_[idx].priorityTier = priorityTier;
            return;
        }
    }

    size_t targetIdx = kMaxAuxTimedReleases;
    for (size_t i = 0U; i < kMaxAuxTimedReleases; ++i) {
        if (((auxTimedActiveMask_ >> i) & 1U) == 0U) {
            targetIdx = i;
            break;
        }
    }

    if (targetIdx == kMaxAuxTimedReleases) {
        targetIdx = 0U;
        uint64_t earliest = auxTimedReleases_[0].releaseDeadlineTsc;
        for (size_t i = 1U; i < kMaxAuxTimedReleases; ++i) {
            if (auxTimedReleases_[i].releaseDeadlineTsc < earliest) {
                earliest = auxTimedReleases_[i].releaseDeadlineTsc;
                targetIdx = i;
            }
        }
        if (auxTimedReleases_[targetIdx].active && auxTimedReleases_[targetIdx].vk != 0U) {
            (void)outputHub_.SetKeyUp(
                kCoordinatorWorkerId,
                auxTimedReleases_[targetIdx].priorityTier,
                auxTimedReleases_[targetIdx].vk);
        }
    }

    auto& entry = auxTimedReleases_[targetIdx];
    entry.releaseDeadlineTsc = releaseDeadlineTsc;
    entry.vk = vk;
    entry.active = true;
    entry.priorityTier = priorityTier;
    auxTimedActiveMask_ |= static_cast<uint16_t>(1U << targetIdx);
}

void ParallelRuleScheduler::CancelAuxTimedReleaseForVk(uint16_t vk) noexcept {
    uint32_t active = auxTimedActiveMask_;
    while (active != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, active);
        active &= (active - 1U);
        auto& entry = auxTimedReleases_[idx];
        if (entry.vk == vk) {
            entry.active = false;
            entry.vk = 0U;
            entry.releaseDeadlineTsc = 0ULL;
            entry.priorityTier = 1U;
            auxTimedActiveMask_ &= static_cast<uint16_t>(~(1U << idx));
        }
    }
}

void ParallelRuleScheduler::ProcessAuxTimedReleases(uint64_t currentTsc) noexcept {
    uint32_t active = auxTimedActiveMask_;
    while (active != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, active);
        active &= (active - 1U);
        auto& entry = auxTimedReleases_[idx];
        if (entry.active && currentTsc >= entry.releaseDeadlineTsc) {
            const uint16_t vk   = entry.vk;
            const uint8_t  tier = entry.priorityTier;
            entry.active = false;
            entry.vk = 0U;
            entry.releaseDeadlineTsc = 0ULL;
            entry.priorityTier = 1U;
            auxTimedActiveMask_ &= static_cast<uint16_t>(~(1U << idx));
            if (vk != 0U) {
                (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, tier, vk);
            }
        }
    }
}

void ParallelRuleScheduler::ReleaseAllAuxTimedReleases() noexcept {
    uint32_t active = auxTimedActiveMask_;
    while (active != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, active);
        active &= (active - 1U);
        auto& entry = auxTimedReleases_[idx];
        if (entry.active && entry.vk != 0U) {
            (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, entry.priorityTier, entry.vk);
        }
        entry.active = false;
        entry.vk = 0U;
        entry.releaseDeadlineTsc = 0ULL;
        entry.priorityTier = 1U;
    }
    auxTimedActiveMask_ = 0U;
}

void ParallelRuleScheduler::ResetLegacyArena() noexcept {
    minPulseFloorTsc_ = timingEngine_.NanosecondsToTsc(mask::core::kMinimumPulseFloorNs);
    arena_.nextDeadlineTsc.fill(kNoDeadline);
    arena_.dwellDurationTsc.fill(0ULL);
    arena_.recoveryDurationTsc.fill(0ULL);
    arena_.phase.fill(mask::core::SlotPhase::IDLE);
    arena_.triggerVk.fill(0U);
    arena_.outputVk.fill(0U);
    arena_.activeDispatchedVk.fill(0U);
    arena_.activeDispatchedIsMouse.fill(0U);
    arena_.mode.fill(0U);
    arena_.isMouse.fill(0U);
    arena_.mouseDeltaX.fill(0);
    arena_.mouseDeltaY.fill(0);
    arena_.targetRepeatCount.fill(1U);
    arena_.remainingRepeats.fill(0U);
    arena_.sequenceStepIndex.fill(0U);
    arena_.sequenceStepCount.fill(4U);
    arena_.humanizePct.fill(0U);
    arena_.socdAssertedVk.fill(0U);
    arena_.configuredMask = 0ULL;
    arena_.activeMask     = 0ULL;
    arena_.toggleMask     = 0ULL;
    auxTimedReleases_.fill(AuxTimedRelease{});
    auxTimedActiveMask_ = 0U;
}

bool ParallelRuleScheduler::ConfigureLegacySlot(const mask::core::MacroConfig& cfg) noexcept {
    const size_t slot = cfg.slotIndex;
    if (slot >= mask::core::kMaxMacroSlots) {
        return false;
    }
    const uint64_t bit = (1ULL << slot);
    const bool wasConfigured = (arena_.configuredMask & bit) != 0ULL;
    const bool nowConfigured = cfg.enabled && cfg.triggerVk != 0U;
    const uint8_t newMode = static_cast<uint8_t>((std::min<unsigned>)(cfg.mode, 4U));
    const bool isSocd = static_cast<mask::core::MacroMode>(newMode) == mask::core::MacroMode::SocdPair;

    const bool updateInPlace =
        wasConfigured && nowConfigured && !isSocd &&
        arena_.mode[slot] == newMode &&
        arena_.triggerVk[slot] == static_cast<uint16_t>(cfg.triggerVk & 0xFFU);

    if (!updateInPlace) {
        StopAndReleaseLegacySlot(slot);
        ReleaseLegacySocdSlot(slot);
    }

    if (!nowConfigured) {
        arena_.configuredMask &= ~bit;
        arena_.humanizePct[slot] = 0U;
        return true;
    }

    const uint16_t outVk = static_cast<uint16_t>(cfg.outputVk & 0xFFU);
    arena_.dwellDurationTsc[slot]    = timingEngine_.NanosecondsToTsc(mask::core::ClampPressNs(cfg.dwellDurationNs));
    arena_.recoveryDurationTsc[slot] = timingEngine_.NanosecondsToTsc(mask::core::ClampReleaseNs(cfg.recoveryDurationNs));
    arena_.triggerVk[slot]           = static_cast<uint16_t>(cfg.triggerVk & 0xFFU);
    arena_.outputVk[slot]            = outVk;
    arena_.mode[slot]                = newMode;
    arena_.isMouse[slot]             = mask::input::InputDispatcher::IsMouseVirtualKey(outVk) ? 1U : 0U;
    arena_.mouseDeltaX[slot]         = cfg.mouseDeltaX;
    arena_.mouseDeltaY[slot]         = cfg.mouseDeltaY;
    arena_.targetRepeatCount[slot]   = (std::max<uint32_t>)(cfg.repeatCount, 1U);
    arena_.sequenceStepCount[slot]   = std::clamp<uint8_t>(cfg.stepCount, 1U, static_cast<uint8_t>(mask::core::kMaxSequenceSteps));
    arena_.humanizePct[slot]         = (std::min<uint8_t>)(mask::core::HumanizePercent(cfg), uint8_t{50});

    for (size_t s = 0U; s < mask::core::kMaxSequenceSteps; ++s) {
        const auto& stepCfg = cfg.steps[s];
        auto& step = arena_.sequenceSteps[slot][s];
        const uint16_t stepVk = static_cast<uint16_t>(stepCfg.outputVk & 0xFFU);
        step.dwellTsc    = timingEngine_.NanosecondsToTsc(mask::core::ClampPressNs(stepCfg.dwellDurationNs));
        step.recoveryTsc = timingEngine_.NanosecondsToTsc(mask::core::ClampReleaseNs(stepCfg.recoveryDurationNs));
        step.outputVk    = stepVk;
        step.isMouse     = mask::input::InputDispatcher::IsMouseVirtualKey(stepVk) ? 1U : 0U;
        step.enabled     = stepCfg.enabled ? 1U : 0U;
    }

    if (updateInPlace) {
        if ((arena_.activeMask & bit) != 0ULL && arena_.nextDeadlineTsc[slot] >= kNoDeadline) {
            arena_.nextDeadlineTsc[slot] = mask::timing::TimingEngine::ReadTsc();
        }
        arena_.remainingRepeats[slot] = (std::min)(arena_.remainingRepeats[slot], arena_.targetRepeatCount[slot]);
        if (arena_.sequenceStepIndex[slot] >= arena_.sequenceStepCount[slot]) {
            arena_.sequenceStepIndex[slot] = 0U;
        }
    } else {
        arena_.remainingRepeats[slot]  = 0U;
        arena_.sequenceStepIndex[slot] = 0U;
    }

    arena_.configuredMask |= bit;
    return true;
}

void ParallelRuleScheduler::TriggerLegacyMacroSlot(uint8_t slotIndex, uint64_t currentTsc) noexcept {
    const size_t slot = static_cast<size_t>(slotIndex);
    if (slot >= mask::core::kMaxMacroSlots) {
        return;
    }
    const uint64_t slotBit = (1ULL << slot);
    if ((arena_.configuredMask & slotBit) == 0ULL) {
        return;
    }
    const bool isActive = (arena_.activeMask & slotBit) != 0ULL;
    const auto mode = static_cast<mask::core::MacroMode>(arena_.mode[slot]);
    switch (mode) {
        case mask::core::MacroMode::HoldToLoop:
            if (!isActive) StartLegacySlot(slot, currentTsc);
            else StopAndReleaseLegacySlot(slot);
            break;
        case mask::core::MacroMode::InfiniteToggleLoop:
            if ((arena_.toggleMask & slotBit) != 0ULL) {
                arena_.toggleMask &= ~slotBit;
                if (arena_.phase[slot] != mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE) {
                    StopAndReleaseLegacySlot(slot);
                }
            } else if (!isActive) {
                arena_.toggleMask |= slotBit;
                StartLegacySlot(slot, currentTsc);
            }
            break;
        case mask::core::MacroMode::RepeatNTimes:
            if (isActive) {
                StopAndReleaseLegacySlot(slot);
            } else {
                arena_.remainingRepeats[slot] = arena_.targetRepeatCount[slot];
                StartLegacySlot(slot, currentTsc);
            }
            break;
        case mask::core::MacroMode::Sequence:
            if ((arena_.toggleMask & slotBit) != 0ULL) {
                arena_.toggleMask &= ~slotBit;
                if (arena_.phase[slot] != mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE) {
                    StopAndReleaseLegacySlot(slot);
                }
            } else if (!isActive) {
                arena_.toggleMask |= slotBit;
                arena_.sequenceStepIndex[slot] = 0U;
                StartLegacySlot(slot, currentTsc);
            }
            break;
        default:
            break;
    }
}

void ParallelRuleScheduler::HandleLegacyTriggerTransition(const mask::core::InputTriggerEvent& ev, uint64_t currentTsc) noexcept {
    uint64_t mask = arena_.configuredMask;
    while (mask != 0ULL) {
        const size_t slot = static_cast<size_t>(NextSetBitIndex64(mask));
        mask &= (mask - 1ULL);
        const auto mode = static_cast<mask::core::MacroMode>(arena_.mode[slot]);
        if (mode == mask::core::MacroMode::SocdPair) {
            if (ev.vkCode == arena_.triggerVk[slot] || ev.vkCode == arena_.outputVk[slot]) {
                ResolveLegacySocd(slot, ev.vkCode, ev.isDown);
            }
            continue;
        }
        if (arena_.triggerVk[slot] != ev.vkCode) {
            continue;
        }
        const uint64_t slotBit = (1ULL << slot);
        const bool isActive = (arena_.activeMask & slotBit) != 0ULL;
        switch (mode) {
            case mask::core::MacroMode::HoldToLoop:
                if (ev.isDown) {
                    if (!isActive) StartLegacySlot(slot, currentTsc);
                } else {
                    StopAndReleaseLegacySlot(slot);
                }
                break;
            case mask::core::MacroMode::InfiniteToggleLoop:
                if (ev.isDown) {
                    if ((arena_.toggleMask & slotBit) != 0ULL) {
                        arena_.toggleMask &= ~slotBit;
                        if (arena_.phase[slot] != mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE) {
                            StopAndReleaseLegacySlot(slot);
                        }
                    } else if (!isActive) {
                        arena_.toggleMask |= slotBit;
                        StartLegacySlot(slot, currentTsc);
                    }
                }
                break;
            case mask::core::MacroMode::RepeatNTimes:
                if (ev.isDown) {
                    if (isActive) {
                        StopAndReleaseLegacySlot(slot);
                    } else {
                        arena_.remainingRepeats[slot] = arena_.targetRepeatCount[slot];
                        StartLegacySlot(slot, currentTsc);
                    }
                }
                break;
            case mask::core::MacroMode::Sequence:
                if (ev.isDown) {
                    if ((arena_.toggleMask & slotBit) != 0ULL) {
                        arena_.toggleMask &= ~slotBit;
                        if (arena_.phase[slot] != mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE) {
                            StopAndReleaseLegacySlot(slot);
                        }
                    } else if (!isActive) {
                        arena_.toggleMask |= slotBit;
                        arena_.sequenceStepIndex[slot] = 0U;
                        StartLegacySlot(slot, currentTsc);
                    }
                }
                break;
            default:
                break;
        }
    }
}

void ParallelRuleScheduler::ResolveLegacySocd(size_t slot, uint16_t changedVk, bool isDown) noexcept {
    const uint16_t primaryVk  = arena_.triggerVk[slot];
    const uint16_t opposingVk = arena_.outputVk[slot];
    if (primaryVk == 0U || opposingVk == 0U || primaryVk == opposingVk) {
        return;
    }
    const uint16_t otherVk = (changedVk == primaryVk) ? opposingVk : primaryVk;
    uint16_t desiredVk = 0U;
    if (isDown) {
        desiredVk = changedVk;
    } else if (IsPhysicallyHeld(otherVk)) {
        desiredVk = otherVk;
    }
    const uint16_t assertedVk = arena_.socdAssertedVk[slot];
    if (desiredVk == assertedVk) {
        return;
    }
    (void)outputHub_.SetSeamlessSwap(kCoordinatorWorkerId, 1U, assertedVk, desiredVk);
    arena_.socdAssertedVk[slot] = desiredVk;
}

void ParallelRuleScheduler::ReleaseLegacyTriggerFollowingSlots() noexcept {
    uint64_t mask = arena_.configuredMask;
    while (mask != 0ULL) {
        const size_t slot = static_cast<size_t>(NextSetBitIndex64(mask));
        mask &= (mask - 1ULL);
        const auto mode = static_cast<mask::core::MacroMode>(arena_.mode[slot]);
        if (mode == mask::core::MacroMode::SocdPair) {
            ReleaseLegacySocdSlot(slot);
        } else if (mode == mask::core::MacroMode::HoldToLoop) {
            StopAndReleaseLegacySlot(slot);
        }
    }
}

void ParallelRuleScheduler::ReleaseLegacySocdSlot(size_t slot) noexcept {
    const uint16_t assertedVk = arena_.socdAssertedVk[slot];
    if (assertedVk != 0U) {
        (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, 1U, assertedVk);
        arena_.socdAssertedVk[slot] = 0U;
    }
}

void ParallelRuleScheduler::SyncLegacyHoldTriggerStates(uint64_t currentTsc, bool allowStart) noexcept {
    uint64_t mask = arena_.configuredMask;
    while (mask != 0ULL) {
        const size_t slot = static_cast<size_t>(NextSetBitIndex64(mask));
        mask &= (mask - 1ULL);
        const auto mode = static_cast<mask::core::MacroMode>(arena_.mode[slot]);
        if (mode == mask::core::MacroMode::SocdPair) {
            const uint16_t assertedVk = arena_.socdAssertedVk[slot];
            if (assertedVk != 0U && !IsPhysicallyHeld(assertedVk)) {
                ResolveLegacySocd(slot, assertedVk, false);
            }
            continue;
        }
        if (mode != mask::core::MacroMode::HoldToLoop) {
            continue;
        }
        const uint16_t trigVk = arena_.triggerVk[slot];
        if (trigVk == 0U) {
            continue;
        }
        const uint64_t slotBit = (1ULL << slot);
        const bool isActive = (arena_.activeMask & slotBit) != 0ULL;
        if (IsPhysicallyHeld(trigVk)) {
            if (!isActive && allowStart) {
                StartLegacySlot(slot, currentTsc);
            }
        } else if (isActive && arena_.phase[slot] != mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE) {
            StopAndReleaseLegacySlot(slot);
        }
    }
}

void ParallelRuleScheduler::AdvanceLegacySlotStateMachine(size_t slot, uint64_t currentTsc) noexcept {
    const uint64_t targetTsc = arena_.nextDeadlineTsc[slot];
    const uint64_t slotBit = (1ULL << slot);
    const auto mode = static_cast<mask::core::MacroMode>(arena_.mode[slot]);
    const bool toggledOn = (arena_.toggleMask & slotBit) != 0ULL;

    switch (arena_.phase[slot]) {
        case mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE: {
            bool shouldStop = false;
            if (mode == mask::core::MacroMode::InfiniteToggleLoop || mode == mask::core::MacroMode::Sequence) {
                shouldStop = !toggledOn;
            } else if (mode == mask::core::MacroMode::HoldToLoop) {
                shouldStop = !IsPhysicallyHeld(arena_.triggerVk[slot]);
            }
            if (shouldStop) {
                StopAndReleaseLegacySlot(slot);
                return;
            }
            if (mode == mask::core::MacroMode::Sequence) {
                const uint8_t count = (std::max<uint8_t>)(1U, arena_.sequenceStepCount[slot]);
                const uint8_t stepIdx = static_cast<uint8_t>(arena_.sequenceStepIndex[slot] % count);
                const uint64_t gapTsc = arena_.sequenceSteps[slot][stepIdx].recoveryTsc;
                if (gapTsc == 0ULL) {
                    arena_.sequenceStepIndex[slot] = static_cast<uint8_t>((stepIdx + 1U) % count);
                    EnterLegacyPressPhase(slot, targetTsc, currentTsc, true);
                    return;
                }
                ReleaseLegacySlotOutput(slot);
                const uint64_t jGap = ApplyUniformJitterTsc(gapTsc, arena_.humanizePct[slot], coordPrngState_);
                arena_.phase[slot] = mask::core::SlotPhase::PHASE_2_RECOVERY_WAIT;
                arena_.nextDeadlineTsc[slot] = NextLegacyDeadline(targetTsc, currentTsc, jGap);
                return;
            }
            ReleaseLegacySlotOutput(slot);
            const uint64_t jRec = ApplyUniformJitterTsc(arena_.recoveryDurationTsc[slot], arena_.humanizePct[slot], coordPrngState_);
            arena_.phase[slot] = mask::core::SlotPhase::PHASE_2_RECOVERY_WAIT;
            arena_.nextDeadlineTsc[slot] = NextLegacyDeadline(targetTsc, currentTsc, jRec);
            return;
        }

        case mask::core::SlotPhase::PHASE_2_RECOVERY_WAIT: {
            bool keepRunning = false;
            switch (mode) {
                case mask::core::MacroMode::HoldToLoop:
                    keepRunning = IsPhysicallyHeld(arena_.triggerVk[slot]);
                    break;
                case mask::core::MacroMode::InfiniteToggleLoop:
                    keepRunning = toggledOn;
                    break;
                case mask::core::MacroMode::RepeatNTimes:
                    if (arena_.remainingRepeats[slot] > 1U) {
                        --arena_.remainingRepeats[slot];
                        keepRunning = true;
                    } else {
                        arena_.remainingRepeats[slot] = 0U;
                    }
                    break;
                case mask::core::MacroMode::Sequence:
                    keepRunning = toggledOn;
                    if (keepRunning) {
                        const uint8_t count = (std::max<uint8_t>)(1U, arena_.sequenceStepCount[slot]);
                        arena_.sequenceStepIndex[slot] = static_cast<uint8_t>((arena_.sequenceStepIndex[slot] + 1U) % count);
                    }
                    break;
                default:
                    break;
            }
            if (keepRunning) {
                EnterLegacyPressPhase(slot, targetTsc, currentTsc, false);
            } else {
                StopAndReleaseLegacySlot(slot);
            }
            return;
        }

        default:
            StopAndReleaseLegacySlot(slot);
            return;
    }
}

void ParallelRuleScheduler::StartLegacySlot(size_t slot, uint64_t currentTsc) noexcept {
    arena_.activeMask |= (1ULL << slot);
    EnterLegacyPressPhase(slot, kNoDeadline, currentTsc, false);
}

void ParallelRuleScheduler::EnterLegacyPressPhase(size_t slot, uint64_t previousTargetTsc, uint64_t currentTsc, bool seamless) noexcept {
    const auto mode = static_cast<mask::core::MacroMode>(arena_.mode[slot]);
    uint16_t outVk = arena_.outputVk[slot];
    uint8_t  outIsMouse = arena_.isMouse[slot];
    uint64_t dwellTsc = arena_.dwellDurationTsc[slot];

    if (mode == mask::core::MacroMode::Sequence) {
        const uint8_t count = (std::max<uint8_t>)(1U, arena_.sequenceStepCount[slot]);
        const auto& step = arena_.sequenceSteps[slot][arena_.sequenceStepIndex[slot] % count];
        outVk      = step.outputVk;
        outIsMouse = step.isMouse;
        dwellTsc   = step.dwellTsc;
    }

    const int32_t dx = arena_.mouseDeltaX[slot];
    const int32_t dy = arena_.mouseDeltaY[slot];
    const uint16_t heldVk = seamless ? arena_.activeDispatchedVk[slot] : uint16_t{0};

    if (mask::input::InputDispatcher::IsWheelVirtualKey(outVk)) {
        if (arena_.activeDispatchedVk[slot] != 0U) {
            ReleaseLegacySlotOutput(slot);
        }
        (void)outputHub_.SetKeyDown(kCoordinatorWorkerId, 1U, outVk);
        if (dx != 0 || dy != 0) {
            (void)outputHub_.SetMouseDelta(kCoordinatorWorkerId, 1U, dx, dy);
        }
        arena_.activeDispatchedVk[slot]      = 0U;
        arena_.activeDispatchedIsMouse[slot] = 0U;
    } else if (heldVk != 0U) {
        (void)outputHub_.SetSeamlessSwap(kCoordinatorWorkerId, 1U, heldVk, outVk);
        if (dx != 0 || dy != 0) {
            (void)outputHub_.SetMouseDelta(kCoordinatorWorkerId, 1U, dx, dy);
        }
        arena_.activeDispatchedVk[slot]      = outVk;
        arena_.activeDispatchedIsMouse[slot] = outIsMouse;
    } else {
        if (outVk != 0U) {
            (void)outputHub_.SetKeyDown(kCoordinatorWorkerId, 1U, outVk);
        }
        if (dx != 0 || dy != 0) {
            (void)outputHub_.SetMouseDelta(kCoordinatorWorkerId, 1U, dx, dy);
        }
        arena_.activeDispatchedVk[slot]      = outVk;
        arena_.activeDispatchedIsMouse[slot] = (outVk != 0U) ? outIsMouse : uint8_t{0};
    }

    const uint64_t jDwell = ApplyUniformJitterTsc(dwellTsc, arena_.humanizePct[slot], coordPrngState_);
    arena_.phase[slot] = mask::core::SlotPhase::PHASE_1_DWELL_ACTIVE;
    arena_.nextDeadlineTsc[slot] = NextLegacyDeadline(previousTargetTsc, currentTsc, jDwell);
}

void ParallelRuleScheduler::ReleaseLegacySlotOutput(size_t slot) noexcept {
    const uint16_t outVk = arena_.activeDispatchedVk[slot];
    if (outVk == 0U) {
        return;
    }
    if (!mask::input::InputDispatcher::IsWheelVirtualKey(outVk)) {
        (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, 1U, outVk);
    }
    arena_.activeDispatchedVk[slot]      = 0U;
    arena_.activeDispatchedIsMouse[slot] = 0U;
}

void ParallelRuleScheduler::StopAndReleaseLegacySlot(size_t slot) noexcept {
    ReleaseLegacySlotOutput(slot);
    const uint64_t bit = (1ULL << slot);
    arena_.activeMask &= ~bit;
    arena_.toggleMask &= ~bit;
    arena_.phase[slot] = mask::core::SlotPhase::IDLE;
    arena_.nextDeadlineTsc[slot] = kNoDeadline;
}

void ParallelRuleScheduler::EmitBridgeCommand(
    const CompiledRuleSnapshot& snap,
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
    cmd.snapshotGen     = snap.generation;
    cmd.profileIdRef    = act.profileIdRef;
    cmd.resourceIndex   = (kind == RuntimeBridgeKind::RadialMenu) ? act.radialMenuIndex : act.commandIndex;

    (void)bridgeQueue_.try_push(cmd);
    mask::input::WakeEngine(); // the engine thread hands it on, and may be asleep
    if (const auto cb = bridgeCallback_.load(std::memory_order_acquire)) {
        cb(cmd);
    }
}

void ParallelRuleScheduler::PushInspectorTelemetry(
    const CompiledRuleSnapshot* snap,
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
    if (snap != nullptr && matchedRuleIdx >= 0 &&
        static_cast<uint32_t>(matchedRuleIdx) < snap->rules.size()) {
        const auto nameSv = snap->GetString(snap->rules[static_cast<size_t>(matchedRuleIdx)].nameRef);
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
