// MacroRuntime compiled-snapshot binding and state (layers, vars, cooldowns, conditions) plus
// compiled input routing: one-shot layers, SOCD, chords, tap-hold / multi-tap and standard rules.

#include "macro_runtime_internal.hpp"

namespace mask::runtime {

// =====================================================================================
//  Schema v3 Snapshot Binding & Compiled State Management
// =====================================================================================

void MacroRuntime::SetSnapshotHolder(CompiledSnapshotHolder* holder) noexcept {
    snapshotHolder_ = holder;
    SyncSnapshotAtTickBoundary();
}

void MacroRuntime::SetCompiledSnapshot(std::shared_ptr<const CompiledRuleSnapshot> snapshot) noexcept {
    ownedSnapshot_ = std::move(snapshot);
    activeSnap_    = ownedSnapshot_.get();
    const uint64_t newGen = (activeSnap_ != nullptr) ? activeSnap_->generation : 0ULL;
    if (newGen != cachedSnapshotGen_) {
        cachedSnapshotGen_ = newGen;
        ResetCompiledRuntimeState(true);
    }
}

void MacroRuntime::SyncSnapshotAtTickBoundary() noexcept {
    if (snapshotHolder_ == nullptr) {
        return;
    }
    const uint64_t pubGen = snapshotHolder_->PublishedGeneration();
    if (pubGen != cachedSnapshotGen_) {
        ownedSnapshot_     = snapshotHolder_->AcquireSnapshot();
        activeSnap_        = ownedSnapshot_.get();
        cachedSnapshotGen_ = pubGen;
        ResetCompiledRuntimeState(true);
    }
}

void MacroRuntime::SetScreenRoiMatched(uint32_t roiIndex, bool matched) noexcept {
    if (roiIndex < kMaxScreenRoiSensors) {
        const size_t w = roiIndex >> 6U;
        const uint64_t bit = 1ULL << (roiIndex & 63U);
        if (matched) {
            localScreenRoiBits_[w] |= bit;
        } else {
            localScreenRoiBits_[w] &= ~bit;
        }
    }
    if (snapshotHolder_ != nullptr && activeSnap_ != nullptr) {
        snapshotHolder_->SetScreenRoiMatched(activeSnap_->generation, roiIndex, matched);
    }
}

void MacroRuntime::SetMonitorRects(const MonitorBounds* monitors, size_t count) noexcept {
    if (monitors == nullptr || count == 0U) {
        return;
    }
    const size_t n = (std::min<size_t>)(count, monitors_.size());
    for (size_t i = 0U; i < n; ++i) {
        monitors_[i] = monitors[i];
    }
    monitorCount_ = n;
}

void MacroRuntime::SetBridgeCallback(RuntimeBridgeCallback cb) noexcept {
    bridgeCallback_.store(cb, std::memory_order_release);
}

bool MacroRuntime::PopBridgeCommand(RuntimeBridgeCommand& outCmd) noexcept {
    return bridgeQueue_.try_pop(outCmd);
}

uint8_t MacroRuntime::GetHighestActiveLayer() const noexcept {
    unsigned long highest = 0;
    if (layerStackMask_ != 0U && _BitScanReverse(&highest, layerStackMask_)) {
        return static_cast<uint8_t>(highest);
    }
    return 0U;
}

int64_t MacroRuntime::GetVarValue(uint16_t slot) const noexcept {
    return (slot < kMaxVarSlots) ? vars_[slot] : 0LL;
}

bool MacroRuntime::IsCooldownReady(uint16_t slot, uint64_t currentTsc) const noexcept {
    return (slot >= kMaxCooldownSlots) || (currentTsc >= cooldownExpireTsc_[slot]);
}

uint32_t MacroRuntime::GetActiveChainCount() const noexcept {
    return PopCount64(static_cast<uint64_t>(activeChainMask_));
}

uint64_t MacroRuntime::GetNextCompiledDeadlineTsc() const noexcept {
    uint64_t earliest = (std::numeric_limits<uint64_t>::max)();
    uint32_t cmask = activeChainMask_;
    while (cmask != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, cmask);
        cmask &= (cmask - 1U);
        const uint64_t d = chainPool_[idx].nextDeadlineTsc;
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
    return earliest;
}

void MacroRuntime::ResetCompiledRuntimeState(bool preserveVarsAndToggles) noexcept {
    AbortCompiledChainsAndPrimitives();
    ruleCooldownExpireTsc_.fill(0ULL);
    rulePendingQueueCount_.fill(0U);
    alwaysActivePrevCondBits_.fill(0ULL);
    localScreenRoiBits_.fill(0ULL);
    audioPersistenceStartTsc_.fill(0ULL);
    if (!preserveVarsAndToggles) {
        vars_.fill(0LL);
        cooldownExpireTsc_.fill(0ULL);
        ruleToggleBits_.fill(0ULL);
        setLayerMask_     = 1U;
        toggleLayerMask_  = 0U;
        RecomputeLayerStackMask();
    }
}

void MacroRuntime::RecomputeLayerStackMask() noexcept {
    layerStackMask_ = 1U | setLayerMask_ | toggleLayerMask_ | momentaryLayerMask_ | oneShotLayerMask_;
    sharedState_.activeLayerMask.store(layerStackMask_, std::memory_order_release);
    sharedState_.activeRemapLayer.store(GetHighestActiveLayer(), std::memory_order_release);
}

void MacroRuntime::AcquireMomentaryLayer(ChainInstance& inst, uint8_t layer) noexcept {
    if (layer >= mask::core::kMaxLayers) {
        return;
    }
    const uint32_t bit = 1U << layer;
    if ((inst.heldMomentaryLayerMask & bit) == 0U) {
        inst.heldMomentaryLayerMask |= bit;
        if (momentaryHoldCounts_[layer] < 255U) {
            ++momentaryHoldCounts_[layer];
        }
        momentaryLayerMask_ |= bit;
        RecomputeLayerStackMask();
    }
}

void MacroRuntime::ReleaseInstanceResources(ChainInstance& inst) noexcept {
    if (inst.activePulseVk != 0U) {
        dispatcher_.DispatchKeyTransition(inst.activePulseVk, false);
        inst.activePulseVk = 0U;
    }
    for (size_t w = 0U; w < 4U; ++w) {
        uint64_t bits = inst.heldVkBits[w];
        while (bits != 0ULL) {
            const uint32_t bitIdx = static_cast<uint32_t>(NextSetBitIndex(bits));
            bits &= (bits - 1ULL);
            const uint16_t vk = static_cast<uint16_t>((w << 6U) | bitIdx);
            if (vk != 0U) {
                dispatcher_.DispatchKeyTransition(vk, false);
            }
        }
        inst.heldVkBits[w] = 0ULL;
    }
    if (inst.heldMomentaryLayerMask != 0U) {
        uint32_t mm = inst.heldMomentaryLayerMask;
        while (mm != 0U) {
            unsigned long layer = 0;
            _BitScanForward(&layer, mm);
            mm &= (mm - 1U);
            if (momentaryHoldCounts_[layer] > 0U) {
                --momentaryHoldCounts_[layer];
                if (momentaryHoldCounts_[layer] == 0U) {
                    momentaryLayerMask_ &= ~(1U << layer);
                }
            }
        }
        inst.heldMomentaryLayerMask = 0U;
        RecomputeLayerStackMask();
    }
    if (inst.heldGamepadButtons != 0U || inst.heldGamepadTargetsMask != 0U) {
        gpButtons_ &= static_cast<uint16_t>(~inst.heldGamepadButtons);
        if (inst.heldGamepadTargetsMask & (1U << 1)) gpLx_ = 0;
        if (inst.heldGamepadTargetsMask & (1U << 2)) gpLy_ = 0;
        if (inst.heldGamepadTargetsMask & (1U << 3)) gpRx_ = 0;
        if (inst.heldGamepadTargetsMask & (1U << 4)) gpRy_ = 0;
        if (inst.heldGamepadTargetsMask & (1U << 5)) gpLt_ = 0;
        if (inst.heldGamepadTargetsMask & (1U << 6)) gpRt_ = 0;
        inst.heldGamepadButtons     = 0U;
        inst.heldGamepadTargetsMask = 0U;
        PushGamepadReport(sharedState_.simulateOnly.load(std::memory_order_relaxed));
    }
}

void MacroRuntime::StopAndReleaseChainInstance(size_t idx) noexcept {
    if (idx >= kMaxConcurrentChains) {
        return;
    }
    auto& inst = chainPool_[idx];
    if (!inst.active) {
        return;
    }
    ReleaseInstanceResources(inst);
    inst.active          = false;
    inst.phase           = ChainPhase::Idle;
    inst.nextDeadlineTsc = kNoDeadline;
    inst.loopDepth       = 0U;
    activeChainMask_ &= ~(1U << idx);
}

void MacroRuntime::AbortCompiledChainsAndPrimitives() noexcept {
    uint32_t cmask = activeChainMask_;
    while (cmask != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, cmask);
        cmask &= (cmask - 1U);
        StopAndReleaseChainInstance(idx);
    }
    for (size_t i = 0U; i < kMaxTrackedSocdPairs; ++i) {
        ReleaseCompiledSocdPair(i);
    }
    tapDanceStates_.fill(TapDanceKeyState{});
    chordStates_.fill(ChordRuntimeState{});
    bufferedChordKeys_.fill(BufferedChordKey{});
    for (size_t w = 0U; w < 4U; ++w) {
        uint64_t bits = chordFallbackPressedVkBits_[w];
        while (bits != 0ULL) {
            const uint32_t bitIdx = static_cast<uint32_t>(NextSetBitIndex(bits));
            bits &= (bits - 1ULL);
            const uint16_t vk = static_cast<uint16_t>((w << 6U) | bitIdx);
            if (vk != 0U) {
                dispatcher_.DispatchKeyTransition(vk, false);
            }
        }
        chordFallbackPressedVkBits_[w] = 0ULL;
    }
    gamepadTimedReleases_.fill(GamepadTimedRelease{});
    rulePendingQueueCount_.fill(0U);
    momentaryHoldCounts_.fill(0U);
    momentaryLayerMask_     = 0U;
    oneShotLayerMask_       = 0U;
    oneShotArmedOnThisDown_ = false;
    oneShotTriggerVk_       = 0U;
    RecomputeLayerStackMask();

    if (gpButtons_ != 0U || gpLt_ != 0U || gpRt_ != 0U ||
        gpLx_ != 0 || gpLy_ != 0 || gpRx_ != 0 || gpRy_ != 0) {
        gpButtons_ = 0U;
        gpLt_ = 0U;
        gpRt_ = 0U;
        gpLx_ = 0;
        gpLy_ = 0;
        gpRx_ = 0;
        gpRy_ = 0;
        PushGamepadReport(sharedState_.simulateOnly.load(std::memory_order_relaxed));
    }
}

bool MacroRuntime::IsLocalScreenRoiMatched(uint32_t roiIndex) const noexcept {
    if (roiIndex >= kMaxScreenRoiSensors) {
        return false;
    }
    return ((localScreenRoiBits_[roiIndex >> 6U] >> (roiIndex & 63U)) & 1ULL) != 0ULL;
}

bool MacroRuntime::EvaluateCompiledCondition(uint32_t condIdx, uint64_t currentTsc) noexcept {
    if (activeSnap_ == nullptr || condIdx >= activeSnap_->conditions.size()) {
        return false;
    }
    const auto& c = activeSnap_->conditions[condIdx];
    bool raw = false;

    switch (c.kind) {
        case mask::rules::ConditionKind::ScreenRoi: {
            if (snapshotHolder_ != nullptr &&
                snapshotHolder_->IsScreenRoiMatched(activeSnap_->generation, c.screenRoiIndex)) {
                raw = true;
            } else {
                raw = IsLocalScreenRoiMatched(c.screenRoiIndex);
            }
            break;
        }

        case mask::rules::ConditionKind::AudioPeak: {
            const size_t band = (static_cast<size_t>(c.audioBand) < 4U)
                ? static_cast<size_t>(c.audioBand) : 0U;
            const int32_t peakDbX100 = sharedState_.audioPeakDbX100[band].load(std::memory_order_acquire);
            const int32_t threshX100 = static_cast<int32_t>(std::llround(static_cast<double>(c.audioThresholdDb) * 100.0));
            const bool above = (peakDbX100 >= threshX100);
            if (c.audioPersistenceMs == 0U || c.audioSensorSlot >= kMaxAudioSensors) {
                raw = above;
            } else if (!above) {
                audioPersistenceStartTsc_[c.audioSensorSlot] = 0ULL;
                raw = false;
            } else {
                uint64_t& startTsc = audioPersistenceStartTsc_[c.audioSensorSlot];
                if (startTsc == 0ULL) {
                    startTsc = currentTsc;
                }
                const uint64_t reqTsc = timingEngine_.NanosecondsToTsc(
                    static_cast<uint64_t>(c.audioPersistenceMs) * 1'000'000ULL);
                raw = (currentTsc >= startTsc) && ((currentTsc - startTsc) >= reqTsc);
            }
            break;
        }

        case mask::rules::ConditionKind::StateCheck: {
            switch (c.stateKind) {
                case mask::rules::StateCheckKind::KeyHeld:
                    raw = IsPhysicallyHeld(c.vkCode);
                    break;
                case mask::rules::StateCheckKind::LayerIs:
                    raw = (c.layerId < mask::core::kMaxLayers) &&
                          ((layerStackMask_ & (1U << c.layerId)) != 0U);
                    break;
                case mask::rules::StateCheckKind::VarCompare: {
                    const int64_t curVal = c.isBuiltinUnlocked
                        ? (sharedState_.remapUnlocked.load(std::memory_order_acquire) ? 1LL : 0LL)
                        : ((c.varSlot < kMaxVarSlots) ? vars_[c.varSlot] : 0LL);
                    raw = c.compareValIsExactInt
                        ? EvalCompareInt64(curVal, c.compareOp, c.compareValInt)
                        : EvalCompareDouble(static_cast<double>(curVal), c.compareOp, c.compareVal);
                    break;
                }
                case mask::rules::StateCheckKind::CooldownReady:
                    raw = (c.cooldownSlot >= kMaxCooldownSlots) ||
                          (currentTsc >= cooldownExpireTsc_[c.cooldownSlot]);
                    break;
                case mask::rules::StateCheckKind::RandomChance: {
                    uint64_t roll = 0ULL;
                    (void)_umul128(NextRandomU64(), 100ULL, &roll);
                    raw = (static_cast<double>(roll) < c.compareVal);
                    break;
                }
            }
            break;
        }
    }

    return c.invert ? !raw : raw;
}

bool MacroRuntime::EvaluateRuleEntryConditions(
    const CompiledRule& rule,
    uint64_t currentTsc,
    bool& outSkipFirstAction
) noexcept {
    outSkipFirstAction = false;
    if (rule.conditionCount == 0U || activeSnap_ == nullptr) {
        return true;
    }

    const bool isAnd = (rule.conditionOp == mask::rules::ConditionGroupOp::And);
    bool anyPassed = false;
    bool allPassed = true;
    bool hasBlockFail = false;
    bool hasSkipNextFail = false;

    for (uint32_t i = 0U; i < rule.conditionCount; ++i) {
        const uint32_t cIdx = rule.firstConditionIdx + i;
        if (cIdx >= activeSnap_->conditions.size()) {
            continue;
        }
        const bool pass = EvaluateCompiledCondition(cIdx, currentTsc);
        if (pass) {
            anyPassed = true;
        } else {
            allPassed = false;
            if (activeSnap_->conditions[cIdx].onFail == mask::rules::ConditionFailPolicy::SkipNextNode) {
                hasSkipNextFail = true;
            } else {
                hasBlockFail = true;
            }
        }
    }

    if (isAnd) {
        if (allPassed) {
            return true;
        }
        if (!hasBlockFail && hasSkipNextFail && rule.actionCount > 1U) {
            outSkipFirstAction = true;
            return true;
        }
        return false;
    }

    if (anyPassed) {
        return true;
    }
    if (!hasBlockFail && hasSkipNextFail && rule.actionCount > 1U) {
        outSkipFirstAction = true;
        return true;
    }
    return false;
}

// =====================================================================================
//  Compiled Input Routing: OSL -> SOCD -> Chord -> Tap-Hold/Multi-Tap -> Standard
// =====================================================================================

void MacroRuntime::HandleCompiledInputEvent(const mask::core::InputTriggerEvent& ev, uint64_t currentTsc) noexcept {
    if (activeSnap_ == nullptr || ev.vkCode == 0U) {
        return;
    }
    const uint64_t eventTsc = (ev.timestampTsc != 0ULL && ev.timestampTsc <= currentTsc)
        ? ev.timestampTsc
        : currentTsc;

    const uint32_t preEventOneShot = oneShotLayerMask_;
    oneShotArmedOnThisDown_ = false;

    // 1. SOCD Cleaning
    const bool consumedBySocd = HandleCompiledSocdTransition(ev.vkCode, ev.isDown);

    // 2. Chords / Combos
    if (!consumedBySocd) {
        if (!HandleCompiledChordTransition(ev.vkCode, ev.isDown, eventTsc, currentTsc)) {
            ProcessKeyAfterChordCheck(ev.vkCode, ev.isDown, eventTsc, currentTsc, false);
        }
    }

    // 3. Consume armed One-Shot Layer after the next key press is evaluated
    if (ev.isDown && preEventOneShot != 0U && !oneShotArmedOnThisDown_ && ev.vkCode != oneShotTriggerVk_) {
        oneShotLayerMask_ &= ~preEventOneShot;
        oneShotTriggerVk_ = 0U;
        RecomputeLayerStackMask();
    }
}

void MacroRuntime::EvaluateCompiledRuntime(uint64_t currentTsc) noexcept {
    if (activeSnap_ == nullptr) {
        return;
    }
    ExpirePendingChordKeys(currentTsc);
    ExpireTapDanceStates(currentTsc);
    SyncCompiledSocdStates();
    EvaluateAlwaysActiveRules(currentTsc);
    SyncCompiledHoldChains(currentTsc);

    uint32_t cmask = activeChainMask_;
    while (cmask != 0U) {
        unsigned long idx = 0;
        _BitScanForward(&idx, cmask);
        cmask &= (cmask - 1U);
        auto& inst = chainPool_[idx];
        if (inst.active && inst.nextDeadlineTsc != kNoDeadline && currentTsc >= inst.nextDeadlineTsc) {
            AdvanceChainInstance(idx, currentTsc);
        }
    }
}

bool MacroRuntime::HandleCompiledSocdTransition(uint16_t vk, bool isDown) noexcept {
    if (activeSnap_ == nullptr || activeSnap_->socdPairs.empty()) {
        return false;
    }
    bool anyMatched = false;
    const size_t limit = (std::min)(activeSnap_->socdPairs.size(), kMaxTrackedSocdPairs);
    for (size_t i = 0U; i < limit; ++i) {
        const auto& sp = activeSnap_->socdPairs[i];
        if ((sp.layerGateMask & layerStackMask_) == 0U) {
            continue;
        }
        if (vk != sp.primaryVk && vk != sp.opposingVk) {
            continue;
        }
        anyMatched = true;
        auto& st = socdStates_[i];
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
            dispatcher_.DispatchSeamlessSwap(st.assertedVk, desiredVk);
            st.assertedVk = desiredVk;
            PushInspectorTelemetry(vk, isDown, static_cast<int32_t>(sp.ruleIndex), 0ULL,
                                   timingEngine_.ReadTsc(),
                                   static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                   "SOCD Output");
        }
    }
    return anyMatched;
}

void MacroRuntime::SyncCompiledSocdStates() noexcept {
    if (activeSnap_ == nullptr) {
        return;
    }
    const size_t limit = (std::min)(activeSnap_->socdPairs.size(), kMaxTrackedSocdPairs);
    for (size_t i = 0U; i < limit; ++i) {
        const auto& sp = activeSnap_->socdPairs[i];
        auto& st = socdStates_[i];
        if (st.assertedVk != 0U && (sp.layerGateMask & layerStackMask_) == 0U) {
            ReleaseCompiledSocdPair(i);
        }
    }
}

void MacroRuntime::ReleaseCompiledSocdPair(size_t idx) noexcept {
    if (idx >= kMaxTrackedSocdPairs) {
        return;
    }
    auto& st = socdStates_[idx];
    if (st.assertedVk != 0U) {
        dispatcher_.DispatchKeyTransition(st.assertedVk, false);
        st.assertedVk = 0U;
    }
    st.lastPressedVk  = 0U;
    st.firstPressedVk = 0U;
}

bool MacroRuntime::HandleCompiledChordTransition(
    uint16_t vk,
    bool isDown,
    uint64_t eventTsc,
    uint64_t currentTsc
) noexcept {
    if (activeSnap_ == nullptr || activeSnap_->chords.empty()) {
        return false;
    }

    const size_t chordLimit = (std::min)(activeSnap_->chords.size(), kMaxTrackedChords);
    bool belongsToAnyActiveLayerChord = false;
    bool anyChordSuppresses = false;
    bool wasAnyChordActive = false;

    for (size_t ci = 0U; ci < chordLimit; ++ci) {
        const auto& ch = activeSnap_->chords[ci];
        if ((ch.layerGateMask & layerStackMask_) == 0U) {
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
        const uint32_t keyBit  = 1U << static_cast<uint32_t>(keyPos);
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
                    // Previous window expired; restart from this key
                    cs.heldBitMask       = keyBit;
                    cs.windowStartTsc    = eventTsc;
                    cs.windowDeadlineTsc = eventTsc + timingEngine_.NanosecondsToTsc(
                        static_cast<uint64_t>(ch.chordWindowMs) * 1'000'000ULL);
                } else {
                    cs.heldBitMask |= keyBit;
                }
            }

            if (cs.pending && (cs.heldBitMask & fullMask) == fullMask && eventTsc <= cs.windowDeadlineTsc) {
                // Chord matched! Suppress any buffered individual keys of this chord.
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

                const auto* rule = activeSnap_->GetRule(ch.ruleIndex);
                const bool isHold = (rule != nullptr) &&
                    (rule->hasHoldWhileHeldAction || rule->hasMomentaryLayerAction || rule->releaseToAbort);
                TriggerRuleChain(ch.ruleIndex, vk, isHold, false, static_cast<uint8_t>(ci), eventTsc, currentTsc);
                PushInspectorTelemetry(vk, true, static_cast<int32_t>(ch.ruleIndex), eventTsc, currentTsc,
                                       static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                       "Chord Fired");
                return true;
            }
        } else {
            cs.heldBitMask &= ~keyBit;
            if (cs.active) {
                // Release held chord chain if any chord key releases
                uint32_t cmask = activeChainMask_;
                while (cmask != 0U) {
                    unsigned long idx = 0;
                    _BitScanForward(&idx, cmask);
                    cmask &= (cmask - 1U);
                    if (chainPool_[idx].active &&
                        chainPool_[idx].chordIndex == static_cast<uint8_t>(ci) &&
                        chainPool_[idx].triggeredByHold) {
                        StopAndReleaseChainInstance(idx);
                    }
                }
                if (cs.heldBitMask == 0U) {
                    cs.active = false;
                }
            } else if (cs.pending) {
                if (cs.heldBitMask == 0U) {
                    cs.pending           = false;
                    cs.windowDeadlineTsc = kNoDeadline;
                }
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
                    FlushBufferedChordKey(bk, currentTsc);
                    return true;
                }
            }
            // Key was already part of an active fired chord -> suppress its release too
            if (wasAnyChordActive) {
                return true;
            }
            return false;
        }
    }

    return false;
}

void MacroRuntime::ExpirePendingChordKeys(uint64_t currentTsc) noexcept {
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
            FlushBufferedChordKey(bk, currentTsc);
        }
    }
}

void MacroRuntime::FlushBufferedChordKey(BufferedChordKey& bk, uint64_t currentTsc) noexcept {
    const BufferedChordKey copy = bk;
    bk = BufferedChordKey{};
    if (copy.vk == 0U) {
        return;
    }
    ProcessKeyAfterChordCheck(copy.vk, true, copy.downTsc, currentTsc, true);
    if (copy.releasedEarly) {
        ProcessKeyAfterChordCheck(copy.vk, false, copy.releaseTsc, currentTsc, true);
    }
}

void MacroRuntime::ProcessKeyAfterChordCheck(
    uint16_t vk,
    bool isDown,
    uint64_t eventTsc,
    uint64_t currentTsc,
    bool fromChordFallback
) noexcept {
    // Notify any active TapHold keys about other key transitions (permissiveHold / holdOnOtherKey)
    NotifyTapHoldOtherKey(vk, isDown, eventTsc, currentTsc);

    if (HasTapDanceOrTapHoldForVk(vk)) {
        ProcessTapDanceTransition(vk, isDown, eventTsc, currentTsc);
        return;
    }
    ProcessStandardRuleTrigger(vk, isDown, eventTsc, currentTsc, fromChordFallback);
}

bool MacroRuntime::HasTapDanceOrTapHoldForVk(uint16_t vk) const noexcept {
    if (activeSnap_ == nullptr || vk == 0U) {
        return false;
    }
    for (const auto& th : activeSnap_->tapHolds) {
        if (th.vkCode == vk && (th.layerGateMask & layerStackMask_) != 0U) {
            return true;
        }
    }
    for (const auto& mt : activeSnap_->multiTaps) {
        if (mt.vkCode == vk &&
            mt.mode != mask::rules::TriggerMode::Tap &&
            (mt.layerGateMask & layerStackMask_) != 0U) {
            return true;
        }
    }
    return false;
}

void MacroRuntime::NotifyTapHoldOtherKey(
    uint16_t otherVk,
    bool otherIsDown,
    uint64_t eventTsc,
    uint64_t currentTsc
) noexcept {
    if (activeSnap_ == nullptr || otherVk == 0U) {
        return;
    }
    const size_t word = (otherVk & 0xFFU) >> 6U;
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
                PushInspectorTelemetry(td.vk, true, static_cast<int32_t>(td.tapHoldRuleIdx), eventTsc, currentTsc,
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
                PushInspectorTelemetry(td.vk, true, static_cast<int32_t>(td.tapHoldRuleIdx), eventTsc, currentTsc,
                                       static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                       "TapHold->Hold(Permissive)");
            }
        }
    }
}

void MacroRuntime::ProcessTapDanceTransition(
    uint16_t vk,
    bool isDown,
    uint64_t eventTsc,
    uint64_t currentTsc
) noexcept {
    if (activeSnap_ == nullptr) {
        return;
    }

    auto findBestRole = [&](mask::rules::TriggerMode mode) noexcept -> const CompiledRule* {
        const CompiledRule* best = nullptr;
        uint8_t bestRank = 0U;
        uint8_t bestPrio = 0U;
        for (const auto& r : activeSnap_->rules) {
            if (!r.enabled || r.triggerVk != vk || r.triggerMode != mode) {
                continue;
            }
            if ((r.layerGateMask & layerStackMask_) == 0U) {
                continue;
            }
            const uint8_t rank = r.EffectiveLayerRank(layerStackMask_);
            const uint8_t prio = static_cast<uint8_t>(r.priority);
            if (best == nullptr || rank > bestRank || (rank == bestRank && prio > bestPrio)) {
                best     = &r;
                bestRank = rank;
                bestPrio = prio;
            }
        }
        return best;
    };

    const CompiledRule* tapHoldRule    = findBestRole(mask::rules::TriggerMode::TapHold);
    const CompiledRule* doubleTapRule  = findBestRole(mask::rules::TriggerMode::DoubleTap);
    const CompiledRule* tripleTapRule  = findBestRole(mask::rules::TriggerMode::TripleTap);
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
                td->deadlineTsc = kNoDeadline; // window starts on Up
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
                                        doubleTapRule->releaseToAbort;
                    TriggerRuleChain(doubleTapRule->ruleIndex, vk, isHold, false, 0xFFU, eventTsc, currentTsc);
                    PushInspectorTelemetry(vk, true, static_cast<int32_t>(doubleTapRule->ruleIndex), eventTsc, currentTsc,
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
                                        tripleTapRule->releaseToAbort;
                    TriggerRuleChain(tripleTapRule->ruleIndex, vk, isHold, false, 0xFFU, eventTsc, currentTsc);
                    PushInspectorTelemetry(vk, true, static_cast<int32_t>(tripleTapRule->ruleIndex), eventTsc, currentTsc,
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
                ResolveTapCountDispatch(vk, td->tapCount, currentTsc);
                *td = TapDanceKeyState{};
            }
        }
    } else {
        if (td->phase == TapDancePhase::ActiveHoldResolved) {
            uint32_t cmask = activeChainMask_;
            while (cmask != 0U) {
                unsigned long idx = 0;
                _BitScanForward(&idx, cmask);
                cmask &= (cmask - 1U);
                if (chainPool_[idx].active &&
                    chainPool_[idx].triggerVk == vk &&
                    chainPool_[idx].triggeredByHold) {
                    StopAndReleaseChainInstance(idx);
                }
            }
            *td = TapDanceKeyState{};
            return;
        }

        if (td->phase == TapDancePhase::DecidingTapOrHold) {
            td->tapCount = 1U;
            if (doubleTapRule == nullptr && tripleTapRule == nullptr && tapThenHoldRule == nullptr) {
                ResolveTapCountDispatch(vk, 1U, currentTsc);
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
                PushInspectorTelemetry(vk, false, static_cast<int32_t>(doubleTapRule->ruleIndex), eventTsc, currentTsc,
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

void MacroRuntime::ExpireTapDanceStates(uint64_t currentTsc) noexcept {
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
                PushInspectorTelemetry(td.vk, true, static_cast<int32_t>(td.tapHoldRuleIdx), currentTsc, currentTsc,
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
                PushInspectorTelemetry(td.vk, true, static_cast<int32_t>(td.tapHoldRuleIdx), currentTsc, currentTsc,
                                       static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                                       "MultiTap->TapThenHold");
            } else {
                td = TapDanceKeyState{};
            }
        } else if (td.phase == TapDancePhase::WaitingNextTap) {
            const uint16_t vk = td.vk;
            const uint8_t cnt = td.tapCount;
            td = TapDanceKeyState{};
            ResolveTapCountDispatch(vk, cnt, currentTsc);
        }
    }
}

void MacroRuntime::ResolveTapCountDispatch(uint16_t vk, uint8_t tapCount, uint64_t currentTsc) noexcept {
    if (activeSnap_ == nullptr || vk == 0U) {
        return;
    }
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
        for (const auto& r : activeSnap_->rules) {
            if (!r.enabled || r.triggerVk != vk || r.triggerMode != mode) {
                continue;
            }
            if ((r.layerGateMask & layerStackMask_) == 0U) {
                continue;
            }
            const uint8_t rank = r.EffectiveLayerRank(layerStackMask_);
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
        PushInspectorTelemetry(vk, true, static_cast<int32_t>(match->ruleIndex), currentTsc, currentTsc,
                               static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                               (tapCount == 1U) ? "Tap->1x" : ((tapCount == 2U) ? "MultiTap->2x" : "MultiTap->3x"));
        return;
    }

    // Fallback when TapHold suppressed physical key and no separate Tap rule exists
    const CompiledRule* th = findBest(mask::rules::TriggerMode::TapHold);
    if (th != nullptr && th->suppressTrigger) {
        dispatcher_.DispatchKeyTransition(vk, true);
        const uint64_t tapHoldTsc = timingEngine_.NanosecondsToTsc(5'000'000ULL);
        ScheduleAuxTimedRelease(vk, currentTsc + tapHoldTsc);
        PushInspectorTelemetry(vk, true, static_cast<int32_t>(th->ruleIndex), currentTsc, currentTsc,
                               static_cast<uint8_t>(mask::core::OutputBatchKind::Keyboard),
                               "TapHold->TapPassthrough");
    }
}

uint32_t MacroRuntime::FindBestMatchingStandardRule(
    uint16_t vk,
    uint64_t currentTsc,
    bool& outSkipFirstAction
) noexcept {
    outSkipFirstAction = false;
    if (activeSnap_ == nullptr || vk == 0U) {
        return kInvalidIndex;
    }

    uint32_t bestIdx     = kInvalidIndex;
    uint8_t  bestRank    = 0U;
    uint8_t  bestPrio    = 0U;
    bool     bestSkipOne = false;

    for (const auto& r : activeSnap_->rules) {
        if (!r.enabled || r.triggerVk != vk) {
            continue;
        }
        if (r.triggerMode != mask::rules::TriggerMode::Hold &&
            r.triggerMode != mask::rules::TriggerMode::Toggle &&
            r.triggerMode != mask::rules::TriggerMode::Tap) {
            continue;
        }
        if ((r.layerGateMask & layerStackMask_) == 0U) {
            continue;
        }

        bool skipFirst = false;
        if (!EvaluateRuleEntryConditions(r, currentTsc, skipFirst)) {
            continue;
        }

        const uint8_t rank = r.EffectiveLayerRank(layerStackMask_);
        const uint8_t prio = static_cast<uint8_t>(r.priority);
        if (bestIdx == kInvalidIndex || rank > bestRank || (rank == bestRank && prio > bestPrio)) {
            bestIdx     = r.ruleIndex;
            bestRank    = rank;
            bestPrio    = prio;
            bestSkipOne = skipFirst;
        }
    }

    outSkipFirstAction = bestSkipOne;
    return bestIdx;
}

void MacroRuntime::ProcessStandardRuleTrigger(
    uint16_t vk,
    bool isDown,
    uint64_t eventTsc,
    uint64_t currentTsc,
    bool rawFallbackAllowed
) noexcept {
    if (activeSnap_ == nullptr || vk == 0U) {
        return;
    }

    if (isDown) {
        bool skipFirst = false;
        const uint32_t ruleIdx = FindBestMatchingStandardRule(vk, currentTsc, skipFirst);
        if (ruleIdx == kInvalidIndex) {
            if (rawFallbackAllowed) {
                const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
                chordFallbackPressedVkBits_[b >> 6U] |= (1ULL << (b & 63U));
                dispatcher_.DispatchKeyTransition(vk, true);
            }
            return;
        }
        const auto& rule = activeSnap_->rules[ruleIdx];
        if (rule.triggerMode == mask::rules::TriggerMode::Toggle) {
            const size_t w = (ruleIdx < kMaxCompiledTrackedRules) ? (ruleIdx >> 6U) : 0U;
            const uint64_t bit = (ruleIdx < kMaxCompiledTrackedRules) ? (1ULL << (ruleIdx & 63U)) : 0ULL;
            if ((ruleToggleBits_[w] & bit) != 0ULL) {
                ruleToggleBits_[w] &= ~bit;
                uint32_t cmask = activeChainMask_;
                while (cmask != 0U) {
                    unsigned long idx = 0;
                    _BitScanForward(&idx, cmask);
                    cmask &= (cmask - 1U);
                    if (chainPool_[idx].active && chainPool_[idx].ruleIndex == ruleIdx) {
                        StopAndReleaseChainInstance(idx);
                    }
                }
                PushInspectorTelemetry(vk, true, static_cast<int32_t>(ruleIdx), eventTsc, currentTsc,
                                       0xFFU, "Toggle->OFF");
                return;
            }
            ruleToggleBits_[w] |= bit;
            TriggerRuleChain(ruleIdx, vk, false, false, 0xFFU, eventTsc, currentTsc, skipFirst);
            PushInspectorTelemetry(vk, true, static_cast<int32_t>(ruleIdx), eventTsc, currentTsc,
                                   0xFFU, "Toggle->ON");
            return;
        }

        const bool isHold = (rule.triggerMode == mask::rules::TriggerMode::Hold) &&
                            !mask::input::InputDispatcher::IsWheelVirtualKey(vk);
        TriggerRuleChain(ruleIdx, vk, isHold, false, 0xFFU, eventTsc, currentTsc, skipFirst);
        PushInspectorTelemetry(vk, true, static_cast<int32_t>(ruleIdx), eventTsc, currentTsc,
                               0xFFU, "Rule Matched");
    } else {
        bool stoppedAny = false;
        uint32_t cmask = activeChainMask_;
        while (cmask != 0U) {
            unsigned long idx = 0;
            _BitScanForward(&idx, cmask);
            cmask &= (cmask - 1U);
            auto& inst = chainPool_[idx];
            if (!inst.active || inst.triggerVk != vk) {
                continue;
            }
            const auto* r = activeSnap_->GetRule(inst.ruleIndex);
            const bool abortOnRel = inst.triggeredByHold || (r != nullptr && r->releaseToAbort &&
                                                             r->triggerMode != mask::rules::TriggerMode::Toggle);
            if (abortOnRel) {
                StopAndReleaseChainInstance(idx);
                stoppedAny = true;
            }
        }
        const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
        const uint64_t fbBit = 1ULL << (b & 63U);
        const bool wasChordFallbackHeld = (chordFallbackPressedVkBits_[b >> 6U] & fbBit) != 0ULL;
        if ((rawFallbackAllowed || wasChordFallbackHeld) && !stoppedAny) {
            chordFallbackPressedVkBits_[b >> 6U] &= ~fbBit;
            dispatcher_.DispatchKeyTransition(vk, false);
        }
    }
}

void MacroRuntime::EvaluateAlwaysActiveRules(uint64_t currentTsc) noexcept {
    if (activeSnap_ == nullptr) {
        return;
    }
    const size_t limit = (std::min)(activeSnap_->rules.size(), kMaxCompiledTrackedRules);
    for (size_t i = 0U; i < limit; ++i) {
        const auto& r = activeSnap_->rules[i];
        if (!r.enabled || r.triggerMode != mask::rules::TriggerMode::AlwaysActive) {
            continue;
        }
        const size_t w = i >> 6U;
        const uint64_t bit = 1ULL << (i & 63U);
        const bool prevActive = (alwaysActivePrevCondBits_[w] & bit) != 0ULL;

        const bool layerOk = (r.layerGateMask & layerStackMask_) != 0U;
        bool skipFirst = false;
        const bool condOk = layerOk && EvaluateRuleEntryConditions(r, currentTsc, skipFirst);

        if (condOk) {
            alwaysActivePrevCondBits_[w] |= bit;
            const bool isContinuousHold = r.hasHoldWhileHeldAction || r.hasMomentaryLayerAction || r.hasHeldGamepadAction;
            if (!prevActive || (r.cooldownNs > 0ULL && !isContinuousHold)) {
                bool alreadyRunning = false;
                uint32_t cmask = activeChainMask_;
                while (cmask != 0U) {
                    unsigned long idx = 0;
                    _BitScanForward(&idx, cmask);
                    cmask &= (cmask - 1U);
                    if (chainPool_[idx].active && chainPool_[idx].ruleIndex == r.ruleIndex) {
                        alreadyRunning = true;
                        break;
                    }
                }
                if (!alreadyRunning || r.concurrency != mask::rules::ConcurrencyPolicy::Ignore) {
                    TriggerRuleChain(r.ruleIndex, 0U, isContinuousHold, true, 0xFFU, currentTsc, currentTsc, skipFirst);
                    PushInspectorTelemetry(0U, true, static_cast<int32_t>(r.ruleIndex), currentTsc, currentTsc,
                                           0xFFU, "AlwaysActive Trigger");
                }
            }
        } else if (prevActive) {
            alwaysActivePrevCondBits_[w] &= ~bit;
            uint32_t cmask = activeChainMask_;
            while (cmask != 0U) {
                unsigned long idx = 0;
                _BitScanForward(&idx, cmask);
                cmask &= (cmask - 1U);
                if (chainPool_[idx].active &&
                    chainPool_[idx].ruleIndex == r.ruleIndex &&
                    chainPool_[idx].triggeredByAlwaysActive &&
                    (chainPool_[idx].triggeredByHold || r.releaseToAbort)) {
                    StopAndReleaseChainInstance(idx);
                }
            }
        }
    }
}

void MacroRuntime::SyncCompiledHoldChains(uint64_t /*currentTsc*/) noexcept {
    // Hold release is driven deterministically via InputTriggerEvent Up edges and
    // AlwaysActive condition transitions; AbortAllActiveSlots handles global flush/pause.
}

} // namespace mask::runtime
