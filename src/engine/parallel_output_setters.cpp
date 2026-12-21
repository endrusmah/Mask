// ParallelOutputHub hot path: lane push/notify, keyboard + gamepad batch builders and the
// per-device setters (keys, mouse delta/lock/absolute, seamless swap, gamepad mixing).
// Split from parallel_output_hub.cpp so the setters and the helpers they call share one TU.

#include "parallel_output_internal.hpp"

namespace mask::hid {

using namespace output_hub_internal;

namespace {

[[nodiscard]] inline uint16_t NormalizeHubVk(uint16_t vk) noexcept {
    return static_cast<uint16_t>(vk & 0xFFU);
}

[[nodiscard]] inline int32_t AbsI32(int32_t v) noexcept {
    return (v < 0) ? -v : v;
}

} // namespace

void ParallelOutputHub::NotifyLaneLocked(DeviceLane& lane, HANDLE wakeEvent, uint64_t count) noexcept {
    // The producer guard serializes increments. The SC store also orders
    // publication before checking the consumer's sleep flag.
    lane.enqueuedCount.store(lane.enqueuedCount.load(std::memory_order_relaxed) + count,
                             std::memory_order_seq_cst);
    if (lane.laneWaiting.load(std::memory_order_acquire) && wakeEvent != nullptr &&
        lane.laneWaiting.exchange(false, std::memory_order_acq_rel)) {
        (void)SetEvent(wakeEvent);
    }
}

uint64_t ParallelOutputHub::PendingEdges(uint16_t vk) const noexcept {
    const auto& lane = mask::input::InputDispatcher::IsMouseVirtualKey(vk) ? mouseLane_ : kbLane_;
    const auto done = lane.completedCount.load(std::memory_order_acquire);
    const auto sent = lane.enqueuedCount.load(std::memory_order_acquire);
    return sent > done ? sent - done : 0;
}

bool ParallelOutputHub::TapInstant(uint8_t worker, uint8_t tier, uint16_t vk, int32_t ruleIdx) noexcept {
    using mask::input::InputDispatcher;
    using mask::core::OutputBatchItem;
    if (worker >= kMaxHubWorkers || !vk || vk > 255U || InputDispatcher::IsWheelVirtualKey(vk))
        return false;
    const bool mouse = InputDispatcher::IsMouseVirtualKey(vk);
    const uint32_t bit = mouse ? mask::bridge::hm::VkToHMMouseButtonBit(vk) : 0U;
    if (mouse && !bit) return false;
    auto& guard = mouse ? mouseGuard_ : kbGuard_;
    auto& lane = mouse ? mouseLane_ : kbLane_;
    const HANDLE event = mouse ? mouseWakeEvent_ : kbWakeEvent_;
    AcquireSpin(guard);
    if (activeTier_[vk] != kHubUnheldTier) {
        ReleaseSpin(guard);
        return SetKeyDown(worker, tier, vk, ruleIdx) && SetKeyUp(worker, tier, vk, ruleIdx);
    }
    if (!lane.fifo.can_push_pair()) [[unlikely]] {
        if (event) (void)SetEvent(event);
        const auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds(32);
        do {
            if (!running_.load(std::memory_order_acquire) || std::chrono::steady_clock::now() >= limit) {
                ReleaseSpin(guard);
                return false;
            }
            for (unsigned spin = 0; spin < 128 && !lane.fifo.can_push_pair(); ++spin) _mm_pause();
            if (!lane.fifo.can_push_pair()) SwitchToThread();
        } while (!lane.fifo.can_push_pair());
    }
    const auto now = mask::timing::TimingEngine::ReadTsc();
    const bool sim = sharedState_.simulateOnly.load(std::memory_order_acquire);
    OutputBatchItem down{}, up{};
    if (mouse) {
        down = OutputBatchItem::MakeMouse(activeMouseButtons_ | bit, 0, 0, 0, 0, now, 0, ruleIdx, 0, sim);
        up = OutputBatchItem::MakeMouse(activeMouseButtons_, 0, 0, 0, 0, now, 0, ruleIdx, 0, sim);
    } else {
        const uint64_t exclude[4]{};
        auto& word = heldKbVkBits_[vk >> 6U];
        const auto saved = word;
        word |= 1ULL << (vk & 63U);
        down = BuildKeyboardBatchItemLocked(exclude, now, 0, ruleIdx, sim);
        word = saved;
        up = BuildKeyboardBatchItemLocked(exclude, now, 0, ruleIdx, sim);
    }
    down.SetTransition(true);
    up.SetTransition(true);
    up.SetRequireAck(true);
    if (!sim) {
        InputDispatcher::StampVirtualEchoToken(sharedState_, vk, true);
        InputDispatcher::StampVirtualEchoToken(sharedState_, vk, false);
        sharedState_.lastSyntheticHardwareWriteTsc.store(now, std::memory_order_release);
    }
    down.simulatedFlag |= kPairStart;
    const bool ok = lane.fifo.try_push_pair(down, up);
    down.simulatedFlag &= static_cast<uint8_t>(~kPairStart);
    if (ok) {
        NotifyLaneLocked(lane, event, 2);
        if (sharedState_.inspectorEnabled.load(std::memory_order_acquire)) {
            PushInspectorEvent(down);
            PushInspectorEvent(up);
        }
    }
    ReleaseSpin(guard);
    return ok;
}

bool ParallelOutputHub::PushToLaneLocked(
    DeviceLane& lane,
    HANDLE wakeEvent,
    const mask::core::OutputBatchItem& item
) noexcept {
    if (!lane.fifo.try_push(item)) [[unlikely]] {
        // The lane consumer never takes the compositor guard. Keep FIFO order
        // across competing producers, but bound stalls if the consumer stops.
        if (wakeEvent) (void)SetEvent(wakeEvent);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(32);
        do {
            if (!running_.load(std::memory_order_acquire) || std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            for (unsigned i = 0; i < 32; ++i) _mm_pause();
            (void)SwitchToThread();
        } while (!lane.fifo.try_push(item));
    }
    NotifyLaneLocked(lane, wakeEvent, 1ULL);
    if (sharedState_.inspectorEnabled.load(std::memory_order_acquire)) {
        PushInspectorEvent(item);
    }
    return true;
}

mask::core::OutputBatchItem ParallelOutputHub::BuildKeyboardBatchItemLocked(
    const uint64_t excludeMask[4],
    uint64_t nowTsc,
    uint64_t benchToken,
    int32_t ruleIdx,
    bool isSim
) const noexcept {
    uint8_t modifiersMask = 0U;
    std::array<uint8_t, 6> keys{};
    uint8_t keyCount = 0U;

    for (size_t w = 0U; w < 4U; ++w) {
        uint64_t bits = heldKbVkBits_[w] & ~excludeMask[w];
        while (bits != 0ULL) {
            const uint32_t bitIdx = FirstSetBitIndex64(bits);
            bits &= (bits - 1ULL);
            const uint16_t vk = static_cast<uint16_t>((w << 6U) | bitIdx);
            const uint16_t packed = kVkToHidAndMod[vk];
            const uint8_t modBit = static_cast<uint8_t>(packed >> 8U);
            if (modBit != 0U) {
                modifiersMask = static_cast<uint8_t>(modifiersMask | modBit);
            } else {
                const uint8_t hidKey = static_cast<uint8_t>(packed & 0xFFU);
                if (hidKey != 0U && keyCount < 6U) {
                    bool dup = false;
                    for (uint8_t k = 0U; k < keyCount; ++k) {
                        if (keys[k] == hidKey) {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup) {
                        keys[keyCount++] = hidKey;
                    }
                }
            }
        }
    }

    return mask::core::OutputBatchItem::MakeKeyboard(
        modifiersMask,
        keys.data(),
        keyCount,
        nowTsc,
        benchToken,
        ruleIdx,
        0U,
        isSim
    );
}

mask::core::OutputBatchItem ParallelOutputHub::BuildGamepadMergedItemLocked(
    uint64_t nowTsc,
    int32_t ruleIdx,
    bool isSim,
    bool& outAnyActive
) const noexcept {
    outAnyActive = false;
    uint16_t mergedButtons = 0U;

    uint8_t bestLtTier = 0U;
    uint8_t mergedLt   = 0U;
    uint8_t bestRtTier = 0U;
    uint8_t mergedRt   = 0U;

    uint8_t bestLxTier = 0U;
    int16_t mergedLx   = 0;
    uint8_t bestLyTier = 0U;
    int16_t mergedLy   = 0;
    uint8_t bestRxTier = 0U;
    int16_t mergedRx   = 0;
    uint8_t bestRyTier = 0U;
    int16_t mergedRy   = 0;

    for (size_t i = 0U; i < kMaxHubWorkers; ++i) {
        const GamepadContribution& gp = gamepadSlots_[i];
        if (!gp.active) {
            continue;
        }
        outAnyActive = true;
        mergedButtons = static_cast<uint16_t>(mergedButtons | gp.buttons);

        if (gp.lt != 0U) {
            if (mergedLt == 0U || gp.tier > bestLtTier || (gp.tier == bestLtTier && gp.lt > mergedLt)) {
                bestLtTier = gp.tier;
                mergedLt   = gp.lt;
            }
        }
        if (gp.rt != 0U) {
            if (mergedRt == 0U || gp.tier > bestRtTier || (gp.tier == bestRtTier && gp.rt > mergedRt)) {
                bestRtTier = gp.tier;
                mergedRt   = gp.rt;
            }
        }
        if (gp.lx != 0) {
            if (mergedLx == 0 || gp.tier > bestLxTier ||
                (gp.tier == bestLxTier && AbsI32(gp.lx) > AbsI32(mergedLx))) {
                bestLxTier = gp.tier;
                mergedLx   = gp.lx;
            }
        }
        if (gp.ly != 0) {
            if (mergedLy == 0 || gp.tier > bestLyTier ||
                (gp.tier == bestLyTier && AbsI32(gp.ly) > AbsI32(mergedLy))) {
                bestLyTier = gp.tier;
                mergedLy   = gp.ly;
            }
        }
        if (gp.rx != 0) {
            if (mergedRx == 0 || gp.tier > bestRxTier ||
                (gp.tier == bestRxTier && AbsI32(gp.rx) > AbsI32(mergedRx))) {
                bestRxTier = gp.tier;
                mergedRx   = gp.rx;
            }
        }
        if (gp.ry != 0) {
            if (mergedRy == 0 || gp.tier > bestRyTier ||
                (gp.tier == bestRyTier && AbsI32(gp.ry) > AbsI32(mergedRy))) {
                bestRyTier = gp.tier;
                mergedRy   = gp.ry;
            }
        }
    }

    return mask::core::OutputBatchItem::MakeGamepad(
        mergedButtons,
        mergedLt,
        mergedRt,
        mergedLx,
        mergedLy,
        mergedRx,
        mergedRy,
        nowTsc,
        0ULL,
        ruleIdx,
        0U,
        isSim
    );
}

bool ParallelOutputHub::SetKeyDown(
    uint8_t workerId,
    uint8_t tier,
    uint16_t vk,
    int32_t ruleIdx,
    uint64_t benchToken
) noexcept {
    if (workerId >= kMaxHubWorkers) {
        return false;
    }
    const uint16_t normVk = NormalizeHubVk(vk);
    if (normVk == 0U) {
        return false;
    }
    const uint8_t clampedTier = ClampTier(tier);
    const uint64_t workerBit  = (1ULL << workerId);
    const uint64_t nowTsc     = mask::timing::TimingEngine::ReadTsc();
    const bool isSim          = sharedState_.simulateOnly.load(std::memory_order_acquire);

    if (mask::input::InputDispatcher::IsMouseVirtualKey(normVk)) {
        AcquireSpin(mouseGuard_);

        if (mask::input::InputDispatcher::IsWheelVirtualKey(normVk)) {
            const uint8_t highestLockTier = HighestOwnerTier(mouseLockOwners_);
            if (highestLockTier != kHubUnheldTier && highestLockTier > clampedTier) {
                ReleaseSpin(mouseGuard_);
                return false;
            }
            if (!isSim) {
                sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
            }
            const int32_t wheelDelta = (normVk == mask::core::kVkWheelUp) ? 1 : -1;
            const mask::core::OutputBatchItem wheelItem = mask::core::OutputBatchItem::MakeMouse(
                activeMouseButtons_, 0, 0, wheelDelta, 0, nowTsc, benchToken, ruleIdx, 0U, isSim);
            const bool ok = PushToLaneLocked(mouseLane_, mouseWakeEvent_, wheelItem);
            ReleaseSpin(mouseGuard_);
            return ok;
        }

        const uint32_t btnBit = mask::bridge::hm::VkToHMMouseButtonBit(normVk);
        if (btnBit == 0U) {
            ReleaseSpin(mouseGuard_);
            return false;
        }

        const uint8_t prevTier = activeTier_[normVk];
        tierOwners_[normVk][clampedTier] |= workerBit;

        bool ok = true;
        if (prevTier == kHubUnheldTier) {
            activeTier_[normVk] = clampedTier;
            activeMouseButtons_ |= btnBit;
            sharedState_.syntheticHeldState[normVk].store(1U, std::memory_order_release);
            sharedState_.activeMouseButtonMask.store(activeMouseButtons_, std::memory_order_release);
            if (!isSim) {
                mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, normVk, true);
                sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
            }
            mask::core::OutputBatchItem pressItem = mask::core::OutputBatchItem::MakeMouse(
                activeMouseButtons_, 0, 0, 0, 0, nowTsc, benchToken, ruleIdx, 0U, isSim);
            pressItem.SetTransition(true);
            ok = PushToLaneLocked(mouseLane_, mouseWakeEvent_, pressItem);
        } else if (clampedTier > prevTier) {
            activeTier_[normVk] = clampedTier;
            if (!isSim) {
                mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, normVk, true);
                sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
            }
            mask::core::OutputBatchItem relItem = mask::core::OutputBatchItem::MakeMouse(
                activeMouseButtons_ & ~btnBit, 0, 0, 0, 0, nowTsc, 0ULL, ruleIdx, 0U, isSim);
            relItem.SetTransition(true);
            relItem.SetRequireAck(true);

            mask::core::OutputBatchItem pressItem = mask::core::OutputBatchItem::MakeMouse(
                activeMouseButtons_, 0, 0, 0, 0, nowTsc, benchToken, ruleIdx, 0U, isSim);
            pressItem.SetTransition(true);

            ok = PushToLaneLocked(mouseLane_, mouseWakeEvent_, relItem) &&
                 PushToLaneLocked(mouseLane_, mouseWakeEvent_, pressItem);
        }

        ReleaseSpin(mouseGuard_);
        return ok;
    }

    // Keyboard lane
    AcquireSpin(kbGuard_);
    const uint8_t prevTier = activeTier_[normVk];
    tierOwners_[normVk][clampedTier] |= workerBit;

    bool ok = true;
    if (prevTier == kHubUnheldTier) {
        activeTier_[normVk] = clampedTier;
        heldKbVkBits_[normVk >> 6U] |= (1ULL << (normVk & 63U));
        sharedState_.syntheticHeldState[normVk].store(1U, std::memory_order_release);
        sharedState_.syntheticKeyBits[normVk >> 6U].fetch_or(
            1ULL << (normVk & 63U), std::memory_order_acq_rel);
        if (!isSim) {
            mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, normVk, true);
            sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
        }
        const uint64_t noExclude[4]{};
        mask::core::OutputBatchItem pressItem = BuildKeyboardBatchItemLocked(
            noExclude, nowTsc, benchToken, ruleIdx, isSim);
        pressItem.SetTransition(true);
        sharedState_.activeKeyModifierMask.store(pressItem.modifiersMask, std::memory_order_release);
        ok = PushToLaneLocked(kbLane_, kbWakeEvent_, pressItem);
    } else if (clampedTier > prevTier) {
        activeTier_[normVk] = clampedTier;
        if (!isSim) {
            mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, normVk, true);
            sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
        }
        uint64_t excludeMask[4]{};
        excludeMask[normVk >> 6U] = (1ULL << (normVk & 63U));
        mask::core::OutputBatchItem relItem = BuildKeyboardBatchItemLocked(
            excludeMask, nowTsc, 0ULL, ruleIdx, isSim);
        relItem.SetTransition(true);
        relItem.SetRequireAck(true);

        const uint64_t noExclude[4]{};
        mask::core::OutputBatchItem pressItem = BuildKeyboardBatchItemLocked(
            noExclude, nowTsc, benchToken, ruleIdx, isSim);
        pressItem.SetTransition(true);
        sharedState_.activeKeyModifierMask.store(pressItem.modifiersMask, std::memory_order_release);

        ok = PushToLaneLocked(kbLane_, kbWakeEvent_, relItem) &&
             PushToLaneLocked(kbLane_, kbWakeEvent_, pressItem);
    }

    ReleaseSpin(kbGuard_);
    return ok;
}

bool ParallelOutputHub::SetKeyUp(
    uint8_t workerId,
    uint8_t tier,
    uint16_t vk,
    int32_t ruleIdx,
    uint64_t benchToken
) noexcept {
    if (workerId >= kMaxHubWorkers) {
        return false;
    }
    const uint16_t normVk = NormalizeHubVk(vk);
    if (normVk == 0U) {
        return false;
    }
    const uint8_t clampedTier = ClampTier(tier);
    const uint64_t workerBit  = (1ULL << workerId);
    const uint64_t nowTsc     = mask::timing::TimingEngine::ReadTsc();
    const bool isSim          = sharedState_.simulateOnly.load(std::memory_order_acquire);

    if (mask::input::InputDispatcher::IsMouseVirtualKey(normVk)) {
        if (mask::input::InputDispatcher::IsWheelVirtualKey(normVk)) {
            return true; // Wheel is a transient pulse with no held bit
        }

        const uint32_t btnBit = mask::bridge::hm::VkToHMMouseButtonBit(normVk);
        if (btnBit == 0U) {
            return false;
        }

        AcquireSpin(mouseGuard_);
        const uint8_t prevTier = activeTier_[normVk];
        tierOwners_[normVk][clampedTier] &= ~workerBit;
        const uint8_t newHighestTier = HighestOwnerTier(tierOwners_[normVk]);

        bool ok = true;
        if (prevTier != kHubUnheldTier) {
            if (newHighestTier == kHubUnheldTier) {
                activeTier_[normVk] = kHubUnheldTier;
                activeMouseButtons_ &= ~btnBit;
                sharedState_.syntheticHeldState[normVk].store(0U, std::memory_order_release);
                sharedState_.activeMouseButtonMask.store(activeMouseButtons_, std::memory_order_release);
                if (!isSim) {
                    mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, normVk, false);
                    sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
                }
                mask::core::OutputBatchItem relItem = mask::core::OutputBatchItem::MakeMouse(
                    activeMouseButtons_, 0, 0, 0, 0, nowTsc, benchToken, ruleIdx, 0U, isSim);
                relItem.SetTransition(true);
                ok = PushToLaneLocked(mouseLane_, mouseWakeEvent_, relItem);
            } else if (newHighestTier < prevTier) {
                activeTier_[normVk] = newHighestTier;
                if (!isSim) {
                    mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, normVk, false);
                    sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
                }
                mask::core::OutputBatchItem relItem = mask::core::OutputBatchItem::MakeMouse(
                    activeMouseButtons_ & ~btnBit, 0, 0, 0, 0, nowTsc, 0ULL, ruleIdx, 0U, isSim);
                relItem.SetTransition(true);
                relItem.SetRequireAck(true);

                mask::core::OutputBatchItem pressItem = mask::core::OutputBatchItem::MakeMouse(
                    activeMouseButtons_, 0, 0, 0, 0, nowTsc, benchToken, ruleIdx, 0U, isSim);
                pressItem.SetTransition(true);

                ok = PushToLaneLocked(mouseLane_, mouseWakeEvent_, relItem) &&
                     PushToLaneLocked(mouseLane_, mouseWakeEvent_, pressItem);
            }
        }

        ReleaseSpin(mouseGuard_);
        return ok;
    }

    // Keyboard lane
    AcquireSpin(kbGuard_);
    const uint8_t prevTier = activeTier_[normVk];
    tierOwners_[normVk][clampedTier] &= ~workerBit;
    const uint8_t newHighestTier = HighestOwnerTier(tierOwners_[normVk]);

    bool ok = true;
    if (prevTier != kHubUnheldTier) {
        if (newHighestTier == kHubUnheldTier) {
            activeTier_[normVk] = kHubUnheldTier;
            heldKbVkBits_[normVk >> 6U] &= ~(1ULL << (normVk & 63U));
            sharedState_.syntheticHeldState[normVk].store(0U, std::memory_order_release);
            sharedState_.syntheticKeyBits[normVk >> 6U].fetch_and(
                ~(1ULL << (normVk & 63U)), std::memory_order_acq_rel);
            if (!isSim) {
                mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, normVk, false);
                sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
            }
            const uint64_t noExclude[4]{};
            mask::core::OutputBatchItem relItem = BuildKeyboardBatchItemLocked(
                noExclude, nowTsc, benchToken, ruleIdx, isSim);
            relItem.SetTransition(true);
            sharedState_.activeKeyModifierMask.store(relItem.modifiersMask, std::memory_order_release);
            ok = PushToLaneLocked(kbLane_, kbWakeEvent_, relItem);
        } else if (newHighestTier < prevTier) {
            activeTier_[normVk] = newHighestTier;
            if (!isSim) {
                mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, normVk, false);
                sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
            }
            uint64_t excludeMask[4]{};
            excludeMask[normVk >> 6U] = (1ULL << (normVk & 63U));
            mask::core::OutputBatchItem relItem = BuildKeyboardBatchItemLocked(
                excludeMask, nowTsc, 0ULL, ruleIdx, isSim);
            relItem.SetTransition(true);
            relItem.SetRequireAck(true);

            const uint64_t noExclude[4]{};
            mask::core::OutputBatchItem pressItem = BuildKeyboardBatchItemLocked(
                noExclude, nowTsc, benchToken, ruleIdx, isSim);
            pressItem.SetTransition(true);
            sharedState_.activeKeyModifierMask.store(pressItem.modifiersMask, std::memory_order_release);

            ok = PushToLaneLocked(kbLane_, kbWakeEvent_, relItem) &&
                 PushToLaneLocked(kbLane_, kbWakeEvent_, pressItem);
        }
    }

    ReleaseSpin(kbGuard_);
    return ok;
}

bool ParallelOutputHub::SetMouseDelta(
    uint8_t workerId,
    uint8_t tier,
    int32_t dx,
    int32_t dy,
    int32_t wheel,
    int32_t pan,
    int32_t ruleIdx,
    uint64_t benchToken
) noexcept {
    if (workerId >= kMaxHubWorkers) {
        return false;
    }
    if (dx == 0 && dy == 0 && wheel == 0 && pan == 0 && benchToken == 0ULL) {
        return true;
    }

    const uint8_t clampedTier = ClampTier(tier);
    const uint64_t nowTsc     = mask::timing::TimingEngine::ReadTsc();
    const bool isSim          = sharedState_.simulateOnly.load(std::memory_order_acquire);

    AcquireSpin(mouseGuard_);
    const uint8_t highestLockTier = HighestOwnerTier(mouseLockOwners_);
    if (highestLockTier != kHubUnheldTier && highestLockTier > clampedTier) {
        ReleaseSpin(mouseGuard_);
        return false;
    }
    if (!isSim && (wheel != 0 || pan != 0)) {
        sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
    }
    const mask::core::OutputBatchItem item = mask::core::OutputBatchItem::MakeMouse(
        activeMouseButtons_, dx, dy, wheel, pan, nowTsc, benchToken, ruleIdx, 0U, isSim);
    const bool ok = PushToLaneLocked(mouseLane_, mouseWakeEvent_, item);
    ReleaseSpin(mouseGuard_);
    return ok;
}

void ParallelOutputHub::SetExclusiveMouseLock(
    uint8_t workerId,
    uint8_t tier,
    bool locked
) noexcept {
    if (workerId >= kMaxHubWorkers) {
        return;
    }
    const uint8_t clampedTier = ClampTier(tier);
    const uint64_t workerBit  = (1ULL << workerId);

    AcquireSpin(mouseGuard_);
    if (locked) {
        mouseLockOwners_[clampedTier] |= workerBit;
    } else {
        mouseLockOwners_[clampedTier] &= ~workerBit;
    }
    ReleaseSpin(mouseGuard_);
}

bool ParallelOutputHub::SetAbsoluteCursorMove(
    uint8_t workerId,
    uint8_t tier,
    int32_t screenX,
    int32_t screenY,
    int32_t ruleIdx
) noexcept {
    if (workerId >= kMaxHubWorkers) {
        return false;
    }
    const uint8_t clampedTier = ClampTier(tier);

    const int32_t vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int32_t vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int32_t vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int32_t vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);

    int32_t targetX = screenX;
    int32_t targetY = screenY;
    if (vw > 0 && vh > 0) {
        targetX = std::clamp<int32_t>(targetX, vx, vx + vw - 1);
        targetY = std::clamp<int32_t>(targetY, vy, vy + vh - 1);
    }

    const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
    const bool isSim      = sharedState_.simulateOnly.load(std::memory_order_acquire);

    AcquireSpin(mouseGuard_);
    const uint8_t highestLockTier = HighestOwnerTier(mouseLockOwners_);
    if (highestLockTier != kHubUnheldTier && highestLockTier > clampedTier) {
        ReleaseSpin(mouseGuard_);
        return false;
    }
    const uint32_t buttonsSnapshot = activeMouseButtons_;
    if (isSim) {
        const mask::core::OutputBatchItem simItem = mask::core::OutputBatchItem::MakeMouse(
            buttonsSnapshot, 0, 0, 0, 0, nowTsc, 0ULL, ruleIdx, 0U, true);
        const bool ok = PushToLaneLocked(mouseLane_, mouseWakeEvent_, simItem);
        ReleaseSpin(mouseGuard_);
        return ok;
    }
    ReleaseSpin(mouseGuard_);

    const BOOL moved = SetCursorPos(targetX, targetY);
    if (NativeHidTransport::Instance().AreControllersLive() ||
        sharedState_.benchDryRunOutput.load(std::memory_order_relaxed)) {
        AcquireSpin(mouseGuard_);
        sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
        const mask::core::OutputBatchItem item = mask::core::OutputBatchItem::MakeMouse(
            activeMouseButtons_, 0, 0, 0, 0, nowTsc, 0ULL, ruleIdx, 0U, false);
        const bool hidOk = PushToLaneLocked(mouseLane_, mouseWakeEvent_, item);
        ReleaseSpin(mouseGuard_);
        return (moved != FALSE) && hidOk;
    }
    return moved != FALSE;
}

bool ParallelOutputHub::SetSeamlessSwap(
    uint8_t workerId,
    uint8_t tier,
    uint16_t releaseVk,
    uint16_t pressVk,
    int32_t ruleIdx
) noexcept {
    if (workerId >= kMaxHubWorkers) {
        return false;
    }
    const uint16_t relVk = NormalizeHubVk(releaseVk);
    const uint16_t prsVk = NormalizeHubVk(pressVk);
    if (relVk == prsVk) {
        return mask::input::InputDispatcher::IsWheelVirtualKey(prsVk)
            ? SetKeyDown(workerId, tier, prsVk, ruleIdx)
            : true;
    }
    if (relVk == 0U) {
        return SetKeyDown(workerId, tier, prsVk, ruleIdx);
    }
    if (prsVk == 0U) {
        return SetKeyUp(workerId, tier, relVk, ruleIdx);
    }

    const bool relMouse = mask::input::InputDispatcher::IsMouseVirtualKey(relVk);
    const bool prsMouse = mask::input::InputDispatcher::IsMouseVirtualKey(prsVk);
    if (relMouse != prsMouse) {
        // Different devices: press first so there is no gap, then release.
        const bool pressed  = SetKeyDown(workerId, tier, prsVk, ruleIdx);
        const bool released = SetKeyUp(workerId, tier, relVk, ruleIdx);
        return pressed && released;
    }

    const uint8_t clampedTier = ClampTier(tier);
    const uint64_t workerBit  = (1ULL << workerId);
    const uint64_t nowTsc     = mask::timing::TimingEngine::ReadTsc();
    const bool isSim          = sharedState_.simulateOnly.load(std::memory_order_acquire);

    if (relMouse) {
        // Both mouse on same device
        const bool relWheel = mask::input::InputDispatcher::IsWheelVirtualKey(relVk);
        const bool prsWheel = mask::input::InputDispatcher::IsWheelVirtualKey(prsVk);
        const uint32_t relBtnBit = relWheel ? 0U : mask::bridge::hm::VkToHMMouseButtonBit(relVk);
        const uint32_t prsBtnBit = prsWheel ? 0U : mask::bridge::hm::VkToHMMouseButtonBit(prsVk);
        if ((!relWheel && relBtnBit == 0U) || (!prsWheel && prsBtnBit == 0U)) {
            return false;
        }

        AcquireSpin(mouseGuard_);
        uint32_t edgeMask = 0U;

        if (!relWheel) {
            const uint8_t prevRelTier = activeTier_[relVk];
            tierOwners_[relVk][clampedTier] &= ~workerBit;
            const uint8_t newRelTier = HighestOwnerTier(tierOwners_[relVk]);
            if (prevRelTier != kHubUnheldTier) {
                if (newRelTier == kHubUnheldTier) {
                    activeTier_[relVk] = kHubUnheldTier;
                    activeMouseButtons_ &= ~relBtnBit;
                    sharedState_.syntheticHeldState[relVk].store(0U, std::memory_order_release);
                    if (!isSim) {
                        mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, relVk, false);
                    }
                } else if (newRelTier < prevRelTier) {
                    activeTier_[relVk] = newRelTier;
                    edgeMask |= relBtnBit;
                    if (!isSim) {
                        mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, relVk, false);
                    }
                }
            }
        }

        int32_t wheelDelta = 0;
        if (prsWheel) {
            wheelDelta = (prsVk == mask::core::kVkWheelUp) ? 1 : -1;
        } else {
            const uint8_t prevPrsTier = activeTier_[prsVk];
            tierOwners_[prsVk][clampedTier] |= workerBit;
            if (prevPrsTier == kHubUnheldTier) {
                activeTier_[prsVk] = clampedTier;
                activeMouseButtons_ |= prsBtnBit;
                sharedState_.syntheticHeldState[prsVk].store(1U, std::memory_order_release);
                if (!isSim) {
                    mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, prsVk, true);
                }
            } else if (clampedTier > prevPrsTier) {
                activeTier_[prsVk] = clampedTier;
                edgeMask |= prsBtnBit;
                if (!isSim) {
                    mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, prsVk, true);
                }
            }
        }

        sharedState_.activeMouseButtonMask.store(activeMouseButtons_, std::memory_order_release);
        if (!isSim) {
            sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
        }

        bool ok = true;
        if (edgeMask != 0U) {
            mask::core::OutputBatchItem preRel = mask::core::OutputBatchItem::MakeMouse(
                activeMouseButtons_ & ~edgeMask, 0, 0, 0, 0, nowTsc, 0ULL, ruleIdx, 0U, isSim);
            preRel.SetTransition(true);
            preRel.SetRequireAck(true);
            ok = PushToLaneLocked(mouseLane_, mouseWakeEvent_, preRel);
        }

        mask::core::OutputBatchItem swapItem = mask::core::OutputBatchItem::MakeMouse(
            activeMouseButtons_, 0, 0, wheelDelta, 0, nowTsc, 0ULL, ruleIdx, 0U, isSim);
        swapItem.SetTransition(true);
        ok = ok && PushToLaneLocked(mouseLane_, mouseWakeEvent_, swapItem);

        ReleaseSpin(mouseGuard_);
        return ok;
    }

    // Both keyboard on same device (atomic single-frame swap for SOCD)
    AcquireSpin(kbGuard_);
    uint64_t edgeExclude[4]{};
    bool needPreEdge = false;

    const uint8_t prevRelTier = activeTier_[relVk];
    tierOwners_[relVk][clampedTier] &= ~workerBit;
    const uint8_t newRelTier = HighestOwnerTier(tierOwners_[relVk]);
    if (prevRelTier != kHubUnheldTier) {
        if (newRelTier == kHubUnheldTier) {
            activeTier_[relVk] = kHubUnheldTier;
            heldKbVkBits_[relVk >> 6U] &= ~(1ULL << (relVk & 63U));
            sharedState_.syntheticHeldState[relVk].store(0U, std::memory_order_release);
            sharedState_.syntheticKeyBits[relVk >> 6U].fetch_and(
                ~(1ULL << (relVk & 63U)), std::memory_order_acq_rel);
            if (!isSim) {
                mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, relVk, false);
            }
        } else if (newRelTier < prevRelTier) {
            activeTier_[relVk] = newRelTier;
            edgeExclude[relVk >> 6U] |= (1ULL << (relVk & 63U));
            needPreEdge = true;
            if (!isSim) {
                mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, relVk, false);
            }
        }
    }

    const uint8_t prevPrsTier = activeTier_[prsVk];
    tierOwners_[prsVk][clampedTier] |= workerBit;
    if (prevPrsTier == kHubUnheldTier) {
        activeTier_[prsVk] = clampedTier;
        heldKbVkBits_[prsVk >> 6U] |= (1ULL << (prsVk & 63U));
        sharedState_.syntheticHeldState[prsVk].store(1U, std::memory_order_release);
        sharedState_.syntheticKeyBits[prsVk >> 6U].fetch_or(
            1ULL << (prsVk & 63U), std::memory_order_acq_rel);
        if (!isSim) {
            mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, prsVk, true);
        }
    } else if (clampedTier > prevPrsTier) {
        activeTier_[prsVk] = clampedTier;
        edgeExclude[prsVk >> 6U] |= (1ULL << (prsVk & 63U));
        needPreEdge = true;
        if (!isSim) {
            mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, prsVk, true);
        }
    }

    if (!isSim) {
        sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
    }

    bool ok = true;
    if (needPreEdge) {
        mask::core::OutputBatchItem preRel = BuildKeyboardBatchItemLocked(
            edgeExclude, nowTsc, 0ULL, ruleIdx, isSim);
        preRel.SetTransition(true);
        preRel.SetRequireAck(true);
        ok = PushToLaneLocked(kbLane_, kbWakeEvent_, preRel);
    }

    const uint64_t noExclude[4]{};
    mask::core::OutputBatchItem swapItem = BuildKeyboardBatchItemLocked(
        noExclude, nowTsc, 0ULL, ruleIdx, isSim);
    swapItem.SetTransition(true);
    sharedState_.activeKeyModifierMask.store(swapItem.modifiersMask, std::memory_order_release);
    ok = ok && PushToLaneLocked(kbLane_, kbWakeEvent_, swapItem);

    ReleaseSpin(kbGuard_);
    return ok;
}

bool ParallelOutputHub::SetGamepadContribution(
    uint8_t workerId,
    uint8_t tier,
    uint16_t buttons,
    uint8_t lt,
    uint8_t rt,
    int16_t lx,
    int16_t ly,
    int16_t rx,
    int16_t ry,
    bool active,
    int32_t ruleIdx
) noexcept {
    if (workerId >= kMaxHubWorkers) {
        return false;
    }
    const uint8_t clampedTier = ClampTier(tier);
    const uint64_t nowTsc     = mask::timing::TimingEngine::ReadTsc();
    const bool isSim          = sharedState_.simulateOnly.load(std::memory_order_acquire);

    AcquireSpin(gamepadGuard_);
    GamepadContribution& slot = gamepadSlots_[workerId];
    if (active) {
        slot.active  = true;
        slot.tier    = clampedTier;
        slot.buttons = buttons;
        slot.lt      = lt;
        slot.rt      = rt;
        slot.lx      = lx;
        slot.ly      = ly;
        slot.rx      = rx;
        slot.ry      = ry;
    } else {
        slot = GamepadContribution{};
    }

    bool anyActive = false;
    mask::core::OutputBatchItem item = BuildGamepadMergedItemLocked(nowTsc, ruleIdx, isSim, anyActive);
    if (!anyActive && !gamepadPreviouslyActive_) {
        ReleaseSpin(gamepadGuard_);
        return true;
    }

    const bool wasActive = gamepadPreviouslyActive_;
    gamepadPreviouslyActive_ = anyActive;
    item.SetTransition(anyActive != wasActive);

    if (!isSim) {
        sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
    }
    const bool ok = PushToLaneLocked(gamepadLane_, gamepadWakeEvent_, item);
    ReleaseSpin(gamepadGuard_);
    return ok;
}

} // namespace mask::hid
