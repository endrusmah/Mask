// RemapEngine device side: Raw Input device identity/registry, physical-device
// transitions and suppression mask, and the hook/raw-input message thread.
// Split from remap_engine.cpp; the per-event hook matching lives in remap_dispatch.cpp.

#include "remap_internal.hpp"
#include "core/timing_engine.hpp"

namespace mask::remap {

using namespace remap_internal;

namespace {

inline constexpr UINT           kMsgSyncHooks  = WM_APP + 101U;
inline constexpr UINT           kMsgRefreshRaw = WM_APP + 102U;
inline constexpr const wchar_t* kHookWndClass  = L"MaskRemapHookMsgWindow";

[[nodiscard]] wchar_t AsciiToUpperW(wchar_t c) noexcept {
    return (c >= L'a' && c <= L'z') ? static_cast<wchar_t>(c - L'a' + L'A') : c;
}

[[nodiscard]] bool ContainsIgnoreCase(const wchar_t* haystack, const wchar_t* needle) noexcept {
    if (haystack == nullptr || needle == nullptr || needle[0] == L'\0') {
        return false;
    }
    const size_t nLen = std::wcslen(needle);
    for (const wchar_t* p = haystack; *p != L'\0'; ++p) {
        size_t i = 0;
        while (i < nLen && p[i] != L'\0' && AsciiToUpperW(p[i]) == AsciiToUpperW(needle[i])) {
            ++i;
        }
        if (i == nLen) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool StartsWithIgnoreCase(const wchar_t* str, const wchar_t* prefix) noexcept {
    if (str == nullptr || prefix == nullptr) {
        return false;
    }
    for (size_t i = 0; prefix[i] != L'\0'; ++i) {
        if (str[i] == L'\0' || AsciiToUpperW(str[i]) != AsciiToUpperW(prefix[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool ParseHex4(const wchar_t* p, uint16_t& out) noexcept {
    if (p == nullptr) {
        return false;
    }
    uint16_t val = 0U;
    for (int i = 0; i < 4; ++i) {
        const wchar_t c = p[i];
        val <<= 4U;
        if (c >= L'0' && c <= L'9') {
            val = static_cast<uint16_t>(val | static_cast<uint16_t>(c - L'0'));
        } else if (c >= L'A' && c <= L'F') {
            val = static_cast<uint16_t>(val | static_cast<uint16_t>(c - L'A' + 10));
        } else if (c >= L'a' && c <= L'f') {
            val = static_cast<uint16_t>(val | static_cast<uint16_t>(c - L'a' + 10));
        } else {
            return false;
        }
    }
    out = val;
    return true;
}

void ParseVidPidFromDevicePath(const wchar_t* path, uint16_t& outVid, uint16_t& outPid) noexcept {
    outVid = 0U;
    outPid = 0U;
    if (path == nullptr) {
        return;
    }
    for (const wchar_t* p = path; *p != L'\0'; ++p) {
        if (outVid == 0U && StartsWithIgnoreCase(p, L"VID_")) {
            uint16_t v = 0U;
            if (ParseHex4(p + 4, v)) {
                outVid = v;
            }
        } else if (outPid == 0U && StartsWithIgnoreCase(p, L"PID_")) {
            uint16_t pid = 0U;
            if (ParseHex4(p + 4, pid)) {
                outPid = pid;
            }
        }
        if (outVid != 0U && outPid != 0U) {
            break;
        }
    }
}

[[nodiscard]] bool IsVirtualHidMaestroDevice(
    uint16_t vid,
    uint16_t pid,
    const wchar_t* devPath
) noexcept {
    if (ContainsIgnoreCase(devPath, L"HIDMAESTRO")) {
        return true;
    }
    if ((vid == mask::input::kHidMaestroMouseVid && pid == mask::input::kHidMaestroMousePid) ||
        (vid == mask::input::kHidMaestroKeyboardVid &&
         (pid == mask::input::kHidMaestroKeyboardPid || pid == mask::input::kHidMaestroKeyboardPidAlt))) {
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
        for (const auto& entry : mask::input::GameInputGlobalContext::registeredVirtualVidPids) {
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

[[nodiscard]] uint64_t HashUpperWideString64(const wchar_t* s, uint64_t seed) noexcept {
    uint64_t h = 0xCBF29CE484222325ULL ^ seed;
    if (s != nullptr) {
        for (; *s != L'\0'; ++s) {
            const uint16_t ch = static_cast<uint16_t>(AsciiToUpperW(*s));
            h ^= static_cast<uint64_t>(ch & 0xFFU);
            h *= 0x100000001B3ULL;
            h ^= static_cast<uint64_t>(ch >> 8);
            h *= 0x100000001B3ULL;
        }
    }
    h ^= h >> 30;
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 27;
    h *= 0x94D049BB133111EBULL;
    h ^= h >> 31;
    return h;
}

void BuildPersistentRawDeviceId(
    const wchar_t* identityStr,
    uint8_t devKind,
    uint16_t vid,
    uint16_t pid,
    uint8_t outBytes[32]
) noexcept {
    const uint64_t h0 = HashUpperWideString64(identityStr, 0x9E3779B97F4A7C15ULL ^ devKind);
    const uint64_t h1 = HashUpperWideString64(identityStr, 0xD1B54A32D192ED03ULL ^ (static_cast<uint64_t>(devKind) << 8));
    const uint64_t h2 = HashUpperWideString64(identityStr, (static_cast<uint64_t>(vid) << 16) | pid);
    std::memcpy(outBytes + 0, &h0, 8U);
    std::memcpy(outBytes + 8, &h1, 8U);
    outBytes[16] = static_cast<uint8_t>(vid & 0xFFU);
    outBytes[17] = static_cast<uint8_t>(vid >> 8);
    outBytes[18] = static_cast<uint8_t>(pid & 0xFFU);
    outBytes[19] = static_cast<uint8_t>(pid >> 8);
    outBytes[20] = devKind;
    outBytes[21] = static_cast<uint8_t>('M');
    outBytes[22] = static_cast<uint8_t>('R');
    outBytes[23] = static_cast<uint8_t>('W');
    std::memcpy(outBytes + 24, &h2, 8U);
}

struct CfgMgrApi {
    using DEVINST_T   = DWORD;
    using CONFIGRET_T = DWORD;
    struct DevPropKey {
        GUID  fmtid;
        ULONG pid;
    };
    using CM_Locate_DevNodeW_Fn       = CONFIGRET_T(WINAPI*)(DEVINST_T*, const wchar_t*, ULONG);
    using CM_Get_Parent_Fn            = CONFIGRET_T(WINAPI*)(DEVINST_T*, DEVINST_T, ULONG);
    using CM_Get_Device_IDW_Fn        = CONFIGRET_T(WINAPI*)(DEVINST_T, wchar_t*, ULONG, ULONG);
    using CM_Get_DevNode_PropertyW_Fn = CONFIGRET_T(WINAPI*)(DEVINST_T, const DevPropKey*, ULONG*, PBYTE, PULONG, ULONG);

    CM_Locate_DevNodeW_Fn       locateDevNode{nullptr};
    CM_Get_Parent_Fn            getParent{nullptr};
    CM_Get_Device_IDW_Fn        getDeviceId{nullptr};
    CM_Get_DevNode_PropertyW_Fn getDevNodeProp{nullptr};
    bool                        initialized{false};
};

[[nodiscard]] const CfgMgrApi& GetCfgMgrApi() noexcept {
    static const CfgMgrApi api = []() noexcept -> CfgMgrApi {
        CfgMgrApi a{};
        HMODULE mod = LoadLibraryExW(L"cfgmgr32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (mod != nullptr) {
            a.locateDevNode  = reinterpret_cast<CfgMgrApi::CM_Locate_DevNodeW_Fn>(GetProcAddress(mod, "CM_Locate_DevNodeW"));
            a.getParent      = reinterpret_cast<CfgMgrApi::CM_Get_Parent_Fn>(GetProcAddress(mod, "CM_Get_Parent"));
            a.getDeviceId    = reinterpret_cast<CfgMgrApi::CM_Get_Device_IDW_Fn>(GetProcAddress(mod, "CM_Get_Device_IDW"));
            a.getDevNodeProp = reinterpret_cast<CfgMgrApi::CM_Get_DevNode_PropertyW_Fn>(GetProcAddress(mod, "CM_Get_DevNode_PropertyW"));
            a.initialized    = (a.locateDevNode != nullptr && a.getDevNodeProp != nullptr);
        }
        return a;
    }();
    return api;
}

void ResolveRawDeviceIdentityAndName(
    const wchar_t* devPath,
    uint8_t devKind,
    uint16_t vid,
    uint16_t pid,
    wchar_t* outIdentityStr,
    size_t outIdentityCap,
    wchar_t* outDisplayName,
    size_t outDisplayCap
) noexcept {
    wcsncpy_s(outIdentityStr, outIdentityCap, devPath != nullptr ? devPath : L"", _TRUNCATE);
    outDisplayName[0] = L'\0';

    wchar_t devInst[384]{};
    if (devPath != nullptr) {
        const wchar_t* p = devPath;
        if (std::wcsncmp(p, L"\\\\?\\", 4) == 0) {
            p += 4;
        }
        size_t pos = 0U;
        int hashes = 0;
        for (; *p != L'\0' && pos + 1U < std::size(devInst); ++p) {
            if (*p == L'#') {
                ++hashes;
                if (hashes == 3) {
                    break;
                }
                devInst[pos++] = L'\\';
            } else {
                devInst[pos++] = *p;
            }
        }
        devInst[pos] = L'\0';
    }

    constexpr CfgMgrApi::DevPropKey kBusDescKey{
        { 0x540b947eU, 0x8b40U, 0x45bcU, { 0xa8U, 0xa2U, 0x6aU, 0x0bU, 0x89U, 0x4cU, 0xbdU, 0xa2U } },
        4U
    };
    const auto& cm = GetCfgMgrApi();
    if (cm.initialized && devInst[0] != L'\0') {
        CfgMgrApi::DEVINST_T dn = 0;
        if (cm.locateDevNode(&dn, devInst, 0U) == 0U) {
            wchar_t busDesc[128]{};
            ULONG propType = 0;
            ULONG sz       = sizeof(busDesc);
            if (cm.getDevNodeProp(dn, &kBusDescKey, &propType, reinterpret_cast<PBYTE>(busDesc), &sz, 0U) == 0U &&
                busDesc[0] != L'\0') {
                wcsncpy_s(outDisplayName, outDisplayCap, busDesc, _TRUNCATE);
            }

            CfgMgrApi::DEVINST_T parentDn = 0;
            if (cm.getParent != nullptr && cm.getDeviceId != nullptr && cm.getParent(&parentDn, dn, 0U) == 0U) {
                wchar_t parentId[256]{};
                if (cm.getDeviceId(parentDn, parentId, static_cast<ULONG>(std::size(parentId)), 0U) == 0U) {
                    const bool usbOrHidParent =
                        StartsWithIgnoreCase(parentId, L"USB\\") ||
                        StartsWithIgnoreCase(parentId, L"HID\\") ||
                        StartsWithIgnoreCase(parentId, L"BTH");
                    if (usbOrHidParent) {
                        wcsncpy_s(outIdentityStr, outIdentityCap, parentId, _TRUNCATE);
                        if (outDisplayName[0] == L'\0') {
                            wchar_t parDesc[128]{};
                            propType = 0;
                            sz       = sizeof(parDesc);
                            if (cm.getDevNodeProp(parentDn, &kBusDescKey, &propType, reinterpret_cast<PBYTE>(parDesc), &sz, 0U) == 0U &&
                                parDesc[0] != L'\0') {
                                wcsncpy_s(outDisplayName, outDisplayCap, parDesc, _TRUNCATE);
                            }
                        }
                    }
                }
            }
        }
    }

    if (outDisplayName[0] == L'\0' && devInst[0] != L'\0') {
        wchar_t regSub[440]{};
        if (std::swprintf(regSub, std::size(regSub), L"SYSTEM\\CurrentControlSet\\Enum\\%ls", devInst) > 0) {
            wchar_t buf[256]{};
            DWORD bytes = sizeof(buf);
            if (RegGetValueW(HKEY_LOCAL_MACHINE, regSub, L"FriendlyName", RRF_RT_REG_SZ, nullptr, buf, &bytes) == ERROR_SUCCESS &&
                buf[0] != L'\0') {
                wcsncpy_s(outDisplayName, outDisplayCap, buf, _TRUNCATE);
            } else {
                bytes = sizeof(buf);
                if (RegGetValueW(HKEY_LOCAL_MACHINE, regSub, L"DeviceDesc", RRF_RT_REG_SZ, nullptr, buf, &bytes) == ERROR_SUCCESS &&
                    buf[0] != L'\0') {
                    const wchar_t* semi  = std::wcsrchr(buf, L';');
                    const wchar_t* clean = (semi != nullptr && semi[1] != L'\0') ? (semi + 1) : buf;
                    wcsncpy_s(outDisplayName, outDisplayCap, clean, _TRUNCATE);
                }
            }
        }
    }

    size_t len = std::wcslen(outDisplayName);
    while (len > 0U && outDisplayName[len - 1U] == L' ') {
        outDisplayName[--len] = L'\0';
    }

    if (outDisplayName[0] == L'\0') {
        const wchar_t* prefix = (devKind == 2U) ? L"HID Mouse" : L"HID Keyboard";
        if (vid != 0U || pid != 0U) {
            std::swprintf(outDisplayName, outDisplayCap, L"%ls (%04X:%04X)", prefix, vid, pid);
        } else {
            std::swprintf(outDisplayName, outDisplayCap, L"%ls", (devKind == 2U) ? L"Mouse" : L"Keyboard");
        }
    }
}

} // namespace

void RemapEngine::RefreshRawInputDevices() noexcept {
    std::array<RAWINPUTDEVICELIST, 128> stackList{};
    UINT numDevices = static_cast<UINT>(stackList.size());
    UINT got        = GetRawInputDeviceList(stackList.data(), &numDevices, sizeof(RAWINPUTDEVICELIST));

    std::unique_ptr<RAWINPUTDEVICELIST[]> heapList;
    const RAWINPUTDEVICELIST* entries = stackList.data();
    if (got == static_cast<UINT>(-1)) {
        if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && numDevices > 0U && numDevices <= 1024U) {
            heapList.reset(new (std::nothrow) RAWINPUTDEVICELIST[numDevices]{});
            if (heapList) {
                got     = GetRawInputDeviceList(heapList.get(), &numDevices, sizeof(RAWINPUTDEVICELIST));
                entries = heapList.get();
            } else {
                got = 0U;
            }
        } else {
            got = 0U;
        }
    }
    if (got == static_cast<UINT>(-1)) {
        got = 0U;
    }

    std::array<RawHandleEntry, kMaxRawHandles> newHandleMap{};
    size_t newHandleCount = 0U;

    std::array<mask::input::PhysicalDeviceInfo, kMaxRawInventory> newDevices{};
    int newDevCount = 0;

    auto addRawDeviceCandidate = [&](const RAWINPUTDEVICELIST& rawEntry, bool usbPreferredPass) noexcept {
        if (rawEntry.dwType != RIM_TYPEKEYBOARD && rawEntry.dwType != RIM_TYPEMOUSE) {
            return;
        }
        const uint8_t devKind = (rawEntry.dwType == RIM_TYPEKEYBOARD) ? 1U : 2U;

        wchar_t devPath[512]{};
        UINT pathChars     = static_cast<UINT>(std::size(devPath));
        const UINT nameRes = GetRawInputDeviceInfoW(rawEntry.hDevice, RIDI_DEVICENAME, devPath, &pathChars);
        if (nameRes == static_cast<UINT>(-1) || devPath[0] == L'\0') {
            return;
        }
        devPath[std::size(devPath) - 1] = L'\0';

        if (ContainsIgnoreCase(devPath, L"RDP_")) {
            return;
        }

        uint16_t vid = 0U;
        uint16_t pid = 0U;
        ParseVidPidFromDevicePath(devPath, vid, pid);

        const bool isUsbVidPid = (vid != 0U || pid != 0U);
        if (isUsbVidPid != usbPreferredPass) {
            return;
        }

        const bool isVirtual = IsVirtualHidMaestroDevice(vid, pid, devPath);

        wchar_t identityStr[384]{};
        wchar_t displayName[40]{};
        uint8_t devIdBytes[32]{};
        if (!isVirtual) {
            ResolveRawDeviceIdentityAndName(
                devPath,
                devKind,
                vid,
                pid,
                identityStr,
                std::size(identityStr),
                displayName,
                std::size(displayName));
            BuildPersistentRawDeviceId(identityStr, devKind, vid, pid, devIdBytes);
        }

        if (newHandleCount < newHandleMap.size()) {
            auto& h     = newHandleMap[newHandleCount++];
            h.hDevice   = rawEntry.hDevice;
            h.vendorId  = vid;
            h.productId = pid;
            h.devKind   = devKind;
            h.isVirtual = isVirtual;
            std::memcpy(h.deviceIdBytes, devIdBytes, sizeof(devIdBytes));
        }

        if (isVirtual) {
            return;
        }

        for (int j = 0; j < newDevCount; ++j) {
            const auto& existing = newDevices[static_cast<size_t>(j)];
            const bool sameKind  = (devKind == 1U) ? existing.isKeyboard : existing.isMouse;
            if (sameKind && std::memcmp(existing.deviceIdBytes, devIdBytes, 32U) == 0) {
                return;
            }
        }

        if (newDevCount < static_cast<int>(kMaxRawInventory)) {
            auto& dst = newDevices[static_cast<size_t>(newDevCount++)];
            dst       = mask::input::PhysicalDeviceInfo{};
            std::memcpy(dst.deviceIdBytes, devIdBytes, sizeof(dst.deviceIdBytes));
            mask::input::FormatDeviceIdHex(dst.deviceIdBytes, dst.deviceIdHex);
            dst.vendorId   = vid;
            dst.productId  = pid;
            dst.isKeyboard = (devKind == 1U);
            dst.isMouse    = (devKind == 2U);
            wcsncpy_s(dst.displayName, displayName, _TRUNCATE);
        }
    };

    for (UINT i = 0; i < got; ++i) {
        addRawDeviceCandidate(entries[i], true);
    }
    for (UINT i = 0; i < got; ++i) {
        addRawDeviceCandidate(entries[i], false);
    }

    std::array<mask::input::PhysicalDeviceInfo, kMaxRawInventory> giList{};
    const int giCount = mask::input::CopyPhysicalDeviceInventory(giList);
    for (int g = 0; g < giCount && newDevCount < static_cast<int>(kMaxRawInventory); ++g) {
        const auto& gi      = giList[static_cast<size_t>(g)];
        bool alreadyPresent = false;
        for (int d = 0; d < newDevCount; ++d) {
            const auto& raw = newDevices[static_cast<size_t>(d)];
            if (std::memcmp(raw.deviceIdBytes, gi.deviceIdBytes, 32U) == 0) {
                alreadyPresent = true;
                break;
            }
            if (gi.vendorId != 0U && raw.vendorId == gi.vendorId && raw.productId == gi.productId &&
                ((gi.isKeyboard && raw.isKeyboard) || (gi.isMouse && raw.isMouse))) {
                alreadyPresent = true;
                break;
            }
        }
        if (!alreadyPresent) {
            newDevices[static_cast<size_t>(newDevCount++)] = gi;
        }
    }

    AcquireSRWLockExclusive(&rawLock_);
    rawHandleMap_   = newHandleMap;
    rawHandleCount_ = newHandleCount;
    mostRecentMouseHandle_.store(nullptr, std::memory_order_release);
    rawDevices_     = newDevices;
    rawDeviceCount_ = newDevCount;
    for (int i = 0; i < rawDeviceCount_; ++i) {
        std::wmemcpy(rawHardwareNames_[static_cast<size_t>(i)].data(),
                     rawDevices_[static_cast<size_t>(i)].displayName,
                     40U);
    }
    ApplyNicknamesLocked();
    ReleaseSRWLockExclusive(&rawLock_);
}

int RemapEngine::GetRawDevices(
    std::array<mask::input::PhysicalDeviceInfo, mask::input::kMaxPhysicalGameInputDevices>& outList
) const noexcept {
    AcquireSRWLockShared(&rawLock_);
    outList         = rawDevices_;
    const int count = rawDeviceCount_;
    ReleaseSRWLockShared(&rawLock_);
    return count;
}


void RemapEngine::OnPhysicalDeviceTransition(
    const uint8_t deviceId[32],
    uint8_t deviceKind,
    uint16_t vk,
    bool isDown,
    uint64_t nowTsc
) noexcept {
    if (!started_.load(std::memory_order_acquire)) {
        return;
    }
    const uint16_t boundedVk = static_cast<uint16_t>(vk & 0xFFU);
    if (boundedVk == 0U) {
        return;
    }

    if (deviceId != nullptr) {
        RecordGameInputCorrelation(deviceId, deviceKind, boundedVk, isDown, nowTsc);
    }

    const bool hookHandlesThis = IsMouseButtonVk(boundedVk)
        ? mouseHookActive_.load(std::memory_order_acquire)
        : kbHookActive_.load(std::memory_order_acquire);
    if (hookHandlesThis) {
        return;
    }

    if (!isDown) {
        (void)HandleKeyRelease(deviceId, boundedVk, nowTsc);
        return;
    }

    if (sharedState_.automationPaused.load(std::memory_order_acquire) ||
        sharedState_.suppressTriggers.load(std::memory_order_relaxed) ||
        sharedState_.captureBindTarget.load(std::memory_order_relaxed) != 0U) {
        return;
    }

    const uint16_t pauseVk   = sharedState_.globalPauseVk.load(std::memory_order_relaxed);
    const uint16_t stopAllVk = sharedState_.globalStopAllVk.load(std::memory_order_relaxed);
    if (IsProtectedSafetyVk(boundedVk, pauseVk, stopAllVk)) {
        return;
    }

    ActiveHoldInfo existing{};
    if (FindExistingHold(deviceId, boundedVk, existing)) {
        return;
    }

    SyncSnapshotIfChanged();
    const uint32_t activeLayerMask = GetActiveLayerMask();
    const uint8_t highestLayer     = GetHighestActiveLayer();
    const bool unlocked            = sharedState_.remapUnlocked.load(std::memory_order_acquire);

    const auto snap = GetSnapshotCopy();
    CorrelatedDevice corr{};
    if (deviceId != nullptr) {
        corr.hasGiId = true;
        std::memcpy(corr.giIdBytes, deviceId, 32U);
        if (!snap || snap->namesDevices) ResolveAliasVidPidFromGi(deviceId, corr.vendorId, corr.productId);
    }

    if (snap) {
        bool remapExecutesAction = false;
        const mask::runtime::CompiledRule* compWinner = FindMatchingCompiledRule(
            *snap, boundedVk, deviceKind, activeLayerMask, unlocked, corr, remapExecutesAction);
        if (compWinner != nullptr) {
            const bool shouldSuppress =
                compWinner->suppressTrigger || compWinner->isPureBlockKey;
            ExecuteCompiledRuleOnDown(
                *snap, *compWinner, remapExecutesAction, deviceId, boundedVk,
                highestLayer, activeLayerMask, unlocked, nowTsc, shouldSuppress);
        }
        return;
    }

    uint8_t activeLayer = sharedState_.activeRemapLayer.load(std::memory_order_acquire);
    if (activeLayer >= mask::core::kMaxRemapLayers) {
        activeLayer = 0U;
    }

    mask::core::RemapRuleConfig winner{};
    if (!FindMatchingRule(boundedVk, deviceKind, activeLayer, unlocked, corr, winner)) {
        return;
    }

    const bool shouldSuppress =
        winner.suppressOriginal ||
        (winner.actionKind == static_cast<uint8_t>(mask::core::RemapLayerAction::BlockKey));
    ExecuteRuleOnDown(winner, deviceId, boundedVk, activeLayer, unlocked, nowTsc, shouldSuppress);
}

void RemapEngine::ResetStateAndSuppression() noexcept {
    std::array<uint16_t, kMaxActiveHolds> keysToRelease{};
    size_t releaseCount  = 0U;
    bool hadShiftedLayer = false;
    uint32_t layersToClearMask = 0U;

    AcquireSRWLockExclusive(&holdLock_);
    for (auto& h : activeHolds_) {
        if (!h.active) {
            continue;
        }
        if (h.actionKind == static_cast<uint8_t>(mask::core::RemapLayerAction::RemapKey) &&
            h.emittedTargetVk != 0U && releaseCount < keysToRelease.size()) {
            keysToRelease[releaseCount++] = h.emittedTargetVk;
        } else if (h.actionKind == static_cast<uint8_t>(mask::core::RemapLayerAction::ShiftLayerHold)) {
            hadShiftedLayer = true;
            if (h.targetLayer > 0U && h.targetLayer < mask::core::kMaxLayers) {
                layersToClearMask |= (1U << h.targetLayer);
            }
        }
        h = ActiveRemapHold{};
    }
    ReleaseSRWLockExclusive(&holdLock_);

    if (releaseCount > 0U && sharedState_.engineRunning.load(std::memory_order_acquire)) {
        const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();
        bool pushed           = false;
        for (size_t i = 0; i < releaseCount; ++i) {
            mask::core::AuxOutputCommand cmd{};
            cmd.timestampTsc = nowTsc;
            cmd.vk           = keysToRelease[i];
            cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp);
            if (sharedState_.auxOutputQueue.try_push(cmd)) {
                pushed = true;
            }
        }
        if (pushed) {
            mask::input::WakeEngine();
        }
    }

    if (hadShiftedLayer) {
        if (layersToClearMask != 0U) {
            sharedState_.activeLayerMask.fetch_and(~layersToClearMask, std::memory_order_acq_rel);
            sharedState_.activeLayerMask.fetch_or(1U, std::memory_order_acq_rel);
        }
        sharedState_.activeRemapLayer.store(0U, std::memory_order_release);
    }

    ResetMouseCurveTracking();
    virtualMoveEchoCount_.store(0U, std::memory_order_release);
    for (auto& word : sharedState_.suppressedVkBits) {
        word.store(0ULL, std::memory_order_release);
    }
    sharedState_.anySuppressionActive.store(false, std::memory_order_release);
    SyncHooks(false, false);
}

void RemapEngine::RecomputeSuppressedMask() noexcept {
    const mask::core::TelemetrySnapshot tele = sharedState_.ReadTelemetry();
    if (tele.calibratedTscFreqHz >= 500'000'000ULL) {
        tscFreqHz_.store(tele.calibratedTscFreqHz, std::memory_order_release);
        echoWindowTsc_.store(tele.calibratedTscFreqHz / 20ULL, std::memory_order_release);
    }

    if (!started_.load(std::memory_order_acquire) ||
        sharedState_.automationPaused.load(std::memory_order_acquire)) {
        for (auto& word : sharedState_.suppressedVkBits) {
            word.store(0ULL, std::memory_order_release);
        }
        sharedState_.anySuppressionActive.store(false, std::memory_order_release);
        ResetMouseCurveTracking();
        SyncHooks(false, false);
        return;
    }

    const uint32_t activeLayerMask = GetActiveLayerMask();
    const uint8_t  highestLayer    = GetHighestActiveLayer();
    const bool     unlocked        = sharedState_.remapUnlocked.load(std::memory_order_acquire);
    const uint16_t pauseVk         = sharedState_.globalPauseVk.load(std::memory_order_relaxed);
    const uint16_t stopAllVk       = sharedState_.globalStopAllVk.load(std::memory_order_relaxed);

    uint64_t suppBits[4]{0ULL, 0ULL, 0ULL, 0ULL};
    bool wantKeyboard = false;
    bool wantMouse    = false;

    auto markVkForHooks = [&](uint16_t vk, bool wantsSuppress) noexcept {
        const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
        if (IsProtectedSafetyVk(b, pauseVk, stopAllVk)) {
            return;
        }
        if (IsMouseButtonVk(b)) {
            wantMouse = true;
        } else {
            wantKeyboard = true;
        }
        if (wantsSuppress) {
            suppBits[b >> 6] |= (1ULL << (b & 63U));
            if (b == VK_SHIFT) {
                suppBits[VK_LSHIFT >> 6] |= (1ULL << (VK_LSHIFT & 63U));
                suppBits[VK_RSHIFT >> 6] |= (1ULL << (VK_RSHIFT & 63U));
            } else if (b == VK_MENU) {
                suppBits[VK_LMENU >> 6] |= (1ULL << (VK_LMENU & 63U));
                suppBits[VK_RMENU >> 6] |= (1ULL << (VK_RMENU & 63U));
            }
        }
    };

    if (const auto snap = GetSnapshotCopy()) {
        for (const auto& r : snap->rules) {
            if (!r.enabled) {
                continue;
            }
            if ((r.layerGateMask & activeLayerMask) == 0U) {
                continue;
            }
            if (!EvaluateCompiledRuleConditions(*snap, r, activeLayerMask, unlocked, false)) {
                continue;
            }
            const bool isRemapRule =
                r.isPureKeyRemap || r.isPureBlockKey || r.suppressTrigger ||
                (r.category == mask::rules::CategoryHint::Remap);
            if (!isRemapRule) {
                continue;
            }

            if (r.triggerMode == mask::rules::TriggerMode::Chord && r.suppressTrigger) {
                for (const auto& ch : snap->chords) {
                    if (ch.ruleIndex == r.ruleIndex) {
                        for (uint32_t k = 0U; k < ch.keyCount; ++k) {
                            markVkForHooks(snap->chordTriggerVks[ch.keyStartIdx + k], true);
                        }
                    }
                }
            } else if (r.triggerMode == mask::rules::TriggerMode::Socd && r.suppressTrigger) {
                for (const auto& sp : snap->socdPairs) {
                    if (sp.ruleIndex == r.ruleIndex) {
                        markVkForHooks(sp.primaryVk, true);
                        markVkForHooks(sp.opposingVk, true);
                    }
                }
            } else if (r.triggerVk != 0U) {
                const bool wantsSuppress = r.suppressTrigger || r.isPureBlockKey;
                markVkForHooks(r.triggerVk, wantsSuppress);
            }
        }

        const auto& curve = snap->GetLayerMouseCurve(highestLayer);
        const bool curveActive = IsMouseCurveNonIdentity(curve);
        if (curveActive) {
            wantMouse = true;
        }
        AcquireSRWLockExclusive(&mouseCurveLock_);
        if (lastCurveLayer_ != highestLayer || lastCurveEnabled_ != curveActive) {
            lastCurveLayer_   = highestLayer;
            lastCurveEnabled_ = curveActive;
            hasLastHookPt_    = false;
            mouseFracAccumX_  = 0.0;
            mouseFracAccumY_  = 0.0;
            lastMouseMoveTsc_ = 0ULL;
        }
        ReleaseSRWLockExclusive(&mouseCurveLock_);
    } else {
        uint8_t activeLayer = sharedState_.activeRemapLayer.load(std::memory_order_acquire);
        if (activeLayer >= mask::core::kMaxRemapLayers) {
            activeLayer = 0U;
        }
        AcquireSRWLockShared(&ruleLock_);
        for (size_t i = 0; i < mask::core::kMaxRemapRules; ++i) {
            const auto& r = rules_[i];
            if (!r.enabled || !r.inUse) {
                continue;
            }
            if (r.layerIndex != activeLayer && r.layerIndex != 0U) {
                continue;
            }
            if (!MatchesUnlockPolicy(r.unlockPolicy, unlocked)) {
                continue;
            }
            const bool wantsSuppress =
                r.suppressOriginal ||
                (r.actionKind == static_cast<uint8_t>(mask::core::RemapLayerAction::BlockKey));
            markVkForHooks(r.sourceVk, wantsSuppress);
        }
        ReleaseSRWLockShared(&ruleLock_);
    }

    for (size_t w = 0; w < 4; ++w) {
        sharedState_.suppressedVkBits[w].store(suppBits[w], std::memory_order_release);
    }
    const bool anySupp = (suppBits[0] | suppBits[1] | suppBits[2] | suppBits[3]) != 0ULL;
    sharedState_.anySuppressionActive.store(anySupp, std::memory_order_release);

    SyncHooks(wantKeyboard, wantMouse);
}


void RemapEngine::SyncHooks(bool wantKeyboardHook, bool wantMouseHook) noexcept {
    const bool wantAny = wantKeyboardHook || wantMouseHook;

    if (GetCurrentThreadId() == hookThreadId_.load(std::memory_order_acquire) &&
        hookThreadId_.load(std::memory_order_acquire) != 0U) {
        RequestSyncFromHookThread(wantKeyboardHook, wantMouseHook);
        return;
    }

    HANDLE joinHandle = nullptr;
    DWORD  joinTid    = 0U;

    AcquireSRWLockExclusive(&hookLock_);
    wantKeyboard_.store(wantKeyboardHook, std::memory_order_release);
    wantMouse_.store(wantMouseHook, std::memory_order_release);
    desiredActive_.store(wantAny, std::memory_order_release);

    if (wantAny) {
        activeInstance_.store(this, std::memory_order_release);

        if (hookThreadHandle_ != nullptr && WaitForSingleObject(hookThreadHandle_, 0U) == WAIT_OBJECT_0) {
            CloseHandle(hookThreadHandle_);
            hookThreadHandle_ = nullptr;
            hookThreadId_.store(0U, std::memory_order_release);
        }

        if (hookThreadHandle_ == nullptr) {
            if (hookReadyEvent_ == nullptr) {
                hookReadyEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            } else {
                ResetEvent(hookReadyEvent_);
            }
            DWORD tid         = 0;
            hookThreadHandle_ = CreateThread(nullptr, 0, &RemapEngine::HookThreadEntry, this, 0, &tid);
            if (hookThreadHandle_ != nullptr) {
                hookThreadId_.store(tid, std::memory_order_release);
                if (hookReadyEvent_ != nullptr) {
                    WaitForSingleObject(hookReadyEvent_, 500U);
                }
            }
        } else {
            const DWORD tid = hookThreadId_.load(std::memory_order_acquire);
            if (tid != 0U) {
                PostThreadMessageW(tid, kMsgSyncHooks, 0, 0);
            }
        }
    } else {
        joinTid = hookThreadId_.load(std::memory_order_acquire);
        if (joinTid != 0U) {
            PostThreadMessageW(joinTid, WM_QUIT, 0, 0);
        }
        joinHandle        = hookThreadHandle_;
        hookThreadHandle_ = nullptr;
        hookThreadId_.store(0U, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&hookLock_);

    if (joinHandle != nullptr) {
        if (WaitForSingleObject(joinHandle, 50U) == WAIT_TIMEOUT && joinTid != 0U) {
            PostThreadMessageW(joinTid, WM_QUIT, 0, 0);
            WaitForSingleObject(joinHandle, 2000U);
        }
        CloseHandle(joinHandle);
    }
}

void RemapEngine::RequestSyncFromHookThread(bool wantKeyboardHook, bool wantMouseHook) noexcept {
    wantKeyboard_.store(wantKeyboardHook, std::memory_order_release);
    wantMouse_.store(wantMouseHook, std::memory_order_release);
    desiredActive_.store(wantKeyboardHook || wantMouseHook, std::memory_order_release);
    const DWORD tid = hookThreadId_.load(std::memory_order_acquire);
    if (tid != 0U) {
        PostThreadMessageW(tid, kMsgSyncHooks, 0, 0);
    }
}

void RemapEngine::ShutdownHooks() noexcept {
    SyncHooks(false, false);

    AcquireSRWLockExclusive(&hookLock_);
    if (hookReadyEvent_ != nullptr) {
        CloseHandle(hookReadyEvent_);
        hookReadyEvent_ = nullptr;
    }
    ReleaseSRWLockExclusive(&hookLock_);

    RemapEngine* expected = this;
    activeInstance_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
}

DWORD WINAPI RemapEngine::HookThreadEntry(LPVOID param) noexcept {
    (void)SetThreadDescription(GetCurrentThread(), L"Mask input hooks");
    auto* self = static_cast<RemapEngine*>(param);
    if (self != nullptr) {
        self->HookThreadLoop();
    }
    return 0;
}

LRESULT CALLBACK RemapEngine::HookWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        if (cs != nullptr) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        return TRUE;
    }
    if (msg == WM_INPUT) {
        auto* self = reinterpret_cast<RemapEngine*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self != nullptr) {
            const mask::input::EngineBorrow borrow;
            self->HandleRawInputMessage(reinterpret_cast<HRAWINPUT>(lParam));
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}


void RemapEngine::SyncInstalledHooks(HHOOK& kbHook, HHOOK& mouseHook) noexcept {
    const bool active = desiredActive_.load(std::memory_order_acquire);
    const bool wantKb = active && wantKeyboard_.load(std::memory_order_acquire);
    const bool wantMs = active && wantMouse_.load(std::memory_order_acquire);

    if (wantKb && kbHook == nullptr) {
        kbHook = SetWindowsHookExW(WH_KEYBOARD_LL, &RemapEngine::LowLevelKeyboardProc, nullptr, 0);
    } else if (!wantKb && kbHook != nullptr) {
        UnhookWindowsHookEx(kbHook);
        kbHook = nullptr;
    }

    if (wantMs && mouseHook == nullptr) {
        mouseHook = SetWindowsHookExW(WH_MOUSE_LL, &RemapEngine::LowLevelMouseProc, nullptr, 0);
    } else if (!wantMs && mouseHook != nullptr) {
        UnhookWindowsHookEx(mouseHook);
        mouseHook = nullptr;
    }

    kbHookActive_.store(kbHook != nullptr, std::memory_order_release);
    mouseHookActive_.store(mouseHook != nullptr, std::memory_order_release);
}

void RemapEngine::HookThreadLoop() noexcept {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    mask::timing::TimingEngine::KeepCurrentThreadFullSpeed();

    MSG msg{};
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

    HWND rawHwnd          = nullptr;
    bool rawRegistered    = false;
    const HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = &RemapEngine::HookWndProc;
    wc.hInstance     = hInst;
    wc.lpszClassName = kHookWndClass;
    SetLastError(0);
    const ATOM clsAtom = RegisterClassExW(&wc);
    if (clsAtom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
        rawHwnd = CreateWindowExW(
            0U, kHookWndClass, L"", 0U,
            0, 0, 0, 0, HWND_MESSAGE, nullptr, hInst, this);
        if (rawHwnd != nullptr) {
            RAWINPUTDEVICE rids[2]{};
            rids[0].usUsagePage = 0x01U;
            rids[0].usUsage     = 0x06U;
            rids[0].dwFlags     = RIDEV_INPUTSINK;
            rids[0].hwndTarget  = rawHwnd;
            rids[1].usUsagePage = 0x01U;
            rids[1].usUsage     = 0x02U;
            rids[1].dwFlags     = RIDEV_INPUTSINK;
            rids[1].hwndTarget  = rawHwnd;
            rawRegistered       = (RegisterRawInputDevices(rids, 2U, sizeof(RAWINPUTDEVICE)) != FALSE);
        }
    }

    HHOOK kbHook    = nullptr;
    HHOOK mouseHook = nullptr;
    if (desiredActive_.load(std::memory_order_acquire)) {
        SyncInstalledHooks(kbHook, mouseHook);
    }

    if (hookReadyEvent_ != nullptr) {
        SetEvent(hookReadyEvent_);
    }

    if (desiredActive_.load(std::memory_order_acquire) &&
        (kbHook != nullptr || mouseHook != nullptr)) {
        while (desiredActive_.load(std::memory_order_acquire)) {
            const BOOL ret = GetMessageW(&msg, nullptr, 0, 0);
            if (ret <= 0) {
                break;
            }
            if (msg.hwnd == nullptr) {
                if (msg.message == kMsgSyncHooks) {
                    SyncInstalledHooks(kbHook, mouseHook);
                    if (!desiredActive_.load(std::memory_order_acquire) ||
                        (kbHook == nullptr && mouseHook == nullptr)) {
                        break;
                    }
                } else if (msg.message == kMsgRefreshRaw) {
                    rawRefreshQueued_.store(false, std::memory_order_release);
                    RefreshRawInputDevices();
                }
            } else {
                DispatchMessageW(&msg);
            }
        }
    }

    if (kbHook != nullptr) {
        UnhookWindowsHookEx(kbHook);
        kbHook = nullptr;
    }
    if (mouseHook != nullptr) {
        UnhookWindowsHookEx(mouseHook);
        mouseHook = nullptr;
    }
    kbHookActive_.store(false, std::memory_order_release);
    mouseHookActive_.store(false, std::memory_order_release);

    if (rawRegistered) {
        RAWINPUTDEVICE removeRids[2]{};
        removeRids[0].usUsagePage = 0x01U;
        removeRids[0].usUsage     = 0x06U;
        removeRids[0].dwFlags     = RIDEV_REMOVE;
        removeRids[1].usUsagePage = 0x01U;
        removeRids[1].usUsage     = 0x02U;
        removeRids[1].dwFlags     = RIDEV_REMOVE;
        RegisterRawInputDevices(removeRids, 2U, sizeof(RAWINPUTDEVICE));
    }
    if (rawHwnd != nullptr) {
        DestroyWindow(rawHwnd);
    }
    mask::input::NotifyRawInputOwnerReleased();
    hookThreadId_.store(0U, std::memory_order_release);
}

void RemapEngine::HandleRawInputMessage(HRAWINPUT hRawInput) noexcept {
    if (hRawInput == nullptr) {
        return;
    }
    RAWINPUT raw{};
    UINT sz = sizeof(raw);
    if (GetRawInputData(hRawInput, RID_INPUT, &raw, &sz, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1)) {
        return;
    }
    HandleRawInput(raw);
}

void RemapEngine::HandleRawInput(const RAWINPUT& raw) noexcept {
    // While this thread holds the process's Raw Input registration, the trigger listener receives nothing
    // itself, so hand the event on (see mask::input::StartRawInputListener).
    mask::input::ProcessRawInputData(raw);
    if (raw.header.hDevice == nullptr) {
        return;
    }
    if (raw.header.dwType != RIM_TYPEKEYBOARD && raw.header.dwType != RIM_TYPEMOUSE) {
        return;
    }

    // A mouse sends up to 8000 reports a second. While they come from one device, all that is new is the time.
    if (raw.header.dwType == RIM_TYPEMOUSE &&
        raw.header.hDevice == mostRecentMouseHandle_.load(std::memory_order_acquire)) {
        unsigned int auxNow = 0;
        mostRecentMouseTsc_.store(__rdtscp(&auxNow), std::memory_order_release);
        return;
    }

    bool found     = false;
    bool isVirtual = false;
    uint8_t devIdBytes[32]{};
    uint16_t vid    = 0U;
    uint16_t pid    = 0U;
    uint8_t devKind = 0U;

    AcquireSRWLockShared(&rawLock_);
    for (size_t i = 0; i < rawHandleCount_; ++i) {
        const auto& e = rawHandleMap_[i];
        if (e.hDevice == raw.header.hDevice) {
            found     = true;
            isVirtual = e.isVirtual;
            vid       = e.vendorId;
            pid       = e.productId;
            devKind   = e.devKind;
            std::memcpy(devIdBytes, e.deviceIdBytes, 32U);
            break;
        }
    }
    if (raw.header.dwType == RIM_TYPEMOUSE && found && !isVirtual && devKind == 2U) {
        // Under the lock, so a new list of devices clears it afterwards. The record itself is filled in below
        // by this same thread, the only one that uses the handle.
        mostRecentMouseHandle_.store(raw.header.hDevice, std::memory_order_release);
    }
    ReleaseSRWLockShared(&rawLock_);

    if (!found) {
        if (!rawRefreshQueued_.exchange(true, std::memory_order_acq_rel)) {
            const DWORD tid = hookThreadId_.load(std::memory_order_acquire);
            if (tid != 0U) {
                PostThreadMessageW(tid, kMsgRefreshRaw, 0, 0);
            }
        }
        return;
    }
    if (isVirtual) {
        return;
    }

    const uint64_t nowTsc = mask::timing::TimingEngine::ReadTsc();

    AcquireSRWLockExclusive(&corrLock_);
    if (devKind == 1U && raw.header.dwType == RIM_TYPEKEYBOARD) {
        uint16_t vk = static_cast<uint16_t>(raw.data.keyboard.VKey & 0xFFU);
        if (vk != 0U && vk != 0xFFU) {
            if (vk == VK_SHIFT) {
                vk = (raw.data.keyboard.MakeCode == 0x36U) ? VK_RSHIFT : VK_LSHIFT;
            } else if (vk == VK_CONTROL) {
                vk = ((raw.data.keyboard.Flags & RI_KEY_E0) != 0U) ? VK_RCONTROL : VK_LCONTROL;
            } else if (vk == VK_MENU) {
                vk = ((raw.data.keyboard.Flags & RI_KEY_E0) != 0U) ? VK_RMENU : VK_LMENU;
            }
            RawTransitionRecord rec{};
            rec.valid        = true;
            rec.vendorId     = vid;
            rec.productId    = pid;
            rec.timestampTsc = nowTsc;
            std::memcpy(rec.deviceIdBytes, devIdBytes, 32U);
            mostRecentKbRaw_ = rec;
            perVkRaw_[vk]    = rec;
        }
    } else if (devKind == 2U && raw.header.dwType == RIM_TYPEMOUSE) {
        RawTransitionRecord rec{};
        rec.valid        = true;
        rec.vendorId     = vid;
        rec.productId    = pid;
        rec.timestampTsc = nowTsc;
        std::memcpy(rec.deviceIdBytes, devIdBytes, 32U);
        mostRecentMouseRaw_ = rec;
        mostRecentMouseTsc_.store(nowTsc, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&corrLock_);
}


} // namespace mask::remap
