// ParallelRuleScheduler dispatch: standard key/button triggers, composite Hold/Toggle +
// condition and AlwaysActive edge evaluation, concurrency policies and worker launch.

#include "parallel_rule_scheduler_internal.hpp"

namespace mask::runtime {

void ParallelRuleScheduler::ProcessStandardRuleTrigger(
    uint16_t vk,
    bool isDown,
    uint64_t eventTsc,
    uint64_t currentTsc,
    bool rawFallbackAllowed,
    std::string_view fgExeLower
) noexcept {
    if (activeSnap_ == nullptr || vk == 0U) {
        return;
    }
    const uint32_t layerMask = layerStackMask_.load(std::memory_order_acquire);

    if (isDown) {
        bool anyRuleMatched = false;

        // Fire ALL distinct matching rules on this trigger VK in parallel!
        for (const auto& rule : activeSnap_->rules) {
            if (!rule.enabled || rule.triggerVk != vk) {
                continue;
            }
            if (rule.triggerMode != mask::rules::TriggerMode::Hold &&
                rule.triggerMode != mask::rules::TriggerMode::Toggle &&
                rule.triggerMode != mask::rules::TriggerMode::Tap &&
                rule.triggerMode != mask::rules::TriggerMode::Press &&
                rule.triggerMode != mask::rules::TriggerMode::Release) {
                continue;
            }
            if ((rule.layerGateMask & layerMask) == 0U ||
                !MatchesAppOverride(*activeSnap_, rule, fgExeLower)) {
                continue;
            }

            const uint32_t ruleIdx = rule.ruleIndex;

            // On-release rules fire from the key-up branch below; the press only claims the key.
            if (rule.triggerMode == mask::rules::TriggerMode::Release) {
                anyRuleMatched = true;
                continue;
            }

            // Composite Hold + dynamic condition (ScreenRoi / AudioPeak / StateCheck)
            if (rule.triggerMode == mask::rules::TriggerMode::Hold &&
                RuleHasDynamicConditions(*activeSnap_, rule)) {
                anyRuleMatched = true;
                if (ruleIdx < kMaxCompiledTrackedRules) {
                    holdArmedBits_[ruleIdx >> 6U] |= (1ULL << (ruleIdx & 63U));
                }
                bool skipFirst = false;
                if (EvaluateRuleEntryConditions(*activeSnap_, rule, currentTsc, coordPrngState_, skipFirst)) {
                    if (ruleIdx < kMaxCompiledTrackedRules) {
                        compositePrevActiveBits_[ruleIdx >> 6U] |= (1ULL << (ruleIdx & 63U));
                    }
                    const bool isHold = !mask::input::InputDispatcher::IsWheelVirtualKey(vk);
                    TriggerRuleChain(ruleIdx, vk, isHold, false, 0xFFU, eventTsc, currentTsc, skipFirst);
                    PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(ruleIdx), eventTsc, currentTsc,
                                           0xFFU, "Hold+Cond Matched");
                }
                continue;
            }

            // Composite Toggle + dynamic condition (ScreenRoi / AudioPeak / StateCheck)
            if (rule.triggerMode == mask::rules::TriggerMode::Toggle &&
                RuleHasDynamicConditions(*activeSnap_, rule)) {
                anyRuleMatched = true;
                const size_t w = (ruleIdx < kMaxCompiledTrackedRules) ? (ruleIdx >> 6U) : 0U;
                const uint64_t bit = (ruleIdx < kMaxCompiledTrackedRules) ? (1ULL << (ruleIdx & 63U)) : 0ULL;
                if ((ruleToggleBits_[w] & bit) != 0ULL) {
                    ruleToggleBits_[w] &= ~bit;
                    compositePrevActiveBits_[w] &= ~bit;
                    CancelWorkersForRule(ruleIdx, false);
                    PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(ruleIdx), eventTsc, currentTsc,
                                           0xFFU, "Toggle+Cond->OFF");
                    continue;
                }
                ruleToggleBits_[w] |= bit;
                bool skipFirst = false;
                if (EvaluateRuleEntryConditions(*activeSnap_, rule, currentTsc, coordPrngState_, skipFirst)) {
                    compositePrevActiveBits_[w] |= bit;
                    const bool isContinuousHold =
                        rule.hasHoldWhileHeldAction || rule.hasMomentaryLayerAction || rule.hasHeldGamepadAction;
                    TriggerRuleChain(ruleIdx, 0U, isContinuousHold, true, 0xFFU, eventTsc, currentTsc, skipFirst);
                    PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(ruleIdx), eventTsc, currentTsc,
                                           0xFFU, "Toggle+Cond->ON");
                }
                continue;
            }

            bool skipFirst = false;
            if (!EvaluateRuleEntryConditions(*activeSnap_, rule, currentTsc, coordPrngState_, skipFirst)) {
                continue;
            }

            anyRuleMatched = true;

            if (rule.triggerMode == mask::rules::TriggerMode::Toggle) {
                const size_t w = (ruleIdx < kMaxCompiledTrackedRules) ? (ruleIdx >> 6U) : 0U;
                const uint64_t bit = (ruleIdx < kMaxCompiledTrackedRules) ? (1ULL << (ruleIdx & 63U)) : 0ULL;
                if ((ruleToggleBits_[w] & bit) != 0ULL) {
                    ruleToggleBits_[w] &= ~bit;
                    CancelWorkersForRule(ruleIdx, false);
                    PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(ruleIdx), eventTsc, currentTsc,
                                           0xFFU, "Toggle->OFF");
                    continue;
                }
                ruleToggleBits_[w] |= bit;
                TriggerRuleChain(ruleIdx, vk, false, false, 0xFFU, eventTsc, currentTsc, skipFirst);
                PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(ruleIdx), eventTsc, currentTsc,
                                       0xFFU, "Toggle->ON");
                continue;
            }

            const bool isHold = (rule.triggerMode == mask::rules::TriggerMode::Hold) &&
                                !mask::input::InputDispatcher::IsWheelVirtualKey(vk);
            TriggerRuleChain(ruleIdx, vk, isHold, false, 0xFFU, eventTsc, currentTsc, skipFirst);
            PushInspectorTelemetry(activeSnap_, vk, true, static_cast<int32_t>(ruleIdx), eventTsc, currentTsc,
                                   0xFFU, "Rule Matched");
        }

        if (!anyRuleMatched && rawFallbackAllowed) {
            const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
            chordFallbackPressedVkBits_[b >> 6U] |= (1ULL << (b & 63U));
            (void)outputHub_.SetKeyDown(kCoordinatorWorkerId, 1U, vk);
        }
    } else {
        // Clear Hold+ROI armed & composite active bits for rules on this VK
        for (const auto& rule : activeSnap_->rules) {
            if (rule.triggerVk == vk && rule.triggerMode == mask::rules::TriggerMode::Hold) {
                const uint32_t ruleIdx = rule.ruleIndex;
                if (ruleIdx < kMaxCompiledTrackedRules) {
                    const size_t w = ruleIdx >> 6U;
                    const uint64_t bit = 1ULL << (ruleIdx & 63U);
                    holdArmedBits_[w] &= ~bit;
                    compositePrevActiveBits_[w] &= ~bit;
                }
            }
        }

        bool hadActiveOnVk = false;
        for (size_t i = 0U; i < kMaxParallelWorkers; ++i) {
            if (workers_[i].busy.load(std::memory_order_acquire) &&
                workers_[i].assignedTriggerVk.load(std::memory_order_acquire) == vk) {
                hadActiveOnVk = true;
                break;
            }
        }
        CancelWorkersForTriggerVk(vk);

        const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
        const uint64_t fbBit = 1ULL << (b & 63U);
        const bool wasChordFallbackHeld = (chordFallbackPressedVkBits_[b >> 6U] & fbBit) != 0ULL;
        if ((rawFallbackAllowed || wasChordFallbackHeld) && !hadActiveOnVk) {
            chordFallbackPressedVkBits_[b >> 6U] &= ~fbBit;
            (void)outputHub_.SetKeyUp(kCoordinatorWorkerId, 1U, vk);
        }

        // On-release rules (graph "On release" triggers) fire after release handling.
        for (const auto& rule : activeSnap_->rules) {
            if (!rule.enabled || rule.triggerVk != vk ||
                rule.triggerMode != mask::rules::TriggerMode::Release) {
                continue;
            }
            if ((rule.layerGateMask & layerMask) == 0U ||
                !MatchesAppOverride(*activeSnap_, rule, fgExeLower)) {
                continue;
            }
            bool skipFirst = false;
            if (!EvaluateRuleEntryConditions(*activeSnap_, rule, currentTsc, coordPrngState_, skipFirst)) {
                continue;
            }
            TriggerRuleChain(rule.ruleIndex, vk, false, false, 0xFFU, eventTsc, currentTsc, skipFirst);
            PushInspectorTelemetry(activeSnap_, vk, false, static_cast<int32_t>(rule.ruleIndex), eventTsc, currentTsc,
                                   0xFFU, "Release Matched");
        }
    }
}

void ParallelRuleScheduler::EvaluateCompositeAndAlwaysActive(
    uint64_t currentTsc,
    std::string_view fgExeLower
) noexcept {
    if (activeSnap_ == nullptr) {
        return;
    }
    const uint32_t layerMask = layerStackMask_.load(std::memory_order_acquire);
    const size_t limit = (std::min)(activeSnap_->rules.size(), kMaxCompiledTrackedRules);

    for (size_t i = 0U; i < limit; ++i) {
        const auto& r = activeSnap_->rules[i];
        if (!r.enabled) {
            continue;
        }
        const bool isAlwaysActive  = (r.triggerMode == mask::rules::TriggerMode::AlwaysActive);
        const bool isHoldDynamic   = (r.triggerMode == mask::rules::TriggerMode::Hold) &&
                                     RuleHasDynamicConditions(*activeSnap_, r);
        const bool isToggleDynamic = (r.triggerMode == mask::rules::TriggerMode::Toggle) &&
                                     RuleHasDynamicConditions(*activeSnap_, r);
        if (!isAlwaysActive && !isHoldDynamic && !isToggleDynamic) {
            continue;
        }

        const size_t w     = i >> 6U;
        const uint64_t bit = 1ULL << (i & 63U);
        const bool prevActive = (compositePrevActiveBits_[w] & bit) != 0ULL;

        if (isHoldDynamic && r.triggerVk != 0U && IsPhysicallyHeld(r.triggerVk) && !TriggersSuppressed()) {
            holdArmedBits_[w] |= bit;
        }

        const bool holdArmed = isHoldDynamic && ((holdArmedBits_[w] & bit) != 0ULL) &&
                               (r.triggerVk != 0U) && IsPhysicallyHeld(r.triggerVk);

        if (isHoldDynamic && ((holdArmedBits_[w] & bit) != 0ULL) && !holdArmed) {
            holdArmedBits_[w] &= ~bit;
        }

        const bool toggleArmed = isToggleDynamic && ((ruleToggleBits_[w] & bit) != 0ULL);

        if (ruleCooldownExpireTsc_[i] > 0ULL && currentTsc >= ruleCooldownExpireTsc_[i]) {
            ruleCooldownExpireTsc_[i] = 0ULL;
        }

        const bool layerOk = (r.layerGateMask & layerMask) != 0U;
        const bool appOk   = MatchesAppOverride(*activeSnap_, r, fgExeLower);
        bool skipFirst = false;
        const bool condNow = !TriggersSuppressed() && (isAlwaysActive || holdArmed || toggleArmed) &&
                             layerOk &&
                             appOk &&
                             EvaluateRuleEntryConditions(*activeSnap_, r, currentTsc, coordPrngState_, skipFirst);

        const bool isContinuousHold =
            r.hasHoldWhileHeldAction || r.hasMomentaryLayerAction || r.hasHeldGamepadAction;
        const uint16_t effTriggerVk = isHoldDynamic ? r.triggerVk : 0U;
        const bool effByAlways      = isAlwaysActive || isToggleDynamic;

        if (condNow) {
            compositePrevActiveBits_[w] |= bit;
            if (!prevActive) {
                // Rising edge false -> true: fire once
                TriggerRuleChain(
                    r.ruleIndex,
                    effTriggerVk,
                    isContinuousHold || (isHoldDynamic && r.releaseToAbort),
                    effByAlways,
                    0xFFU,
                    currentTsc,
                    currentTsc,
                    skipFirst);
                PushInspectorTelemetry(activeSnap_, effTriggerVk, true,
                                       static_cast<int32_t>(r.ruleIndex), currentTsc, currentTsc,
                                       0xFFU,
                                       isAlwaysActive ? "AlwaysActive Rising"
                                                      : (isToggleDynamic ? "Toggle+Cond Rising" : "Hold+Cond Rising"));
            } else {
                // Held-true completion: re-arm/fire cleanly when no worker is running & cooldown ready
                if (r.isAtomicSingleTap && outputHub_.PendingEdges(r.atomicTapVk, r.atomicTapSend) >= mask::hid::kHubPacedBacklog) continue;
                const bool atomicReleasePending =
                    r.isAtomicSingleTap && HasActiveAuxTimedReleaseForVk(r.atomicTapVk);
                if (!isContinuousHold &&
                    !atomicReleasePending &&
                    CountActiveWorkersForRule(r.ruleIndex) == 0U &&
                    currentTsc >= ruleCooldownExpireTsc_[i] &&
                    r.concurrency != mask::rules::ConcurrencyPolicy::Ignore) {
                    TriggerRuleChain(
                        r.ruleIndex,
                        effTriggerVk,
                        isHoldDynamic && r.releaseToAbort,
                        effByAlways,
                        0xFFU,
                        currentTsc,
                        currentTsc,
                        skipFirst);
                }
            }
        } else if (prevActive) {
            // Falling edge true -> false: cancel continuous-hold or releaseToAbort workers
            compositePrevActiveBits_[w] &= ~bit;
            if (isContinuousHold || r.releaseToAbort) {
                CancelWorkersForRule(r.ruleIndex, true);
            }
        }
    }
}

void ParallelRuleScheduler::WaitForWorkersOfRule(uint32_t ruleIndex) const noexcept {
    const uint64_t waitLimit = mask::timing::TimingEngine::ReadTsc() + timingEngine_.NanosecondsToTsc(2'000'000ULL);
    while (CountActiveWorkersForRule(ruleIndex) > 0U && mask::timing::TimingEngine::ReadTsc() < waitLimit) {
        _mm_pause();
    }
}

// Every worker of the rule has been told to stop. Only the thread that launches workers may ask.
bool ParallelRuleScheduler::OnlyCancelledWorkersForRule(uint32_t ruleIndex) const noexcept {
    for (const auto& w : workers_) {
        if (w.busy.load(std::memory_order_acquire) &&
            w.assignedRuleIndex.load(std::memory_order_acquire) == ruleIndex &&
            w.cancelGen.load(std::memory_order_acquire) == w.jobExpectedCancelGen) return false;
    }
    return true;
}

void ParallelRuleScheduler::TriggerRuleChain(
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

    if (rule.cooldownNs > 0ULL && ruleIndex < kMaxCompiledTrackedRules) {
        if (currentTsc < ruleCooldownExpireTsc_[ruleIndex]) {
            return;
        }
    }

    uint32_t activeCount = CountActiveWorkersForRule(ruleIndex);
    if (activeCount > 0U && OnlyCancelledWorkersForRule(ruleIndex)) {
        // The last run is over and its worker just has not woken to notice. That must not cost this press.
        WaitForWorkersOfRule(ruleIndex);
        activeCount = CountActiveWorkersForRule(ruleIndex);
    }
    if (rule.isAtomicSingleTap && !skipFirstAction && activeCount == 0U) {
        if (rule.cooldownNs > 0ULL && ruleIndex < kMaxCompiledTrackedRules) {
            ruleCooldownExpireTsc_[ruleIndex] = currentTsc + timingEngine_.NanosecondsToTsc(rule.cooldownNs);
        }
        if (rule.telemetrySlot != mask::core::kNoTelemetrySlot) {
            NoteGraphTriggerFired(*activeSnap_, rule, currentTsc, true);
        }
        if (!rule.atomicTapDownNs && !mask::core::kMinimumPulseFloorNs &&
            !mask::input::InputDispatcher::IsWheelVirtualKey(rule.atomicTapVk) &&
            !HasActiveAuxTimedReleaseForVk(rule.atomicTapVk)) {
            (void)outputHub_.TapInstant(kCoordinatorWorkerId, static_cast<uint8_t>(rule.priority),
                                        rule.atomicTapVk, static_cast<int32_t>(ruleIndex), rule.atomicTapSend);
            return;
        }
        (void)outputHub_.SetKeyDown(
            kCoordinatorWorkerId,
            static_cast<uint8_t>(rule.priority),
            rule.atomicTapVk,
            static_cast<int32_t>(ruleIndex),
            0ULL,
            rule.atomicTapSend);
        if (!mask::input::InputDispatcher::IsWheelVirtualKey(rule.atomicTapVk)) {
            const uint64_t downNsEff = (rule.atomicTapDownNs > 0ULL)
                ? rule.atomicTapDownNs
                : mask::core::kMinimumPulseFloorNs;
            const uint64_t downTsc = timingEngine_.NanosecondsToTsc(downNsEff);
            ScheduleAuxTimedRelease(
                rule.atomicTapVk,
                currentTsc + downTsc,
                static_cast<uint8_t>(rule.priority));
        }
        return;
    }

    if (activeCount > 0U) {
        switch (rule.concurrency) {
            case mask::rules::ConcurrencyPolicy::Ignore:
                return;

            case mask::rules::ConcurrencyPolicy::Restart:
                CancelWorkersForRule(ruleIndex, false);
                WaitForWorkersOfRule(ruleIndex);
                break;

            case mask::rules::ConcurrencyPolicy::Queue:
                if (ruleIndex >= kMaxCompiledTrackedRules) return;
                // A worker that is finishing drops its claim on the rule and then looks here; this queues and then
                // looks for the claim. With both in one global order at least one sees the other, and the
                // exchange lets only one of them take the run.
                rulePendingQueue_[ruleIndex].store(true, std::memory_order_seq_cst);
                if (CountActiveWorkersForRule(ruleIndex) != 0U ||
                    !rulePendingQueue_[ruleIndex].exchange(false, std::memory_order_acq_rel)) return;
                break;

            case mask::rules::ConcurrencyPolicy::Cancel:
                CancelWorkersForRule(ruleIndex, false);
                if (ruleIndex < kMaxCompiledTrackedRules) {
                    rulePendingQueue_[ruleIndex].store(false, std::memory_order_release);
                }
                return;

            case mask::rules::ConcurrencyPolicy::Parallel:
                if (activeCount >= rule.maxParallelInstances) {
                    return;
                }
                break;
        }
    }

    if (rule.cooldownNs > 0ULL && ruleIndex < kMaxCompiledTrackedRules) {
        ruleCooldownExpireTsc_[ruleIndex] = currentTsc + timingEngine_.NanosecondsToTsc(rule.cooldownNs);
    }

    LaunchOnFreeWorker(
        ruleIndex,
        triggerVk,
        triggeredByHold,
        triggeredByAlwaysActive,
        chordIndex,
        currentTsc,
        skipFirstAction);
}

void ParallelRuleScheduler::NoteGraphTriggerFired(
    const CompiledRuleSnapshot& snap,
    const CompiledRule& rule,
    uint64_t tsc,
    bool stampFirstAction
) noexcept {
    auto& t = sharedState_.graphTelemetry;
    t.Stamp(rule.telemetrySlot, tsc);
    t.triggerActivations.fetch_add(1ULL, std::memory_order_relaxed);
    // The coordinator's atomic single-tap path runs the first action without a worker.
    if (stampFirstAction && rule.actionCount > 0U && rule.firstActionIdx < snap.actions.size()) {
        t.Stamp(snap.actions[rule.firstActionIdx].telemetrySlot, tsc);
    }
}

bool ParallelRuleScheduler::IsInstantTap(const CompiledAction& a) noexcept {
    return a.vkCode != 0U && a.vkCode < 256U && a.downNs == 0U && a.upNs == 0U &&
           !mask::input::InputDispatcher::IsWheelVirtualKey(a.vkCode);
}

// Most flows open with a press. Sending it before the worker wakes takes a whole thread wake-up off the
// reaction. It belongs to the worker, which does the timing and the release from there on. False = not sent,
// and the worker does the step as usual.
bool ParallelRuleScheduler::SendFirstPress(const CompiledRule& rule, uint32_t actionIndex, uint8_t workerId) noexcept {
    if (rule.exclusiveMouseLock || actionIndex >= rule.firstActionIdx + rule.actionCount) return false;
    const auto& act = ownedSnapshot_->actions[actionIndex];
    if (act.kind != mask::rules::ActionNodeKind::KeyAction || act.vkCode == 0U) return false;
    const auto mode = static_cast<mask::rules::KeyActionMode>(act.subMode);
    if (mode != mask::rules::KeyActionMode::Tap && mode != mask::rules::KeyActionMode::HoldWhileHeld) return false;
    if (outputHub_.PendingEdges(act.vkCode, act.send) + 2ULL > mask::hid::kHubPacedBacklog) return false;
    // A key press needs room in both keyboard lanes and would wait for it. The engine serves every rule: leave
    // that wait to the worker.
    if (!mask::input::InputDispatcher::IsMouseVirtualKey(act.vkCode) && !outputHub_.HasSlack()) return false;
    const auto tier = static_cast<uint8_t>(rule.priority);
    const auto ruleIdx = static_cast<int32_t>(rule.ruleIndex);
    return (mode == mask::rules::KeyActionMode::Tap && IsInstantTap(act)
        ? outputHub_.TryTapInstant(workerId, tier, act.vkCode, ruleIdx, act.send)
        : outputHub_.TryKeyDown(workerId, tier, act.vkCode, ruleIdx, 0ULL, act.send)) == mask::hid::HubSubmit::Ok;
}

void ParallelRuleScheduler::LaunchOnFreeWorker(
    uint32_t ruleIndex,
    uint16_t triggerVk,
    bool triggeredByHold,
    bool triggeredByAlwaysActive,
    uint8_t chordIndex,
    uint64_t launchTsc,
    bool skipFirstAction
) noexcept {
    if (!started_.load(std::memory_order_acquire)) {
        Start();
    }
    if (ownedSnapshot_ == nullptr || ruleIndex >= ownedSnapshot_->rules.size()) {
        return;
    }

    size_t freeIdx = kMaxParallelWorkers;
    for (size_t i = 0U; i < kMaxParallelWorkers; ++i) {
        if (!workers_[i].busy.load(std::memory_order_acquire)) {
            freeIdx = i;
            break;
        }
    }
    if (freeIdx >= kMaxParallelWorkers) {
        return;
    }

    const auto& rule = ownedSnapshot_->rules[ruleIndex];
    if (rule.telemetrySlot != mask::core::kNoTelemetrySlot) {
        NoteGraphTriggerFired(*ownedSnapshot_, rule, launchTsc, false);
    }
    if (rule.feedback == mask::rules::FeedbackMode::AudioTick) {
        EmitBridgeCommand(*ownedSnapshot_, RuntimeBridgeKind::FeedbackAudio, rule, CompiledAction{}, kInvalidIndex);
    } else if (rule.feedback == mask::rules::FeedbackMode::Toast) {
        EmitBridgeCommand(*ownedSnapshot_, RuntimeBridgeKind::FeedbackToast, rule, CompiledAction{}, kInvalidIndex);
    }

    auto& w = workers_[freeIdx];
    w.busy.store(true, std::memory_order_release);
    w.assignedRuleIndex.store(ruleIndex, std::memory_order_release);
    w.assignedSourceRuleIndex.store(rule.sourceRuleIndex, std::memory_order_release);
    w.assignedTriggerVk.store(triggerVk, std::memory_order_release);
    w.assignedChordIndex.store(chordIndex, std::memory_order_release);
    w.assignedTriggeredByHold.store(triggeredByHold, std::memory_order_release);
    w.assignedTriggeredByAlwaysActive.store(triggeredByAlwaysActive, std::memory_order_release);

    w.jobSnapshot                 = ownedSnapshot_;
    w.jobLaunchTsc                = launchTsc;
    w.jobRuleIndex                = ruleIndex;
    w.jobExpectedCancelGen        = w.cancelGen.load(std::memory_order_acquire);
    w.jobTriggerVk                = triggerVk;
    w.jobChordIndex               = chordIndex;
    w.jobPriorityTier             = static_cast<uint8_t>(rule.priority);
    w.jobTriggeredByHold          = triggeredByHold;
    w.jobTriggeredByAlwaysActive = triggeredByAlwaysActive;
    w.jobSkipFirstAction          = skipFirstAction;
    w.jobFirstPressTsc            = SendFirstPress(
        rule, rule.firstActionIdx + (skipFirstAction ? 1U : 0U), static_cast<uint8_t>(freeIdx))
        ? mask::timing::TimingEngine::ReadTsc() : 0ULL;
    mask::core::AtHandoff(mask::core::HandoffPoint::FirstPressSent);

    w.commandGen.fetch_add(1U, std::memory_order_acq_rel);
    if (w.wakeEvent != nullptr) {
        (void)SetEvent(w.wakeEvent);
    }
}

} // namespace mask::runtime
