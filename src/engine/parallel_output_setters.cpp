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
    if (!lane.laneWaiting.load(std::memory_order_acquire)) return;
    if (wakeEvent != nullptr &&
        lane.laneWaiting.exchange(false, std::memory_order_acq_rel)) {
        (void)SetEvent(wakeEvent);
    }
}

uint64_t ParallelOutputHub::PendingEdges(uint16_t vk, KeySend send) const noexcept {
    const auto& lane = mask::input::InputDispatcher::IsMouseVirtualKey(vk) ? mouseLane_
        : (ResolveSend(send) == KeySend::Device ? kbLane_ : winKeyLane_);
    const auto done = lane.completedCount.load(std::memory_order_acquire);
    const auto sent = lane.enqueuedCount.load(std::memory_order_acquire);
    return sent > done ? sent - done : 0;
}

KeySend ParallelOutputHub::ResolveSend(KeySend send) noexcept {
    if (send != KeySend::Settings) return send;
    return NativeHidTransport::Instance().WindowsInputOn() ? KeySend::Windows : KeySend::Device;
}

// A worker has only its own rule to delay, so it sits out a full lane for up to ~250 ms (32 ms a try).
constexpr int kFullLaneRetries = 7;

void ParallelOutputHub::CountRejectedPress(uint16_t vk) noexcept {
    NativeHidTransport::Instance().CountRejected(
        mask::input::InputDispatcher::IsMouseVirtualKey(vk) ? HidDeviceRole::Mouse : HidDeviceRole::Keyboard);
}

bool ParallelOutputHub::AcquireWithRoom(
    std::atomic_flag& guard, DeviceLane& lane, HANDLE wakeEvent, size_t need, bool release, uint8_t workerId) noexcept {
    const size_t want = need + (release ? 0U : kHubReleaseReserve);
    AcquireSpin(guard);
    if (lane.fifo.has_room(want)) [[likely]] return true;

    // Wait without the guard: a stop must be able to take it at any moment. The coordinator serves
    // every rule, so it only waits briefly for a press.
    const uint64_t limitUs = release ? 32'000ULL : (workerId >= kHubWorkerLegacyCoord ? 500ULL : 32'000ULL);
    const uint64_t start = mask::timing::TimingEngine::ReadTsc();
    const uint64_t limit = timingEngine_.MicrosecondsToTsc(limitUs);
    for (;;) {
        ReleaseSpin(guard);
        if (wakeEvent != nullptr && lane.laneWaiting.load(std::memory_order_acquire)) (void)SetEvent(wakeEvent);
        if (!running_.load(std::memory_order_acquire) ||
            mask::timing::TimingEngine::ReadTsc() - start >= limit) return false;
        for (unsigned i = 0; i < 64U; ++i) _mm_pause();
        (void)SwitchToThread();
        AcquireSpin(guard);
        if (lane.fifo.has_room(want)) return true;
    }
}

// One key change touches one keyboard, but which one is only known under the guard.
bool ParallelOutputHub::AcquireKeysWithRoom(size_t need, bool release, uint8_t workerId) noexcept {
    const size_t want = need + (release ? 0U : kHubReleaseReserve);
    for (int i = 0; i < 4; ++i) {
        if (!AcquireWithRoom(kbGuard_, kbLane_, kbWakeEvent_, need, release, workerId)) return false;
        if (winKeyLane_.fifo.has_room(want)) [[likely]] return true;
        ReleaseSpin(kbGuard_);
        if (!AcquireWithRoom(kbGuard_, winKeyLane_, winKeyWakeEvent_, need, release, workerId)) return false;
        if (kbLane_.fifo.has_room(want)) return true;
        ReleaseSpin(kbGuard_);
    }
    return false;
}

// Everything queued so far is dropped, and the lane thread stops waiting for the device.
void ParallelOutputHub::StartDiscardLocked(DeviceLane& lane) noexcept {
    lane.discardBefore.store(lane.enqueuedCount.load(std::memory_order_relaxed), std::memory_order_seq_cst);
}

// The boot report carries six ordinary keys. A seventh would push one of them out, which the target
// sees as a release nobody asked for.
bool ParallelOutputHub::KeyboardFull(uint16_t extraVk) const noexcept {
    const auto ordinary = [](uint16_t vk) noexcept {
        const uint16_t packed = kVkToHidAndMod[vk & 0xFFU];
        return (packed >> 8U) == 0U && (packed & 0xFFU) != 0U;
    };
    if (!ordinary(extraVk)) return false;
    uint32_t held = 0U;
    for (size_t w = 0U; w < 4U; ++w) {
        for (uint64_t bits = heldKbVkBits_[w]; bits != 0ULL; bits &= bits - 1ULL) {
            const auto vk = static_cast<uint16_t>((w << 6U) | FirstSetBitIndex64(bits));
            if (ordinary(vk) && ViaWindows(vk) == ViaWindows(extraVk)) ++held;
        }
    }
    return held >= 6U;
}

bool ParallelOutputHub::TapInstant(uint8_t worker, uint8_t tier, uint16_t vk, int32_t ruleIdx, KeySend send) noexcept {
    HubSubmit r = TryTapInstant(worker, tier, vk, ruleIdx, send);
    for (int i = 0; i < kFullLaneRetries && r == HubSubmit::Full && worker < kHubWorkerLegacyCoord; ++i) {
        r = TryTapInstant(worker, tier, vk, ruleIdx, send);
    }
    if (r == HubSubmit::Full) CountRejectedPress(vk);
    return r == HubSubmit::Ok;
}

HubSubmit ParallelOutputHub::TryTapInstant(
    uint8_t worker, uint8_t tier, uint16_t vk, int32_t ruleIdx, KeySend send) noexcept {
    using mask::input::InputDispatcher;
    using mask::core::OutputBatchItem;
    if (worker >= kMaxHubWorkers || !vk || vk > 255U || InputDispatcher::IsWheelVirtualKey(vk))
        return HubSubmit::Refused;
    const bool mouse = InputDispatcher::IsMouseVirtualKey(vk);
    const uint32_t bit = mouse ? mask::bridge::hm::VkToHMMouseButtonBit(vk) : 0U;
    if (mouse && !bit) return HubSubmit::Refused;
    auto& guard = mouse ? mouseGuard_ : kbGuard_;
    if (!(mouse ? AcquireWithRoom(guard, mouseLane_, mouseWakeEvent_, 2U, false, worker)
                : AcquireKeysWithRoom(2U, false, worker))) return HubSubmit::Full;

    // Tapping something already held: let go and press again, so the target sees one more press and
    // the hold carries on. A higher-priority hold still wins.
    const bool held = activeTier_[vk] != kHubUnheldTier;
    if (held && ClampTier(tier) < activeTier_[vk]) {
        ReleaseSpin(guard);
        return HubSubmit::Ok;
    }
    if (!held && !mouse) sendOf_[vk] = ResolveSend(send);
    auto& lane = mouse ? mouseLane_ : KeyLane(vk);
    const HANDLE event = mouse ? mouseWakeEvent_ : KeyWake(vk);
    if (!held && !mouse && KeyboardFull(vk)) {
        ReleaseSpin(guard);
        return HubSubmit::Full;
    }
    const auto now = mask::timing::TimingEngine::ReadTsc();
    const bool sim = sharedState_.simulateOnly.load(std::memory_order_acquire);
    OutputBatchItem down{}, up{};
    if (mouse) {
        down = OutputBatchItem::MakeMouse(activeMouseButtons_ | bit, 0, 0, 0, 0, now, 0, ruleIdx, 0, sim);
        up = OutputBatchItem::MakeMouse(activeMouseButtons_ & ~bit, 0, 0, 0, 0, now, 0, ruleIdx, 0, sim);
    } else {
        const uint64_t exclude[4]{};
        auto& word = heldKbVkBits_[vk >> 6U];
        const auto saved = word;
        word |= 1ULL << (vk & 63U);
        down = BuildKeyboardBatchItemLocked(vk, exclude, now, 0, ruleIdx, sim);
        word &= ~(1ULL << (vk & 63U));
        up = BuildKeyboardBatchItemLocked(vk, exclude, now, 0, ruleIdx, sim);
        word = saved;
    }
    OutputBatchItem& first = held ? up : down;
    OutputBatchItem& second = held ? down : up;
    first.SetTransition(true);
    second.SetTransition(true);
    second.SetRequireAck(true);
    if (!sim) {
        InputDispatcher::StampVirtualEchoToken(sharedState_, vk, !held);
        InputDispatcher::StampVirtualEchoToken(sharedState_, vk, held);
        sharedState_.lastSyntheticHardwareWriteTsc.store(now, std::memory_order_release);
    }
    first.simulatedFlag |= kPairStart;
    // Room for both was reserved above. The second half usually has to wait for the device to take the first.
    const OutputBatchItem pair[2]{first, second};
    const size_t sent = SendDirectLocked(lane, pair, 2U);
    const bool ok = sent == 2U || (sent == 1U ? lane.fifo.try_push(second) : lane.fifo.try_push_pair(first, second));
    first.simulatedFlag &= static_cast<uint8_t>(~kPairStart);
    if (ok && sent != 2U) {
        NotifyLaneLocked(lane, event, 2U - sent);
    }
    ReleaseSpin(guard);
    if (ok && sharedState_.inspectorEnabled.load(std::memory_order_acquire)) {
        PushInspectorEvent(first);
        PushInspectorEvent(second);
    }
    return ok ? HubSubmit::Ok : HubSubmit::Full;
}

bool ParallelOutputHub::PushToLaneLocked(
    DeviceLane& lane,
    HANDLE wakeEvent,
    const mask::core::OutputBatchItem& item
) noexcept {
    // Sending from here saves the queue and waking the lane thread, which costs far more than the send.
    if (SendDirectLocked(lane, &item, 1U) != 0U) {
        if (sharedState_.inspectorEnabled.load(std::memory_order_acquire)) PushInspectorEvent(item);
        return true;
    }
    if (!lane.fifo.try_push(item)) [[unlikely]] {
        // Callers reserve room first, so this is a stop frame meeting a full lane that has just been
        // told to discard its backlog, or a release after the reserve ran out.
        if (wakeEvent) (void)SetEvent(wakeEvent);
        const uint64_t start = mask::timing::TimingEngine::ReadTsc();
        const uint64_t limit = timingEngine_.MicrosecondsToTsc(32'000ULL);
        do {
            const bool giveWay = (item.simulatedFlag & kNeutral) == 0U && lane.stopWaiting.load(std::memory_order_acquire);
            if (giveWay || !running_.load(std::memory_order_acquire) ||
                mask::timing::TimingEngine::ReadTsc() - start >= limit) {
                if (item.IsTransition() && !item.IsGamepad()) {
                    NativeHidTransport::Instance().CountLost(static_cast<HidDeviceRole>(item.kind), 1U);
                }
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
    uint16_t ofVk,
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
            if (ViaWindows(vk) != ViaWindows(ofVk)) continue;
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

    mask::core::OutputBatchItem item = mask::core::OutputBatchItem::MakeKeyboard(
        modifiersMask,
        keys.data(),
        keyCount,
        nowTsc,
        benchToken,
        ruleIdx,
        0U,
        isSim
    );
    item.keySend = static_cast<uint8_t>(sendOf_[ofVk & 0xFFU]);
    return item;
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
    uint64_t benchToken,
    KeySend send
) noexcept {
    HubSubmit r = TryKeyDown(workerId, tier, vk, ruleIdx, benchToken, send);
    for (int i = 0; i < kFullLaneRetries && r == HubSubmit::Full && workerId < kHubWorkerLegacyCoord; ++i) {
        r = TryKeyDown(workerId, tier, vk, ruleIdx, benchToken, send);
    }
    if (r == HubSubmit::Full) CountRejectedPress(NormalizeHubVk(vk));
    return r == HubSubmit::Ok;
}

HubSubmit ParallelOutputHub::TryKeyDown(
    uint8_t workerId,
    uint8_t tier,
    uint16_t vk,
    int32_t ruleIdx,
    uint64_t benchToken,
    KeySend send
) noexcept {
    if (workerId >= kMaxHubWorkers) {
        return HubSubmit::Refused;
    }
    const uint16_t normVk = NormalizeHubVk(vk);
    if (normVk == 0U) {
        return HubSubmit::Refused;
    }
    const uint8_t clampedTier = ClampTier(tier);
    const uint64_t workerBit  = (1ULL << workerId);
    const uint64_t nowTsc     = mask::timing::TimingEngine::ReadTsc();
    const bool isSim          = sharedState_.simulateOnly.load(std::memory_order_acquire);

    if (mask::input::InputDispatcher::IsMouseVirtualKey(normVk)) {
        if (!AcquireWithRoom(mouseGuard_, mouseLane_, mouseWakeEvent_, 2U, false, workerId)) return HubSubmit::Full;

        if (mask::input::InputDispatcher::IsWheelVirtualKey(normVk)) {
            const uint8_t highestLockTier = HighestOwnerTier(mouseLockOwners_);
            if (highestLockTier != kHubUnheldTier && highestLockTier > clampedTier) {
                ReleaseSpin(mouseGuard_);
                return HubSubmit::Refused;
            }
            if (!isSim) {
                sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
            }
            const int32_t wheelDelta = (normVk == mask::core::kVkWheelUp) ? 1 : -1;
            const mask::core::OutputBatchItem wheelItem = mask::core::OutputBatchItem::MakeMouse(
                activeMouseButtons_, 0, 0, wheelDelta, 0, nowTsc, benchToken, ruleIdx, 0U, isSim);
            const bool ok = PushToLaneLocked(mouseLane_, mouseWakeEvent_, wheelItem);
            ReleaseSpin(mouseGuard_);
            return ok ? HubSubmit::Ok : HubSubmit::Full;
        }

        const uint32_t btnBit = mask::bridge::hm::VkToHMMouseButtonBit(normVk);
        if (btnBit == 0U) {
            ReleaseSpin(mouseGuard_);
            return HubSubmit::Refused;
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
        return ok ? HubSubmit::Ok : HubSubmit::Full;
    }

    // Keyboard lane
    if (!AcquireKeysWithRoom(2U, false, workerId)) return HubSubmit::Full;
    const uint8_t prevTier = activeTier_[normVk];
    if (prevTier == kHubUnheldTier) sendOf_[normVk] = ResolveSend(send);
    if (prevTier == kHubUnheldTier && KeyboardFull(normVk)) {
        ReleaseSpin(kbGuard_);
        return HubSubmit::Full;
    }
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
            normVk, noExclude, nowTsc, benchToken, ruleIdx, isSim);
        pressItem.SetTransition(true);
        sharedState_.activeKeyModifierMask.store(pressItem.modifiersMask, std::memory_order_release);
        ok = PushToLaneLocked(KeyLane(normVk), KeyWake(normVk), pressItem);
    } else if (clampedTier > prevTier) {
        activeTier_[normVk] = clampedTier;
        if (!isSim) {
            mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, normVk, true);
            sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
        }
        uint64_t excludeMask[4]{};
        excludeMask[normVk >> 6U] = (1ULL << (normVk & 63U));
        mask::core::OutputBatchItem relItem = BuildKeyboardBatchItemLocked(
            normVk, excludeMask, nowTsc, 0ULL, ruleIdx, isSim);
        relItem.SetTransition(true);
        relItem.SetRequireAck(true);

        const uint64_t noExclude[4]{};
        mask::core::OutputBatchItem pressItem = BuildKeyboardBatchItemLocked(
            normVk, noExclude, nowTsc, benchToken, ruleIdx, isSim);
        pressItem.SetTransition(true);
        sharedState_.activeKeyModifierMask.store(pressItem.modifiersMask, std::memory_order_release);

        ok = PushToLaneLocked(KeyLane(normVk), KeyWake(normVk), relItem) &&
             PushToLaneLocked(KeyLane(normVk), KeyWake(normVk), pressItem);
    }

    ReleaseSpin(kbGuard_);
    return ok ? HubSubmit::Ok : HubSubmit::Full;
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

        if (!AcquireWithRoom(mouseGuard_, mouseLane_, mouseWakeEvent_, 2U, true, workerId)) AcquireSpin(mouseGuard_);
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
    if (!AcquireKeysWithRoom(2U, true, workerId)) AcquireSpin(kbGuard_);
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
                normVk, noExclude, nowTsc, benchToken, ruleIdx, isSim);
            relItem.SetTransition(true);
            sharedState_.activeKeyModifierMask.store(relItem.modifiersMask, std::memory_order_release);
            ok = PushToLaneLocked(KeyLane(normVk), KeyWake(normVk), relItem);
        } else if (newHighestTier < prevTier) {
            activeTier_[normVk] = newHighestTier;
            if (!isSim) {
                mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, normVk, false);
                sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
            }
            uint64_t excludeMask[4]{};
            excludeMask[normVk >> 6U] = (1ULL << (normVk & 63U));
            mask::core::OutputBatchItem relItem = BuildKeyboardBatchItemLocked(
                normVk, excludeMask, nowTsc, 0ULL, ruleIdx, isSim);
            relItem.SetTransition(true);
            relItem.SetRequireAck(true);

            const uint64_t noExclude[4]{};
            mask::core::OutputBatchItem pressItem = BuildKeyboardBatchItemLocked(
                normVk, noExclude, nowTsc, benchToken, ruleIdx, isSim);
            pressItem.SetTransition(true);
            sharedState_.activeKeyModifierMask.store(pressItem.modifiersMask, std::memory_order_release);

            ok = PushToLaneLocked(KeyLane(normVk), KeyWake(normVk), relItem) &&
                 PushToLaneLocked(KeyLane(normVk), KeyWake(normVk), pressItem);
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

    if (!AcquireWithRoom(mouseGuard_, mouseLane_, mouseWakeEvent_, 1U, false, workerId)) return false;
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

        if (!AcquireWithRoom(mouseGuard_, mouseLane_, mouseWakeEvent_, 2U, true, workerId)) AcquireSpin(mouseGuard_);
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
    if (!AcquireKeysWithRoom(2U, true, workerId)) AcquireSpin(kbGuard_);
    if (activeTier_[prsVk] == kHubUnheldTier) sendOf_[prsVk] = ResolveSend(KeySend::Settings);
    if (activeTier_[relVk] != kHubUnheldTier && ViaWindows(relVk) != ViaWindows(prsVk)) {
        // The two keys go out different ways: press first so there is no gap, then release.
        ReleaseSpin(kbGuard_);
        const bool pressed  = SetKeyDown(workerId, tier, prsVk, ruleIdx);
        const bool released = SetKeyUp(workerId, tier, relVk, ruleIdx);
        return pressed && released;
    }
    {
        // The released key frees its slot only if nobody else holds it.
        const uint64_t relBit = 1ULL << (relVk & 63U);
        const uint64_t saved  = heldKbVkBits_[relVk >> 6U];
        heldKbVkBits_[relVk >> 6U] &= ~relBit;
        const bool full = activeTier_[prsVk] == kHubUnheldTier && KeyboardFull(prsVk);
        heldKbVkBits_[relVk >> 6U] = saved;
        if (full) {
            ReleaseSpin(kbGuard_);
            (void)SetKeyUp(workerId, tier, relVk, ruleIdx);
            CountRejectedPress(prsVk);
            return false;
        }
    }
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
            prsVk, edgeExclude, nowTsc, 0ULL, ruleIdx, isSim);
        preRel.SetTransition(true);
        preRel.SetRequireAck(true);
        ok = PushToLaneLocked(KeyLane(prsVk), KeyWake(prsVk), preRel);
    }

    const uint64_t noExclude[4]{};
    mask::core::OutputBatchItem swapItem = BuildKeyboardBatchItemLocked(
        prsVk, noExclude, nowTsc, 0ULL, ruleIdx, isSim);
    swapItem.SetTransition(true);
    sharedState_.activeKeyModifierMask.store(swapItem.modifiersMask, std::memory_order_release);
    ok = ok && PushToLaneLocked(KeyLane(prsVk), KeyWake(prsVk), swapItem);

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

    if (!AcquireWithRoom(gamepadGuard_, gamepadLane_, gamepadWakeEvent_, 1U, !active, workerId)) return false;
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
