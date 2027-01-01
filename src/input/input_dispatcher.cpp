// InputDispatcher: turns engine key/mouse/gamepad transitions into OutputBatchItems for the
// native HID output queue, with virtual-echo tokens and inspector events.
// Split from input_pipeline.cpp (input sources stay there).

#include "core/timing_engine.hpp"
#include "input_pipeline_internal.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace mask::input {

using namespace pipeline_internal;

// =====================================================================================
//  InputDispatcher
// =====================================================================================

InputDispatcher::InputDispatcher(mask::core::EngineSharedState& sharedState, bool batchQueueMode) noexcept
    : sharedState_(sharedState)
    , hmHost_(mask::bridge::HIDMaestroHost::Instance())
    , batchQueueMode_(batchQueueMode) {}

InputDispatcher::~InputDispatcher() noexcept {
    FlushBatchWake();
}

void InputDispatcher::StampVirtualEchoToken(
    mask::core::EngineSharedState& state,
    uint16_t vk,
    bool isDown
) noexcept {
    if (vk == 0U || IsWheelVirtualKey(vk)) {
        return;
    }
    const uint16_t normVk = NormalizeEchoVk(vk);
    if (normVk == 0U || normVk >= 256U) {
        return;
    }
    const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
    if (isDown) {
        state.virtualEchoDownTsc[normVk].store(nowTsc, std::memory_order_release);
        state.virtualEchoDownCount[normVk].fetch_add(1U, std::memory_order_acq_rel);
    } else {
        state.virtualEchoUpTsc[normVk].store(nowTsc, std::memory_order_release);
        state.virtualEchoUpCount[normVk].fetch_add(1U, std::memory_order_acq_rel);
    }
}

void InputDispatcher::ClearVirtualEchoTokens(mask::core::EngineSharedState& state) noexcept {
    for (size_t i = 0; i < 256; ++i) {
        state.virtualEchoDownCount[i].store(0U, std::memory_order_release);
        state.virtualEchoUpCount[i].store(0U, std::memory_order_release);
        state.virtualEchoDownTsc[i].store(0ULL, std::memory_order_release);
        state.virtualEchoUpTsc[i].store(0ULL, std::memory_order_release);
    }
}

bool InputDispatcher::EnqueueMouseItem(
    uint32_t buttons,
    int32_t dx,
    int32_t dy,
    int32_t wheel,
    int32_t pan,
    uint64_t benchToken,
    int32_t ruleIndex,
    uint8_t deviceSlot
) noexcept {
    const bool isSim = sharedState_.simulateOnly.load(std::memory_order_acquire);
    const mask::core::OutputBatchItem item = mask::core::OutputBatchItem::MakeMouse(
        buttons,
        dx,
        dy,
        wheel,
        pan,
        mask::timing::TimingEngine::ReadTsc(),
        benchToken,
        ruleIndex,
        deviceSlot,
        isSim);
    return DispatchOutputBatchItem(item);
}

bool InputDispatcher::EnqueueKeyboardItem(
    uint8_t mods,
    const uint8_t* keys,
    int32_t keyCount,
    uint64_t benchToken,
    int32_t ruleIndex,
    uint8_t deviceSlot
) noexcept {
    const bool isSim = sharedState_.simulateOnly.load(std::memory_order_acquire);
    const uint8_t clamped = (keys != nullptr && keyCount > 0)
        ? static_cast<uint8_t>((std::min<int32_t>)(keyCount, 6))
        : 0U;
    const mask::core::OutputBatchItem item = mask::core::OutputBatchItem::MakeKeyboard(
        mods,
        keys,
        clamped,
        mask::timing::TimingEngine::ReadTsc(),
        benchToken,
        ruleIndex,
        deviceSlot,
        isSim);
    return DispatchOutputBatchItem(item);
}

bool InputDispatcher::EnqueueGamepadItem(
    uint16_t buttons,
    uint8_t lt,
    uint8_t rt,
    int16_t lx,
    int16_t ly,
    int16_t rx,
    int16_t ry,
    uint64_t benchToken,
    int32_t ruleIndex,
    uint8_t deviceSlot
) noexcept {
    const bool isSim = sharedState_.simulateOnly.load(std::memory_order_acquire);
    const mask::core::OutputBatchItem item = mask::core::OutputBatchItem::MakeGamepad(
        buttons,
        lt,
        rt,
        lx,
        ly,
        rx,
        ry,
        mask::timing::TimingEngine::ReadTsc(),
        benchToken,
        ruleIndex,
        deviceSlot,
        isSim);
    return DispatchOutputBatchItem(item);
}

bool InputDispatcher::DispatchOutputBatchItem(const mask::core::OutputBatchItem& rawItem) noexcept {
    mask::core::OutputBatchItem item = rawItem;
    const bool isSim = sharedState_.simulateOnly.load(std::memory_order_acquire) || item.IsSimulated();
    item.SetSimulated(isSim);
    if (item.enqueueTsc == 0ULL) {
        item.enqueueTsc = mask::timing::TimingEngine::ReadTsc();
    }

    bool ok = false;
    if (batchQueueMode_) {
        ok = sharedState_.outputBatchQueue.try_push(item);
        if (ok) {
            ++enqueuedSinceWake_;
            if (autoWake_) {
                FlushBatchWake();
            }
        } else {
            WakeOutput();
        }
    } else {
        const bool dryRun = sharedState_.benchDryRunOutput.load(std::memory_order_relaxed);
        ok = hmHost_.SubmitBatchHardware(&item, 1, dryRun, isSim);
    }

    if (ok && sharedState_.inspectorEnabled.load(std::memory_order_acquire)) {
        PushOutputInspectorEvent(item);
    }
    return Record(ok);
}

void InputDispatcher::FlushBatchWake() noexcept {
    if (enqueuedSinceWake_ > 0U) {
        enqueuedSinceWake_ = 0U;
        WakeOutput();
    }
}

bool InputDispatcher::DispatchKeyTransition(uint16_t vk, bool isDown) noexcept {
    if (IsMouseVirtualKey(vk)) {
        return DispatchMouseButtonTransition(vk, isDown);
    }
    const uint8_t boundedVk = static_cast<uint8_t>(vk & 0xFFU);
    if (boundedVk == 0U) {
        return false;
    }

    const uint8_t newVal = isDown ? 1U : 0U;
    const uint8_t prevVal = sharedState_.syntheticHeldState[boundedVk].load(std::memory_order_relaxed);
    if (prevVal == newVal && lastKbSubmitOk_) {
        if (newVal == 0U) {
            sharedState_.syntheticKeyBits[boundedVk >> 6].fetch_and(~(1ULL << (boundedVk & 63U)), std::memory_order_acq_rel);
        }
        return true;
    }

    const bool isSim = sharedState_.simulateOnly.load(std::memory_order_acquire);
    if (!isSim) {
        // Update echo token and echo timestamp BEFORE queuing/submitting to HIDMaestro
        StampVirtualEchoToken(sharedState_, boundedVk, isDown);
        StampSyntheticWrite();
    }
    sharedState_.syntheticHeldState[boundedVk].store(newVal, std::memory_order_release);
    if (newVal != 0U) {
        sharedState_.syntheticKeyBits[boundedVk >> 6].fetch_or(1ULL << (boundedVk & 63U), std::memory_order_acq_rel);
    } else {
        sharedState_.syntheticKeyBits[boundedVk >> 6].fetch_and(~(1ULL << (boundedVk & 63U)), std::memory_order_acq_rel);
    }
    return SubmitKeyboardReport();
}

bool InputDispatcher::DispatchMouseButtonTransition(uint16_t buttonVk, bool isDown, int32_t dx, int32_t dy) noexcept {
    const bool isSim = sharedState_.simulateOnly.load(std::memory_order_acquire);
    if (IsWheelVirtualKey(buttonVk)) {
        const uint32_t currentButtons = sharedState_.activeMouseButtonMask.load(std::memory_order_relaxed);
        if (isDown) {
            if (!isSim) {
                StampSyntheticWrite();
            }
            const int32_t wheelDelta = (buttonVk == mask::core::kVkWheelUp) ? 1 : -1;
            const bool ok = SubmitMouseReport(currentButtons, dx, dy, wheelDelta, 0);
            lastMouseSubmitOk_ = ok;
            return ok;
        }
        if (dx != 0 || dy != 0) {
            if (!isSim) {
                StampSyntheticWrite();
            }
            const bool ok = SubmitMouseReport(currentButtons, dx, dy, 0, 0);
            lastMouseSubmitOk_ = ok;
            return ok;
        }
        return true;
    }

    const uint8_t trackedVk = static_cast<uint8_t>(buttonVk & 0xFFU);
    const uint32_t btnBit = mask::bridge::hm::VkToHMMouseButtonBit(trackedVk);
    if (btnBit == 0U) {
        return false;
    }

    const uint32_t prevMask = sharedState_.activeMouseButtonMask.load(std::memory_order_acquire);
    const bool alreadySame = isDown ? ((prevMask & btnBit) != 0U) : ((prevMask & btnBit) == 0U);
    if (alreadySame && dx == 0 && dy == 0 && lastMouseSubmitOk_) {
        return true;
    }

    if (!isSim) {
        if (!alreadySame) {
            StampVirtualEchoToken(sharedState_, trackedVk, isDown);
        }
        StampSyntheticWrite();
    }
    sharedState_.syntheticHeldState[trackedVk].store(isDown ? 1U : 0U, std::memory_order_release);
    const uint32_t newMask = isDown
        ? (sharedState_.activeMouseButtonMask.fetch_or(btnBit, std::memory_order_acq_rel) | btnBit)
        : (sharedState_.activeMouseButtonMask.fetch_and(~btnBit, std::memory_order_acq_rel) & ~btnBit);

    const bool ok = SubmitMouseReport(newMask, dx, dy, 0, 0);
    lastMouseSubmitOk_ = ok;
    return ok;
}

bool InputDispatcher::DispatchSeamlessSwap(uint16_t releaseVk, uint16_t pressVk) noexcept {
    const uint8_t relVk = static_cast<uint8_t>(releaseVk & 0xFFU);
    const uint8_t prsVk = static_cast<uint8_t>(pressVk & 0xFFU);
    if (relVk == prsVk) {
        return IsWheelVirtualKey(prsVk) ? DispatchMouseButtonTransition(prsVk, true) : true;
    }
    if (relVk == 0U) {
        return DispatchKeyTransition(prsVk, true);
    }
    if (prsVk == 0U) {
        return DispatchKeyTransition(relVk, false);
    }

    const bool relMouse = IsMouseVirtualKey(relVk);
    const bool prsMouse = IsMouseVirtualKey(prsVk);
    const bool isSim = sharedState_.simulateOnly.load(std::memory_order_acquire);

    if (relMouse && prsMouse) {
        const bool relWheel = IsWheelVirtualKey(relVk);
        const bool prsWheel = IsWheelVirtualKey(prsVk);
        if (!isSim) {
            if (!relWheel) {
                StampVirtualEchoToken(sharedState_, relVk, false);
            }
            if (!prsWheel) {
                StampVirtualEchoToken(sharedState_, prsVk, true);
            }
            StampSyntheticWrite();
        }
        uint32_t clearBits = 0U;
        uint32_t setBits = 0U;
        if (!relWheel) {
            sharedState_.syntheticHeldState[relVk].store(0U, std::memory_order_release);
            clearBits = mask::bridge::hm::VkToHMMouseButtonBit(relVk);
        }
        int32_t wheelDelta = 0;
        if (!prsWheel) {
            sharedState_.syntheticHeldState[prsVk].store(1U, std::memory_order_release);
            setBits = mask::bridge::hm::VkToHMMouseButtonBit(prsVk);
        } else {
            wheelDelta = (prsVk == mask::core::kVkWheelUp) ? 1 : -1;
        }
        uint32_t newMask = sharedState_.activeMouseButtonMask.load(std::memory_order_acquire);
        if (clearBits != 0U) {
            newMask = sharedState_.activeMouseButtonMask.fetch_and(~clearBits, std::memory_order_acq_rel) & ~clearBits;
        }
        if (setBits != 0U) {
            newMask = sharedState_.activeMouseButtonMask.fetch_or(setBits, std::memory_order_acq_rel) | setBits;
        }
        const bool ok = SubmitMouseReport(newMask, 0, 0, wheelDelta, 0);
        lastMouseSubmitOk_ = ok;
        return ok;
    }
    if (!relMouse && !prsMouse) {
        if (!isSim) {
            StampVirtualEchoToken(sharedState_, relVk, false);
            StampVirtualEchoToken(sharedState_, prsVk, true);
            StampSyntheticWrite();
        }
        sharedState_.syntheticHeldState[relVk].store(0U, std::memory_order_release);
        sharedState_.syntheticHeldState[prsVk].store(1U, std::memory_order_release);
        sharedState_.syntheticKeyBits[relVk >> 6].fetch_and(~(1ULL << (relVk & 63U)), std::memory_order_acq_rel);
        sharedState_.syntheticKeyBits[prsVk >> 6].fetch_or(1ULL << (prsVk & 63U), std::memory_order_acq_rel);
        return SubmitKeyboardReport();
    }
    // Different devices: two reports, issued back to back (press first so there is no gap).
    const bool pressed  = DispatchKeyTransition(prsVk, true);
    const bool released = DispatchKeyTransition(relVk, false);
    return pressed && released;
}

bool InputDispatcher::DispatchMouseMoveUncoalesced(int32_t dx, int32_t dy) noexcept {
    if (dx == 0 && dy == 0) {
        return true;
    }
    const uint32_t currentButtons = sharedState_.activeMouseButtonMask.load(std::memory_order_relaxed);
    const bool ok = SubmitMouseReport(currentButtons, dx, dy, 0, 0);
    lastMouseSubmitOk_ = ok;
    return ok;
}

bool InputDispatcher::DispatchScrollWheel(int32_t wheelDelta, int32_t panDelta) noexcept {
    if (wheelDelta == 0 && panDelta == 0) {
        return true;
    }
    if (!sharedState_.simulateOnly.load(std::memory_order_acquire)) {
        StampSyntheticWrite();
    }
    const uint32_t currentButtons = sharedState_.activeMouseButtonMask.load(std::memory_order_relaxed);
    const bool ok = SubmitMouseReport(currentButtons, 0, 0, wheelDelta, panDelta);
    lastMouseSubmitOk_ = ok;
    return ok;
}

bool InputDispatcher::DispatchAbsoluteCursorMove(int32_t screenX, int32_t screenY) noexcept {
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

    const uint32_t currentButtons = sharedState_.activeMouseButtonMask.load(std::memory_order_relaxed);
    if (sharedState_.simulateOnly.load(std::memory_order_acquire)) {
        const bool simOk = SubmitMouseReport(currentButtons, 0, 0, 0, 0);
        lastMouseSubmitOk_ = simOk;
        return simOk;
    }

    const BOOL moved = SetCursorPos(targetX, targetY);
    if (hmHost_.AreControllersLive() || sharedState_.benchDryRunOutput.load(std::memory_order_relaxed)) {
        StampSyntheticWrite();
        const bool hidOk = SubmitMouseReport(currentButtons, 0, 0, 0, 0);
        lastMouseSubmitOk_ = hidOk;
        return (moved != FALSE) && hidOk;
    }
    if (moved != FALSE) {
        ++totalDispatched_;
        return true;
    }
    return false;
}

bool InputDispatcher::DispatchGamepadState(
    uint16_t buttons,
    uint8_t lt,
    uint8_t rt,
    int16_t lx,
    int16_t ly,
    int16_t rx,
    int16_t ry,
    int32_t ruleIndex,
    uint8_t deviceSlot
) noexcept {
    if (!sharedState_.simulateOnly.load(std::memory_order_acquire)) {
        StampSyntheticWrite();
    }
    return EnqueueGamepadItem(buttons, lt, rt, lx, ly, rx, ry, 0ULL, ruleIndex, deviceSlot);
}

void InputDispatcher::StampSyntheticWrite() noexcept {
    sharedState_.lastSyntheticHardwareWriteTsc.store(mask::timing::TimingEngine::ReadTsc(), std::memory_order_release);
}

void InputDispatcher::PushOutputInspectorEvent(const mask::core::OutputBatchItem& item) const noexcept {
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
        std::snprintf(buf, sizeof(buf), "%s Batch kind=%u", prefix, static_cast<unsigned>(item.kind));
    }
    ev.SetSummaryAscii(buf);
    sharedState_.TryPushInspectorEvent(ev);
}

bool InputDispatcher::SubmitMouseReport(
    uint32_t buttons,
    int32_t dx,
    int32_t dy,
    int32_t wheel,
    int32_t pan
) noexcept {
    return EnqueueMouseItem(buttons, dx, dy, wheel, pan, 0ULL, -1, 0U);
}

bool InputDispatcher::SubmitKeyboardReport() noexcept {
    uint8_t modifiersMask = 0;
    std::array<uint8_t, 6> activeHidKeys{};
    int32_t keyCount = 0;

    for (size_t w = 0; w < 4; ++w) {
        uint64_t bits = sharedState_.syntheticKeyBits[w].load(std::memory_order_acquire);
        while (bits != 0ULL) {
            const uint32_t bitIdx = FirstSetBitIndex64(bits);
            bits &= (bits - 1ULL);
            const uint16_t vk = static_cast<uint16_t>((w << 6) | bitIdx);
            if (sharedState_.syntheticHeldState[vk].load(std::memory_order_acquire) == 0U) {
                sharedState_.syntheticKeyBits[w].fetch_and(~(1ULL << bitIdx), std::memory_order_acq_rel);
                continue;
            }
            const uint16_t packed = kVkToHidAndMod[vk];
            const uint8_t modBit = static_cast<uint8_t>(packed >> 8);
            if (modBit != 0U) {
                modifiersMask |= modBit;
            } else {
                const uint8_t hidKey = static_cast<uint8_t>(packed & 0xFFU);
                if (hidKey != 0U && keyCount < 6) {
                    activeHidKeys[static_cast<size_t>(keyCount)] = hidKey;
                    ++keyCount;
                }
            }
        }
    }

    sharedState_.activeKeyModifierMask.store(modifiersMask, std::memory_order_release);
    const bool ok = EnqueueKeyboardItem(modifiersMask, activeHidKeys.data(), keyCount, 0ULL, -1, 0U);
    lastKbSubmitOk_ = ok;
    return ok;
}

bool InputDispatcher::Record(bool ok) noexcept {
    if (ok) [[likely]] {
        ++totalDispatched_;
        if (failureStreak_ != 0U) {
            failureStreak_ = 0U;
            sharedState_.outputFailureStreak.store(0U, std::memory_order_relaxed);
        }
    } else if (failureStreak_ < 1'000'000U) {
        ++failureStreak_;
        sharedState_.outputFailureStreak.store(failureStreak_, std::memory_order_relaxed);
    }
    return ok;
}

} // namespace mask::input
