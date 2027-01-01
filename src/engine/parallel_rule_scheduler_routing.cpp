// ParallelRuleScheduler coordinator: tick entry points, queue draining, dynamic timers and
// the compiled input routing primitives (one-shot layers, SOCD, chords, tap-hold / multi-tap).

#include "parallel_rule_scheduler_internal.hpp"

namespace mask::runtime {

// =====================================================================================
//  Coordinator Tick, Queues & Dynamic Timers
// =====================================================================================

void ParallelRuleScheduler::CoordinatorTick(uint64_t currentTsc, bool borrowed) noexcept {
    if (!borrowed && std::exchange(abortOwed_, false)) AbortAllWorkers(true);
    borrowedTick_ = borrowed;
    if (ProcessPendingQueues(currentTsc)) EvaluateDynamicAndTimers(currentTsc);
    borrowedTick_ = false;
}

bool ParallelRuleScheduler::CanBorrowTick() const noexcept {
    return !abortOwed_ && TriggersSuppressed() == wasSuppressed_ &&
           (snapshotHolder_ == nullptr ||
            snapshotHolder_->PublishedGeneration() == cachedSnapshotGen_.load(std::memory_order_acquire));
}

// A stop hotkey: what workers only hold down is let go here and now. Waiting for the workers to finish can
// take 50 ms, which an input thread must not do: Windows holds up the whole PC's keyboard for a hook.
// False = that wait is left to the engine, which does it before anything else.
bool ParallelRuleScheduler::StopWorkersOrLeaveIt() noexcept {
    if (!borrowedTick_) {
        AbortAllWorkers(true);
        return true;
    }
    ForEachBusyWorker([this](size_t i, const WorkerSlot&) noexcept { CancelWorkerSlot(i, true); });
    abortOwed_ = true;
    return false;
}

bool ParallelRuleScheduler::ProcessPendingQueues(uint64_t currentTsc) noexcept {
    const WakeAtExit wakes{*this};
    SyncSnapshotAtTickBoundary();

    // Look first: writing on every pass would take the line of flags away from every thread that reads it.
    if (!borrowedTick_ && sharedState_.flushAllRequested.load(std::memory_order_acquire) &&
        sharedState_.flushAllRequested.exchange(false, std::memory_order_acq_rel)) {
        AbortAllWorkers(true);
    }

    mask::core::MacroConfig cmd{};
    while (sharedState_.uiCommandQueue.try_pop(cmd)) {
        (void)ConfigureLegacySlot(cmd);
    }

    bool paused = sharedState_.automationPaused.load(std::memory_order_acquire);
    const bool capturingBind = (sharedState_.captureBindTarget.load(std::memory_order_relaxed) != 0U);
    const bool suppressed = TriggersSuppressed();

    if (suppressed && !wasSuppressed_) {
        if (borrowedTick_) return false;
        ReleaseLegacyTriggerFollowingSlots();
        AbortAllWorkers(true);
    }
    wasSuppressed_ = suppressed;

    const uint16_t pauseVk   = sharedState_.globalPauseVk.load(std::memory_order_relaxed);
    const uint16_t stopAllVk = sharedState_.globalStopAllVk.load(std::memory_order_relaxed);

    mask::core::InputTriggerEvent ev{};
    while (sharedState_.inputEventQueue.try_pop(ev)) {
        ++totalHookEventsProcessed_;

        if (pauseVk != 0U && !capturingBind && ev.isDown && ev.vkCode == pauseVk) {
            const bool newPaused = !sharedState_.automationPaused.load(std::memory_order_acquire);
            sharedState_.automationPaused.store(newPaused, std::memory_order_release);
            if (newPaused) {
                if (!StopWorkersOrLeaveIt()) return false;
            } else {
                sharedState_.safeStopReason.store(0U, std::memory_order_release);
            }
            paused = newPaused;
            continue;
        }

        if (stopAllVk != 0U && !capturingBind && ev.isDown && ev.vkCode == stopAllVk) {
            if (!StopWorkersOrLeaveIt()) return false;
            continue;
        }

        if (paused || suppressed) {
            continue;
        }

        if (arena_.configuredMask != 0ULL) {
            HandleLegacyTriggerTransition(ev, currentTsc);
        }
        if (activeSnap_ != nullptr) {
            HandleCompiledInputEvent(ev, currentTsc);
        }
    }

    mask::core::AuxOutputCommand auxCmd{};
    size_t auxProcessed = 0U;
    while (auxProcessed < kMaxAuxBatchPerPass && sharedState_.auxOutputQueue.try_pop(auxCmd)) {
        ++auxProcessed;
        const auto action = static_cast<mask::core::AuxActionKind>(auxCmd.kind);
        if (paused && action != mask::core::AuxActionKind::KeyUp) {
            continue;
        }
        ExecuteAuxOutputCommand(auxCmd, currentTsc);
    }
    if (auxProcessed == kMaxAuxBatchPerPass && !sharedState_.auxOutputQueue.empty()) {
        mask::input::WakeEngine();
    }
    return true;
}

void ParallelRuleScheduler::EvaluateDynamicAndTimers(uint64_t currentTsc) noexcept {
    const WakeAtExit wakes{*this};
    SyncSnapshotAtTickBoundary();

    if (auxTimedActiveMask_ != 0U) {
        ProcessAuxTimedReleases(currentTsc);
    }
    ProcessTimedGamepadReleases(currentTsc);

    if (sharedState_.automationPaused.load(std::memory_order_acquire)) [[unlikely]] {
        return;
    }

    if (arena_.configuredMask != 0ULL) {
        SyncLegacyHoldTriggerStates(currentTsc, !TriggersSuppressed());
    }

    if (arena_.activeMask != 0ULL) {
        uint64_t workMask = arena_.activeMask;
        while (workMask != 0ULL) {
            const uint64_t slotIdx = NextSetBitIndex64(workMask);
            workMask &= (workMask - 1ULL);
            const size_t s = static_cast<size_t>(slotIdx);
            if (arena_.nextDeadlineTsc[s] <= currentTsc) {
                AdvanceLegacySlotStateMachine(s, currentTsc);
            }
        }
    }

    if (activeSnap_ == nullptr) {
        return;
    }

    char fgExeBuf[64];
    fgExeBuf[0] = '\0';
    if (activeSnap_->readsForegroundApp) sharedState_.ReadForegroundExeLower(fgExeBuf);
    const std::string_view fgExeLower(fgExeBuf);

    // These hold state only for the snapshot they came from: a new snapshot clears them all.
    if (!activeSnap_->chords.empty()) ExpirePendingChordKeys(currentTsc, fgExeLower);
    if (activeSnap_->hasTapDance) ExpireTapDanceStates(currentTsc, fgExeLower);
    SyncCompiledSocdStates();
    EvaluateCompositeAndAlwaysActive(currentTsc, fgExeLower);
}

// Only continuous screen taps without requested timing can bypass
// periodic polling. Re-evaluate all gates before every new pair.

uint64_t ParallelRuleScheduler::GetNextCoordinatorDeadlineTsc() const noexcept {
    uint64_t earliest = (std::numeric_limits<uint64_t>::max)();

    uint64_t amask = arena_.activeMask;
    while (amask != 0ULL) {
        const size_t idx = static_cast<size_t>(NextSetBitIndex64(amask));
        amask &= (amask - 1ULL);
        const uint64_t d = arena_.nextDeadlineTsc[idx];
        if (d < kNoDeadline && d < earliest) {
            earliest = d;
        }
    }

    uint32_t auxMask = auxTimedActiveMask_;
    while (auxMask != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, auxMask);
        auxMask &= (auxMask - 1U);
        const uint64_t d = auxTimedReleases_[idx].releaseDeadlineTsc;
        if (d < kNoDeadline && d < earliest) {
            earliest = d;
        }
    }

    for (const auto& td : tapDanceStates_) {
        if (td.active && td.deadlineTsc < kNoDeadline && td.deadlineTsc < earliest) {
            earliest = td.deadlineTsc;
        }
    }
    for (const auto& bk : bufferedChordKeys_) {
        if (bk.active && bk.deadlineTsc < kNoDeadline && bk.deadlineTsc < earliest) {
            earliest = bk.deadlineTsc;
        }
    }
    for (const auto& gp : gamepadTimedReleases_) {
        if (gp.active && gp.releaseDeadlineTsc < kNoDeadline && gp.releaseDeadlineTsc < earliest) {
            earliest = gp.releaseDeadlineTsc;
        }
    }

    // AlwaysActive rules, and armed Hold/Toggle rules with a live condition, are looked at periodically.
    // A plain toggle that is on runs in its worker and needs nothing from here.
    bool needsDynamicPoll =
        ((holdArmedBits_[0] | holdArmedBits_[1] | holdArmedBits_[2] | holdArmedBits_[3]) != 0ULL);
    const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
    if (activeSnap_ != nullptr) {
        // Only these can be armed: a hold is armed for its live condition, which puts it on this list.
        for (const uint32_t i : activeSnap_->polledRules) {
            if (i >= kMaxCompiledTrackedRules) break;
            const auto& r = activeSnap_->rules[i];
            const size_t w     = i >> 6U;
            const uint64_t bit = 1ULL << (i & 63U);
            const bool isAlwaysActive = (r.triggerMode == mask::rules::TriggerMode::AlwaysActive);
            const bool holdArmed      = (holdArmedBits_[w] & bit) != 0ULL;
            const bool toggleArmed    = (ruleToggleBits_[w] & bit) != 0ULL && r.hasLiveCondition;
            if (isAlwaysActive || toggleArmed) {
                needsDynamicPoll = true;
            }
            if (isAlwaysActive || holdArmed || toggleArmed) {
                if ((compositePrevActiveBits_[w] & bit) && IsImmediateScreenTap(*activeSnap_, r) &&
                    sharedState_.spinPolicy.load(std::memory_order_relaxed) == 1U &&
                    !sharedState_.automationPaused.load(std::memory_order_acquire) && !TriggersSuppressed() &&
                    !HasActiveAuxTimedReleaseForVk(r.atomicTapVk)) {
                    const auto retry = outputHub_.PendingEdges(r.atomicTapVk, r.atomicTapSend) < mask::hid::kHubPacedBacklog ?
                        nowTsc : nowTsc + timingEngine_.MicrosecondsToTsc(5);
                    earliest = (std::min)(earliest, retry);
                }
                const uint64_t cdExp = ruleCooldownExpireTsc_[i];
                if (cdExp > nowTsc && cdExp < earliest && CountActiveWorkersForRule(r.ruleIndex) == 0U) {
                    earliest = (std::min)(earliest, cdExp);
                }
            }
        }
    }
    if (needsDynamicPoll) {
        const uint64_t dynDeadline = nowTsc + timingEngine_.NanosecondsToTsc(500'000ULL);
        if (dynDeadline < earliest) {
            earliest = dynDeadline;
        }
    }

    return earliest;
}

// =====================================================================================
//  Compiled Input Routing: OSL -> SOCD -> Chord -> Tap-Hold/Multi-Tap -> Parallel Rules
// =====================================================================================

void ParallelRuleScheduler::HandleCompiledInputEvent(const mask::core::InputTriggerEvent& ev, uint64_t currentTsc) noexcept {
    if (activeSnap_ == nullptr || ev.vkCode == 0U) {
        return;
    }
    const uint64_t eventTsc = (ev.timestampTsc != 0ULL && ev.timestampTsc <= currentTsc)
        ? ev.timestampTsc
        : currentTsc;

    char fgExeBuf[64];
    fgExeBuf[0] = '\0';
    if (activeSnap_->readsForegroundApp) sharedState_.ReadForegroundExeLower(fgExeBuf);
    const std::string_view fgExeLower(fgExeBuf);

    const uint32_t preEventOneShot = oneShotLayerMask_;
    oneShotArmedOnThisDown_ = false;

    const bool consumedBySocd = HandleCompiledSocdTransition(ev.vkCode, ev.isDown, fgExeLower);

    if (!consumedBySocd) {
        if (!HandleCompiledChordTransition(ev.vkCode, ev.isDown, eventTsc, currentTsc, fgExeLower)) {
            ProcessKeyAfterChordCheck(ev.vkCode, ev.isDown, eventTsc, currentTsc, false, fgExeLower);
        }
    }

    if (ev.isDown && preEventOneShot != 0U) {
        ConsumeOneShotLayerIfArmed(preEventOneShot, ev.vkCode);
    }
}

bool ParallelRuleScheduler::HandleCompiledSocdTransition(
    uint16_t vk,
    bool isDown,
    std::string_view fgExeLower
) noexcept {
    if (activeSnap_ == nullptr || activeSnap_->socdPairs.empty()) {
        return false;
    }
    const uint32_t layerMask = layerStackMask_.load(std::memory_order_acquire);
    bool anyMatched = false;
    const size_t limit = (std::min)(activeSnap_->socdPairs.size(), kMaxTrackedSocdPairs);
    for (size_t i = 0U; i < limit; ++i) {
        const auto& sp = activeSnap_->socdPairs[i];
        if ((sp.layerGateMask & layerMask) == 0U) {
            continue;
        }
        if (vk != sp.primaryVk && vk != sp.opposingVk) {
            continue;
        }
        const auto* rule = activeSnap_->GetRule(sp.ruleIndex);
        if (rule != nullptr && !MatchesAppOverride(*activeSnap_, *rule, fgExeLower)) {
            continue;
        }
        anyMatched = true;
        auto& st = socdStates_[i];
        st.priorityTier = sp.priority;
        const bool primaryHeld  = (vk == sp.primaryVk) ? isDown : IsPhysicallyHeld(sp.primaryVk);
        const bool opposingHeld = (vk == sp.opposingVk) ? isDown : IsPhysicallyHeld(sp.opposingVk);

        if (isDown) {
            st.lastPressedVk = vk;
            if (st.firstPressedVk == 0U) {
                st.firstPressedVk = vk;
            }
        } else {
            if (st.firstPressedVk == vk) {
                st.firstPressedVk = (vk == sp.primaryVk && opposingHeld) ? sp.opposingVk
                    : ((vk == sp.opposingVk && primaryHeld) ? sp.primaryVk : 0U);
            }
        }

        uint16_t desiredVk = 0U;
        if (primaryHeld && opposingHeld) {
            switch (sp.socdMode) {
                case mask::rules::SocdMode::LastInput:
                    desiredVk = (st.lastPressedVk == sp.primaryVk || st.lastPressedVk == sp.opposingVk)
                        ? st.lastPressedVk : vk;
                    break;
                case mask::rules::SocdMode::FirstInput:
                    desiredVk = (st.firstPressedVk == sp.primaryVk || st.firstPressedVk == sp.opposingVk)
                        ? st.firstPressedVk : sp.primaryVk;
                    break;
                case mask::rules::SocdMode::Neutral:
                    desiredVk = 0U;
                    break;
                case mask::rules::SocdMode::AbsolutePrimary:
                    desiredVk = sp.primaryVk;
                    break;
            }
        } else if (primaryHeld) {
            desiredVk = sp.primaryVk;
        } else if (opposingHeld) {
            desiredVk = sp.opposingVk;
        } else {
            desiredVk = 0U;
            st.firstPressedVk = 0U;
        }

        if (desiredVk != st.assertedVk) {
            (void)outputHub_.SetSeamlessSwap(
                kCoordinatorWorkerId,
                sp.priority,
                st.assertedVk,
                desiredVk,
                static_cast<int32_t>(sp.ruleIndex));
            st.assertedVk = desiredVk;
            PushInspectorTelemetry(activeSnap_, vk, isDown, static_cast<int32_t>(sp.ruleIndex), 0ULL,
                                   mask::timing::TimingEngine::ReadTsc(),
                                   static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                   "SOCD Output");
        }
    }
    return anyMatched;
}

void ParallelRuleScheduler::SyncCompiledSocdStates() noexcept {
    if (activeSnap_ == nullptr) {
        return;
    }
    const uint32_t layerMask = layerStackMask_.load(std::memory_order_acquire);
    const size_t limit = (std::min)(activeSnap_->socdPairs.size(), kMaxTrackedSocdPairs);
    for (size_t i = 0U; i < limit; ++i) {
        const auto& sp = activeSnap_->socdPairs[i];
        auto& st = socdStates_[i];
        if (st.assertedVk != 0U && (sp.layerGateMask & layerMask) == 0U) {
            ReleaseCompiledSocdPair(i);
        }
    }
}

void ParallelRuleScheduler::ReleaseCompiledSocdPair(size_t idx) noexcept {
    if (idx >= kMaxTrackedSocdPairs) {
        return;
    }
    auto& st = socdStates_[idx];
    if (st.assertedVk != 0U) {
        (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, st.priorityTier, st.assertedVk);
        st.assertedVk = 0U;
    }
    st.lastPressedVk  = 0U;
    st.firstPressedVk = 0U;
}

bool ParallelRuleScheduler::HandleCompiledChordTransition(
    uint16_t vk,
    bool isDown,
    uint64_t eventTsc,
    uint64_t currentTsc,
    std::string_view fgExeLower
) noexcept {
    if (activeSnap_ == nullptr || activeSnap_->chords.empty()) {
        return false;
    }

    const uint32_t layerMask = layerStackMask_.load(std::memory_order_acquire);
    const size_t chordLimit = (std::min)(activeSnap_->chords.size(), kMaxTrackedChords);
    bool belongsToAnyActiveLayerChord = false;
    bool anyChordSuppresses = false;
    bool wasAnyChordActive = false;

    for (size_t ci = 0U; ci < chordLimit; ++ci) {
        const auto& ch = activeSnap_->chords[ci];
        if ((ch.layerGateMask & layerMask) == 0U) {
            continue;
        }
        const auto* rule = activeSnap_->GetRule(ch.ruleIndex);
        if (rule != nullptr && !MatchesAppOverride(*activeSnap_, *rule, fgExeLower)) {
            continue;
        }
        int keyPos = -1;
        for (uint32_t k = 0U; k < ch.keyCount && k < 31U; ++k) {
            if (activeSnap_->chordTriggerVks[ch.keyStartIdx + k] == vk) {
                keyPos = static_cast<int>(k);
                break;
            }
        }
        if (keyPos < 0) {
            continue;
        }
        belongsToAnyActiveLayerChord = true;
        if (ch.suppressTrigger) {
            anyChordSuppresses = true;
            if (chordStates_[ci].active) {
                wasAnyChordActive = true;
            }
        }

        auto& cs = chordStates_[ci];
        const uint32_t keyBit   = 1U << static_cast<uint32_t>(keyPos);
        const uint32_t fullMask = (ch.keyCount >= 31U) ? 0x7FFFFFFFU : ((1U << ch.keyCount) - 1U);

        if (isDown) {
            if (!cs.pending && !cs.active) {
                cs.pending           = true;
                cs.heldBitMask       = keyBit;
                cs.windowStartTsc    = eventTsc;
                cs.windowDeadlineTsc = eventTsc + timingEngine_.NanosecondsToTsc(
                    static_cast<uint64_t>(ch.chordWindowMs) * 1'000'000ULL);
            } else {
                if (cs.pending && eventTsc > cs.windowDeadlineTsc) {
                    cs.heldBitMask       = keyBit;
                    cs.windowStartTsc    = eventTsc;
                    cs.windowDeadlineTsc = eventTsc + timingEngine_.NanosecondsToTsc(
                        static_cast<uint64_t>(ch.chordWindowMs) * 1'000'000ULL);
                } else {
                    cs.heldBitMask |= keyBit;
                }
            }

            if (cs.pending && (cs.heldBitMask & fullMask) == fullMask && eventTsc <= cs.windowDeadlineTsc) {
                for (uint32_t k = 0U; k < ch.keyCount; ++k) {
                    const uint16_t cvk = activeSnap_->chordTriggerVks[ch.keyStartIdx + k];
                    for (auto& bk : bufferedChordKeys_) {
                        if (bk.active && bk.vk == cvk) {
                            bk = BufferedChordKey{};
                        }
                    }
                }
                cs.pending           = false;
                cs.active            = true;
                cs.windowDeadlineTsc = kNoDeadline;

                const bool isHold = (rule != nullptr) &&
                    (rule->hasHoldWhileHeldAction || rule->hasMomentaryLayerAction ||
                     rule->hasHeldGamepadAction || rule->releaseToAbort);
                TriggerRuleChain(ch.ruleIndex, vk, isHold, false, static_cast<uint8_t>(ci), eventTsc, currentTsc);
                PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(ch.ruleIndex), eventTsc, currentTsc,
                                       static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                       "Chord Fired");
                return true;
            }
        } else {
            cs.heldBitMask &= ~keyBit;
            if (cs.active) {
                CancelWorkersForChord(static_cast<uint8_t>(ci));
                if (cs.heldBitMask == 0U) {
                    cs.active = false;
                }
            } else if (cs.pending && cs.heldBitMask == 0U) {
                cs.pending           = false;
                cs.windowDeadlineTsc = kNoDeadline;
            }
        }
    }

    if (!belongsToAnyActiveLayerChord) {
        return false;
    }

    if (anyChordSuppresses) {
        if (isDown) {
            uint64_t earliestDead = kNoDeadline;
            for (size_t ci = 0U; ci < chordLimit; ++ci) {
                const auto& ch = activeSnap_->chords[ci];
                if (!chordStates_[ci].pending || !ch.suppressTrigger) {
                    continue;
                }
                for (uint32_t k = 0U; k < ch.keyCount; ++k) {
                    if (activeSnap_->chordTriggerVks[ch.keyStartIdx + k] == vk) {
                        if (chordStates_[ci].windowDeadlineTsc < earliestDead) {
                            earliestDead = chordStates_[ci].windowDeadlineTsc;
                        }
                        break;
                    }
                }
            }
            for (auto& bk : bufferedChordKeys_) {
                if (!bk.active) {
                    bk.active        = true;
                    bk.releasedEarly = false;
                    bk.vk            = vk;
                    bk.downTsc       = eventTsc;
                    bk.releaseTsc    = 0ULL;
                    bk.deadlineTsc   = earliestDead;
                    return true;
                }
            }
        } else {
            for (auto& bk : bufferedChordKeys_) {
                if (bk.active && bk.vk == vk) {
                    bk.releasedEarly = true;
                    bk.releaseTsc    = eventTsc;
                    FlushBufferedChordKey(bk, currentTsc, fgExeLower);
                    return true;
                }
            }
            if (wasAnyChordActive) {
                return true;
            }
            return false;
        }
    }

    return false;
}

void ParallelRuleScheduler::ExpirePendingChordKeys(uint64_t currentTsc, std::string_view fgExeLower) noexcept {
    if (activeSnap_ == nullptr) {
        return;
    }
    const size_t chordLimit = (std::min)(activeSnap_->chords.size(), kMaxTrackedChords);
    for (size_t ci = 0U; ci < chordLimit; ++ci) {
        if (chordStates_[ci].pending && currentTsc >= chordStates_[ci].windowDeadlineTsc) {
            chordStates_[ci].pending           = false;
            chordStates_[ci].windowDeadlineTsc = kNoDeadline;
        }
    }
    for (auto& bk : bufferedChordKeys_) {
        if (bk.active && currentTsc >= bk.deadlineTsc) {
            FlushBufferedChordKey(bk, currentTsc, fgExeLower);
        }
    }
}

void ParallelRuleScheduler::FlushBufferedChordKey(
    BufferedChordKey& bk,
    uint64_t currentTsc,
    std::string_view fgExeLower
) noexcept {
    const BufferedChordKey copy = bk;
    bk = BufferedChordKey{};
    if (copy.vk == 0U) {
        return;
    }
    ProcessKeyAfterChordCheck(copy.vk, true, copy.downTsc, currentTsc, true, fgExeLower);
    if (copy.releasedEarly) {
        ProcessKeyAfterChordCheck(copy.vk, false, copy.releaseTsc, currentTsc, true, fgExeLower);
    }
}

void ParallelRuleScheduler::ProcessKeyAfterChordCheck(
    uint16_t vk,
    bool isDown,
    uint64_t eventTsc,
    uint64_t currentTsc,
    bool fromChordFallback,
    std::string_view fgExeLower
) noexcept {
    if (activeSnap_ != nullptr && activeSnap_->hasTapDance) {
        NotifyTapHoldOtherKey(vk, isDown, eventTsc, currentTsc, fgExeLower);
    }

    if (HasTapDanceOrTapHoldForVk(vk)) {
        ProcessTapDanceTransition(vk, isDown, eventTsc, currentTsc, fgExeLower);
        return;
    }
    ProcessStandardRuleTrigger(vk, isDown, eventTsc, currentTsc, fromChordFallback, fgExeLower);
}

bool ParallelRuleScheduler::HasTapDanceOrTapHoldForVk(uint16_t vk) const noexcept {
    if (activeSnap_ == nullptr || vk == 0U ||
        ((activeSnap_->tapDanceVkMask[(vk & 0xFFU) >> 6U] >> (vk & 63U)) & 1ULL) == 0ULL) {
        return false;
    }
    const uint32_t layerMask = layerStackMask_.load(std::memory_order_acquire);
    for (const auto& th : activeSnap_->tapHolds) {
        if (th.vkCode == vk && (th.layerGateMask & layerMask) != 0U) {
            return true;
        }
    }
    for (const auto& mt : activeSnap_->multiTaps) {
        if (mt.vkCode == vk &&
            mt.mode != mask::rules::TriggerMode::Tap &&
            (mt.layerGateMask & layerMask) != 0U) {
            return true;
        }
    }
    return false;
}

void ParallelRuleScheduler::NotifyTapHoldOtherKey(
    uint16_t otherVk,
    bool otherIsDown,
    uint64_t eventTsc,
    uint64_t currentTsc,
    std::string_view /*fgExeLower*/
) noexcept {
    if (activeSnap_ == nullptr || otherVk == 0U) {
        return;
    }
    const size_t word  = (otherVk & 0xFFU) >> 6U;
    const uint64_t bit = 1ULL << (otherVk & 63U);

    for (auto& td : tapDanceStates_) {
        if (!td.active || td.vk == otherVk || td.phase != TapDancePhase::DecidingTapOrHold) {
            continue;
        }
        if (otherIsDown) {
            if (td.holdOnOtherKey && td.tapHoldRuleIdx != kInvalidIndex) {
                td.phase               = TapDancePhase::ActiveHoldResolved;
                td.resolvedHoldRuleIdx = td.tapHoldRuleIdx;
                td.deadlineTsc         = kNoDeadline;
                TriggerRuleChain(td.tapHoldRuleIdx, td.vk, true, false, 0xFFU, eventTsc, currentTsc);
                PushInspectorTelemetry(activeSnap_, td.vk, true, static_cast<int32_t>(td.tapHoldRuleIdx), eventTsc, currentTsc,
                                       static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                       "TapHold->Hold(OtherDown)");
            } else {
                td.pressedWhileDecidingBits[word] |= bit;
            }
        } else {
            if (td.permissiveHold &&
                (td.pressedWhileDecidingBits[word] & bit) != 0ULL &&
                td.tapHoldRuleIdx != kInvalidIndex) {
                td.phase               = TapDancePhase::ActiveHoldResolved;
                td.resolvedHoldRuleIdx = td.tapHoldRuleIdx;
                td.deadlineTsc         = kNoDeadline;
                TriggerRuleChain(td.tapHoldRuleIdx, td.vk, true, false, 0xFFU, eventTsc, currentTsc);
                PushInspectorTelemetry(activeSnap_, td.vk, true, static_cast<int32_t>(td.tapHoldRuleIdx), eventTsc, currentTsc,
                                       static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                       "TapHold->Hold(Permissive)");
            }
        }
    }
}

void ParallelRuleScheduler::ProcessTapDanceTransition(
    uint16_t vk,
    bool isDown,
    uint64_t eventTsc,
    uint64_t currentTsc,
    std::string_view fgExeLower
) noexcept {
    if (activeSnap_ == nullptr) {
        return;
    }
    const uint32_t layerMask = layerStackMask_.load(std::memory_order_acquire);

    auto findBestRole = [&](mask::rules::TriggerMode mode) noexcept -> const CompiledRule* {
        const CompiledRule* best = nullptr;
        uint8_t bestRank = 0U;
        uint8_t bestPrio = 0U;
        for (const uint32_t ruleIdx : activeSnap_->RulesForKey(vk)) {
            const auto& r = activeSnap_->rules[ruleIdx];
            if (!r.enabled || r.triggerVk != vk || r.triggerMode != mode) {
                continue;
            }
            if ((r.layerGateMask & layerMask) == 0U || !MatchesAppOverride(*activeSnap_, r, fgExeLower)) {
                continue;
            }
            const uint8_t rank = r.EffectiveLayerRank(layerMask);
            const uint8_t prio = static_cast<uint8_t>(r.priority);
            if (best == nullptr || rank > bestRank || (rank == bestRank && prio > bestPrio)) {
                best     = &r;
                bestRank = rank;
                bestPrio = prio;
            }
        }
        return best;
    };

    const CompiledRule* tapHoldRule     = findBestRole(mask::rules::TriggerMode::TapHold);
    const CompiledRule* doubleTapRule   = findBestRole(mask::rules::TriggerMode::DoubleTap);
    const CompiledRule* tripleTapRule   = findBestRole(mask::rules::TriggerMode::TripleTap);
    const CompiledRule* tapThenHoldRule = findBestRole(mask::rules::TriggerMode::TapThenHold);

    TapDanceKeyState* td = nullptr;
    TapDanceKeyState* freeTd = nullptr;
    for (auto& entry : tapDanceStates_) {
        if (entry.active && entry.vk == vk) {
            td = &entry;
            break;
        }
        if (!entry.active && freeTd == nullptr) {
            freeTd = &entry;
        }
    }
    if (td == nullptr) {
        if (!isDown || freeTd == nullptr) {
            return;
        }
        td = freeTd;
        *td = TapDanceKeyState{};
        td->active = true;
        td->vk     = vk;
    }

    const uint32_t termMs = (tapHoldRule != nullptr) ? tapHoldRule->tappingTermMs
        : (doubleTapRule != nullptr) ? doubleTapRule->tappingTermMs
        : (tapThenHoldRule != nullptr) ? tapThenHoldRule->tappingTermMs
        : (tripleTapRule != nullptr ? tripleTapRule->tappingTermMs : 200U);
    td->tappingTermMs = termMs;
    const uint64_t termTsc = timingEngine_.NanosecondsToTsc(static_cast<uint64_t>(termMs) * 1'000'000ULL);

    if (isDown) {
        if (td->phase == TapDancePhase::Idle) {
            if (tapHoldRule != nullptr) {
                td->phase           = TapDancePhase::DecidingTapOrHold;
                td->tapCount        = 0U;
                td->pressStartTsc   = eventTsc;
                td->deadlineTsc     = eventTsc + termTsc;
                td->permissiveHold  = tapHoldRule->permissiveHold;
                td->holdOnOtherKey  = tapHoldRule->holdOnOtherKey;
                td->suppressTrigger = tapHoldRule->suppressTrigger;
                td->tapHoldRuleIdx  = tapHoldRule->ruleIndex;
                td->pressedWhileDecidingBits.fill(0ULL);
            } else {
                td->phase       = TapDancePhase::WaitingNextTap;
                td->tapCount    = 1U;
                td->deadlineTsc = kNoDeadline;
            }
            return;
        }

        if (td->phase == TapDancePhase::WaitingNextTap) {
            ++td->tapCount;
            if (td->tapCount == 2U) {
                if (tapThenHoldRule != nullptr) {
                    td->phase          = TapDancePhase::DecidingTapThenHold;
                    td->tapHoldRuleIdx = tapThenHoldRule->ruleIndex;
                    td->deadlineTsc    = eventTsc + timingEngine_.NanosecondsToTsc(
                        static_cast<uint64_t>(tapThenHoldRule->tappingTermMs) * 1'000'000ULL);
                    return;
                }
                if (tripleTapRule == nullptr && doubleTapRule != nullptr) {
                    const bool isHold = doubleTapRule->hasHoldWhileHeldAction ||
                                        doubleTapRule->hasMomentaryLayerAction ||
                                        doubleTapRule->hasHeldGamepadAction ||
                                        doubleTapRule->releaseToAbort;
                    TriggerRuleChain(doubleTapRule->ruleIndex, vk, isHold, false, 0xFFU, eventTsc, currentTsc);
                    PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(doubleTapRule->ruleIndex), eventTsc, currentTsc,
                                           static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                           "MultiTap->2x");
                    if (isHold) {
                        td->phase               = TapDancePhase::ActiveHoldResolved;
                        td->resolvedHoldRuleIdx = doubleTapRule->ruleIndex;
                        td->deadlineTsc         = kNoDeadline;
                    } else {
                        *td = TapDanceKeyState{};
                    }
                    return;
                }
                td->deadlineTsc = kNoDeadline;
                return;
            }
            if (td->tapCount >= 3U) {
                if (tripleTapRule != nullptr) {
                    const bool isHold = tripleTapRule->hasHoldWhileHeldAction ||
                                        tripleTapRule->hasMomentaryLayerAction ||
                                        tripleTapRule->hasHeldGamepadAction ||
                                        tripleTapRule->releaseToAbort;
                    TriggerRuleChain(tripleTapRule->ruleIndex, vk, isHold, false, 0xFFU, eventTsc, currentTsc);
                    PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(tripleTapRule->ruleIndex), eventTsc, currentTsc,
                                           static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                           "MultiTap->3x");
                    if (isHold) {
                        td->phase               = TapDancePhase::ActiveHoldResolved;
                        td->resolvedHoldRuleIdx = tripleTapRule->ruleIndex;
                        td->deadlineTsc         = kNoDeadline;
                    } else {
                        *td = TapDanceKeyState{};
                    }
                    return;
                }
                ResolveTapCountDispatch(vk, td->tapCount, currentTsc, fgExeLower);
                *td = TapDanceKeyState{};
            }
        }
    } else {
        if (td->phase == TapDancePhase::ActiveHoldResolved) {
            CancelWorkersForTriggerVk(vk);
            *td = TapDanceKeyState{};
            return;
        }

        if (td->phase == TapDancePhase::DecidingTapOrHold) {
            td->tapCount = 1U;
            if (doubleTapRule == nullptr && tripleTapRule == nullptr && tapThenHoldRule == nullptr) {
                ResolveTapCountDispatch(vk, 1U, currentTsc, fgExeLower);
                *td = TapDanceKeyState{};
            } else {
                td->phase       = TapDancePhase::WaitingNextTap;
                td->deadlineTsc = eventTsc + termTsc;
            }
            return;
        }

        if (td->phase == TapDancePhase::DecidingTapThenHold) {
            if (tripleTapRule == nullptr && doubleTapRule != nullptr) {
                TriggerRuleChain(doubleTapRule->ruleIndex, vk, false, false, 0xFFU, eventTsc, currentTsc);
                PushInspectorTelemetry(activeSnap_, vk, false, static_cast<int32_t>(doubleTapRule->ruleIndex), eventTsc, currentTsc,
                                       static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                       "MultiTap->2x");
                *td = TapDanceKeyState{};
            } else {
                td->phase       = TapDancePhase::WaitingNextTap;
                td->deadlineTsc = eventTsc + termTsc;
            }
            return;
        }

        if (td->phase == TapDancePhase::WaitingNextTap) {
            td->deadlineTsc = eventTsc + termTsc;
        }
    }
}

void ParallelRuleScheduler::ExpireTapDanceStates(uint64_t currentTsc, std::string_view fgExeLower) noexcept {
    if (activeSnap_ == nullptr) {
        return;
    }
    for (auto& td : tapDanceStates_) {
        if (!td.active || td.deadlineTsc == kNoDeadline || currentTsc < td.deadlineTsc) {
            continue;
        }
        if (td.phase == TapDancePhase::DecidingTapOrHold) {
            if (td.tapHoldRuleIdx != kInvalidIndex) {
                td.phase               = TapDancePhase::ActiveHoldResolved;
                td.resolvedHoldRuleIdx = td.tapHoldRuleIdx;
                td.deadlineTsc         = kNoDeadline;
                TriggerRuleChain(td.tapHoldRuleIdx, td.vk, true, false, 0xFFU, currentTsc, currentTsc);
                PushInspectorTelemetry(activeSnap_, td.vk, true, static_cast<int32_t>(td.tapHoldRuleIdx), currentTsc, currentTsc,
                                       static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                       "TapHold->Hold(Term)");
            } else {
                td = TapDanceKeyState{};
            }
        } else if (td.phase == TapDancePhase::DecidingTapThenHold) {
            if (td.tapHoldRuleIdx != kInvalidIndex) {
                td.phase               = TapDancePhase::ActiveHoldResolved;
                td.resolvedHoldRuleIdx = td.tapHoldRuleIdx;
                td.deadlineTsc         = kNoDeadline;
                TriggerRuleChain(td.tapHoldRuleIdx, td.vk, true, false, 0xFFU, currentTsc, currentTsc);
                PushInspectorTelemetry(activeSnap_, td.vk, true, static_cast<int32_t>(td.tapHoldRuleIdx), currentTsc, currentTsc,
                                       static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                       "MultiTap->TapThenHold");
            } else {
                td = TapDanceKeyState{};
            }
        } else if (td.phase == TapDancePhase::WaitingNextTap) {
            const uint16_t vk = td.vk;
            const uint8_t cnt = td.tapCount;
            td = TapDanceKeyState{};
            ResolveTapCountDispatch(vk, cnt, currentTsc, fgExeLower);
        }
    }
}

void ParallelRuleScheduler::ResolveTapCountDispatch(
    uint16_t vk,
    uint8_t tapCount,
    uint64_t currentTsc,
    std::string_view fgExeLower
) noexcept {
    if (activeSnap_ == nullptr || vk == 0U) {
        return;
    }
    const uint32_t layerMask = layerStackMask_.load(std::memory_order_acquire);
    mask::rules::TriggerMode targetMode = mask::rules::TriggerMode::Tap;
    if (tapCount == 2U) {
        targetMode = mask::rules::TriggerMode::DoubleTap;
    } else if (tapCount >= 3U) {
        targetMode = mask::rules::TriggerMode::TripleTap;
    }

    auto findBest = [&](mask::rules::TriggerMode mode) noexcept -> const CompiledRule* {
        const CompiledRule* best = nullptr;
        uint8_t bestRank = 0U;
        uint8_t bestPrio = 0U;
        for (const uint32_t ruleIdx : activeSnap_->RulesForKey(vk)) {
            const auto& r = activeSnap_->rules[ruleIdx];
            if (!r.enabled || r.triggerVk != vk || r.triggerMode != mode) {
                continue;
            }
            if ((r.layerGateMask & layerMask) == 0U || !MatchesAppOverride(*activeSnap_, r, fgExeLower)) {
                continue;
            }
            const uint8_t rank = r.EffectiveLayerRank(layerMask);
            const uint8_t prio = static_cast<uint8_t>(r.priority);
            if (best == nullptr || rank > bestRank || (rank == bestRank && prio > bestPrio)) {
                best     = &r;
                bestRank = rank;
                bestPrio = prio;
            }
        }
        return best;
    };

    const CompiledRule* match = findBest(targetMode);
    if (match == nullptr && targetMode != mask::rules::TriggerMode::Tap) {
        match = findBest(mask::rules::TriggerMode::Tap);
    }

    if (match != nullptr) {
        TriggerRuleChain(match->ruleIndex, vk, false, false, 0xFFU, currentTsc, currentTsc);
        PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(match->ruleIndex), currentTsc, currentTsc,
                               static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                               (tapCount == 1U) ? "Tap->1x" : ((tapCount == 2U) ? "MultiTap->2x" : "MultiTap->3x"));
        return;
    }

    const CompiledRule* th = findBest(mask::rules::TriggerMode::TapHold);
    if (th != nullptr && th->suppressTrigger) {
        (void)outputHub_.SetKeyDown(kCoordinatorWorkerId, 1U, vk);
        const uint64_t tapHoldTsc = timingEngine_.NanosecondsToTsc(5'000'000ULL);
        ScheduleAuxTimedRelease(vk, currentTsc + tapHoldTsc);
        PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(th->ruleIndex), currentTsc, currentTsc,
                               static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                               "TapHold->TapPassthrough");
    }
}

} // namespace mask::runtime
