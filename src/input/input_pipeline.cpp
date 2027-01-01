// Physical input sources: GameInput reading callback, per-device state/inventory,
// echo filtering of the virtual devices and the background Raw Input listener.
// The output side (InputDispatcher) lives in input_dispatcher.cpp.

#include "input_pipeline_internal.hpp"
#include "core/timing_engine.hpp"

#include "core/handoff_test_hook.hpp"

#include <cfgmgr32.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace mask::input {

using namespace pipeline_internal;

namespace {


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

namespace {

enum : uint32_t { kEngineAwake = 0U, kEngineParked = 1U, kEngineBorrowed = 2U };
alignas(mask::core::kCacheLineSize) std::atomic<uint32_t> g_engineOwner{kEngineAwake};
EngineBorrow::Pass g_borrowPass{nullptr};
void*              g_borrowContext{nullptr};

thread_local bool t_borrowOpen{false};
thread_local bool t_wakePending{false};

void SignalEngine() noexcept {
    // An engine that is awake reads engineWakeSeq again before it waits, so only a parked one needs the event.
    if (g_engineOwner.load(std::memory_order_seq_cst) == kEngineAwake) return;
    if (const HANDLE ev = GameInputGlobalContext::engineWakeEvent) {
        SetEvent(ev);
    }
}

} // namespace

void WakeEngine() noexcept {
    if (auto* state = GameInputGlobalContext::sharedState) {
        state->engineWakeSeq.fetch_add(1U, std::memory_order_seq_cst);
    }
    mask::core::AtHandoff(mask::core::HandoffPoint::WakeCounted);
    if (t_borrowOpen) {
        t_wakePending = true;
        return;
    }
    SignalEngine();
}

EngineBorrow::EngineBorrow() noexcept : outermost_(!t_borrowOpen) { t_borrowOpen = true; }

EngineBorrow::~EngineBorrow() noexcept {
    if (!outermost_) return;
    t_borrowOpen = false;
    if (!t_wakePending) return;
    t_wakePending = false;
    uint32_t expected = kEngineParked;
    if (g_engineOwner.compare_exchange_strong(expected, kEngineBorrowed, std::memory_order_acquire, std::memory_order_relaxed)) {
        mask::core::AtHandoff(mask::core::HandoffPoint::BorrowTaken);
        if (g_borrowPass != nullptr) (void)g_borrowPass(g_borrowContext);
        g_engineOwner.store(kEngineParked, std::memory_order_release);
    }
    SignalEngine();
}

// Called before the engine first parks and after it last unparks, so no borrower can be reading these.
void EngineBorrow::SetPass(Pass pass, void* context) noexcept {
    g_borrowPass    = pass;
    g_borrowContext = context;
}

void EngineBorrow::Park() noexcept {
    g_engineOwner.store(kEngineParked, std::memory_order_seq_cst);
    mask::core::AtHandoff(mask::core::HandoffPoint::EngineParked);
}

void EngineBorrow::Unpark() noexcept {
    for (unsigned spins = 0U;; ++spins) {
        uint32_t expected = kEngineParked;
        if (g_engineOwner.compare_exchange_weak(expected, kEngineAwake, std::memory_order_acquire, std::memory_order_relaxed)) return;
        if (spins < 2048U) _mm_pause(); else Sleep(0U); // the borrower was interrupted: let it finish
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

namespace {

struct ReadingGuard { // deviceStates and the combined key state are shared by the callback and polling threads
    ReadingGuard() noexcept {
        while (GameInputGlobalContext::readingLock.test_and_set(std::memory_order_acquire)) _mm_pause();
    }
    ~ReadingGuard() { GameInputGlobalContext::readingLock.clear(std::memory_order_release); }
    ReadingGuard(const ReadingGuard&) = delete;
    ReadingGuard& operator=(const ReadingGuard&) = delete;
};

// With readingLock held. Null if this device has not been seen yet.
[[nodiscard]] PerDeviceInputState* FindPhysicalDeviceSlot(const APP_LOCAL_DEVICE_ID& deviceId) noexcept {
    for (auto& entry : GameInputGlobalContext::deviceStates) {
        if (entry.active && entry.hasDeviceId && std::memcmp(&entry.deviceId, &deviceId, sizeof(deviceId)) == 0) return &entry;
    }
    return nullptr;
}

// A device's name never changes, so this is asked once for each device.
[[nodiscard]] bool IsNamedAsOurs(const GameInputDeviceInfo& info) noexcept {
    return info.displayName != nullptr && info.displayName->data != nullptr &&
           ContainsAsciiIgnoreCase(info.displayName->data,
                                   info.displayName->sizeInBytes > 0U ? info.displayName->sizeInBytes : 128U,
                                   "HIDMaestro");
}

// Asked for every reading that matters: the IDs in use only become known once our devices are set up.
[[nodiscard]] bool HasVirtualIds(const GameInputDeviceInfo* info) noexcept {
    if (info->deviceFamily == GameInputFamilyVirtual) {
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

} // namespace

bool IsSyntheticVirtualDeviceInfo(const GameInputDeviceInfo* info) noexcept {
    return info != nullptr && (HasVirtualIds(info) || IsNamedAsOurs(*info));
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
        ts = mask::timing::TimingEngine::ReadTsc();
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
    const ReadingGuard guard;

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

    const GameInputKind kind = reading->GetInputKind();
    const bool readingIsKb    = (kind & GameInputKindKeyboard) != 0;
    const bool readingIsMouse = (kind & GameInputKindMouse) != 0;
    if (!readingIsKb && !readingIsMouse) {
        return;
    }

    struct DeviceRef { // released on every way out, so no reference outlives this call
        IGameInputDevice* device{nullptr};
        ~DeviceRef() { if (device != nullptr) device->Release(); }
    } ref;
    reading->GetDevice(&ref.device);
    const GameInputDeviceInfo* const info = (ref.device != nullptr) ? ref.device->GetDeviceInfo() : nullptr;

    GameInputMouseState mouseState{};
    const bool haveMouseState = readingIsMouse && reading->GetMouseState(&mouseState);

    // Most readings only say that the mouse moved, up to 8000 times a second. With no button changed on a
    // device already seen there is nothing to do, whosever device it is.
    if (haveMouseState && !readingIsKb && info != nullptr) {
        const ReadingGuard guard;
        auto* const known = FindPhysicalDeviceSlot(info->deviceId);
        if (known != nullptr && known->hasMouseReading && known->mouseButtons == static_cast<uint32_t>(mouseState.buttons)) {
            known->lastTouchSeq = ++GameInputGlobalContext::deviceTouchCounter;
            return;
        }
    }

    // Our own virtual devices report here too.
    if (info != nullptr && HasVirtualIds(info)) {
        return;
    }
    const EngineBorrow borrow;

    const bool hasDeviceId = info != nullptr;
    const APP_LOCAL_DEVICE_ID deviceId = hasDeviceId ? info->deviceId : APP_LOCAL_DEVICE_ID{};

    struct PendingPerDeviceEvent {
        uint8_t  deviceKind;
        uint16_t vk;
        bool     isDown;
    };
    const auto perDevCb = GameInputGlobalContext::perDeviceCallback.load(std::memory_order_acquire);
    const bool inspOn   = state->inspectorEnabled.load(std::memory_order_acquire);
    const bool collectPerDevice = (perDevCb != nullptr) || inspOn;
    PendingPerDeviceEvent pendingDevEvents[40]; // the first pendingDevCount are set
    size_t pendingDevCount = 0;
    uint8_t devIdBytesCopy[32]{};
    uint8_t devSlotIdx = 0U;
    uint64_t nowTsc = 0;
    bool needsName = false;

    {
        const ReadingGuard guard;

        if (hasDeviceId && FindPhysicalDeviceSlot(deviceId) == nullptr && IsNamedAsOurs(*info)) {
            return;
        }
        PerDeviceInputState* slot = FindOrAllocatePhysicalDeviceSlot(hasDeviceId, deviceId);
        devSlotIdx = static_cast<uint8_t>(slot - GameInputGlobalContext::deviceStates.data());
        const uint64_t readingTs = reading->GetTimestamp();

        nowTsc = mask::timing::TimingEngine::ReadTsc();
        if (!slot->hasMetadata) {
            needsName = true;
            if (info != nullptr) {
                slot->vendorId  = info->vendorId;
                slot->productId = info->productId;
                slot->isKeyboard |= ((info->supportedInput & GameInputKindKeyboard) != 0) || info->keyboardInfo != nullptr;
                slot->isMouse    |= ((info->supportedInput & GameInputKindMouse) != 0) || info->mouseInfo != nullptr;
            }
        }
        slot->isKeyboard |= readingIsKb;
        slot->isMouse    |= readingIsMouse;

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
                if (haveMouseState) {
                    slot->hasMouseReading = true;
                    slot->lastMouseTimestamp = readingTs;
                    const uint32_t newDevButtons = static_cast<uint32_t>(mouseState.buttons);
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

    // A new device's name is for the device list only, so it waits until the input has been dealt with, and is
    // written out with the lock free.
    if (needsName) {
        PerDeviceInputState named{};
        const auto* const name = (info != nullptr) ? info->displayName : nullptr;
        char utf8[128]{};
        if (name != nullptr && name->data != nullptr) {
            const size_t limit = (name->sizeInBytes == 0U) ? sizeof(utf8) - 1U : (std::min<size_t>)(name->sizeInBytes, sizeof(utf8) - 1U);
            for (size_t i = 0; i < limit && name->data[i] != '\0'; ++i) utf8[i] = name->data[i];
        }
        PerDeviceInputState& slot = GameInputGlobalContext::deviceStates[devSlotIdx];
        bool isKeyboard = false;
        bool isMouse    = false;
        {
            const ReadingGuard guard;
            isKeyboard = slot.isKeyboard;
            isMouse    = slot.isMouse;
        }
        PopulatePhysicalDeviceMetadata(named, (info != nullptr) ? info->vendorId : uint16_t{0},
                                       (info != nullptr) ? info->productId : uint16_t{0}, isKeyboard, isMouse, utf8);
        const ReadingGuard guard;
        if (slot.active && slot.hasDeviceId == hasDeviceId && std::memcmp(&slot.deviceId, &deviceId, sizeof(deviceId)) == 0) {
            std::wmemcpy(slot.displayName, named.displayName, std::size(slot.displayName));
            slot.hasMetadata = true;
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
    bool     placeKnown{false};         // softwareEnumerated has been worked out
    bool     softwareEnumerated{false}; // sits under ROOT, as our virtual devices do; no real USB device does
};

// A physical mouse of the same model has the same VID/PID, so confirmation also needs the device tree.
[[nodiscard]] bool IsSoftwareEnumerated(const wchar_t* rawPath) noexcept {
    // \\?\HID#VID_046D&PID_C08B#7&1a2b&0&0000#{guid} -> HID\VID_046D&PID_C08B\7&1a2b&0&0000
    wchar_t id[MAX_DEVICE_ID_LEN]{};
    const wchar_t* src = rawPath;
    if (std::wcsncmp(src, L"\\\\?\\", 4) == 0) src += 4;
    size_t n = 0;
    for (; src[n] != L'\0' && n + 1 < std::size(id); ++n) {
        if (src[n] == L'#' && src[n + 1] == L'{') break;
        id[n] = (src[n] == L'#') ? L'\\' : src[n];
    }
    id[n] = L'\0';
    DEVINST node = 0;
    if (CM_Locate_DevNodeW(&node, id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) return false;
    for (int depth = 0; depth < 4; ++depth) {
        DEVINST parent = 0;
        if (CM_Get_Parent(&parent, node, 0) != CR_SUCCESS ||
            CM_Get_Device_IDW(parent, id, static_cast<ULONG>(std::size(id)), 0) != CR_SUCCESS) return false;
        if (_wcsnicmp(id, L"HTREE\\", 6) == 0) return false;
        if (_wcsnicmp(id, L"USB\\", 4) == 0 || _wcsnicmp(id, L"BTH", 3) == 0 || _wcsnicmp(id, L"ACPI\\", 5) == 0) return false;
        if (_wcsnicmp(id, L"ROOT\\", 5) == 0 || _wcsnicmp(id, L"SWD\\", 4) == 0) return true;
        node = parent;
    }
    return false;
}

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

/// Looks up (or reads once and caches) the VID/PID and HIDMaestro marker of a Raw Input device. Walking the
/// device tree takes far longer and matters only for a device with our IDs, so it is done only when asked for:
/// a real mouse's first click must not wait for it.
[[nodiscard]] bool LookupRawDevice(HANDLE hDevice, RawDeviceEntry& out, bool wantPlace = false) noexcept {
    AcquireSRWLockShared(&g_rawDeviceLock);
    for (const auto& e : g_rawDevices) {
        if (e.hDevice == hDevice && (e.placeKnown || !wantPlace)) {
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

    if (wantPlace) {
        entry.softwareEnumerated = IsSoftwareEnumerated(path);
        entry.placeKnown         = true;
    }

    AcquireSRWLockExclusive(&g_rawDeviceLock);
    RawDeviceEntry* slot = nullptr;
    for (auto& e : g_rawDevices) {
        if (e.hDevice == hDevice) slot = &e;
    }
    if (slot == nullptr) {
        slot            = &g_rawDevices[g_rawDeviceNext];
        g_rawDeviceNext = (g_rawDeviceNext + 1U) % g_rawDevices.size();
    }
    *slot = entry;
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

/// Set-1 scan code (E0-prefixed codes have bit 7 set) to HID usage, for the keys whose edges are matched up.
[[nodiscard]] constexpr std::array<uint8_t, 256> BuildScanToUsage() noexcept {
    std::array<uint8_t, 256> t{};
    // Usages 4..99 in order; 0 = not matched.
    constexpr uint8_t kScan[96] = {
        0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32, // A..M
        0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C, // N..Z
        0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B,                   // 1..0
        0x1C, 0x01, 0x0E, 0x0F, 0x39, 0x0C, 0x0D, 0x1A, 0x1B, 0x2B, 0,                // Enter..backslash, non-US #
        0x27, 0x28, 0x29, 0x33, 0x34, 0x35, 0x3A,                                     // ; ' ` , . / Caps
        0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x40, 0x41, 0x42, 0x43, 0x44, 0x57, 0x58,       // F1..F12
        0, 0x46, 0,                                                                   // PrintScreen, Scroll, Pause
        0xD2, 0xC7, 0xC9, 0xD3, 0xCF, 0xD1, 0xCD, 0xCB, 0xD0, 0xC8,                   // Ins..Up
        0x45, 0xB5, 0x37, 0x4A, 0x4E, 0x9C, 0x4F, 0x50, 0x51,                         // Num / * - + Enter 1 2 3
        0x4B, 0x4C, 0x4D, 0x47, 0x48, 0x49, 0x52, 0x53                                // 4..9 0 .
    };
    for (size_t i = 0; i < 96U; ++i) if (kScan[i] != 0U) t[kScan[i]] = static_cast<uint8_t>(4U + i);
    t[0xDD] = 101U;                                                   // Menu
    for (uint8_t i = 0; i < 11U; ++i) t[0x64U + i] = static_cast<uint8_t>(104U + i); // F13..F23
    t[0xC5] = 83U;                                                    // Num Lock, as some layers flag it
    t[0x76] = 115U;                                                   // F24
    t[0x1D] = 224U; t[0x2A] = 225U; t[0x38] = 226U; t[0xDB] = 227U;   // left Ctrl Shift Alt Win
    t[0x9D] = 228U; t[0x36] = 229U; t[0xB8] = 230U; t[0xDC] = 231U;   // right
    return t;
}
constexpr auto kScanToUsage = BuildScanToUsage();
static_assert(kScanToUsage[0x53] == 99U && kScanToUsage[0x1C] == 40U && kScanToUsage[0x58] == 69U &&
              kScanToUsage[0xC8] == 82U && kScanToUsage[0x45] == 83U && kScanToUsage[0x3A] == 57U);

/// Tells the transport what Windows made of our own virtual device's reports.
void ReportOwnDeviceEdges(const RAWINPUT& raw) noexcept {
    auto& transport = mask::hid::NativeHidTransport::Instance();
    if (raw.header.dwType == RIM_TYPEKEYBOARD) {
        const RAWKEYBOARD& kb = raw.data.keyboard;
        if ((kb.Flags & RI_KEY_E1) != 0U || kb.MakeCode == 0U || kb.MakeCode > 0x7FU) return;
        const size_t scan = kb.MakeCode | (((kb.Flags & RI_KEY_E0) != 0U) ? 0x80U : 0U);
        if (kScanToUsage[scan] == 0U) return;
        transport.OnWindowsReportedEdge(
            mask::hid::HidDeviceRole::Keyboard, kScanToUsage[scan], (kb.Flags & RI_KEY_BREAK) == 0U);
        return;
    }
    // Flag pairs are down, up for left, right, middle, back, forward from bit 0 up.
    const USHORT flags = raw.data.mouse.usButtonFlags;
    for (uint8_t b = 0; b < 5U; ++b) {
        if ((flags & (1U << (2U * b))) != 0U) transport.OnWindowsReportedEdge(mask::hid::HidDeviceRole::Mouse, b, true);
        if ((flags & (2U << (2U * b))) != 0U) transport.OnWindowsReportedEdge(mask::hid::HidDeviceRole::Mouse, b, false);
    }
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
            const EngineBorrow borrow;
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
        } else if (wParam == GIDC_ARRIVAL) {
            // Now rather than at its first click. Also sent for every device already there when we register.
            RawDeviceEntry known{};
            ForgetRawDevice(reinterpret_cast<HANDLE>(lParam)); // a handle can be used again for another device
            (void)LookupRawDevice(reinterpret_cast<HANDLE>(lParam), known);
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

DWORD WINAPI RawInputListenerThread(LPVOID) noexcept {
    (void)SetThreadDescription(GetCurrentThread(), L"Mask raw input");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    mask::timing::TimingEngine::KeepCurrentThreadFullSpeed();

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

    EnsureRawInputRegistration(hwnd);
    ULONGLONG nextRegistrationCheck = GetTickCount64() + 100ULL;
    while (!g_rawStop.load(std::memory_order_acquire)) {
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
        // Only with every message handled, so that input never waits for this check.
        if (const ULONGLONG now = GetTickCount64(); now >= nextRegistrationCheck) {
            EnsureRawInputRegistration(hwnd);
            nextRegistrationCheck = now + 100ULL;
        }
    }

    g_rawSinkHwnd.store(nullptr, std::memory_order_release);
    RemoveRawInputRegistrationIfOurs(hwnd);
    DestroyWindow(hwnd);
    return 0;
}

} // namespace

bool IsOwnVirtualDevice(HANDLE hDevice) noexcept {
    RawDeviceEntry dev{};
    return hDevice != nullptr && LookupRawDevice(hDevice, dev) && IsVirtualRawDevice(dev) &&
           (dev.softwareEnumerated || dev.pathNamesHidMaestro);
}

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
    if (!LookupRawDevice(raw.header.hDevice, dev)) {
        return;
    }
    if (IsVirtualRawDevice(dev)) {
        if (dev.pathNamesHidMaestro ||
            ((dev.placeKnown || LookupRawDevice(raw.header.hDevice, dev, true)) && dev.softwareEnumerated)) {
            ReportOwnDeviceEdges(raw);
        }
        return;
    }

    const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();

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

} // namespace mask::input
