// RemapEngine per-event hot path: low-level keyboard/mouse hook procedures, rule and
// compiled-rule matching, device correlation, hold tracking and action execution.
// Split from remap_engine.cpp so the hook-time code and its helpers share one TU.

#include "remap_internal.hpp"

namespace mask::remap {

using namespace remap_internal;

namespace {

[[nodiscard]] bool TryParseVidPidFromAscii(const char* text, size_t len, uint16_t& outVid, uint16_t& outPid) noexcept {
    if (text == nullptr || len < 9U) {
        return false;
    }
    auto parseHex4 = [](const char* p, uint16_t& out) noexcept -> bool {
        uint16_t v = 0U;
        for (int i = 0; i < 4; ++i) {
            const char c = p[i];
            uint16_t nib = 0U;
            if (c >= '0' && c <= '9')      nib = static_cast<uint16_t>(c - '0');
            else if (c >= 'A' && c <= 'F') nib = static_cast<uint16_t>(c - 'A' + 10);
            else if (c >= 'a' && c <= 'f') nib = static_cast<uint16_t>(c - 'a' + 10);
            else return false;
            v = static_cast<uint16_t>((v << 4U) | nib);
        }
        out = v;
        return true;
    };
    if (len == 9U && text[4] == ':') {
        return parseHex4(text, outVid) && parseHex4(text + 5, outPid);
    }
    for (size_t i = 0U; i + 17U <= len; ++i) {
        const bool isVidPrefix =
            (text[i] == 'V' || text[i] == 'v') &&
            (text[i + 1] == 'I' || text[i + 1] == 'i') &&
            (text[i + 2] == 'D' || text[i + 2] == 'd') &&
            (text[i + 3] == '_');
        const bool isPidPrefix =
            (text[i + 8] == '&') &&
            (text[i + 9] == 'P' || text[i + 9] == 'p') &&
            (text[i + 10] == 'I' || text[i + 10] == 'i') &&
            (text[i + 11] == 'D' || text[i + 11] == 'd') &&
            (text[i + 12] == '_');
        if (isVidPrefix && isPidPrefix) {
            return parseHex4(text + i + 4, outVid) && parseHex4(text + i + 13, outPid);
        }
    }
    return false;
}

[[nodiscard]] constexpr uint16_t NormalizeHookVk(uint16_t vk, DWORD scanCode, DWORD flags) noexcept {
    const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
    if (b == VK_SHIFT) {
        return (scanCode == 0x36U) ? VK_RSHIFT : VK_LSHIFT;
    }
    if (b == VK_CONTROL) {
        return ((flags & LLKHF_EXTENDED) != 0U) ? VK_RCONTROL : VK_LCONTROL;
    }
    if (b == VK_MENU) {
        return ((flags & LLKHF_EXTENDED) != 0U) ? VK_RMENU : VK_LMENU;
    }
    return b;
}

[[nodiscard]] constexpr bool VkMatchesRuleSource(uint16_t ruleSourceVk, uint16_t hookVk) noexcept {
    const uint16_t r = static_cast<uint16_t>(ruleSourceVk & 0xFFU);
    const uint16_t h = static_cast<uint16_t>(hookVk & 0xFFU);
    if (r == 0U || h == 0U) {
        return false;
    }
    if (r == h) {
        return true;
    }
    if (r == VK_SHIFT   && (h == VK_LSHIFT   || h == VK_RSHIFT))   return true;
    if (r == VK_CONTROL && (h == VK_LCONTROL || h == VK_RCONTROL)) return true;
    if (r == VK_MENU    && (h == VK_LMENU    || h == VK_RMENU))    return true;
    return false;
}

[[nodiscard]] bool ConsumeVirtualEchoToken(
    mask::core::EngineSharedState& state,
    uint16_t vk,
    bool isDown,
    uint64_t nowTsc,
    uint64_t windowTsc
) noexcept {
    const uint16_t normVk = mask::input::InputDispatcher::NormalizeEchoVk(vk);
    if (normVk == 0U || normVk >= 256U) {
        return false;
    }

    auto& countAtom = isDown ? state.virtualEchoDownCount[normVk] : state.virtualEchoUpCount[normVk];
    auto& tscAtom   = isDown ? state.virtualEchoDownTsc[normVk]   : state.virtualEchoUpTsc[normVk];

    constexpr uint64_t kMaxCrossCoreSkewTsc = 100'000ULL;

    uint32_t cnt = countAtom.load(std::memory_order_acquire);
    while (cnt > 0U) {
        const uint64_t stampTsc = tscAtom.load(std::memory_order_acquire);
        const bool fresh = (nowTsc >= stampTsc)
            ? ((nowTsc - stampTsc) <= windowTsc)
            : ((stampTsc - nowTsc) <= kMaxCrossCoreSkewTsc);

        if (!fresh) {
            if (tscAtom.load(std::memory_order_acquire) == stampTsc) {
                countAtom.compare_exchange_strong(cnt, 0U, std::memory_order_acq_rel, std::memory_order_acquire);
            } else {
                cnt = countAtom.load(std::memory_order_acquire);
                continue;
            }
            return false;
        }

        if (countAtom.compare_exchange_weak(cnt, cnt - 1U, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

} // namespace

LRESULT CALLBACK RemapEngine::LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) noexcept {
    if (nCode != HC_ACTION || lParam == 0) {
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }
    RemapEngine* self = activeInstance_.load(std::memory_order_acquire);
    if (self == nullptr) {
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    const bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
    const bool isUp   = (wParam == WM_KEYUP   || wParam == WM_SYSKEYUP);
    if (!isDown && !isUp) {
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    const auto* kb        = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
    unsigned int aux      = 0;
    const uint64_t nowTsc = __rdtscp(&aux);
    bool swallow = false;
    {
        // Closed before the event is passed on, so the output does not wait for other programs' hooks.
        const mask::input::EngineBorrow borrow;
        swallow = self->ProcessHookKeyEvent(static_cast<uint16_t>(kb->vkCode), kb->scanCode, kb->flags, isDown, nowTsc);
    }
    return swallow ? 1 : CallNextHookEx(nullptr, nCode, wParam, lParam);
}

bool RemapEngine::ProcessHookMouseMoveDelta(
    int32_t dx,
    int32_t dy,
    DWORD flags,
    uint64_t nowTsc
) noexcept {
    if ((flags & (LLMHF_INJECTED | LLMHF_LOWER_IL_INJECTED)) != 0U) {
        return false;
    }
    if (!started_.load(std::memory_order_acquire) ||
        sharedState_.automationPaused.load(std::memory_order_acquire) ||
        sharedState_.captureBindTarget.load(std::memory_order_relaxed) != 0U ||
        sharedState_.suppressTriggers.load(std::memory_order_relaxed)) {
        return false;
    }

    SyncSnapshotIfChanged();
    const auto snap = GetSnapshotCopy();
    if (!snap) {
        ResetMouseCurveTracking();
        return false;
    }

    const uint8_t highestLayer = GetHighestActiveLayer();
    const auto& curve = snap->GetLayerMouseCurve(highestLayer);
    if (!IsMouseCurveNonIdentity(curve)) {
        AcquireSRWLockExclusive(&mouseCurveLock_);
        lastCurveLayer_   = highestLayer;
        lastCurveEnabled_ = false;
        mouseFracAccumX_  = 0.0;
        mouseFracAccumY_  = 0.0;
        lastMouseMoveTsc_ = 0ULL;
        ReleaseSRWLockExclusive(&mouseCurveLock_);
        return false;
    }

    if (nowTsc == 0ULL) {
        unsigned int aux = 0;
        nowTsc = __rdtscp(&aux);
    }

    int32_t outX = 0;
    int32_t outY = 0;

    AcquireSRWLockExclusive(&mouseCurveLock_);
    if (lastCurveLayer_ != highestLayer || !lastCurveEnabled_) {
        lastCurveLayer_   = highestLayer;
        lastCurveEnabled_ = true;
        mouseFracAccumX_  = 0.0;
        mouseFracAccumY_  = 0.0;
        lastMouseMoveTsc_ = 0ULL;
    }

    if (dx != 0 || dy != 0) {
        const double sx = static_cast<double>(curve.sensMultiplier) * static_cast<double>(curve.xScale);
        const double sy = static_cast<double>(curve.sensMultiplier) * static_cast<double>(curve.yScale);
        double accelGain = 1.0;
        if (curve.accelStrength > 0.0f) {
            const double mag = std::hypot(static_cast<double>(dx), static_cast<double>(dy));
            double dtMs = 8.0;
            if (lastMouseMoveTsc_ != 0ULL && nowTsc > lastMouseMoveTsc_) {
                const uint64_t freq = tscFreqHz_.load(std::memory_order_relaxed);
                const double safeFreq = (freq >= 500'000'000ULL)
                    ? static_cast<double>(freq)
                    : 3'000'000'000.0;
                dtMs = std::clamp(
                    static_cast<double>(nowTsc - lastMouseMoveTsc_) * 1000.0 / safeFreq,
                    0.25,
                    250.0);
            } else if (lastMouseMoveTsc_ == nowTsc && nowTsc != 0ULL) {
                dtMs = 1.0;
            }
            const double speedPxPerMs = mag / dtMs;
            accelGain = std::clamp(
                1.0 + static_cast<double>(curve.accelStrength) * speedPxPerMs * 0.25,
                0.1,
                16.0);
        }
        lastMouseMoveTsc_ = nowTsc;

        const double targetX = static_cast<double>(dx) * sx * accelGain + mouseFracAccumX_;
        const double targetY = static_cast<double>(dy) * sy * accelGain + mouseFracAccumY_;
        outX = static_cast<int32_t>(std::trunc(targetX));
        outY = static_cast<int32_t>(std::trunc(targetY));
        mouseFracAccumX_ = targetX - static_cast<double>(outX);
        mouseFracAccumY_ = targetY - static_cast<double>(outY);
    }
    ReleaseSRWLockExclusive(&mouseCurveLock_);

    if (outX != 0 || outY != 0) {
        StampVirtualMouseMoveEcho(nowTsc);
        mask::core::AuxOutputCommand cmd{};
        cmd.timestampTsc = nowTsc;
        cmd.vk           = 0U;
        cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::MouseMoveRel);
        cmd.argX         = outX;
        cmd.argY         = outY;
        if (sharedState_.auxOutputQueue.try_push(cmd)) {
            mask::input::WakeEngine();
        }
        if (sharedState_.inspectorEnabled.load(std::memory_order_acquire)) {
            mask::core::InspectorEvent ev{};
            ev.timestampTsc   = nowTsc;
            ev.matchedRuleIdx = -1;
            ev.rawVk          = 0U;
            ev.isDown         = true;
            ev.activeLayer    = highestLayer;
            ev.deviceSlot     = 0U;
            ev.outputKind     = static_cast<uint8_t>(mask::core::OutputBatchKind::Mouse);
            ev.simulated      = sharedState_.simulateOnly.load(std::memory_order_acquire);
            ev.batchCount     = 1U;
            ev.SetSummary(L"MouseCurve");
            sharedState_.TryPushInspectorEvent(ev);
        }
    }

    return true;
}

bool RemapEngine::EvaluateCompiledRuleConditions(
    const mask::runtime::CompiledRuleSnapshot& snap,
    const mask::runtime::CompiledRule& rule,
    uint32_t activeLayerMask,
    bool unlocked,
    bool evaluateDynamic
) const noexcept {
    if (rule.conditionCount == 0U) {
        return true;
    }

    auto compareInt = [](int64_t lhs, int64_t rhs, mask::rules::CompareOp op) noexcept -> bool {
        switch (op) {
        case mask::rules::CompareOp::Eq: return lhs == rhs;
        case mask::rules::CompareOp::Ne: return lhs != rhs;
        case mask::rules::CompareOp::Gt: return lhs > rhs;
        case mask::rules::CompareOp::Ge: return lhs >= rhs;
        case mask::rules::CompareOp::Lt: return lhs < rhs;
        case mask::rules::CompareOp::Le: return lhs <= rhs;
        default:                         return false;
        }
    };

    const bool isOr = (rule.conditionOp == mask::rules::ConditionGroupOp::Or);
    bool anyMatched = false;

    for (uint32_t k = 0U; k < rule.conditionCount; ++k) {
        const uint32_t cIdx = rule.firstConditionIdx + k;
        if (cIdx >= snap.conditions.size()) {
            break;
        }
        const auto& cond = snap.conditions[cIdx];
        bool evaluated   = false;
        bool matched     = true;

        switch (cond.kind) {
        case mask::rules::ConditionKind::StateCheck:
            switch (cond.stateKind) {
            case mask::rules::StateCheckKind::LayerIs:
                evaluated = true;
                matched   = (cond.layerId < mask::core::kMaxLayers) &&
                            ((activeLayerMask & (1U << cond.layerId)) != 0U);
                break;
            case mask::rules::StateCheckKind::VarCompare:
                if (cond.isBuiltinUnlocked) {
                    evaluated = true;
                    matched   = compareInt(unlocked ? 1LL : 0LL, cond.compareValInt, cond.compareOp);
                }
                break;
            case mask::rules::StateCheckKind::KeyHeld:
                if (evaluateDynamic) {
                    const uint16_t b = static_cast<uint16_t>(cond.vkCode & 0xFFU);
                    evaluated = true;
                    matched   = (b != 0U) &&
                                (sharedState_.physicalKeyState[b].load(std::memory_order_acquire) != 0U);
                }
                break;
            default:
                break;
            }
            break;

        case mask::rules::ConditionKind::ScreenRoi:
            if (const auto* const holder = snapshotHolder_.load(std::memory_order_acquire);
                evaluateDynamic && holder != nullptr &&
                cond.screenRoiIndex != mask::runtime::kInvalidIndex) {
                evaluated = true;
                matched   = holder->IsScreenRoiMatched(snap.generation, cond.screenRoiIndex);
            }
            break;

        case mask::rules::ConditionKind::AudioPeak:
            if (evaluateDynamic) {
                const size_t bandIdx = static_cast<size_t>(cond.audioBand) & 3U;
                const int32_t peakDbX100 = sharedState_.audioPeakDbX100[bandIdx].load(std::memory_order_acquire);
                const int32_t threshX100 = static_cast<int32_t>(cond.audioThresholdDb * 100.0f);
                evaluated = true;
                matched   = (peakDbX100 >= threshX100);
            }
            break;

        default:
            break;
        }

        const bool res = evaluated ? (cond.invert ? !matched : matched) : true;
        if (isOr) {
            if (res) {
                anyMatched = true;
                break;
            }
        } else {
            if (!res) {
                return false;
            }
        }
    }

    return isOr ? anyMatched : true;
}

bool RemapEngine::MatchesCompiledDevice(
    const mask::runtime::CompiledRuleSnapshot& snap,
    const mask::runtime::CompiledRule& rule,
    const CorrelatedDevice& corr
) const noexcept {
    if (rule.anyDevice) {
        return true;
    }
    const std::string_view devStr = snap.GetString(rule.deviceIdRef);
    if (devStr.empty() || EqualsIgnoreCaseAscii(devStr, "any")) {
        return true;
    }
    if (corr.hasRawId && EqualsIgnoreCaseAscii(devStr, corr.rawIdHex)) {
        return true;
    }
    if (corr.hasGiId && EqualsIgnoreCaseAscii(devStr, corr.giIdHex)) {
        return true;
    }

    if (devStr.size() == 64U) {
        char tmpHex[65]{};
        std::memcpy(tmpHex, devStr.data(), 64U);
        tmpHex[64] = '\0';
        uint8_t ruleBytes[32]{};
        if (mask::input::ParseDeviceIdHex(tmpHex, ruleBytes)) {
            if (corr.hasRawId && std::memcmp(ruleBytes, corr.rawIdBytes, 32U) == 0) {
                return true;
            }
            if (corr.hasGiId && std::memcmp(ruleBytes, corr.giIdBytes, 32U) == 0) {
                return true;
            }
            if ((corr.vendorId != 0U || corr.productId != 0U) &&
                ruleBytes[21] == 'M' && ruleBytes[22] == 'R' && ruleBytes[23] == 'W') {
                const uint16_t ruleVid = static_cast<uint16_t>(ruleBytes[16]) |
                                         (static_cast<uint16_t>(ruleBytes[17]) << 8);
                const uint16_t rulePid = static_cast<uint16_t>(ruleBytes[18]) |
                                         (static_cast<uint16_t>(ruleBytes[19]) << 8);
                if (ruleVid == corr.vendorId && rulePid == corr.productId) {
                    return true;
                }
            }
        }
    }

    if (corr.vendorId != 0U || corr.productId != 0U) {
        uint16_t vid = 0U;
        uint16_t pid = 0U;
        if (TryParseVidPidFromAscii(devStr.data(), devStr.size(), vid, pid) &&
            vid == corr.vendorId && pid == corr.productId) {
            return true;
        }
    }

    if (!corr.hasRawId && !corr.hasGiId) {
        int matchingKindCount = 0;
        bool ruleDevPresent   = false;
        const uint8_t wantKind = (rule.triggerType == mask::rules::TriggerType::MouseButton) ? 2U : 1U;
        AcquireSRWLockShared(&rawLock_);
        for (int i = 0; i < rawDeviceCount_; ++i) {
            const auto& d = rawDevices_[static_cast<size_t>(i)];
            const bool kindMatch = (wantKind == 1U && d.isKeyboard) || (wantKind == 2U && d.isMouse);
            if (kindMatch) {
                ++matchingKindCount;
            }
            if (EqualsIgnoreCaseAscii(devStr, d.deviceIdHex)) {
                ruleDevPresent = true;
            }
        }
        ReleaseSRWLockShared(&rawLock_);
        if (ruleDevPresent && matchingKindCount == 1) {
            return true;
        }
    }

    return false;
}

const mask::runtime::CompiledRule* RemapEngine::FindMatchingCompiledRule(
    const mask::runtime::CompiledRuleSnapshot& snap,
    uint16_t vk,
    uint8_t deviceKind,
    uint32_t activeLayerMask,
    bool unlocked,
    const CorrelatedDevice& corr,
    bool& outRemapExecutesAction
) const noexcept {
    outRemapExecutesAction = false;
    const uint16_t boundedVk = static_cast<uint16_t>(vk & 0xFFU);
    if (boundedVk == 0U) {
        return nullptr;
    }

    uint16_t fallbackVk = 0U;
    if (boundedVk == VK_LSHIFT || boundedVk == VK_RSHIFT) {
        fallbackVk = VK_SHIFT;
    } else if (boundedVk == VK_LMENU || boundedVk == VK_RMENU) {
        fallbackVk = VK_MENU;
    } else if (boundedVk == VK_LCONTROL || boundedVk == VK_RCONTROL) {
        fallbackVk = VK_CONTROL;
    }

    const mask::runtime::CompiledRule* best = nullptr;
    uint8_t bestLayerRank = 0U;
    bool    bestExactVk   = false;
    bool    bestDevSpec   = false;
    uint8_t bestPriority  = 0U;
    bool    bestExecutes  = false;

    // A rule for the exact key beats one for either-side Shift, Ctrl or Alt whatever the order, so the two
    // lists can be looked at one after the other.
    const auto consider = [&](const mask::runtime::CompiledRule& r) noexcept {
        if (!r.enabled) {
            return;
        }
        if ((r.layerGateMask & activeLayerMask) == 0U) {
            return;
        }
        if (r.triggerType != mask::rules::TriggerType::Key &&
            r.triggerType != mask::rules::TriggerType::MouseButton) {
            return;
        }
        const bool isMouseTrig = IsMouseButtonVk(r.triggerVk) ||
                                 (r.triggerType == mask::rules::TriggerType::MouseButton);
        if (deviceKind == 1U && isMouseTrig) {
            return;
        }
        if (deviceKind == 2U && !isMouseTrig) {
            return;
        }

        const bool exactVk = (r.triggerVk == boundedVk);
        if (!exactVk && (fallbackVk == 0U || r.triggerVk != fallbackVk)) {
            return;
        }

        bool executesAction = r.isPureKeyRemap || r.isPureBlockKey;
        if (!executesAction && r.actionCount == 1U && r.firstActionIdx < snap.actions.size()) {
            const auto& a0 = snap.actions[r.firstActionIdx];
            if (a0.kind == mask::rules::ActionNodeKind::LayerAction ||
                (a0.kind == mask::rules::ActionNodeKind::SetVar && a0.isBuiltinUnlockedVar) ||
                a0.kind == mask::rules::ActionNodeKind::WarpToMonitor) {
                if (r.category == mask::rules::CategoryHint::Remap || r.suppressTrigger) {
                    executesAction = true;
                }
            }
        }
        if (!executesAction && !r.suppressTrigger) {
            return;
        }

        if (!EvaluateCompiledRuleConditions(snap, r, activeLayerMask, unlocked, true)) {
            return;
        }
        if (!MatchesCompiledDevice(snap, r, corr)) {
            return;
        }

        const uint8_t rank    = r.EffectiveLayerRank(activeLayerMask);
        const bool    devSpec = !r.anyDevice;
        const uint8_t prio    = static_cast<uint8_t>(r.priority);

        const bool better = (best == nullptr) ||
            (rank > bestLayerRank) ||
            (rank == bestLayerRank && exactVk && !bestExactVk) ||
            (rank == bestLayerRank && exactVk == bestExactVk && devSpec && !bestDevSpec) ||
            (rank == bestLayerRank && exactVk == bestExactVk && devSpec == bestDevSpec && prio > bestPriority);

        if (better) {
            best          = &r;
            bestLayerRank = rank;
            bestExactVk   = exactVk;
            bestDevSpec   = devSpec;
            bestPriority  = prio;
            bestExecutes  = executesAction;
        }
    };
    for (const uint32_t idx : snap.RulesForKey(boundedVk)) consider(snap.rules[idx]);
    if (fallbackVk != 0U) {
        for (const uint32_t idx : snap.RulesForKey(fallbackVk)) consider(snap.rules[idx]);
    }

    outRemapExecutesAction = bestExecutes;
    return best;
}

void RemapEngine::ExecuteCompiledRuleOnDown(
    const mask::runtime::CompiledRuleSnapshot& snap,
    const mask::runtime::CompiledRule& rule,
    bool remapExecutesAction,
    const uint8_t deviceId[32],
    uint16_t sourceVk,
    uint8_t currentLayer,
    uint32_t currentLayerMask,
    bool currentlyUnlocked,
    uint64_t nowTsc,
    bool wasSuppressed
) noexcept {
    auto recordCompiledHold = [&](
        uint16_t emittedTargetVk,
        uint8_t actionKind,
        uint8_t targetLayer,
        bool suppressOnly
    ) noexcept {
        AcquireSRWLockExclusive(&holdLock_);
        for (auto& h : activeHolds_) {
            if (!h.active) {
                h.active          = true;
                h.hasDeviceId     = (deviceId != nullptr);
                h.wasSuppressed   = wasSuppressed;
                h.isCompiledRule  = true;
                h.suppressOnly    = suppressOnly;
                if (deviceId != nullptr) {
                    std::memcpy(h.deviceId, deviceId, 32U);
                } else {
                    std::memset(h.deviceId, 0, 32U);
                }
                h.sourceVk        = sourceVk;
                h.emittedTargetVk = emittedTargetVk;
                h.actionKind      = actionKind;
                h.prevLayer       = currentLayer;
                h.targetLayer     = targetLayer;
                h.prevLayerMask   = currentLayerMask;
                h.compiledRuleIdx = rule.ruleIndex;
                break;
            }
        }
        ReleaseSRWLockExclusive(&holdLock_);
    };

    if (!remapExecutesAction) {
        recordCompiledHold(0U, static_cast<uint8_t>(mask::core::RemapLayerAction::RemapKey), 0U, true);
        return;
    }

    if (rule.isPureKeyRemap) {
        const uint16_t targetVk = static_cast<uint16_t>(rule.remapPrimaryTargetVk & 0xFFU);
        if (targetVk != 0U) {
            recordCompiledHold(targetVk, static_cast<uint8_t>(mask::core::RemapLayerAction::RemapKey), 0U, false);
            mask::core::AuxOutputCommand cmd{};
            cmd.timestampTsc = nowTsc;
            cmd.vk           = targetVk;
            cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown);
            cmd.send         = rule.remapSend;
            if (sharedState_.auxOutputQueue.try_push(cmd)) {
                mask::input::WakeEngine();
            }
        }
        return;
    }

    if (rule.isPureBlockKey || rule.actionCount == 0U || rule.firstActionIdx >= snap.actions.size()) {
        recordCompiledHold(0U, static_cast<uint8_t>(mask::core::RemapLayerAction::BlockKey), 0U, true);
        return;
    }

    const auto& a0 = snap.actions[rule.firstActionIdx];
    switch (a0.kind) {
    case mask::rules::ActionNodeKind::LayerAction: {
        const uint8_t targetLayer = static_cast<uint8_t>(a0.targetLayer % mask::core::kMaxLayers);
        const auto mode = static_cast<mask::rules::LayerActionMode>(a0.subMode);
        auto syncHighestFromMask = [this](uint32_t mask) noexcept {
            const uint32_t m = mask | 1U;
            unsigned long highest = 0;
            const uint8_t hl = _BitScanReverse(&highest, m) ? static_cast<uint8_t>(highest) : 0U;
            sharedState_.activeRemapLayer.store(hl, std::memory_order_release);
        };
        if (mode == mask::rules::LayerActionMode::Momentary) {
            recordCompiledHold(
                0U, static_cast<uint8_t>(mask::core::RemapLayerAction::ShiftLayerHold), targetLayer, false);
            const uint32_t next = sharedState_.activeLayerMask.fetch_or(1U | (1U << targetLayer), std::memory_order_acq_rel) |
                                  1U | (1U << targetLayer);
            syncHighestFromMask(next);
            RecomputeSuppressedMask();
        } else if (mode == mask::rules::LayerActionMode::Toggle) {
            recordCompiledHold(
                0U, static_cast<uint8_t>(mask::core::RemapLayerAction::ToggleLayer), targetLayer, false);
            uint32_t next = 1U;
            if (targetLayer > 0U) {
                const uint32_t bit = (1U << targetLayer);
                const uint32_t cur = sharedState_.activeLayerMask.load(std::memory_order_acquire) | 1U;
                next = ((cur & bit) != 0U) ? ((cur & ~bit) | 1U) : (cur | bit);
            }
            sharedState_.activeLayerMask.store(next, std::memory_order_release);
            syncHighestFromMask(next);
            RecomputeSuppressedMask();
        } else {
            recordCompiledHold(
                0U, static_cast<uint8_t>(mask::core::RemapLayerAction::ToggleLayer), targetLayer, false);
            const uint32_t next = (1U << targetLayer) | 1U;
            sharedState_.activeLayerMask.store(next, std::memory_order_release);
            sharedState_.activeRemapLayer.store(targetLayer, std::memory_order_release);
            RecomputeSuppressedMask();
        }
        break;
    }

    case mask::rules::ActionNodeKind::SetVar: {
        if (a0.isBuiltinUnlockedVar) {
            recordCompiledHold(
                0U, static_cast<uint8_t>(mask::core::RemapLayerAction::ToggleUnlockState), 0U, false);
            const auto op = static_cast<mask::rules::SetVarOp>(a0.subMode);
            const bool nextUnlock = (op == mask::rules::SetVarOp::Toggle)
                ? !currentlyUnlocked
                : (a0.varValueInt != 0);
            sharedState_.remapUnlocked.store(nextUnlock, std::memory_order_release);
            RecomputeSuppressedMask();
        }
        break;
    }

    case mask::rules::ActionNodeKind::WarpToMonitor: {
        recordCompiledHold(
            0U, static_cast<uint8_t>(mask::core::RemapLayerAction::WarpToMonitor), 0U, false);
        int32_t cx = 0;
        int32_t cy = 0;
        bool valid = false;
        AcquireSRWLockShared(&monitorLock_);
        if (monitorCount_ > 0) {
            int idx = (a0.auxParamA >= 0) ? static_cast<int>(a0.auxParamA) : 0;
            if (idx >= monitorCount_) {
                idx = monitorCount_ - 1;
            }
            const auto& m = monitors_[static_cast<size_t>(idx)];
            cx            = m.left + ((m.right - m.left) / 2);
            cy            = m.top + ((m.bottom - m.top) / 2);
            valid         = true;
        }
        ReleaseSRWLockShared(&monitorLock_);
        if (valid) {
            mask::core::AuxOutputCommand cmd{};
            cmd.timestampTsc = nowTsc;
            cmd.argX         = cx;
            cmd.argY         = cy;
            cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::MouseMoveAbs);
            if (sharedState_.auxOutputQueue.try_push(cmd)) {
                mask::input::WakeEngine();
            }
        }
        break;
    }

    default:
        recordCompiledHold(0U, static_cast<uint8_t>(mask::core::RemapLayerAction::BlockKey), 0U, true);
        break;
    }
}

LRESULT CALLBACK RemapEngine::LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) noexcept {
    if (nCode != HC_ACTION || lParam == 0) {
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
    if (wParam == WM_MOUSEMOVE) {
        RemapEngine* self = activeInstance_.load(std::memory_order_acquire);
        if (self == nullptr || self->MouseMovesAreUntouched()) {
            return CallNextHookEx(nullptr, nCode, wParam, lParam);
        }
        if ((ms->flags & (LLMHF_INJECTED | LLMHF_LOWER_IL_INJECTED)) != 0U) {
            AcquireSRWLockExclusive(&self->mouseCurveLock_);
            self->lastHookPt_    = ms->pt;
            self->hasLastHookPt_ = true;
            ReleaseSRWLockExclusive(&self->mouseCurveLock_);
            return CallNextHookEx(nullptr, nCode, wParam, lParam);
        }
        unsigned int aux      = 0;
        const uint64_t nowTsc = __rdtscp(&aux);
        if (self->ConsumeVirtualMouseMoveEcho(nowTsc)) {
            AcquireSRWLockExclusive(&self->mouseCurveLock_);
            self->lastHookPt_    = ms->pt;
            self->hasLastHookPt_ = true;
            ReleaseSRWLockExclusive(&self->mouseCurveLock_);
            return CallNextHookEx(nullptr, nCode, wParam, lParam);
        }

        int32_t dx = 0;
        int32_t dy = 0;
        bool hasDelta = false;
        AcquireSRWLockExclusive(&self->mouseCurveLock_);
        if (!self->hasLastHookPt_) {
            self->lastHookPt_    = ms->pt;
            self->hasLastHookPt_ = true;
        } else {
            dx = static_cast<int32_t>(ms->pt.x - self->lastHookPt_.x);
            dy = static_cast<int32_t>(ms->pt.y - self->lastHookPt_.y);
            hasDelta = (dx != 0 || dy != 0);
        }
        ReleaseSRWLockExclusive(&self->mouseCurveLock_);

        bool curved = false;
        if (hasDelta) {
            const mask::input::EngineBorrow borrow;
            curved = self->ProcessHookMouseMoveDelta(dx, dy, ms->flags, nowTsc);
        }
        if (curved) {
            if (mask::hid::NativeHidTransport::Instance().CanReachApps()) {
                return 1;
            }
        }
        AcquireSRWLockExclusive(&self->mouseCurveLock_);
        self->lastHookPt_    = ms->pt;
        self->hasLastHookPt_ = true;
        ReleaseSRWLockExclusive(&self->mouseCurveLock_);
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    uint16_t vk    = 0U;
    bool isDown    = false;
    switch (wParam) {
    case WM_LBUTTONDOWN: vk = VK_LBUTTON; isDown = true;  break;
    case WM_LBUTTONUP:   vk = VK_LBUTTON; isDown = false; break;
    case WM_RBUTTONDOWN: vk = VK_RBUTTON; isDown = true;  break;
    case WM_RBUTTONUP:   vk = VK_RBUTTON; isDown = false; break;
    case WM_MBUTTONDOWN: vk = VK_MBUTTON; isDown = true;  break;
    case WM_MBUTTONUP:   vk = VK_MBUTTON; isDown = false; break;
    case WM_XBUTTONDOWN:
        vk     = (HIWORD(ms->mouseData) == XBUTTON1) ? VK_XBUTTON1 : VK_XBUTTON2;
        isDown = true;
        break;
    case WM_XBUTTONUP:
        vk     = (HIWORD(ms->mouseData) == XBUTTON1) ? VK_XBUTTON1 : VK_XBUTTON2;
        isDown = false;
        break;
    default:
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    RemapEngine* self = activeInstance_.load(std::memory_order_acquire);
    if (self == nullptr) {
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }
    unsigned int aux      = 0;
    const uint64_t nowTsc = __rdtscp(&aux);
    bool swallow = false;
    {
        const mask::input::EngineBorrow borrow;
        swallow = self->ProcessHookMouseButtonEvent(vk, isDown, ms->flags, nowTsc);
    }
    return swallow ? 1 : CallNextHookEx(nullptr, nCode, wParam, lParam);
}


bool RemapEngine::ProcessHookKeyEvent(
    uint16_t rawVk,
    DWORD scanCode,
    DWORD flags,
    bool isDown,
    uint64_t nowTsc
) noexcept {
    const uint16_t vk = NormalizeHookVk(rawVk, scanCode, flags);
    if (vk == 0U || vk >= 256U) {
        return false;
    }

    const uint64_t winTsc = echoWindowTsc_.load(std::memory_order_relaxed);
    if (ConsumeVirtualEchoToken(sharedState_, vk, isDown, nowTsc, winTsc)) {
        return false;
    }

    if ((flags & (LLKHF_INJECTED | LLKHF_LOWER_IL_INJECTED)) != 0U) {
        return false;
    }
    const uint16_t pauseVk   = sharedState_.globalPauseVk.load(std::memory_order_relaxed);
    const uint16_t stopAllVk = sharedState_.globalStopAllVk.load(std::memory_order_relaxed);
    if (IsProtectedSafetyVk(vk, pauseVk, stopAllVk)) {
        return false;
    }

    if (!isDown) {
        ActiveHoldInfo released{};
        if (HandleKeyRelease(nullptr, vk, nowTsc, &released)) {
            return released.wasSuppressed;
        }
        return false;
    }

    if (!started_.load(std::memory_order_acquire) ||
        sharedState_.automationPaused.load(std::memory_order_acquire) ||
        sharedState_.captureBindTarget.load(std::memory_order_relaxed) != 0U ||
        sharedState_.suppressTriggers.load(std::memory_order_relaxed)) {
        return false;
    }

    ActiveHoldInfo existing{};
    if (FindExistingHold(nullptr, vk, existing)) {
        return existing.wasSuppressed;
    }

    SyncSnapshotIfChanged();
    const uint32_t activeLayerMask = GetActiveLayerMask();
    const uint8_t  highestLayer    = GetHighestActiveLayer();
    const bool     unlocked        = sharedState_.remapUnlocked.load(std::memory_order_acquire);
    const CorrelatedDevice corr    = GetCorrelatedDevice(1U, vk, nowTsc, winTsc);
    const uint8_t* devBytes        = corr.hasRawId ? corr.rawIdBytes : (corr.hasGiId ? corr.giIdBytes : nullptr);

    if (const auto snap = GetSnapshotCopy()) {
        bool remapExecutesAction = false;
        const mask::runtime::CompiledRule* compWinner = FindMatchingCompiledRule(
            *snap, vk, 1U, activeLayerMask, unlocked, corr, remapExecutesAction);
        if (compWinner == nullptr) {
            return false;
        }
        const bool shouldSuppress =
            compWinner->suppressTrigger || compWinner->isPureBlockKey;
        ExecuteCompiledRuleOnDown(
            *snap, *compWinner, remapExecutesAction, devBytes, vk,
            highestLayer, activeLayerMask, unlocked, nowTsc, shouldSuppress);
        return shouldSuppress;
    }

    uint8_t activeLayer = sharedState_.activeRemapLayer.load(std::memory_order_acquire);
    if (activeLayer >= mask::core::kMaxRemapLayers) {
        activeLayer = 0U;
    }
    mask::core::RemapRuleConfig winner{};
    if (!FindMatchingRule(vk, 1U, activeLayer, unlocked, corr, winner)) {
        return false;
    }

    const bool shouldSuppress =
        winner.suppressOriginal ||
        (winner.actionKind == static_cast<uint8_t>(mask::core::RemapLayerAction::BlockKey));
    ExecuteRuleOnDown(winner, devBytes, vk, activeLayer, unlocked, nowTsc, shouldSuppress);
    return shouldSuppress;
}

bool RemapEngine::ProcessHookMouseButtonEvent(
    uint16_t vk,
    bool isDown,
    DWORD flags,
    uint64_t nowTsc
) noexcept {
    if (vk == 0U || vk >= 256U) {
        return false;
    }

    const uint64_t winTsc = echoWindowTsc_.load(std::memory_order_relaxed);
    if (ConsumeVirtualEchoToken(sharedState_, vk, isDown, nowTsc, winTsc)) {
        return false;
    }

    if ((flags & (LLMHF_INJECTED | LLMHF_LOWER_IL_INJECTED)) != 0U) {
        return false;
    }
    const uint16_t pauseVk   = sharedState_.globalPauseVk.load(std::memory_order_relaxed);
    const uint16_t stopAllVk = sharedState_.globalStopAllVk.load(std::memory_order_relaxed);
    if (IsProtectedSafetyVk(vk, pauseVk, stopAllVk)) {
        return false;
    }

    if (!isDown) {
        ActiveHoldInfo released{};
        if (HandleKeyRelease(nullptr, vk, nowTsc, &released)) {
            return released.wasSuppressed;
        }
        return false;
    }

    if (!started_.load(std::memory_order_acquire) ||
        sharedState_.automationPaused.load(std::memory_order_acquire) ||
        sharedState_.captureBindTarget.load(std::memory_order_relaxed) != 0U ||
        sharedState_.suppressTriggers.load(std::memory_order_relaxed)) {
        return false;
    }

    ActiveHoldInfo existing{};
    if (FindExistingHold(nullptr, vk, existing)) {
        return existing.wasSuppressed;
    }

    SyncSnapshotIfChanged();
    const uint32_t activeLayerMask = GetActiveLayerMask();
    const uint8_t  highestLayer    = GetHighestActiveLayer();
    const bool     unlocked        = sharedState_.remapUnlocked.load(std::memory_order_acquire);
    const CorrelatedDevice corr    = GetCorrelatedDevice(2U, vk, nowTsc, winTsc);
    const uint8_t* devBytes        = corr.hasRawId ? corr.rawIdBytes : (corr.hasGiId ? corr.giIdBytes : nullptr);

    if (const auto snap = GetSnapshotCopy()) {
        bool remapExecutesAction = false;
        const mask::runtime::CompiledRule* compWinner = FindMatchingCompiledRule(
            *snap, vk, 2U, activeLayerMask, unlocked, corr, remapExecutesAction);
        if (compWinner == nullptr) {
            return false;
        }
        const bool shouldSuppress =
            compWinner->suppressTrigger || compWinner->isPureBlockKey;
        ExecuteCompiledRuleOnDown(
            *snap, *compWinner, remapExecutesAction, devBytes, vk,
            highestLayer, activeLayerMask, unlocked, nowTsc, shouldSuppress);
        return shouldSuppress;
    }

    uint8_t activeLayer = sharedState_.activeRemapLayer.load(std::memory_order_acquire);
    if (activeLayer >= mask::core::kMaxRemapLayers) {
        activeLayer = 0U;
    }
    mask::core::RemapRuleConfig winner{};
    if (!FindMatchingRule(vk, 2U, activeLayer, unlocked, corr, winner)) {
        return false;
    }

    const bool shouldSuppress =
        winner.suppressOriginal ||
        (winner.actionKind == static_cast<uint8_t>(mask::core::RemapLayerAction::BlockKey));
    ExecuteRuleOnDown(winner, devBytes, vk, activeLayer, unlocked, nowTsc, shouldSuppress);
    return shouldSuppress;
}

void RemapEngine::RecordGameInputCorrelation(
    const uint8_t deviceId[32],
    uint8_t deviceKind,
    uint16_t vk,
    bool isDown,
    uint64_t nowTsc
) noexcept {
    if (deviceId == nullptr || vk >= 256U) {
        return;
    }
    AcquireSRWLockExclusive(&corrLock_);
    GiTransitionRecord rec{};
    rec.valid        = true;
    rec.timestampTsc = nowTsc;
    std::memcpy(rec.deviceIdBytes, deviceId, 32U);
    if (isDown) {
        perVkGi_[vk] = rec;
    }
    if (deviceKind == 1U) {
        mostRecentGiKb_ = rec;
    } else if (deviceKind == 2U) {
        mostRecentGiMouse_ = rec;
    }
    ReleaseSRWLockExclusive(&corrLock_);
}

void RemapEngine::ResolveAliasVidPidFromGi(const uint8_t giId[32], uint16_t& outVid, uint16_t& outPid) const noexcept {
    outVid = 0U;
    outPid = 0U;
    std::array<mask::input::PhysicalDeviceInfo, kMaxRawInventory> giList{};
    const int count = mask::input::CopyPhysicalDeviceInventory(giList);
    for (int i = 0; i < count; ++i) {
        if (std::memcmp(giList[static_cast<size_t>(i)].deviceIdBytes, giId, 32U) == 0) {
            outVid = giList[static_cast<size_t>(i)].vendorId;
            outPid = giList[static_cast<size_t>(i)].productId;
            return;
        }
    }
}

RemapEngine::CorrelatedDevice RemapEngine::GetCorrelatedDevice(
    uint8_t deviceKind,
    uint16_t vk,
    uint64_t nowTsc,
    uint64_t windowTsc
) const noexcept {
    CorrelatedDevice out{};
    auto isFresh = [nowTsc, windowTsc](uint64_t ts) noexcept -> bool {
        return (ts != 0ULL) && (nowTsc >= ts) && ((nowTsc - ts) <= windowTsc);
    };

    AcquireSRWLockShared(&corrLock_);
    if (deviceKind == 1U) {
        if (vk < 256U && perVkRaw_[vk].valid && isFresh(perVkRaw_[vk].timestampTsc)) {
            out.hasRawId  = true;
            out.vendorId  = perVkRaw_[vk].vendorId;
            out.productId = perVkRaw_[vk].productId;
            std::memcpy(out.rawIdBytes, perVkRaw_[vk].deviceIdBytes, 32U);
        } else if (mostRecentKbRaw_.valid && isFresh(mostRecentKbRaw_.timestampTsc)) {
            out.hasRawId  = true;
            out.vendorId  = mostRecentKbRaw_.vendorId;
            out.productId = mostRecentKbRaw_.productId;
            std::memcpy(out.rawIdBytes, mostRecentKbRaw_.deviceIdBytes, 32U);
        }

        if (vk < 256U && perVkGi_[vk].valid && isFresh(perVkGi_[vk].timestampTsc)) {
            out.hasGiId = true;
            std::memcpy(out.giIdBytes, perVkGi_[vk].deviceIdBytes, 32U);
        } else if (mostRecentGiKb_.valid && isFresh(mostRecentGiKb_.timestampTsc)) {
            out.hasGiId = true;
            std::memcpy(out.giIdBytes, mostRecentGiKb_.deviceIdBytes, 32U);
        }
    } else if (deviceKind == 2U) {
        if (mostRecentMouseRaw_.valid && isFresh(mostRecentMouseTsc_.load(std::memory_order_acquire))) {
            out.hasRawId  = true;
            out.vendorId  = mostRecentMouseRaw_.vendorId;
            out.productId = mostRecentMouseRaw_.productId;
            std::memcpy(out.rawIdBytes, mostRecentMouseRaw_.deviceIdBytes, 32U);
        }
        if (mostRecentGiMouse_.valid && isFresh(mostRecentGiMouse_.timestampTsc)) {
            out.hasGiId = true;
            std::memcpy(out.giIdBytes, mostRecentGiMouse_.deviceIdBytes, 32U);
        }
    }
    ReleaseSRWLockShared(&corrLock_);

    if (out.hasGiId && out.vendorId == 0U && out.productId == 0U) {
        ResolveAliasVidPidFromGi(out.giIdBytes, out.vendorId, out.productId);
    }
    if (out.hasRawId) {
        mask::input::FormatDeviceIdHex(out.rawIdBytes, out.rawIdHex);
    }
    if (out.hasGiId) {
        mask::input::FormatDeviceIdHex(out.giIdBytes, out.giIdHex);
    }
    return out;
}

bool RemapEngine::MatchesCorrelatedDevice(
    const mask::core::RemapRuleConfig& rule,
    const CorrelatedDevice& corr
) const noexcept {
    if (rule.anyDevice) {
        return true;
    }
    if (corr.hasRawId && std::memcmp(rule.deviceIdBytes, corr.rawIdBytes, 32U) == 0) {
        return true;
    }
    if (corr.hasGiId && std::memcmp(rule.deviceIdBytes, corr.giIdBytes, 32U) == 0) {
        return true;
    }

    if (corr.vendorId != 0U || corr.productId != 0U) {
        if (rule.deviceIdBytes[21] == 'M' && rule.deviceIdBytes[22] == 'R' && rule.deviceIdBytes[23] == 'W') {
            const uint16_t ruleVid = static_cast<uint16_t>(rule.deviceIdBytes[16]) |
                                     (static_cast<uint16_t>(rule.deviceIdBytes[17]) << 8);
            const uint16_t rulePid = static_cast<uint16_t>(rule.deviceIdBytes[18]) |
                                     (static_cast<uint16_t>(rule.deviceIdBytes[19]) << 8);
            if (ruleVid == corr.vendorId && rulePid == corr.productId) {
                return true;
            }
        }
    }

    if (!corr.hasRawId && !corr.hasGiId) {
        int matchingKindCount  = 0;
        bool ruleDevPresent    = false;
        const uint8_t wantKind = rule.deviceKind;
        AcquireSRWLockShared(&rawLock_);
        for (int i = 0; i < rawDeviceCount_; ++i) {
            const auto& d       = rawDevices_[static_cast<size_t>(i)];
            const bool kindMatch = (wantKind == 0U) ||
                                   (wantKind == 1U && d.isKeyboard) ||
                                   (wantKind == 2U && d.isMouse);
            if (kindMatch) {
                ++matchingKindCount;
            }
            if (std::memcmp(d.deviceIdBytes, rule.deviceIdBytes, 32U) == 0) {
                ruleDevPresent = true;
            }
        }
        ReleaseSRWLockShared(&rawLock_);
        if (ruleDevPresent && matchingKindCount == 1) {
            return true;
        }
    }

    return false;
}

bool RemapEngine::FindMatchingRule(
    uint16_t vk,
    uint8_t deviceKind,
    uint8_t activeLayer,
    bool unlocked,
    const CorrelatedDevice& corr,
    mask::core::RemapRuleConfig& outWinner
) const noexcept {
    bool hasCursorPos = false;
    POINT cursorPt{};

    bool foundExact    = false;
    bool foundFallback = false;
    mask::core::RemapRuleConfig exactRule{};
    mask::core::RemapRuleConfig fallbackRule{};

    auto scoreRule = [vk](const mask::core::RemapRuleConfig& r) noexcept -> int {
        int s = 0;
        if ((r.sourceVk & 0xFFU) == vk) s += 4;
        if (!r.anyDevice)                s += 2;
        if (r.monitorIndex >= 0)         s += 1;
        return s;
    };

    AcquireSRWLockShared(&ruleLock_);
    for (size_t i = 0; i < mask::core::kMaxRemapRules; ++i) {
        const auto& r = rules_[i];
        if (!r.enabled || !r.inUse) {
            continue;
        }
        if (!VkMatchesRuleSource(r.sourceVk, vk)) {
            continue;
        }
        if (r.deviceKind != 0U && r.deviceKind != deviceKind) {
            continue;
        }
        if (!MatchesCorrelatedDevice(r, corr)) {
            continue;
        }
        if (!MatchesUnlockPolicy(r.unlockPolicy, unlocked)) {
            continue;
        }

        const bool isExact    = (r.layerIndex == activeLayer);
        const bool isFallback = (activeLayer > 0U && r.layerIndex == 0U);
        if (!isExact && !isFallback) {
            continue;
        }

        const auto action = static_cast<mask::core::RemapLayerAction>(r.actionKind);
        if (action != mask::core::RemapLayerAction::WarpToMonitor && r.monitorIndex >= 0) {
            if (!hasCursorPos) {
                hasCursorPos = (GetCursorPos(&cursorPt) != FALSE);
            }
            if (!hasCursorPos || !IsPointInMonitor(cursorPt, r.monitorIndex)) {
                continue;
            }
        }

        if (isExact) {
            if (!foundExact || scoreRule(r) > scoreRule(exactRule)) {
                exactRule  = r;
                foundExact = true;
            }
        } else {
            if (!foundFallback || scoreRule(r) > scoreRule(fallbackRule)) {
                fallbackRule  = r;
                foundFallback = true;
            }
        }
    }
    ReleaseSRWLockShared(&ruleLock_);

    if (!foundExact && !foundFallback) {
        return false;
    }
    outWinner = foundExact ? exactRule : fallbackRule;
    return true;
}

bool RemapEngine::MatchesUnlockPolicy(uint8_t policyRaw, bool unlocked) noexcept {
    const auto policy = static_cast<mask::core::RemapUnlockPolicy>(policyRaw);
    switch (policy) {
    case mask::core::RemapUnlockPolicy::Always:       return true;
    case mask::core::RemapUnlockPolicy::WhenUnlocked: return unlocked;
    case mask::core::RemapUnlockPolicy::WhenLocked:   return !unlocked;
    default:                                          return true;
    }
}

bool RemapEngine::SameDevice(const ActiveRemapHold& h, const uint8_t deviceId[32]) noexcept {
    if (!h.hasDeviceId || deviceId == nullptr) {
        return true;
    }
    return std::memcmp(h.deviceId, deviceId, 32U) == 0;
}

bool RemapEngine::IsPointInMonitor(const POINT& pt, int8_t monitorIndex) const noexcept {
    if (monitorIndex < 0) {
        return true;
    }
    AcquireSRWLockShared(&monitorLock_);
    bool inside = false;
    if (monitorIndex < monitorCount_) {
        const auto& m = monitors_[static_cast<size_t>(monitorIndex)];
        inside        = (pt.x >= m.left && pt.x < m.right && pt.y >= m.top && pt.y < m.bottom);
    }
    ReleaseSRWLockShared(&monitorLock_);
    return inside;
}

bool RemapEngine::FindExistingHold(
    const uint8_t deviceId[32],
    uint16_t sourceVk,
    ActiveHoldInfo& outInfo
) const noexcept {
    AcquireSRWLockShared(&holdLock_);
    bool found = false;
    for (const auto& h : activeHolds_) {
        if (h.active && h.sourceVk == sourceVk && SameDevice(h, deviceId)) {
            outInfo.wasSuppressed = h.wasSuppressed;
            found                 = true;
            break;
        }
    }
    ReleaseSRWLockShared(&holdLock_);
    return found;
}

void RemapEngine::RecordActiveHold(
    const uint8_t deviceId[32],
    uint16_t sourceVk,
    uint16_t emittedTargetVk,
    uint8_t actionKind,
    uint8_t prevLayer,
    bool wasSuppressed
) noexcept {
    AcquireSRWLockExclusive(&holdLock_);
    for (auto& h : activeHolds_) {
        if (!h.active) {
            h.active        = true;
            h.hasDeviceId   = (deviceId != nullptr);
            h.wasSuppressed = wasSuppressed;
            if (deviceId != nullptr) {
                std::memcpy(h.deviceId, deviceId, 32U);
            } else {
                std::memset(h.deviceId, 0, 32U);
            }
            h.sourceVk        = sourceVk;
            h.emittedTargetVk = emittedTargetVk;
            h.actionKind      = actionKind;
            h.prevLayer       = prevLayer;
            break;
        }
    }
    ReleaseSRWLockExclusive(&holdLock_);
}

bool RemapEngine::HandleKeyRelease(
    const uint8_t deviceId[32],
    uint16_t sourceVk,
    uint64_t nowTsc,
    ActiveHoldInfo* outReleasedInfo
) noexcept {
    uint16_t releaseTargetVk = 0U;
    bool restoreLayer        = false;
    bool restoreCompiled     = false;
    uint8_t prevLayer        = 0U;
    uint32_t clearLayerBit   = 0U;
    bool foundHold           = false;
    bool wasSuppressed       = false;

    AcquireSRWLockExclusive(&holdLock_);
    size_t matchIdx = activeHolds_.size();
    for (size_t i = 0; i < activeHolds_.size(); ++i) {
        const auto& h = activeHolds_[i];
        if (h.active && h.sourceVk == sourceVk && SameDevice(h, deviceId)) {
            matchIdx = i;
            break;
        }
    }
    if (matchIdx == activeHolds_.size()) {
        for (size_t i = 0; i < activeHolds_.size(); ++i) {
            const auto& h = activeHolds_[i];
            if (h.active && h.sourceVk == sourceVk) {
                matchIdx = i;
                break;
            }
        }
    }

    if (matchIdx < activeHolds_.size()) {
        auto& h                  = activeHolds_[matchIdx];
        foundHold                = true;
        wasSuppressed            = h.wasSuppressed;
        const uint8_t kind       = h.actionKind;
        const uint16_t targetVk  = h.emittedTargetVk;
        const uint8_t savedLayer = h.prevLayer;
        const bool isCompiled    = h.isCompiledRule;
        const bool suppressOnly  = h.suppressOnly;
        const uint8_t tgtLayer   = h.targetLayer;
        h                        = ActiveRemapHold{};

        if (!suppressOnly &&
            kind == static_cast<uint8_t>(mask::core::RemapLayerAction::RemapKey) &&
            targetVk != 0U) {
            bool stillHeldElsewhere = false;
            for (const auto& other : activeHolds_) {
                if (other.active &&
                    !other.suppressOnly &&
                    other.actionKind == static_cast<uint8_t>(mask::core::RemapLayerAction::RemapKey) &&
                    other.emittedTargetVk == targetVk) {
                    stillHeldElsewhere = true;
                    break;
                }
            }
            if (!stillHeldElsewhere) {
                releaseTargetVk = targetVk;
            }
        } else if (kind == static_cast<uint8_t>(mask::core::RemapLayerAction::ShiftLayerHold)) {
            restoreLayer    = true;
            restoreCompiled = isCompiled;
            prevLayer       = savedLayer;
            if (isCompiled && tgtLayer > 0U && tgtLayer < mask::core::kMaxLayers) {
                bool otherHoldingLayer = false;
                for (const auto& other : activeHolds_) {
                    if (other.active &&
                        other.isCompiledRule &&
                        other.actionKind == static_cast<uint8_t>(mask::core::RemapLayerAction::ShiftLayerHold) &&
                        other.targetLayer == tgtLayer) {
                        otherHoldingLayer = true;
                        break;
                    }
                }
                if (!otherHoldingLayer) {
                    clearLayerBit = (1U << tgtLayer);
                }
            }
        }
    }
    ReleaseSRWLockExclusive(&holdLock_);

    if (outReleasedInfo != nullptr) {
        outReleasedInfo->wasSuppressed = wasSuppressed;
    }

    if (releaseTargetVk != 0U) {
        mask::core::AuxOutputCommand cmd{};
        cmd.timestampTsc = nowTsc;
        cmd.vk           = releaseTargetVk;
        cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp);
        if (sharedState_.auxOutputQueue.try_push(cmd)) {
            mask::input::WakeEngine();
        }
    }

    if (restoreLayer) {
        if (restoreCompiled) {
            uint32_t nextMask = sharedState_.activeLayerMask.load(std::memory_order_acquire) | 1U;
            if (clearLayerBit != 0U) {
                nextMask = (sharedState_.activeLayerMask.fetch_and(~clearLayerBit, std::memory_order_acq_rel) & ~clearLayerBit) | 1U;
                sharedState_.activeLayerMask.fetch_or(1U, std::memory_order_acq_rel);
            }
            unsigned long highest = 0;
            const uint8_t hl = _BitScanReverse(&highest, nextMask) ? static_cast<uint8_t>(highest) : 0U;
            sharedState_.activeRemapLayer.store(hl, std::memory_order_release);
        } else {
            sharedState_.activeRemapLayer.store(prevLayer, std::memory_order_release);
        }
        RecomputeSuppressedMask();
    }

    return foundHold;
}

void RemapEngine::ExecuteRuleOnDown(
    const mask::core::RemapRuleConfig& rule,
    const uint8_t deviceId[32],
    uint16_t sourceVk,
    uint8_t currentLayer,
    bool currentlyUnlocked,
    uint64_t nowTsc,
    bool wasSuppressed
) noexcept {
    const auto action = static_cast<mask::core::RemapLayerAction>(rule.actionKind);
    switch (action) {
    case mask::core::RemapLayerAction::RemapKey: {
        const uint16_t targetVk = static_cast<uint16_t>(rule.targetVk & 0xFFU);
        if (targetVk != 0U) {
            RecordActiveHold(deviceId, sourceVk, targetVk, rule.actionKind, currentLayer, wasSuppressed);
            mask::core::AuxOutputCommand cmd{};
            cmd.timestampTsc = nowTsc;
            cmd.vk           = targetVk;
            cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown);
            if (sharedState_.auxOutputQueue.try_push(cmd)) {
                mask::input::WakeEngine();
            }
        }
        break;
    }
    case mask::core::RemapLayerAction::BlockKey: {
        RecordActiveHold(deviceId, sourceVk, 0U, rule.actionKind, currentLayer, true);
        break;
    }
    case mask::core::RemapLayerAction::ShiftLayerHold: {
        const uint8_t nextLayer = static_cast<uint8_t>(rule.targetLayer % mask::core::kMaxRemapLayers);
        RecordActiveHold(deviceId, sourceVk, 0U, rule.actionKind, currentLayer, wasSuppressed);
        sharedState_.activeRemapLayer.store(nextLayer, std::memory_order_release);
        RecomputeSuppressedMask();
        break;
    }
    case mask::core::RemapLayerAction::ToggleLayer: {
        const uint8_t targetLayer = static_cast<uint8_t>(rule.targetLayer % mask::core::kMaxRemapLayers);
        const uint8_t nextLayer   = (currentLayer == targetLayer) ? 0U : targetLayer;
        RecordActiveHold(deviceId, sourceVk, 0U, rule.actionKind, currentLayer, wasSuppressed);
        sharedState_.activeRemapLayer.store(nextLayer, std::memory_order_release);
        RecomputeSuppressedMask();
        break;
    }
    case mask::core::RemapLayerAction::ToggleUnlockState: {
        RecordActiveHold(deviceId, sourceVk, 0U, rule.actionKind, currentLayer, wasSuppressed);
        sharedState_.remapUnlocked.store(!currentlyUnlocked, std::memory_order_release);
        RecomputeSuppressedMask();
        break;
    }
    case mask::core::RemapLayerAction::WarpToMonitor: {
        RecordActiveHold(deviceId, sourceVk, 0U, rule.actionKind, currentLayer, wasSuppressed);
        int32_t cx = 0;
        int32_t cy = 0;
        bool valid = false;
        AcquireSRWLockShared(&monitorLock_);
        if (monitorCount_ > 0) {
            int idx = (rule.monitorIndex >= 0) ? static_cast<int>(rule.monitorIndex) : 0;
            if (idx >= monitorCount_) {
                idx = monitorCount_ - 1;
            }
            const auto& m = monitors_[static_cast<size_t>(idx)];
            cx            = m.left + ((m.right - m.left) / 2);
            cy            = m.top + ((m.bottom - m.top) / 2);
            valid         = true;
        }
        ReleaseSRWLockShared(&monitorLock_);

        if (valid) {
            mask::core::AuxOutputCommand cmd{};
            cmd.timestampTsc = nowTsc;
            cmd.argX         = cx;
            cmd.argY         = cy;
            cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::MouseMoveAbs);
            if (sharedState_.auxOutputQueue.try_push(cmd)) {
                mask::input::WakeEngine();
            }
        }
        break;
    }
    default:
        break;
    }
}

} // namespace mask::remap
