#include "input/input_pipeline.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace mask::input {

namespace {

[[nodiscard]] inline uint32_t FirstSetBitIndex64(uint64_t mask) noexcept {
    unsigned long idx = 0;
    return _BitScanForward64(&idx, mask) ? static_cast<uint32_t>(idx) : 64U;
}

[[nodiscard]] inline char AsciiToLowerC(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] bool ContainsAsciiIgnoreCase(const char* haystack, size_t maxBytes, const char* needle) noexcept {
    if (haystack == nullptr || needle == nullptr || needle[0] == '\0') {
        return false;
    }
    const size_t nLen = std::strlen(needle);
    for (size_t i = 0U; i < maxBytes && haystack[i] != '\0'; ++i) {
        size_t j = 0U;
        while (j < nLen && (i + j) < maxBytes && haystack[i + j] != '\0' &&
               AsciiToLowerC(haystack[i + j]) == AsciiToLowerC(needle[j])) {
            ++j;
        }
        if (j == nLen) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] int HexNibbleValue(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

} // namespace

void FormatDeviceIdHex(const uint8_t bytes[32], char outHex[65]) noexcept {
    if (outHex == nullptr) {
        return;
    }
    static constexpr char kHex[] = "0123456789abcdef";
    if (bytes == nullptr) {
        std::memset(outHex, 0, 65U);
        return;
    }
    for (size_t i = 0U; i < 32U; ++i) {
        const uint8_t b = bytes[i];
        outHex[i * 2U]      = kHex[(b >> 4U) & 0x0FU];
        outHex[i * 2U + 1U] = kHex[b & 0x0FU];
    }
    outHex[64] = '\0';
}

bool ParseDeviceIdHex(std::string_view hex, uint8_t outBytes[32]) noexcept {
    if (outBytes == nullptr || hex.size() != 64U) {
        return false;
    }
    for (size_t i = 0U; i < 32U; ++i) {
        const int hi = HexNibbleValue(hex[i * 2U]);
        const int lo = HexNibbleValue(hex[i * 2U + 1U]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        outBytes[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

void RegisterVirtualDeviceVidPid(uint16_t vendorId, uint16_t productId) noexcept {
    if (vendorId == 0U && productId == 0U) {
        return;
    }
    const uint32_t packed = (static_cast<uint32_t>(vendorId) << 16) | static_cast<uint32_t>(productId);
    for (auto& slot : GameInputGlobalContext::registeredVirtualVidPids) {
        const uint32_t cur = slot.load(std::memory_order_relaxed);
        if (cur == packed) {
            return;
        }
        if (cur == 0U) {
            uint32_t expected = 0U;
            if (slot.compare_exchange_strong(expected, packed, std::memory_order_release, std::memory_order_relaxed) ||
                expected == packed) {
                return;
            }
        }
    }
}

void WakeEngine() noexcept {
    if (auto* state = GameInputGlobalContext::sharedState) {
        state->engineWakeSeq.fetch_add(1U, std::memory_order_release);
    }
    if (const HANDLE ev = GameInputGlobalContext::engineWakeEvent) {
        SetEvent(ev);
    }
}

void WakeWatchdog() noexcept {
    if (const HANDLE ev = GameInputGlobalContext::watchdogWakeEvent) {
        SetEvent(ev);
    }
}

void WakeOutput() noexcept {
    if (const HANDLE ev = GameInputGlobalContext::outputWakeEvent) {
        SetEvent(ev);
    }
}

bool IsSyntheticVirtualDeviceInfo(const GameInputDeviceInfo* info) noexcept {
    if (info == nullptr) {
        return false;
    }
    if (info->deviceFamily == GameInputFamilyVirtual) {
        return true;
    }
    if (info->displayName != nullptr && info->displayName->data != nullptr &&
        ContainsAsciiIgnoreCase(info->displayName->data,
                                info->displayName->sizeInBytes > 0U ? info->displayName->sizeInBytes : 128U,
                                "HIDMaestro")) {
        return true;
    }
    const uint16_t vid = info->vendorId;
    const uint16_t pid = info->productId;
    if ((vid == kHidMaestroMouseVid && pid == kHidMaestroMousePid) ||
        (vid == kHidMaestroKeyboardVid && (pid == kHidMaestroKeyboardPid || pid == kHidMaestroKeyboardPidAlt))) {
        return true;
    }

    uint16_t activeMouseVid = 0, activeMousePid = 0, activeKbVid = 0, activeKbPid = 0;
    uint16_t activeGpVid = 0, activeGpPid = 0;
    mask::bridge::HIDMaestroHost::Instance().Transport().GetActiveHardwareIds(
        activeMouseVid, activeMousePid, activeKbVid, activeKbPid, &activeGpVid, &activeGpPid);
    if ((activeMouseVid != 0U && vid == activeMouseVid && pid == activeMousePid) ||
        (activeKbVid != 0U && vid == activeKbVid && pid == activeKbPid)) {
        return true;
    }
    // Filter custom-VID virtual gamepad if provisioned (standard 045E:028E Xbox 360 is guarded by deviceFamily/displayName above)
    if (activeGpVid != 0U && activeGpVid != 0x045EU && vid == activeGpVid && pid == activeGpPid) {
        return true;
    }

    const uint32_t packed = (static_cast<uint32_t>(vid) << 16) | static_cast<uint32_t>(pid);
    for (const auto& entry : GameInputGlobalContext::registeredVirtualVidPids) {
        const uint32_t reg = entry.load(std::memory_order_relaxed);
        if (reg == 0U) {
            break;
        }
        if (reg == packed) {
            return true;
        }
    }
    return false;
}

bool IsSyntheticVirtualDevice(IGameInputDevice* device) noexcept {
    if (device == nullptr) {
        return false;
    }
    return IsSyntheticVirtualDeviceInfo(device->GetDeviceInfo());
}

void UpdatePhysicalAndEnqueueTransition(
    mask::core::EngineSharedState* state,
    uint16_t vk,
    bool isDown,
    uint64_t nowTsc,
    bool isMouse,
    bool trustedPhysicalSource
) noexcept {
    if (state == nullptr) {
        return;
    }
    const uint8_t boundedVk = static_cast<uint8_t>(vk & 0xFFU);
    if (boundedVk == 0U) {
        return;
    }

    const uint8_t newState = isDown ? 1U : 0U;

    // Secondary echo guard only for untrusted/aggregate readings where device identity could not be verified.
    // Verified physical sources (Raw Input with non-null hDevice, GameInput with verified physical deviceId)
    // have already been filtered at the hardware device level, so never drop real physical transitions
    // even when a macro is outputting the same VK concurrently.
    if (!trustedPhysicalSource) {
        const uint16_t echoVk = InputDispatcher::NormalizeEchoVk(boundedVk);
        const uint64_t echoStampTsc = isDown
            ? state->virtualEchoDownTsc[echoVk & 0xFFU].load(std::memory_order_acquire)
            : state->virtualEchoUpTsc[echoVk & 0xFFU].load(std::memory_order_acquire);
        const uint64_t echoWin = GameInputGlobalContext::echoSuppressionWindowTsc.load(std::memory_order_relaxed);
        const bool withinEchoWindow = (echoStampTsc != 0ULL) && (nowTsc >= echoStampTsc) &&
                                      ((nowTsc - echoStampTsc) <= echoWin);
        const uint8_t synthState = state->syntheticHeldState[boundedVk].load(std::memory_order_relaxed);

        if (withinEchoWindow && synthState == newState && boundedVk != VK_ESCAPE) {
            return;
        }
    }

    const uint8_t prevState = state->physicalKeyState[boundedVk].exchange(newState, std::memory_order_acq_rel);

    // Also mirror Left/Right modifiers into generic VK_SHIFT / VK_CONTROL / VK_MENU
    if (boundedVk == VK_LSHIFT || boundedVk == VK_RSHIFT) {
        const uint8_t l = state->physicalKeyState[VK_LSHIFT].load(std::memory_order_relaxed);
        const uint8_t r = state->physicalKeyState[VK_RSHIFT].load(std::memory_order_relaxed);
        state->physicalKeyState[VK_SHIFT].store((l | r) ? 1U : 0U, std::memory_order_release);
    } else if (boundedVk == VK_LCONTROL || boundedVk == VK_RCONTROL) {
        const uint8_t l = state->physicalKeyState[VK_LCONTROL].load(std::memory_order_relaxed);
        const uint8_t r = state->physicalKeyState[VK_RCONTROL].load(std::memory_order_relaxed);
        state->physicalKeyState[VK_CONTROL].store((l | r) ? 1U : 0U, std::memory_order_release);
    } else if (boundedVk == VK_LMENU || boundedVk == VK_RMENU) {
        const uint8_t l = state->physicalKeyState[VK_LMENU].load(std::memory_order_relaxed);
        const uint8_t r = state->physicalKeyState[VK_RMENU].load(std::memory_order_relaxed);
        state->physicalKeyState[VK_MENU].store((l | r) ? 1U : 0U, std::memory_order_release);
    }

    // Check physical emergency panic chord: L-Ctrl + R-Ctrl + Esc
    if (isDown &&
        state->panicChordEnabled.load(std::memory_order_relaxed) &&
        (boundedVk == VK_ESCAPE || boundedVk == VK_LCONTROL || boundedVk == VK_RCONTROL || boundedVk == VK_CONTROL)) [[unlikely]] {
        if (state->physicalKeyState[VK_LCONTROL].load(std::memory_order_relaxed) != 0U &&
            state->physicalKeyState[VK_RCONTROL].load(std::memory_order_relaxed) != 0U &&
            state->physicalKeyState[VK_ESCAPE].load(std::memory_order_relaxed) != 0U) {
            // The watchdog thread releases every output and pauses automation; the app keeps running.
            state->emergencyPanicTriggered.store(true, std::memory_order_release);
            WakeWatchdog();
            WakeEngine();
            return;
        }
    }

    // Interactive Click-to-Bind capture check
    if (isDown && state->captureBindTarget.load(std::memory_order_relaxed) != 0U) [[unlikely]] {
        state->capturedVk.store(boundedVk, std::memory_order_release);
        const HWND uiHwnd = GameInputGlobalContext::uiWindowHandle.load(std::memory_order_relaxed);
        if (uiHwnd != nullptr) {
            PostMessageW(uiHwnd, WM_APP_KEY_CAPTURED, static_cast<WPARAM>(boundedVk), isMouse ? 1 : 0);
        }
        return;
    }

    if (prevState != newState) {
        const mask::core::InputTriggerEvent ev{
            nowTsc,
            boundedVk,
            isDown,
            {0, 0, 0, 0, 0}
        };
        if (state->inputEventQueue.try_push(ev)) {
            WakeEngine();
        }
    }
}

void OnPhysicalInputForInspector(
    mask::core::EngineSharedState& state,
    uint16_t vk,
    bool isDown,
    uint8_t deviceSlot,
    uint64_t nowTsc,
    bool isMouse
) noexcept {
    if (!state.inspectorEnabled.load(std::memory_order_acquire)) {
        return;
    }
    const uint8_t boundedSlot = static_cast<uint8_t>(deviceSlot & 0x0FU);
    uint64_t ts = nowTsc;
    if (ts == 0ULL) {
        unsigned int aux = 0;
        ts = __rdtscp(&aux);
    }

    mask::core::InspectorEvent ev{};
    ev.timestampTsc   = ts;
    ev.latencyUs      = 0.0f;
    ev.matchedRuleIdx = -1;
    ev.rawVk          = vk;
    ev.isDown         = isDown;
    ev.activeLayer    = state.activeRemapLayer.load(std::memory_order_relaxed);
    ev.deviceSlot     = boundedSlot;
    ev.outputKind     = 0xFFU;
    ev.simulated      = state.simulateOnly.load(std::memory_order_relaxed);
    ev.batchCount     = 0U;

    char summary[48]{};
    std::snprintf(
        summary,
        sizeof(summary),
        "Phys #%u %s 0x%02X %s",
        static_cast<unsigned>(boundedSlot),
        isMouse ? "Mouse" : "Key",
        static_cast<unsigned>(vk & 0xFFU),
        isDown ? "DOWN" : "UP");
    ev.SetSummaryAscii(summary);
    state.TryPushInspectorEvent(ev);
}

PerDeviceInputState* FindOrAllocatePhysicalDeviceSlot(
    bool hasDeviceId,
    const APP_LOCAL_DEVICE_ID& deviceId
) noexcept {
    auto& table = GameInputGlobalContext::deviceStates;
    const uint64_t touch = ++GameInputGlobalContext::deviceTouchCounter;

    size_t freeIdx = kMaxPhysicalGameInputDevices;
    for (size_t i = 0; i < kMaxPhysicalGameInputDevices; ++i) {
        auto& entry = table[i];
        if (entry.active) {
            if (hasDeviceId) {
                if (entry.hasDeviceId && std::memcmp(&entry.deviceId, &deviceId, sizeof(APP_LOCAL_DEVICE_ID)) == 0) {
                    entry.lastTouchSeq = touch;
                    return &entry;
                }
            } else if (!entry.hasDeviceId) {
                entry.lastTouchSeq = touch;
                return &entry;
            }
        } else if (freeIdx == kMaxPhysicalGameInputDevices) {
            freeIdx = i;
        }
    }

    if (freeIdx == kMaxPhysicalGameInputDevices) {
        // Table full: evict the least recently seen idle slot (or oldest overall if all have active keys)
        size_t bestIdleIdx = kMaxPhysicalGameInputDevices;
        size_t bestAnyIdx = 0;
        for (size_t i = 0; i < kMaxPhysicalGameInputDevices; ++i) {
            const auto& entry = table[i];
            if (entry.lastTouchSeq < table[bestAnyIdx].lastTouchSeq) {
                bestAnyIdx = i;
            }
            const bool idle = (entry.kbBits[0] | entry.kbBits[1] | entry.kbBits[2] | entry.kbBits[3]) == 0ULL &&
                              entry.mouseButtons == 0U;
            if (idle && (bestIdleIdx == kMaxPhysicalGameInputDevices ||
                         entry.lastTouchSeq < table[bestIdleIdx].lastTouchSeq)) {
                bestIdleIdx = i;
            }
        }
        freeIdx = (bestIdleIdx != kMaxPhysicalGameInputDevices) ? bestIdleIdx : bestAnyIdx;
    }

    auto& slot = table[freeIdx];
    slot = PerDeviceInputState{};
    slot.deviceId = deviceId;
    slot.lastTouchSeq = touch;
    slot.active = true;
    slot.hasDeviceId = hasDeviceId;

    uint32_t activeCount = 0;
    for (const auto& entry : table) {
        if (entry.active) {
            ++activeCount;
        }
    }
    GameInputGlobalContext::activePhysicalDeviceCount.store(activeCount, std::memory_order_release);
    return &slot;
}

int CopyPhysicalDeviceInventory(
    std::array<PhysicalDeviceInfo, kMaxPhysicalGameInputDevices>& outList
) noexcept {
    while (GameInputGlobalContext::readingLock.test_and_set(std::memory_order_acquire)) {
        _mm_pause();
    }
    struct InventoryUnlock {
        ~InventoryUnlock() noexcept { GameInputGlobalContext::readingLock.clear(std::memory_order_release); }
    } unlock;

    int count = 0;
    for (size_t i = 0; i < kMaxPhysicalGameInputDevices; ++i) {
        const auto& entry = GameInputGlobalContext::deviceStates[i];
        if (!entry.active) {
            continue;
        }
        auto& dst = outList[static_cast<size_t>(count)];
        dst = PhysicalDeviceInfo{};
        std::memcpy(dst.deviceIdBytes, entry.deviceId.value, sizeof(dst.deviceIdBytes));
        FormatDeviceIdHex(dst.deviceIdBytes, dst.deviceIdHex);
        dst.vendorId   = entry.vendorId;
        dst.productId  = entry.productId;
        dst.isKeyboard = entry.isKeyboard;
        dst.isMouse    = entry.isMouse;
        std::wmemcpy(dst.displayName, entry.displayName, std::size(dst.displayName));
        dst.displayName[std::size(dst.displayName) - 1] = L'\0';
        ++count;
    }
    for (size_t i = static_cast<size_t>(count); i < kMaxPhysicalGameInputDevices; ++i) {
        outList[i] = PhysicalDeviceInfo{};
    }
    return count;
}

void PopulatePhysicalDeviceMetadata(
    PerDeviceInputState& slot,
    uint16_t vendorId,
    uint16_t productId,
    bool isKeyboard,
    bool isMouse,
    const char* utf8DisplayName
) noexcept {
    slot.vendorId   = vendorId;
    slot.productId  = productId;
    slot.isKeyboard = slot.isKeyboard || isKeyboard;
    slot.isMouse    = slot.isMouse || isMouse;

    bool haveName = false;
    if (utf8DisplayName != nullptr && utf8DisplayName[0] != '\0') {
        wchar_t wideTmp[128]{};
        const int wlen = MultiByteToWideChar(
            CP_UTF8, 0, utf8DisplayName, -1, wideTmp, static_cast<int>(std::size(wideTmp)));
        if (wlen > 1) {
            const size_t maxChars = std::size(slot.displayName) - 1;
            const size_t copyLen = (std::min<size_t>)(static_cast<size_t>(wlen - 1), maxChars);
            std::wmemcpy(slot.displayName, wideTmp, copyLen);
            slot.displayName[copyLen] = L'\0';
            haveName = true;
        }
    }

    if (!haveName) {
        const wchar_t* prefix = L"HID Device";
        if (slot.isKeyboard && !slot.isMouse) {
            prefix = L"HID Keyboard";
        } else if (slot.isMouse && !slot.isKeyboard) {
            prefix = L"HID Mouse";
        } else if (slot.isKeyboard && slot.isMouse) {
            prefix = L"HID Keyboard/Mouse";
        }
        std::swprintf(
            slot.displayName,
            std::size(slot.displayName),
            L"%ls (%04X:%04X)",
            prefix,
            static_cast<unsigned>(slot.vendorId),
            static_cast<unsigned>(slot.productId));
    }

    slot.hasMetadata = true;
}

void ProcessGameInputReading(IGameInputReading* reading) noexcept {
    if (reading == nullptr) {
        return;
    }
    auto* state = GameInputGlobalContext::sharedState;
    if (state == nullptr) {
        return;
    }

    // Check if the reading came from one of our own HIDMaestro virtual controllers,
    // copying deviceId and metadata before releasing the COM pointer so zero COM refs are ever held.
    IGameInputDevice* device = nullptr;
    reading->GetDevice(&device);
    bool isVirtual = false;
    bool hasDeviceId = false;
    APP_LOCAL_DEVICE_ID deviceId{};
    uint16_t vendorId = 0;
    uint16_t productId = 0;
    bool infoIsKeyboard = false;
    bool infoIsMouse = false;
    char rawDisplayName[128]{};
    if (device != nullptr) {
        const GameInputDeviceInfo* info = device->GetDeviceInfo();
        if (info != nullptr) {
            isVirtual = IsSyntheticVirtualDeviceInfo(info);
            if (!isVirtual) {
                deviceId = info->deviceId;
                hasDeviceId = true;
                vendorId = info->vendorId;
                productId = info->productId;
                infoIsKeyboard = ((info->supportedInput & GameInputKindKeyboard) != 0) || (info->keyboardInfo != nullptr);
                infoIsMouse    = ((info->supportedInput & GameInputKindMouse) != 0)    || (info->mouseInfo != nullptr);
                if (info->displayName != nullptr && info->displayName->data != nullptr && info->displayName->data[0] != '\0') {
                    const size_t maxCopy = sizeof(rawDisplayName) - 1;
                    size_t limit = info->displayName->sizeInBytes;
                    if (limit == 0U || limit > maxCopy) {
                        limit = maxCopy;
                    }
                    size_t i = 0;
                    for (; i < limit && info->displayName->data[i] != '\0'; ++i) {
                        rawDisplayName[i] = info->displayName->data[i];
                    }
                    rawDisplayName[i] = '\0';
                }
            }
        }
        device->Release();
        device = nullptr;
    }
    if (isVirtual) {
        return;
    }

    const GameInputKind kind = reading->GetInputKind();
    const bool readingIsKb    = (kind & GameInputKindKeyboard) != 0;
    const bool readingIsMouse = (kind & GameInputKindMouse) != 0;
    if (!readingIsKb && !readingIsMouse) {
        return;
    }

    struct PendingPerDeviceEvent {
        uint8_t  deviceKind{0};
        uint16_t vk{0};
        bool     isDown{false};
    };
    const auto perDevCb = GameInputGlobalContext::perDeviceCallback.load(std::memory_order_acquire);
    const bool inspOn   = state->inspectorEnabled.load(std::memory_order_acquire);
    const bool collectPerDevice = (perDevCb != nullptr) || inspOn;
    PendingPerDeviceEvent pendingDevEvents[40]{};
    size_t pendingDevCount = 0;
    uint8_t devIdBytesCopy[32]{};
    uint8_t devSlotIdx = 0U;
    uint64_t nowTsc = 0;

    {
        // Short critical section: the callback thread and the polling thread both update per-device state.
        while (GameInputGlobalContext::readingLock.test_and_set(std::memory_order_acquire)) {
            _mm_pause();
        }
        struct ReadingUnlock {
            ~ReadingUnlock() noexcept { GameInputGlobalContext::readingLock.clear(std::memory_order_release); }
        } readingUnlock;

        PerDeviceInputState* slot = FindOrAllocatePhysicalDeviceSlot(hasDeviceId, deviceId);
        devSlotIdx = static_cast<uint8_t>(slot - GameInputGlobalContext::deviceStates.data());
        const uint64_t readingTs = reading->GetTimestamp();

        unsigned int aux = 0;
        nowTsc = __rdtscp(&aux);
        if (!slot->hasMetadata) {
            PopulatePhysicalDeviceMetadata(
                *slot,
                vendorId,
                productId,
                infoIsKeyboard || readingIsKb,
                infoIsMouse || readingIsMouse,
                rawDisplayName);
        } else {
            if (readingIsKb) {
                slot->isKeyboard = true;
            }
            if (readingIsMouse) {
                slot->isMouse = true;
            }
        }

        if (perDevCb != nullptr) {
            std::memcpy(devIdBytesCopy, slot->deviceId.value, sizeof(devIdBytesCopy));
        }

        // 1. Process Keyboard Reading
        if (readingIsKb) {
            if (!slot->hasKbReading || readingTs != slot->lastKbTimestamp) {
                slot->hasKbReading = true;
                slot->lastKbTimestamp = readingTs;

                std::array<GameInputKeyState, 32> keyStates{};
                const uint32_t rawCount = reading->GetKeyState(static_cast<uint32_t>(keyStates.size()), keyStates.data());
                const uint32_t count = (rawCount <= static_cast<uint32_t>(keyStates.size()))
                    ? rawCount : static_cast<uint32_t>(keyStates.size());

                uint64_t deviceBits[4]{0, 0, 0, 0};
                for (uint32_t i = 0; i < count; ++i) {
                    uint8_t vk = keyStates[i].virtualKey;
                    const uint32_t sc = keyStates[i].scanCode;
                    // Refine generic modifier VKs using hardware scan codes when provided
                    if (vk == VK_SHIFT) {
                        vk = (sc == 0x36U) ? VK_RSHIFT : VK_LSHIFT;
                    } else if (vk == VK_CONTROL) {
                        vk = (sc > 0xFFU) ? VK_RCONTROL : VK_LCONTROL;
                    } else if (vk == VK_MENU) {
                        vk = (sc > 0xFFU) ? VK_RMENU : VK_LMENU;
                    }
                    // Skip 0 and mouse VKs in the keyboard bitmask
                    if (vk != 0U &&
                        vk != VK_LBUTTON && vk != VK_RBUTTON && vk != VK_MBUTTON &&
                        vk != VK_XBUTTON1 && vk != VK_XBUTTON2) {
                        deviceBits[vk >> 6] |= (1ULL << (vk & 63U));
                    }
                }

                if (collectPerDevice) {
                    for (size_t w = 0; w < 4; ++w) {
                        uint64_t devDiff = deviceBits[w] ^ slot->kbBits[w];
                        while (devDiff != 0ULL) {
                            const uint32_t bitIdx = FirstSetBitIndex64(devDiff);
                            devDiff &= (devDiff - 1ULL);
                            const uint16_t vk = static_cast<uint16_t>((w << 6) | bitIdx);
                            if (vk != 0U && pendingDevCount < std::size(pendingDevEvents)) {
                                const bool isDown = ((deviceBits[w] >> bitIdx) & 1ULL) != 0ULL;
                                pendingDevEvents[pendingDevCount++] = PendingPerDeviceEvent{1U, vk, isDown};
                            }
                        }
                    }
                }

                for (size_t w = 0; w < 4; ++w) {
                    slot->kbBits[w] = deviceBits[w];
                }

                uint64_t combinedBits[4]{0, 0, 0, 0};
                for (size_t d = 0; d < kMaxPhysicalGameInputDevices; ++d) {
                    const auto& entry = GameInputGlobalContext::deviceStates[d];
                    if (!entry.active) {
                        continue;
                    }
                    combinedBits[0] |= entry.kbBits[0];
                    combinedBits[1] |= entry.kbBits[1];
                    combinedBits[2] |= entry.kbBits[2];
                    combinedBits[3] |= entry.kbBits[3];
                }

                // Diff against previous combined keyboard state using 4 XORs + _BitScanForward64
                for (size_t w = 0; w < 4; ++w) {
                    uint64_t diff = combinedBits[w] ^ GameInputGlobalContext::prevCombinedKbBits[w];
                    if (diff == 0ULL) {
                        continue;
                    }
                    GameInputGlobalContext::prevCombinedKbBits[w] = combinedBits[w];
                    while (diff != 0ULL) {
                        const uint32_t bitIdx = FirstSetBitIndex64(diff);
                        diff &= (diff - 1ULL);
                        const uint16_t vk = static_cast<uint16_t>((w << 6) | bitIdx);
                        if (vk != 0U) {
                            const bool isDown = ((combinedBits[w] >> bitIdx) & 1ULL) != 0ULL;
                            UpdatePhysicalAndEnqueueTransition(state, vk, isDown, nowTsc, false, hasDeviceId);
                        }
                    }
                }
            }
        }

        // 2. Process Mouse Reading
        if (readingIsMouse) {
            if (!slot->hasMouseReading || readingTs != slot->lastMouseTimestamp) {
                GameInputMouseState ms{};
                if (reading->GetMouseState(&ms)) {
                    slot->hasMouseReading = true;
                    slot->lastMouseTimestamp = readingTs;
                    const uint32_t newDevButtons = static_cast<uint32_t>(ms.buttons);
                    const uint32_t devDiffMask = newDevButtons ^ slot->mouseButtons;
                    slot->mouseButtons = newDevButtons;

                    struct MouseBtnMap {
                        uint32_t flag;
                        uint16_t vk;
                    };
                    constexpr MouseBtnMap kMap[5] = {
                        { static_cast<uint32_t>(GameInputMouseLeftButton),   VK_LBUTTON  },
                        { static_cast<uint32_t>(GameInputMouseRightButton),  VK_RBUTTON  },
                        { static_cast<uint32_t>(GameInputMouseMiddleButton), VK_MBUTTON  },
                        { static_cast<uint32_t>(GameInputMouseButton4),      VK_XBUTTON1 },
                        { static_cast<uint32_t>(GameInputMouseButton5),      VK_XBUTTON2 }
                    };

                    if (collectPerDevice && devDiffMask != 0U) {
                        for (const auto& m : kMap) {
                            if ((devDiffMask & m.flag) != 0U && pendingDevCount < std::size(pendingDevEvents)) {
                                const bool isDown = (newDevButtons & m.flag) != 0U;
                                pendingDevEvents[pendingDevCount++] = PendingPerDeviceEvent{2U, m.vk, isDown};
                            }
                        }
                    }

                    uint32_t combinedMask = 0U;
                    for (size_t d = 0; d < kMaxPhysicalGameInputDevices; ++d) {
                        const auto& entry = GameInputGlobalContext::deviceStates[d];
                        if (entry.active) {
                            combinedMask |= entry.mouseButtons;
                        }
                    }

                    const uint32_t prevMask = GameInputGlobalContext::prevCombinedMouseButtonsMask;
                    const uint32_t diffMask = combinedMask ^ prevMask;

                    if (diffMask != 0U) {
                        GameInputGlobalContext::prevCombinedMouseButtonsMask = combinedMask;
                        for (const auto& m : kMap) {
                            if ((diffMask & m.flag) != 0U) {
                                const bool isDown = (combinedMask & m.flag) != 0U;
                                UpdatePhysicalAndEnqueueTransition(state, m.vk, isDown, nowTsc, true, hasDeviceId);
                            }
                        }
                    }
                }
            }
        }
    }

    // Invoke Live Inspector and per-device transition callback outside readingLock to avoid any re-entrancy/deadlock.
    if (pendingDevCount > 0U) {
        for (size_t i = 0; i < pendingDevCount; ++i) {
            const auto& pde = pendingDevEvents[i];
            OnPhysicalInputForInspector(*state, pde.vk, pde.isDown, devSlotIdx, nowTsc, pde.deviceKind == 2U);
            if (perDevCb != nullptr) {
                perDevCb(
                    devIdBytesCopy,
                    pde.deviceKind,
                    pde.vk,
                    pde.isDown,
                    nowTsc);
            }
        }
    }
}

void CALLBACK OnGameInputReadingCallback(
    _In_ GameInputCallbackToken /*callbackToken*/,
    _In_ void* /*context*/,
    _In_ IGameInputReading* reading,
    _In_ bool /*hasOverrunOccurred*/
) noexcept {
    ProcessGameInputReading(reading);
}

// =====================================================================================
//  Raw Input listener (background-safe second source for physical keyboard / mouse buttons)
// =====================================================================================

namespace {

constexpr const wchar_t* kRawSinkWndClass = L"MaskRawInputSinkWindow";

struct RawDeviceEntry {
    HANDLE   hDevice{nullptr};
    uint16_t vendorId{0};
    uint16_t productId{0};
    bool     pathNamesHidMaestro{false};
};

std::array<RawDeviceEntry, 32> g_rawDevices{};
size_t                         g_rawDeviceNext{0};
SRWLOCK                        g_rawDeviceLock = SRWLOCK_INIT;

HANDLE             g_rawThread{nullptr};
std::atomic<DWORD> g_rawThreadId{0};
std::atomic<HWND>  g_rawSinkHwnd{nullptr};
std::atomic<bool>  g_rawStop{false};

[[nodiscard]] bool ParseHex4W(const wchar_t* p, uint16_t& out) noexcept {
    uint16_t v = 0;
    for (int i = 0; i < 4; ++i) {
        const wchar_t c = p[i];
        int d = -1;
        if (c >= L'0' && c <= L'9') d = c - L'0';
        else if (c >= L'a' && c <= L'f') d = 10 + (c - L'a');
        else if (c >= L'A' && c <= L'F') d = 10 + (c - L'A');
        if (d < 0) return false;
        v = static_cast<uint16_t>((v << 4) | static_cast<uint16_t>(d));
    }
    out = v;
    return true;
}

[[nodiscard]] bool StartsWithUpperW(const wchar_t* s, const wchar_t* upperPrefix) noexcept {
    for (; *upperPrefix != L'\0'; ++s, ++upperPrefix) {
        const wchar_t c = (*s >= L'a' && *s <= L'z') ? static_cast<wchar_t>(*s - L'a' + L'A') : *s;
        if (c != *upperPrefix) return false;
    }
    return true;
}

void ClearRawDeviceCache() noexcept {
    AcquireSRWLockExclusive(&g_rawDeviceLock);
    g_rawDevices.fill(RawDeviceEntry{});
    g_rawDeviceNext = 0;
    ReleaseSRWLockExclusive(&g_rawDeviceLock);
}

void ForgetRawDevice(HANDLE hDevice) noexcept {
    AcquireSRWLockExclusive(&g_rawDeviceLock);
    for (auto& e : g_rawDevices) {
        if (e.hDevice == hDevice) {
            e = RawDeviceEntry{};
        }
    }
    ReleaseSRWLockExclusive(&g_rawDeviceLock);
}

/// Looks up (or reads once and caches) the VID/PID and HIDMaestro marker of a Raw Input device.
[[nodiscard]] bool LookupRawDevice(HANDLE hDevice, RawDeviceEntry& out) noexcept {
    AcquireSRWLockShared(&g_rawDeviceLock);
    for (const auto& e : g_rawDevices) {
        if (e.hDevice == hDevice) {
            out = e;
            ReleaseSRWLockShared(&g_rawDeviceLock);
            return true;
        }
    }
    ReleaseSRWLockShared(&g_rawDeviceLock);

    wchar_t path[512]{};
    UINT chars = static_cast<UINT>(std::size(path));
    const UINT res = GetRawInputDeviceInfoW(hDevice, RIDI_DEVICENAME, path, &chars);
    if (res == static_cast<UINT>(-1) || path[0] == L'\0') {
        return false;
    }
    path[std::size(path) - 1] = L'\0';

    RawDeviceEntry entry{};
    entry.hDevice = hDevice;
    for (const wchar_t* p = path; *p != L'\0'; ++p) {
        if (entry.vendorId == 0U && StartsWithUpperW(p, L"VID_")) {
            (void)ParseHex4W(p + 4, entry.vendorId);
        } else if (entry.productId == 0U && StartsWithUpperW(p, L"PID_")) {
            (void)ParseHex4W(p + 4, entry.productId);
        } else if (!entry.pathNamesHidMaestro && StartsWithUpperW(p, L"HIDMAESTRO")) {
            entry.pathNamesHidMaestro = true;
        }
    }

    AcquireSRWLockExclusive(&g_rawDeviceLock);
    g_rawDevices[g_rawDeviceNext] = entry;
    g_rawDeviceNext = (g_rawDeviceNext + 1U) % g_rawDevices.size();
    ReleaseSRWLockExclusive(&g_rawDeviceLock);
    out = entry;
    return true;
}

/// Same rules as RemapEngine's IsVirtualHidMaestroDevice. Evaluated on every event (not cached), because the
/// active virtual IDs only become known once the devices have been provisioned.
[[nodiscard]] bool IsVirtualRawDevice(const RawDeviceEntry& d) noexcept {
    if (d.pathNamesHidMaestro) {
        return true;
    }
    const uint16_t vid = d.vendorId;
    const uint16_t pid = d.productId;
    if ((vid == kHidMaestroMouseVid && pid == kHidMaestroMousePid) ||
        (vid == kHidMaestroKeyboardVid && (pid == kHidMaestroKeyboardPid || pid == kHidMaestroKeyboardPidAlt))) {
        return true;
    }
    uint16_t activeMouseVid = 0, activeMousePid = 0, activeKbVid = 0, activeKbPid = 0;
    mask::bridge::HIDMaestroHost::Instance().GetActiveVirtualHardwareIds(
        activeMouseVid, activeMousePid, activeKbVid, activeKbPid);
    if ((activeMouseVid != 0U && vid == activeMouseVid && pid == activeMousePid) ||
        (activeKbVid != 0U && vid == activeKbVid && pid == activeKbPid)) {
        return true;
    }
    if (vid != 0U || pid != 0U) {
        const uint32_t packed = (static_cast<uint32_t>(vid) << 16) | static_cast<uint32_t>(pid);
        for (const auto& entry : GameInputGlobalContext::registeredVirtualVidPids) {
            const uint32_t reg = entry.load(std::memory_order_relaxed);
            if (reg == 0U) {
                break;
            }
            if (reg == packed) {
                return true;
            }
        }
    }
    return false;
}

/// Registers the sink window for keyboard and mouse Raw Input unless a live window in this process (normally
/// RemapEngine's, which forwards to ProcessRawInputData) already holds that registration.
void EnsureRawInputRegistration(HWND sinkHwnd) noexcept {
    RAWINPUTDEVICE regs[32]{};
    UINT n = static_cast<UINT>(std::size(regs));
    const UINT got = GetRegisteredRawInputDevices(regs, &n, sizeof(RAWINPUTDEVICE));
    bool haveKb = false;
    bool haveMouse = false;
    if (got != static_cast<UINT>(-1)) {
        for (UINT i = 0; i < got; ++i) {
            if (regs[i].usUsagePage != 0x01U || regs[i].hwndTarget == nullptr || !IsWindow(regs[i].hwndTarget)) {
                continue;
            }
            if (regs[i].usUsage == 0x06U) haveKb = true;
            if (regs[i].usUsage == 0x02U) haveMouse = true;
        }
    }
    if (haveKb && haveMouse) {
        return;
    }
    RAWINPUTDEVICE rids[2]{};
    UINT count = 0;
    if (!haveKb) {
        rids[count].usUsagePage = 0x01U;
        rids[count].usUsage     = 0x06U;
        rids[count].dwFlags     = RIDEV_INPUTSINK | RIDEV_DEVNOTIFY;
        rids[count].hwndTarget  = sinkHwnd;
        ++count;
    }
    if (!haveMouse) {
        rids[count].usUsagePage = 0x01U;
        rids[count].usUsage     = 0x02U;
        rids[count].dwFlags     = RIDEV_INPUTSINK | RIDEV_DEVNOTIFY;
        rids[count].hwndTarget  = sinkHwnd;
        ++count;
    }
    if (RegisterRawInputDevices(rids, count, sizeof(RAWINPUTDEVICE)) != FALSE) {
        ClearRawDeviceCache(); // device handles may have been reused while someone else held the registration
    }
}

void RemoveRawInputRegistrationIfOurs(HWND sinkHwnd) noexcept {
    RAWINPUTDEVICE regs[32]{};
    UINT n = static_cast<UINT>(std::size(regs));
    const UINT got = GetRegisteredRawInputDevices(regs, &n, sizeof(RAWINPUTDEVICE));
    if (got == static_cast<UINT>(-1)) {
        return;
    }
    RAWINPUTDEVICE rem[2]{};
    UINT count = 0;
    for (UINT i = 0; i < got && count < 2U; ++i) {
        if (regs[i].usUsagePage == 0x01U && (regs[i].usUsage == 0x06U || regs[i].usUsage == 0x02U) &&
            regs[i].hwndTarget == sinkHwnd) {
            rem[count].usUsagePage = 0x01U;
            rem[count].usUsage     = regs[i].usUsage;
            rem[count].dwFlags     = RIDEV_REMOVE;
            rem[count].hwndTarget  = nullptr;
            ++count;
        }
    }
    if (count > 0U) {
        (void)RegisterRawInputDevices(rem, count, sizeof(RAWINPUTDEVICE));
    }
}

LRESULT CALLBACK RawInputSinkWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
    if (msg == WM_INPUT) {
        RAWINPUT raw{};
        UINT sz = sizeof(raw);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, &raw, &sz, sizeof(RAWINPUTHEADER)) !=
            static_cast<UINT>(-1)) {
            ProcessRawInputData(raw);
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam); // lets the system free the raw input buffer
    }
    if (msg == WM_APP_REFRESH_RAW) {
        EnsureRawInputRegistration(hwnd);
        return 0;
    }
    if (msg == WM_INPUT_DEVICE_CHANGE) {
        if (wParam == GIDC_REMOVAL) {
            ForgetRawDevice(reinterpret_cast<HANDLE>(lParam));
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

DWORD WINAPI RawInputListenerThread(LPVOID) noexcept {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    MSG msg{};
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE); // create this thread's message queue

    const HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = &RawInputSinkWndProc;
    wc.hInstance     = hInst;
    wc.lpszClassName = kRawSinkWndClass;
    SetLastError(0);
    const ATOM atom = RegisterClassExW(&wc);
    HWND hwnd = nullptr;
    if (atom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
        hwnd = CreateWindowExW(0U, kRawSinkWndClass, L"", 0U, 0, 0, 0, 0, HWND_MESSAGE, nullptr, hInst, nullptr);
    }
    if (hwnd == nullptr) {
        return 0;
    }
    g_rawSinkHwnd.store(hwnd, std::memory_order_release);

    ULONGLONG nextRegistrationCheck = 0;
    while (!g_rawStop.load(std::memory_order_acquire)) {
        const ULONGLONG now = GetTickCount64();
        if (now >= nextRegistrationCheck) {
            EnsureRawInputRegistration(hwnd);
            nextRegistrationCheck = now + 100ULL;
        }
        (void)MsgWaitForMultipleObjectsEx(0, nullptr, 100U, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                g_rawStop.store(true, std::memory_order_release);
                break;
            }
            if (msg.hwnd == nullptr && msg.message == WM_APP_REFRESH_RAW) {
                EnsureRawInputRegistration(hwnd);
                nextRegistrationCheck = GetTickCount64() + 100ULL;
                continue;
            }
            DispatchMessageW(&msg);
        }
    }

    g_rawSinkHwnd.store(nullptr, std::memory_order_release);
    RemoveRawInputRegistrationIfOurs(hwnd);
    DestroyWindow(hwnd);
    return 0;
}

} // namespace

void ProcessRawInputData(const RAWINPUT& raw) noexcept {
    auto* state = GameInputGlobalContext::sharedState;
    if (state == nullptr || raw.header.hDevice == nullptr) {
        return; // no device handle = injected by software, not a physical device
    }
    if (raw.header.dwType != RIM_TYPEKEYBOARD && raw.header.dwType != RIM_TYPEMOUSE) {
        return;
    }
    if (raw.header.dwType == RIM_TYPEMOUSE && raw.data.mouse.usButtonFlags == 0U) {
        return; // movement only (the bulk of mouse traffic): nothing to do
    }
    RawDeviceEntry dev{};
    if (!LookupRawDevice(raw.header.hDevice, dev) || IsVirtualRawDevice(dev)) {
        return;
    }

    unsigned int aux = 0;
    const uint64_t nowTsc = __rdtscp(&aux);

    if (raw.header.dwType == RIM_TYPEKEYBOARD) {
        const RAWKEYBOARD& kb = raw.data.keyboard;
        uint16_t vk = static_cast<uint16_t>(kb.VKey & 0xFFU);
        if (vk == 0U || vk == 0xFFU) {
            return;
        }
        if (vk == VK_SHIFT) {
            if ((kb.Flags & RI_KEY_E0) != 0U) {
                return; // "fake" shift the keyboard sends around navigation keys, not a real Shift press
            }
            vk = (kb.MakeCode == 0x36U) ? VK_RSHIFT : VK_LSHIFT;
        } else if (vk == VK_CONTROL) {
            vk = ((kb.Flags & RI_KEY_E0) != 0U) ? VK_RCONTROL : VK_LCONTROL;
        } else if (vk == VK_MENU) {
            vk = ((kb.Flags & RI_KEY_E0) != 0U) ? VK_RMENU : VK_LMENU;
        }
        if (InputDispatcher::IsMouseVirtualKey(vk)) {
            return;
        }
        const bool isDown = (kb.Flags & RI_KEY_BREAK) == 0U;
        if (state->physicalKeyState[vk].load(std::memory_order_relaxed) == (isDown ? 1U : 0U)) {
            return; // auto-repeat, or GameInput already reported it
        }
        UpdatePhysicalAndEnqueueTransition(state, vk, isDown, nowTsc, false, true);
        return;
    }

    const USHORT flags = raw.data.mouse.usButtonFlags;
    struct ButtonFlags {
        USHORT   down;
        USHORT   up;
        uint16_t vk;
    };
    constexpr ButtonFlags kButtons[5] = {
        { RI_MOUSE_LEFT_BUTTON_DOWN,   RI_MOUSE_LEFT_BUTTON_UP,   VK_LBUTTON  },
        { RI_MOUSE_RIGHT_BUTTON_DOWN,  RI_MOUSE_RIGHT_BUTTON_UP,  VK_RBUTTON  },
        { RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_UP, VK_MBUTTON  },
        { RI_MOUSE_BUTTON_4_DOWN,      RI_MOUSE_BUTTON_4_UP,      VK_XBUTTON1 },
        { RI_MOUSE_BUTTON_5_DOWN,      RI_MOUSE_BUTTON_5_UP,      VK_XBUTTON2 },
    };
    for (const auto& b : kButtons) {
        // A report can carry both a down and an up for the same button; apply them in that order.
        if ((flags & b.down) != 0U && state->physicalKeyState[b.vk].load(std::memory_order_relaxed) == 0U) {
            UpdatePhysicalAndEnqueueTransition(state, b.vk, true, nowTsc, true, true);
        }
        if ((flags & b.up) != 0U && state->physicalKeyState[b.vk].load(std::memory_order_relaxed) != 0U) {
            UpdatePhysicalAndEnqueueTransition(state, b.vk, false, nowTsc, true, true);
        }
    }
}

void StartRawInputListener() noexcept {
    if (g_rawThread != nullptr) {
        return;
    }
    g_rawStop.store(false, std::memory_order_release);
    DWORD tid = 0;
    g_rawThread = CreateThread(nullptr, 0, &RawInputListenerThread, nullptr, 0, &tid);
    g_rawThreadId.store(g_rawThread != nullptr ? tid : 0U, std::memory_order_release);
}

void StopRawInputListener() noexcept {
    if (g_rawThread == nullptr) {
        return;
    }
    g_rawStop.store(true, std::memory_order_release);
    const DWORD tid = g_rawThreadId.load(std::memory_order_acquire);
    if (tid != 0U) {
        (void)PostThreadMessageW(tid, WM_QUIT, 0, 0);
    }
    (void)WaitForSingleObject(g_rawThread, 2000U);
    CloseHandle(g_rawThread);
    g_rawThread = nullptr;
    g_rawThreadId.store(0U, std::memory_order_release);
    g_rawSinkHwnd.store(nullptr, std::memory_order_release);
}

void NotifyRawInputOwnerReleased() noexcept {
    if (const HWND hwnd = g_rawSinkHwnd.load(std::memory_order_acquire)) {
        (void)PostMessageW(hwnd, WM_APP_REFRESH_RAW, 0, 0);
        return;
    }
    const DWORD tid = g_rawThreadId.load(std::memory_order_acquire);
    if (tid != 0U) {
        (void)PostThreadMessageW(tid, WM_APP_REFRESH_RAW, 0, 0);
    }
}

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
    unsigned int aux = 0;
    const uint64_t nowTsc = __rdtscp(&aux);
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
    unsigned int aux = 0;
    const bool isSim = sharedState_.simulateOnly.load(std::memory_order_acquire);
    const mask::core::OutputBatchItem item = mask::core::OutputBatchItem::MakeMouse(
        buttons,
        dx,
        dy,
        wheel,
        pan,
        __rdtscp(&aux),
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
    unsigned int aux = 0;
    const bool isSim = sharedState_.simulateOnly.load(std::memory_order_acquire);
    const uint8_t clamped = (keys != nullptr && keyCount > 0)
        ? static_cast<uint8_t>((std::min<int32_t>)(keyCount, 6))
        : 0U;
    const mask::core::OutputBatchItem item = mask::core::OutputBatchItem::MakeKeyboard(
        mods,
        keys,
        clamped,
        __rdtscp(&aux),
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
    unsigned int aux = 0;
    const bool isSim = sharedState_.simulateOnly.load(std::memory_order_acquire);
    const mask::core::OutputBatchItem item = mask::core::OutputBatchItem::MakeGamepad(
        buttons,
        lt,
        rt,
        lx,
        ly,
        rx,
        ry,
        __rdtscp(&aux),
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
        unsigned int aux = 0;
        item.enqueueTsc = __rdtscp(&aux);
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
    unsigned int aux = 0;
    sharedState_.lastSyntheticHardwareWriteTsc.store(__rdtscp(&aux), std::memory_order_release);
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
