#include "engine/parallel_output_hub.hpp"

#include <intrin.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>

namespace mask::hid {

namespace {

// Private FIFO marker. Never passed through to HID or the inspector.
constexpr uint8_t kPairStart = 0x08U;
static_assert((kPairStart & (mask::core::kOutputFlagTransition | mask::core::kOutputFlagSimulated |
                            mask::core::kOutputFlagRequireAck)) == 0);

[[nodiscard]] inline uint32_t FirstSetBitIndex64(uint64_t mask) noexcept {
    unsigned long idx = 0;
    return _BitScanForward64(&idx, mask) ? static_cast<uint32_t>(idx) : 64U;
}

[[nodiscard]] inline uint16_t NormalizeHubVk(uint16_t vk) noexcept {
    return static_cast<uint16_t>(vk & 0xFFU);
}

[[nodiscard]] inline int32_t AbsI32(int32_t v) noexcept {
    return (v < 0) ? -v : v;
}

} // namespace

std::atomic<ParallelOutputHub*> ParallelOutputHub::s_activeHub_{nullptr};

ParallelOutputHub::ParallelOutputHub(
    mask::core::EngineSharedState& sharedState,
    mask::timing::TimingEngine& timingEngine
) noexcept
    : sharedState_(sharedState)
    , timingEngine_(timingEngine) {
    activeTier_.fill(kHubUnheldTier);
}

ParallelOutputHub::~ParallelOutputHub() noexcept {
    Shutdown();
}

void ParallelOutputHub::AcquireSpin(std::atomic_flag& flag) noexcept {
    while (flag.test_and_set(std::memory_order_acquire)) {
        while (flag.test(std::memory_order_relaxed)) _mm_pause();
    }
}

void ParallelOutputHub::ReleaseSpin(std::atomic_flag& flag) noexcept {
    flag.clear(std::memory_order_release);
}

uint8_t ParallelOutputHub::ClampTier(uint8_t tier) noexcept {
    return (tier < static_cast<uint8_t>(kNumPriorityTiers))
        ? tier
        : static_cast<uint8_t>(kNumPriorityTiers - 1U);
}

uint8_t ParallelOutputHub::HighestOwnerTier(const uint64_t tierBits[kNumPriorityTiers]) noexcept {
    for (int t = static_cast<int>(kNumPriorityTiers) - 1; t >= 0; --t) {
        if (tierBits[t] != 0ULL) {
            return static_cast<uint8_t>(t);
        }
    }
    return kHubUnheldTier;
}

void ParallelOutputHub::Start() noexcept {
    if (running_.load(std::memory_order_acquire)) {
        return;
    }

    mouseWakeEvent_   = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    kbWakeEvent_      = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    gamepadWakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    mouseLane_.laneWaiting.store(false, std::memory_order_relaxed);
    kbLane_.laneWaiting.store(false, std::memory_order_relaxed);
    gamepadLane_.laneWaiting.store(false, std::memory_order_relaxed);

    running_.store(true, std::memory_order_release);
    s_activeHub_.store(this, std::memory_order_release);

    mouseThread_    = std::thread([this]() noexcept { LaneThreadMain(mouseLane_, mouseWakeEvent_); });
    keyboardThread_ = std::thread([this]() noexcept { LaneThreadMain(kbLane_, kbWakeEvent_); });
    gamepadThread_  = std::thread([this]() noexcept { LaneThreadMain(gamepadLane_, gamepadWakeEvent_); });
}

void ParallelOutputHub::Shutdown() noexcept {
    ParallelOutputHub* expected = this;
    (void)s_activeHub_.compare_exchange_strong(
        expected, nullptr, std::memory_order_acq_rel, std::memory_order_relaxed);

    const bool wasRunning = running_.exchange(false, std::memory_order_acq_rel);
    if (wasRunning) {
        if (mouseWakeEvent_ != nullptr)   (void)SetEvent(mouseWakeEvent_);
        if (kbWakeEvent_ != nullptr)      (void)SetEvent(kbWakeEvent_);
        if (gamepadWakeEvent_ != nullptr) (void)SetEvent(gamepadWakeEvent_);
    }

    if (mouseThread_.joinable())    mouseThread_.join();
    if (keyboardThread_.joinable()) keyboardThread_.join();
    if (gamepadThread_.joinable())  gamepadThread_.join();

    if (mouseWakeEvent_ != nullptr) {
        CloseHandle(mouseWakeEvent_);
        mouseWakeEvent_ = nullptr;
    }
    if (kbWakeEvent_ != nullptr) {
        CloseHandle(kbWakeEvent_);
        kbWakeEvent_ = nullptr;
    }
    if (gamepadWakeEvent_ != nullptr) {
        CloseHandle(gamepadWakeEvent_);
        gamepadWakeEvent_ = nullptr;
    }
}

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

void ParallelOutputHub::PushInspectorEvent(const mask::core::OutputBatchItem& item) const noexcept {
    mask::core::InspectorEvent ev{};
    ev.timestampTsc   = item.enqueueTsc;
    ev.latencyUs      = 0.0f;
    ev.matchedRuleIdx = item.ruleIndex;
    ev.rawVk          = 0U;
    ev.isDown         = true;
    ev.activeLayer    = sharedState_.activeRemapLayer.load(std::memory_order_relaxed);
    ev.deviceSlot     = item.deviceSlot;
    ev.outputKind     = item.kind;
    ev.simulated      = item.IsSimulated();
    ev.batchCount     = 1U;

    char buf[48]{};
    const char* prefix = ev.simulated ? "Sim" : "Out";
    if (item.IsMouse()) {
        std::snprintf(buf, sizeof(buf), "%s Mouse btn=0x%X (%d,%d)",
                      prefix, static_cast<unsigned>(item.buttonsMask), item.dx, item.dy);
    } else if (item.IsKeyboard()) {
        std::snprintf(buf, sizeof(buf), "%s Kbd mod=0x%02X keys=%u",
                      prefix, static_cast<unsigned>(item.modifiersMask), static_cast<unsigned>(item.keyCount));
    } else if (item.IsGamepad()) {
        std::snprintf(buf, sizeof(buf), "%s Pad btn=0x%04X lt=%u rt=%u",
                      prefix, static_cast<unsigned>(item.gpButtons),
                      static_cast<unsigned>(item.gpLt), static_cast<unsigned>(item.gpRt));
    } else {
        std::snprintf(buf, sizeof(buf), "%s Lane kind=%u", prefix, static_cast<unsigned>(item.kind));
    }
    ev.SetSummaryAscii(buf);
    sharedState_.TryPushInspectorEvent(ev);
}

bool ParallelOutputHub::DrainLaneItem(DeviceLane& lane) noexcept {
    mask::core::OutputBatchItem item{};
    if (!lane.fifo.try_pop(item)) {
        return false;
    }

    auto& transport = NativeHidTransport::Instance();
    const bool dryRun  = sharedState_.benchDryRunOutput.load(std::memory_order_relaxed);
    const bool simOnly = sharedState_.simulateOnly.load(std::memory_order_acquire);

    // Preserve a pair across simulation changes and concurrent direct
    // submissions. Both reports use the same transport guard and mode.
    const bool paired = (item.simulatedFlag & kPairStart) != 0;
    bool ok = false;
    if (paired) {
        item.simulatedFlag &= static_cast<uint8_t>(~kPairStart);
        mask::core::OutputBatchItem pair[2]{item, {}};
        if (lane.fifo.try_pop(pair[1])) {
            pair[0].SetRequireAck(true);
            pair[1].SetRequireAck(true);
            ok = transport.SubmitBatch(pair, 2, dryRun, simOnly) == 0;
        }
    } else {
        ok = transport.SubmitSingleItem(item, dryRun, simOnly, true);
    }

    if (ok) {
        sharedState_.benchTotalBatches.fetch_add(paired ? 2ULL : 1ULL, std::memory_order_release);
        if (item.benchToken != 0ULL) {
            sharedState_.benchLastCompleteTsc.store(mask::timing::TimingEngine::ReadTsc(), std::memory_order_release);
            sharedState_.benchLastCompleteToken.store(item.benchToken, std::memory_order_release);
            sharedState_.benchCompletedCount.fetch_add(1ULL, std::memory_order_release);
        }
        if (sharedState_.outputFailureStreak.load(std::memory_order_relaxed) != 0U) {
            sharedState_.outputFailureStreak.store(0U, std::memory_order_relaxed);
        }
    } else if (!dryRun && !simOnly && !item.IsSimulated() &&
               (item.IsMouse() || item.IsKeyboard()) && transport.AreControllersLive()) {
        const uint32_t prev = sharedState_.outputFailureStreak.load(std::memory_order_relaxed);
        if (prev < 1'000'000U) {
            sharedState_.outputFailureStreak.store(prev + 1U, std::memory_order_relaxed);
        }
    }

    lane.completedCount.store(lane.completedCount.load(std::memory_order_relaxed) + (paired ? 2ULL : 1ULL),
                              std::memory_order_release);
    return true;
}

void ParallelOutputHub::LaneThreadMain(DeviceLane& lane, HANDLE wakeEvent) noexcept {
    HANDLE mmcss = mask::timing::TimingEngine::BoostThreadToProAudio();

    for (;;) {
        if (DrainLaneItem(lane)) {
            while (DrainLaneItem(lane)) {}
            // Briefly bridge gaps inside a burst, then park when idle.
            const auto policy = sharedState_.spinPolicy.load(std::memory_order_relaxed);
            const unsigned spins = policy == 1U ? 1536U : (policy == 2U ? 0U : 64U);
            for (unsigned i = 0; i < spins && lane.fifo.empty(); ++i) _mm_pause();
            if (!lane.fifo.empty()) continue;
        }

        lane.laneWaiting.store(true, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);

        if (!lane.fifo.empty()) {
            lane.laneWaiting.store(false, std::memory_order_release);
            continue;
        }
        if (!running_.load(std::memory_order_acquire)) {
            lane.laneWaiting.store(false, std::memory_order_release);
            break;
        }

        if (wakeEvent != nullptr) {
            (void)WaitForSingleObject(wakeEvent, 50U);
        } else {
            Sleep(1U);
        }
        lane.laneWaiting.store(false, std::memory_order_release);
    }

    while (DrainLaneItem(lane)) {
    }

    mask::timing::TimingEngine::RevertThreadProAudio(mmcss);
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

void ParallelOutputHub::ReleaseAllOwnedByWorker(uint8_t workerId) noexcept {
    if (workerId >= kMaxHubWorkers) {
        return;
    }
    const uint64_t workerBit = (1ULL << workerId);
    const uint64_t nowTsc    = mask::timing::TimingEngine::ReadTsc();
    const bool isSim         = sharedState_.simulateOnly.load(std::memory_order_acquire);

    // 1. Mouse lane: clear mouseLockOwners_ + all mouse button VKs
    {
        constexpr uint16_t kMouseButtonVks[5]{
            VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2
        };

        AcquireSpin(mouseGuard_);
        for (size_t t = 0U; t < kNumPriorityTiers; ++t) {
            mouseLockOwners_[t] &= ~workerBit;
        }

        bool anyReleased     = false;
        uint32_t restoreMask = 0U;
        for (const uint16_t vk : kMouseButtonVks) {
            const uint8_t prevTier = activeTier_[vk];
            if (prevTier == kHubUnheldTier) {
                continue;
            }
            for (size_t t = 0U; t < kNumPriorityTiers; ++t) {
                tierOwners_[vk][t] &= ~workerBit;
            }
            const uint8_t newHighestTier = HighestOwnerTier(tierOwners_[vk]);
            const uint32_t btnBit = mask::bridge::hm::VkToHMMouseButtonBit(vk);

            if (newHighestTier == kHubUnheldTier) {
                activeTier_[vk] = kHubUnheldTier;
                activeMouseButtons_ &= ~btnBit;
                sharedState_.syntheticHeldState[vk].store(0U, std::memory_order_release);
                if (!isSim) {
                    mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, vk, false);
                }
                anyReleased = true;
            } else if (newHighestTier < prevTier) {
                activeTier_[vk] = newHighestTier;
                restoreMask |= btnBit;
                if (!isSim) {
                    mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, vk, false);
                }
            }
        }

        if (anyReleased || restoreMask != 0U) {
            sharedState_.activeMouseButtonMask.store(activeMouseButtons_, std::memory_order_release);
            if (!isSim) {
                sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
            }
            if (restoreMask != 0U) {
                mask::core::OutputBatchItem relItem = mask::core::OutputBatchItem::MakeMouse(
                    activeMouseButtons_ & ~restoreMask, 0, 0, 0, 0, nowTsc, 0ULL, -1, 0U, isSim);
                relItem.SetTransition(true);
                relItem.SetRequireAck(true);
                (void)PushToLaneLocked(mouseLane_, mouseWakeEvent_, relItem);

                mask::core::OutputBatchItem pressItem = mask::core::OutputBatchItem::MakeMouse(
                    activeMouseButtons_, 0, 0, 0, 0, nowTsc, 0ULL, -1, 0U, isSim);
                pressItem.SetTransition(true);
                (void)PushToLaneLocked(mouseLane_, mouseWakeEvent_, pressItem);
            } else {
                mask::core::OutputBatchItem relItem = mask::core::OutputBatchItem::MakeMouse(
                    activeMouseButtons_, 0, 0, 0, 0, nowTsc, 0ULL, -1, 0U, isSim);
                relItem.SetTransition(true);
                (void)PushToLaneLocked(mouseLane_, mouseWakeEvent_, relItem);
            }
        }
        ReleaseSpin(mouseGuard_);
    }

    // 2. Keyboard lane: clear all keyboard VKs owned by workerId
    {
        AcquireSpin(kbGuard_);
        bool anyReleased = false;
        bool anyRestored = false;
        uint64_t restoreExclude[4]{};

        for (size_t w = 0U; w < 4U; ++w) {
            uint64_t bits = heldKbVkBits_[w];
            while (bits != 0ULL) {
                const uint32_t bitIdx = FirstSetBitIndex64(bits);
                bits &= (bits - 1ULL);
                const uint16_t vk = static_cast<uint16_t>((w << 6U) | bitIdx);
                const uint8_t prevTier = activeTier_[vk];
                if (prevTier == kHubUnheldTier) {
                    continue;
                }
                for (size_t t = 0U; t < kNumPriorityTiers; ++t) {
                    tierOwners_[vk][t] &= ~workerBit;
                }
                const uint8_t newHighestTier = HighestOwnerTier(tierOwners_[vk]);
                if (newHighestTier == kHubUnheldTier) {
                    activeTier_[vk] = kHubUnheldTier;
                    heldKbVkBits_[w] &= ~(1ULL << bitIdx);
                    sharedState_.syntheticHeldState[vk].store(0U, std::memory_order_release);
                    sharedState_.syntheticKeyBits[w].fetch_and(~(1ULL << bitIdx), std::memory_order_acq_rel);
                    if (!isSim) {
                        mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, vk, false);
                    }
                    anyReleased = true;
                } else if (newHighestTier < prevTier) {
                    activeTier_[vk] = newHighestTier;
                    restoreExclude[w] |= (1ULL << bitIdx);
                    if (!isSim) {
                        mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, vk, false);
                    }
                    anyRestored = true;
                }
            }
        }

        if (anyReleased || anyRestored) {
            if (!isSim) {
                sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
            }
            const uint64_t noExclude[4]{};
            if (anyRestored) {
                mask::core::OutputBatchItem relItem = BuildKeyboardBatchItemLocked(
                    restoreExclude, nowTsc, 0ULL, -1, isSim);
                relItem.SetTransition(true);
                relItem.SetRequireAck(true);
                (void)PushToLaneLocked(kbLane_, kbWakeEvent_, relItem);

                mask::core::OutputBatchItem pressItem = BuildKeyboardBatchItemLocked(
                    noExclude, nowTsc, 0ULL, -1, isSim);
                pressItem.SetTransition(true);
                sharedState_.activeKeyModifierMask.store(pressItem.modifiersMask, std::memory_order_release);
                (void)PushToLaneLocked(kbLane_, kbWakeEvent_, pressItem);
            } else {
                mask::core::OutputBatchItem relItem = BuildKeyboardBatchItemLocked(
                    noExclude, nowTsc, 0ULL, -1, isSim);
                relItem.SetTransition(true);
                sharedState_.activeKeyModifierMask.store(relItem.modifiersMask, std::memory_order_release);
                (void)PushToLaneLocked(kbLane_, kbWakeEvent_, relItem);
            }
        }
        ReleaseSpin(kbGuard_);
    }

    // 3. Gamepad lane: clear workerId contribution and emit consolidated update/neutral
    {
        AcquireSpin(gamepadGuard_);
        const bool wasSlotActive = gamepadSlots_[workerId].active;
        gamepadSlots_[workerId] = GamepadContribution{};
        if (wasSlotActive) {
            bool anyActive = false;
            mask::core::OutputBatchItem item = BuildGamepadMergedItemLocked(nowTsc, -1, isSim, anyActive);
            const bool wasPrevActive = gamepadPreviouslyActive_;
            gamepadPreviouslyActive_ = anyActive;
            item.SetTransition(anyActive != wasPrevActive);
            if (!isSim) {
                sharedState_.lastSyntheticHardwareWriteTsc.store(nowTsc, std::memory_order_release);
            }
            (void)PushToLaneLocked(gamepadLane_, gamepadWakeEvent_, item);
        }
        ReleaseSpin(gamepadGuard_);
    }
}

void ParallelOutputHub::ReleaseAllNeutral() noexcept {
    const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
    const bool isSim      = sharedState_.simulateOnly.load(std::memory_order_acquire);

    // 1. Mouse lane neutral
    {
        constexpr uint16_t kMouseButtonVks[5]{
            VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2
        };

        AcquireSpin(mouseGuard_);
        for (size_t t = 0U; t < kNumPriorityTiers; ++t) {
            mouseLockOwners_[t] = 0ULL;
        }
        for (const uint16_t vk : kMouseButtonVks) {
            for (size_t t = 0U; t < kNumPriorityTiers; ++t) {
                tierOwners_[vk][t] = 0ULL;
            }
            activeTier_[vk] = kHubUnheldTier;
            if (sharedState_.syntheticHeldState[vk].exchange(0U, std::memory_order_acq_rel) != 0U && !isSim) {
                mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, vk, false);
            }
        }
        activeMouseButtons_ = 0U;
        sharedState_.activeMouseButtonMask.store(0U, std::memory_order_release);

        mask::core::OutputBatchItem neutralMouse = mask::core::OutputBatchItem::MakeMouse(
            0U, 0, 0, 0, 0, nowTsc, 0ULL, -1, 0U, isSim);
        neutralMouse.SetTransition(true);
        neutralMouse.SetRequireAck(true);
        (void)PushToLaneLocked(mouseLane_, mouseWakeEvent_, neutralMouse);
        ReleaseSpin(mouseGuard_);
    }

    // 2. Keyboard lane neutral
    {
        AcquireSpin(kbGuard_);
        for (size_t w = 0U; w < 4U; ++w) {
            uint64_t bits = heldKbVkBits_[w];
            while (bits != 0ULL) {
                const uint32_t bitIdx = FirstSetBitIndex64(bits);
                bits &= (bits - 1ULL);
                const uint16_t vk = static_cast<uint16_t>((w << 6U) | bitIdx);
                for (size_t t = 0U; t < kNumPriorityTiers; ++t) {
                    tierOwners_[vk][t] = 0ULL;
                }
                activeTier_[vk] = kHubUnheldTier;
                if (sharedState_.syntheticHeldState[vk].exchange(0U, std::memory_order_acq_rel) != 0U && !isSim) {
                    mask::input::InputDispatcher::StampVirtualEchoToken(sharedState_, vk, false);
                }
            }
            heldKbVkBits_[w] = 0ULL;
            sharedState_.syntheticKeyBits[w].store(0ULL, std::memory_order_release);
        }
        sharedState_.activeKeyModifierMask.store(0U, std::memory_order_release);

        mask::core::OutputBatchItem neutralKb = mask::core::OutputBatchItem::MakeKeyboard(
            0U, nullptr, 0U, nowTsc, 0ULL, -1, 0U, isSim);
        neutralKb.SetTransition(true);
        neutralKb.SetRequireAck(true);
        (void)PushToLaneLocked(kbLane_, kbWakeEvent_, neutralKb);
        ReleaseSpin(kbGuard_);
    }

    // 3. Gamepad lane neutral
    {
        AcquireSpin(gamepadGuard_);
        gamepadSlots_.fill(GamepadContribution{});
        gamepadPreviouslyActive_ = false;

        mask::core::OutputBatchItem neutralGp = mask::core::OutputBatchItem::MakeGamepad(
            0U, 0U, 0U, 0, 0, 0, 0, nowTsc, 0ULL, -1, 0U, isSim);
        neutralGp.SetTransition(true);
        neutralGp.SetRequireAck(true);
        (void)PushToLaneLocked(gamepadLane_, gamepadWakeEvent_, neutralGp);
        ReleaseSpin(gamepadGuard_);
    }
}

void ParallelOutputHub::ReleaseActiveHubNeutral() noexcept {
    ParallelOutputHub* hub = s_activeHub_.load(std::memory_order_acquire);
    if (hub != nullptr) {
        hub->ReleaseAllNeutral();
    }
}

bool ParallelOutputHub::EnqueueDirectBatchItem(const mask::core::OutputBatchItem& rawItem) noexcept {
    mask::core::OutputBatchItem item = rawItem;
    const bool isSim = sharedState_.simulateOnly.load(std::memory_order_acquire) || item.IsSimulated();
    item.SetSimulated(isSim);
    item.simulatedFlag &= static_cast<uint8_t>(~kPairStart);
    if (item.enqueueTsc == 0ULL) {
        item.enqueueTsc = mask::timing::TimingEngine::ReadTsc();
    }

    if (item.IsMouse()) {
        AcquireSpin(mouseGuard_);
        const bool ok = PushToLaneLocked(mouseLane_, mouseWakeEvent_, item);
        ReleaseSpin(mouseGuard_);
        return ok;
    }
    if (item.IsKeyboard()) {
        AcquireSpin(kbGuard_);
        const bool ok = PushToLaneLocked(kbLane_, kbWakeEvent_, item);
        ReleaseSpin(kbGuard_);
        return ok;
    }
    if (item.IsGamepad()) {
        AcquireSpin(gamepadGuard_);
        const bool ok = PushToLaneLocked(gamepadLane_, gamepadWakeEvent_, item);
        ReleaseSpin(gamepadGuard_);
        return ok;
    }
    return false;
}

bool ParallelOutputHub::FlushAndDrainForTest(uint32_t timeoutMs) noexcept {
    const uint64_t targetM = mouseLane_.enqueuedCount.load(std::memory_order_acquire);
    const uint64_t targetK = kbLane_.enqueuedCount.load(std::memory_order_acquire);
    const uint64_t targetG = gamepadLane_.enqueuedCount.load(std::memory_order_acquire);

    if (mouseWakeEvent_ != nullptr)   (void)SetEvent(mouseWakeEvent_);
    if (kbWakeEvent_ != nullptr)      (void)SetEvent(kbWakeEvent_);
    if (gamepadWakeEvent_ != nullptr) (void)SetEvent(gamepadWakeEvent_);

    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    for (;;) {
        const bool doneM = mouseLane_.completedCount.load(std::memory_order_acquire) >= targetM;
        const bool doneK = kbLane_.completedCount.load(std::memory_order_acquire) >= targetK;
        const bool doneG = gamepadLane_.completedCount.load(std::memory_order_acquire) >= targetG;
        if (doneM && doneK && doneG) {
            return true;
        }
        if (GetTickCount64() >= deadline) {
            return false;
        }
        Sleep(1U);
    }
}

bool ParallelOutputHub::RunParallelOutputSelfTest() noexcept {
    auto& transport = NativeHidTransport::Instance();
    if (!transport.InitializeLoopbackBench(false)) {
        return false;
    }

    ParallelOutputHub* const prevActiveHub = s_activeHub_.load(std::memory_order_acquire);
    std::unique_ptr<mask::core::EngineSharedState> statePtr(
        new (std::nothrow) mask::core::EngineSharedState());
    std::unique_ptr<mask::timing::TimingEngine> timingPtr(
        new (std::nothrow) mask::timing::TimingEngine());
    if (!statePtr || !timingPtr) {
        transport.Shutdown(false);
        return false;
    }
    mask::core::EngineSharedState& state = *statePtr;
    mask::timing::TimingEngine& timing   = *timingPtr;
    state.benchDryRunOutput.store(false, std::memory_order_release);
    state.simulateOnly.store(false, std::memory_order_release);

    std::unique_ptr<ParallelOutputHub> hubPtr(
        new (std::nothrow) ParallelOutputHub(state, timing));
    if (!hubPtr) {
        transport.Shutdown(false);
        return false;
    }
    ParallelOutputHub& hub = *hubPtr;
    hub.Start();

    bool ok = true;
    auto fail = [&]() noexcept {
        ok = false;
    };

    // Case 1: 3 isolated device lanes (Mouse + Keyboard + Gamepad)
    {
        const uint64_t pkts0 = transport.SubmittedPackets();
        if (!hub.SetKeyDown(0U, 1U, 'W', 0, 1001ULL) ||
            !hub.SetKeyDown(0U, 1U, VK_LBUTTON, 0, 1002ULL) ||
            !hub.SetMouseDelta(0U, 1U, 12, -8, 0, 0, 0, 1003ULL) ||
            !hub.SetGamepadContribution(kHubWorkerGamepad, 1U, 0x1000U, 128U, 0U, 12000, -8000, 0, 0, true, 0)) {
            fail();
        }
        if (!hub.FlushAndDrainForTest(500U)) {
            fail();
        }
        NativeHidTelemetry telem{};
        transport.QueryTelemetry(telem);
        if (transport.SubmittedPackets() < pkts0 + 4ULL ||
            state.syntheticHeldState['W'].load(std::memory_order_acquire) != 1U ||
            state.syntheticHeldState[VK_LBUTTON].load(std::memory_order_acquire) != 1U ||
            state.activeMouseButtonMask.load(std::memory_order_acquire) != mask::bridge::hm::MouseBtn_Left ||
            state.benchLastCompleteToken.load(std::memory_order_acquire) == 0ULL ||
            state.benchCompletedCount.load(std::memory_order_acquire) < 3ULL ||
            telem.mouseSeqNo < 2U || (telem.mouseSeqNo & 1U) != 0U ||
            telem.kbSeqNo < 2U || (telem.kbSeqNo & 1U) != 0U ||
            telem.gamepadSeqNo < 2U || (telem.gamepadSeqNo & 1U) != 0U) {
            fail();
        }
        hub.ReleaseAllOwnedByWorker(0U);
        hub.ReleaseAllOwnedByWorker(kHubWorkerGamepad);
        if (!hub.FlushAndDrainForTest(500U)) {
            fail();
        }
    }

    // Case 2: Idempotent double-down / single-up
    if (ok) {
        const uint64_t pkts0 = transport.SubmittedPackets();
        if (!hub.SetKeyDown(1U, 1U, 'A') || !hub.SetKeyDown(1U, 1U, 'A')) {
            fail();
        }
        if (!hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 1ULL ||
            state.syntheticHeldState['A'].load(std::memory_order_acquire) != 1U) {
            fail();
        }
        if (!hub.SetKeyUp(1U, 1U, 'A') || !hub.SetKeyUp(1U, 1U, 'A')) {
            fail();
        }
        if (!hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 2ULL ||
            state.syntheticHeldState['A'].load(std::memory_order_acquire) != 0U) {
            fail();
        }

        const uint64_t pktsM = transport.SubmittedPackets();
        if (!hub.SetKeyDown(1U, 1U, VK_RBUTTON) || !hub.SetKeyDown(1U, 1U, VK_RBUTTON)) {
            fail();
        }
        if (!hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pktsM + 1ULL ||
            state.activeMouseButtonMask.load(std::memory_order_acquire) != mask::bridge::hm::MouseBtn_Right) {
            fail();
        }
        if (!hub.SetKeyUp(1U, 1U, VK_RBUTTON) || !hub.SetKeyUp(1U, 1U, VK_RBUTTON)) {
            fail();
        }
        if (!hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pktsM + 2ULL ||
            state.activeMouseButtonMask.load(std::memory_order_acquire) != 0U) {
            fail();
        }
    }

    // Case 3: Same-priority OR merge (KB + Gamepad)
    if (ok) {
        const uint64_t pkts0 = transport.SubmittedPackets();
        if (!hub.SetKeyDown(2U, 1U, 'D') || !hub.SetKeyDown(3U, 1U, 'D')) {
            fail();
        }
        if (!hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 1ULL ||
            state.syntheticHeldState['D'].load(std::memory_order_acquire) != 1U) {
            fail();
        }
        if (!hub.SetKeyUp(2U, 1U, 'D')) {
            fail();
        }
        if (!hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 1ULL ||
            state.syntheticHeldState['D'].load(std::memory_order_acquire) != 1U) {
            fail();
        }
        if (!hub.SetKeyUp(3U, 1U, 'D')) {
            fail();
        }
        if (!hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 2ULL ||
            state.syntheticHeldState['D'].load(std::memory_order_acquire) != 0U) {
            fail();
        }

        if (!hub.SetGamepadContribution(4U, 1U, 0x1000U, 0U, 0U, 0, 0, 0, 0, true) ||
            !hub.SetGamepadContribution(5U, 1U, 0x2000U, 0U, 0U, 0, 0, 0, 0, true) ||
            !hub.SetGamepadContribution(4U, 1U, 0U, 0U, 0U, 0, 0, 0, 0, false) ||
            !hub.SetGamepadContribution(5U, 1U, 0U, 0U, 0U, 0, 0, 0, 0, false) ||
            !hub.FlushAndDrainForTest(500U)) {
            fail();
        }
    }

    // Case 4: Higher-priority preemption + lower-priority hold restoration
    if (ok) {
        const uint64_t pkts0 = transport.SubmittedPackets();
        if (!hub.SetKeyDown(6U, 1U, 'E') || !hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 1ULL) {
            fail();
        }
        // Higher tier preempts -> emits Release(RequireAck) + Press = 2 packets
        if (!hub.SetKeyDown(7U, 2U, 'E') || !hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 3ULL ||
            state.syntheticHeldState['E'].load(std::memory_order_acquire) != 1U) {
            fail();
        }
        // Higher tier releases -> emits Release(RequireAck) + Press restoring lower hold = 2 packets
        if (!hub.SetKeyUp(7U, 2U, 'E') || !hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 5ULL ||
            state.syntheticHeldState['E'].load(std::memory_order_acquire) != 1U) {
            fail();
        }
        // Lower tier releases -> emits 1 Release packet -> unheld
        if (!hub.SetKeyUp(6U, 1U, 'E') || !hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 6ULL ||
            state.syntheticHeldState['E'].load(std::memory_order_acquire) != 0U) {
            fail();
        }

        // Same preemption + restoration check on Mouse button
        const uint64_t pktsM = transport.SubmittedPackets();
        if (!hub.SetKeyDown(6U, 0U, VK_LBUTTON) ||
            !hub.SetKeyDown(7U, 3U, VK_LBUTTON) ||
            !hub.SetKeyUp(7U, 3U, VK_LBUTTON) ||
            !hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pktsM + 5ULL ||
            state.activeMouseButtonMask.load(std::memory_order_acquire) != mask::bridge::hm::MouseBtn_Left) {
            fail();
        }
        if (!hub.SetKeyUp(6U, 0U, VK_LBUTTON) || !hub.FlushAndDrainForTest(500U) ||
            state.activeMouseButtonMask.load(std::memory_order_acquire) != 0U) {
            fail();
        }
    }

    // Case 5: exclusiveMouseLock
    if (ok) {
        hub.SetExclusiveMouseLock(8U, 2U, true);
        if (!hub.FlushAndDrainForTest(500U)) {
            fail();
        }
        const uint64_t pkts0 = transport.SubmittedPackets();
        if (hub.SetMouseDelta(9U, 1U, 40, 40)) {
            fail(); // Strictly lower tier must be blocked
        }
        if (!hub.SetMouseDelta(8U, 2U, 10, -5)) {
            fail(); // Lock holder at tier 2 allowed
        }
        if (!hub.SetMouseDelta(10U, 3U, 5, 5)) {
            fail(); // Strictly higher tier 3 allowed
        }
        if (!hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 2ULL) {
            fail();
        }
        hub.SetExclusiveMouseLock(8U, 2U, false);
        if (!hub.SetMouseDelta(9U, 1U, 20, 20) ||
            !hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pkts0 + 3ULL) {
            fail();
        }
    }

    // Case 6: ReleaseAllOwnedByWorker + SeamlessSwap + ReleaseActiveHubNeutral
    if (ok) {
        if (!hub.SetKeyDown(11U, 2U, 'Q') ||
            !hub.SetKeyDown(11U, 2U, 'R') ||
            !hub.SetKeyDown(11U, 2U, VK_MBUTTON) ||
            !hub.SetGamepadContribution(11U, 2U, 0x4000U, 0U, 255U, 0, 0, 0, 0, true)) {
            fail();
        }
        hub.SetExclusiveMouseLock(11U, 2U, true);
        if (!hub.SetKeyDown(12U, 1U, 'Q') || !hub.SetKeyDown(12U, 1U, 'Z')) {
            fail();
        }
        if (!hub.FlushAndDrainForTest(500U)) {
            fail();
        }

        hub.ReleaseAllOwnedByWorker(11U);
        if (!hub.FlushAndDrainForTest(500U)) {
            fail();
        }
        if (state.syntheticHeldState['R'].load(std::memory_order_acquire) != 0U ||
            state.syntheticHeldState['Q'].load(std::memory_order_acquire) != 1U ||
            state.syntheticHeldState['Z'].load(std::memory_order_acquire) != 1U ||
            state.activeMouseButtonMask.load(std::memory_order_acquire) != 0U ||
            !hub.SetMouseDelta(12U, 1U, 3, 3) ||
            !hub.FlushAndDrainForTest(500U)) {
            fail();
        }

        const uint64_t pktsSwap = transport.SubmittedPackets();
        if (!hub.SetSeamlessSwap(12U, 1U, 'Z', 'X') ||
            !hub.FlushAndDrainForTest(500U) ||
            transport.SubmittedPackets() != pktsSwap + 1ULL ||
            state.syntheticHeldState['Z'].load(std::memory_order_acquire) != 0U ||
            state.syntheticHeldState['X'].load(std::memory_order_acquire) != 1U) {
            fail();
        }

        ParallelOutputHub::ReleaseActiveHubNeutral();
        if (!hub.FlushAndDrainForTest(500U) ||
            state.syntheticHeldState['Q'].load(std::memory_order_acquire) != 0U ||
            state.syntheticHeldState['X'].load(std::memory_order_acquire) != 0U ||
            state.activeMouseButtonMask.load(std::memory_order_acquire) != 0U) {
            fail();
        }
    }

    // A full ring with only one free entry must not expose half a tap.
    if (ok) {
        mask::core::SPSCQueue<uint32_t, 4> q;
        uint32_t v{};
        if (!q.try_push_pair(1,2) || q.try_push_pair(3,4) || !q.try_pop(v) || v != 1 ||
            !q.try_pop(v) || v != 2 || !q.empty() || !q.try_push(3) || !q.try_push_pair(4,5) ||
            !q.try_pop(v) || v != 3 || !q.try_pop(v) || v != 4 || !q.try_pop(v) || v != 5 || !q.empty()) fail();
        const auto before = transport.SubmittedPackets();
        if (!hub.SetKeyDown(2,1,'K') || !hub.TapInstant(3,1,'K',-1) ||
            !hub.TapInstant(3,1,'J',-1) || !hub.TapInstant(3,1,VK_LBUTTON,-1) ||
            !hub.FlushAndDrainForTest(1000) || transport.SubmittedPackets() != before + 5 ||
            !state.syntheticHeldState['K'].load() || state.syntheticHeldState['J'].load() ||
            state.activeMouseButtonMask.load() || !hub.SetKeyUp(2,1,'K') ||
            !hub.FlushAndDrainForTest(1000)) fail();
    }

    // Cross multiple FIFO wraps without pacing the producer. Check both
    // edges of each click were submitted and no synthetic hold remains.
    if (ok) {
        const auto before = transport.SubmittedPackets();
        constexpr size_t clicks = 2 * kHubLaneFifoCapacity;
        for (size_t i = 0; i < clicks && ok; ++i) {
            ok = hub.SetKeyDown(11U, 1U, VK_LBUTTON) && hub.SetKeyUp(11U, 1U, VK_LBUTTON);
        }
        if (!hub.FlushAndDrainForTest(2000U) ||
            transport.SubmittedPackets() != before + 2 * clicks ||
            state.activeMouseButtonMask.load(std::memory_order_acquire) != 0U) fail();
    }

    hub.Shutdown();
    s_activeHub_.store(prevActiveHub, std::memory_order_release);
    transport.Shutdown(false);
    return ok;
}

} // namespace mask::hid
