#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "input/remap_engine.hpp"
#include "hid/hidmaestro_bridge.hpp"

#include <windows.h>
#include <intrin.h>

#ifdef _MSC_VER
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <memory>
#include <new>
#include <type_traits>

namespace mask::remap {

namespace {

inline constexpr UINT           kMsgSyncHooks  = WM_APP + 101U;
inline constexpr UINT           kMsgRefreshRaw = WM_APP + 102U;
inline constexpr const wchar_t* kHookWndClass  = L"MaskRemapHookMsgWindow";

[[nodiscard]] bool SanitizeBool(const bool& value) noexcept {
    uint8_t raw = 0;
    std::memcpy(&raw, &value, 1);
    return raw != 0U;
}

[[nodiscard]] constexpr bool IsMouseButtonVk(uint16_t vk) noexcept {
    const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
    return b == VK_LBUTTON || b == VK_RBUTTON || b == VK_MBUTTON ||
           b == VK_XBUTTON1 || b == VK_XBUTTON2;
}

[[nodiscard]] constexpr bool IsProtectedSafetyVk(uint16_t vk, uint16_t pauseVk, uint16_t stopAllVk) noexcept {
    const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
    if (b == 0U || b == VK_ESCAPE || b == VK_LCONTROL || b == VK_RCONTROL || b == VK_CONTROL) {
        return true;
    }
    if (pauseVk != 0U && b == (pauseVk & 0xFFU)) {
        return true;
    }
    if (stopAllVk != 0U && b == (stopAllVk & 0xFFU)) {
        return true;
    }
    return false;
}

[[nodiscard]] bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0U; i < a.size(); ++i) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        const unsigned char la = (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca - 'A' + 'a') : ca;
        const unsigned char lb = (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb - 'A' + 'a') : cb;
        if (la != lb) {
            return false;
        }
    }
    return true;
}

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

void CopyUtf8ToWideCapped(std::string_view utf8, wchar_t* dst, size_t dstCap) noexcept {
    if (dst == nullptr || dstCap == 0U) {
        return;
    }
    dst[0] = L'\0';
    if (utf8.empty()) {
        return;
    }
    const int n = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), dst, static_cast<int>(dstCap - 1U));
    if (n > 0) {
        dst[static_cast<size_t>(n)] = L'\0';
    } else {
        dst[0] = L'\0';
    }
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

[[nodiscard]] uint64_t Estimate50MsTscCycles() noexcept {
    DWORD mhz = 0;
    DWORD sz  = sizeof(mhz);
    if (RegGetValueW(
            HKEY_LOCAL_MACHINE,
            L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
            L"~MHz",
            RRF_RT_REG_DWORD,
            nullptr,
            &mhz,
            &sz) == ERROR_SUCCESS && mhz >= 500U && mhz <= 10'000U) {
        return static_cast<uint64_t>(mhz) * 50'000ULL;
    }
    return 150'000'000ULL;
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

void SanitizeRemapRule(mask::core::RemapRuleConfig& r, size_t slotIdx) noexcept {
    r.slotIndex        = static_cast<uint8_t>(slotIdx);
    r.enabled          = SanitizeBool(r.enabled);
    r.inUse            = SanitizeBool(r.inUse);
    r.suppressOriginal = SanitizeBool(r.suppressOriginal);
    r.anyDevice        = SanitizeBool(r.anyDevice);
    if (r.deviceKind > 2U) {
        r.deviceKind = 0U;
    }
    if (r.layerIndex >= mask::core::kMaxRemapLayers) {
        r.layerIndex = 0U;
    }
    if (r.unlockPolicy > static_cast<uint8_t>(mask::core::RemapUnlockPolicy::WhenLocked)) {
        r.unlockPolicy = static_cast<uint8_t>(mask::core::RemapUnlockPolicy::Always);
    }
    if (r.actionKind > static_cast<uint8_t>(mask::core::RemapLayerAction::WarpToMonitor)) {
        r.actionKind = static_cast<uint8_t>(mask::core::RemapLayerAction::RemapKey);
    }
    if (r.targetLayer >= mask::core::kMaxRemapLayers) {
        r.targetLayer = 0U;
    }
    if (r.monitorIndex < -1 || r.monitorIndex >= static_cast<int8_t>(kMaxMonitors)) {
        r.monitorIndex = -1;
    }
    r.reserved = 0U;
    r.sourceVk = static_cast<uint16_t>(r.sourceVk & 0xFFU);
    r.targetVk = static_cast<uint16_t>(r.targetVk & 0xFFU);

    r.deviceLabel[std::size(r.deviceLabel) - 1] = L'\0';
    if (r.deviceLabel[0] == L'\0') {
        wcscpy_s(r.deviceLabel, L"Any device");
    }
    r.name[std::size(r.name) - 1] = L'\0';
    if (r.name[0] == L'\0') {
        std::swprintf(r.name, std::size(r.name), L"Remap %zu", slotIdx + 1U);
    }
}

struct RemapsFilePayloadV1 {
    uint32_t magic{kRemapRulesMagic};
    uint32_t version{kRemapRulesVersionV1};
    uint32_t count{static_cast<uint32_t>(mask::core::kMaxRemapRules)};
    uint32_t reserved{0};
    std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
};

struct RemapsFilePayload {
    uint32_t magic{kRemapRulesMagic};
    uint32_t version{kRemapRulesVersion};
    uint32_t count{static_cast<uint32_t>(mask::core::kMaxRemapRules)};
    uint32_t reserved{0};
    std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
};

static_assert(std::is_trivially_copyable_v<RemapsFilePayloadV1>,
              "RemapsFilePayloadV1 must be trivially copyable.");
static_assert(std::is_trivially_copyable_v<RemapsFilePayload>,
              "RemapsFilePayload must be trivially copyable.");
static_assert(sizeof(RemapsFilePayloadV1) == sizeof(RemapsFilePayload),
              "RemapsFilePayloadV1 layout must match RemapsFilePayload.");

[[nodiscard]] bool WriteFileAtomic(const wchar_t* path, const void* data, size_t size) noexcept {
    if (path == nullptr || path[0] == L'\0' || data == nullptr || size == 0U) {
        return false;
    }

    wchar_t tmp[1040]{};
    wchar_t bak[1040]{};
    if (std::swprintf(tmp, std::size(tmp), L"%ls.tmp", path) < 0 ||
        std::swprintf(bak, std::size(bak), L"%ls.bak", path) < 0) {
        return false;
    }

    wchar_t dir[1040]{};
    if (wcscpy_s(dir, path) == 0) {
        if (wchar_t* slash = std::wcsrchr(dir, L'\\')) {
            *slash = L'\0';
            if (dir[0] != L'\0') {
                CreateDirectoryW(dir, nullptr);
            }
        }
    }

    const HANDLE h = CreateFileW(
        tmp,
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    DWORD written = 0;
    const bool ok = WriteFile(h, data, static_cast<DWORD>(size), &written, nullptr) != FALSE &&
                    written == static_cast<DWORD>(size) &&
                    FlushFileBuffers(h) != FALSE;
    CloseHandle(h);

    if (!ok) {
        DeleteFileW(tmp);
        return false;
    }

    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES &&
        ReplaceFileW(path, tmp, bak, REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr) != FALSE) {
        return true;
    }
    if (MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE) {
        return true;
    }

    DeleteFileW(tmp);
    return false;
}

[[nodiscard]] bool ReadRemapsFileRaw(const wchar_t* path, RemapsFilePayload& out) noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return false;
    }
    const HANDLE h = CreateFileW(
        path,
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER fileSize{};
    const bool sizeOk = GetFileSizeEx(h, &fileSize) != FALSE &&
                        fileSize.QuadPart == static_cast<LONGLONG>(sizeof(RemapsFilePayload));

    bool ok = false;
    if (sizeOk) {
        DWORD bytesRead = 0;
        if (ReadFile(h, &out, static_cast<DWORD>(sizeof(RemapsFilePayload)), &bytesRead, nullptr) != FALSE &&
            bytesRead == static_cast<DWORD>(sizeof(RemapsFilePayload)) &&
            out.magic == kRemapRulesMagic &&
            out.count == static_cast<uint32_t>(mask::core::kMaxRemapRules)) {
            if (out.version == kRemapRulesVersion) {
                ok = true;
            } else if (out.version == kRemapRulesVersionV1) {
                out.version  = kRemapRulesVersion;
                out.reserved = 0U;
                ok           = true;
            }
        }
    }

    CloseHandle(h);
    return ok;
}

void CleanupTempFileTriplet(const wchar_t* path) noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return;
    }
    DeleteFileW(path);
    wchar_t aux[1040]{};
    if (std::swprintf(aux, std::size(aux), L"%ls.bak", path) >= 0) {
        DeleteFileW(aux);
    }
    if (std::swprintf(aux, std::size(aux), L"%ls.tmp", path) >= 0) {
        DeleteFileW(aux);
    }
}

[[nodiscard]] bool BuildUniqueTempFilePath(const wchar_t* tag, wchar_t* outPath, size_t outCap) noexcept {
    static std::atomic<uint32_t> s_seq{0};
    wchar_t tempDir[MAX_PATH]{};
    const DWORD len = GetTempPathW(static_cast<DWORD>(std::size(tempDir)), tempDir);
    if (len == 0U || len >= static_cast<DWORD>(std::size(tempDir))) {
        return false;
    }
    const uint32_t seq = s_seq.fetch_add(1U, std::memory_order_relaxed);
    return std::swprintf(
        outPath,
        outCap,
        L"%ls%ls_%lu_%u.bin",
        tempDir,
        tag,
        static_cast<unsigned long>(GetCurrentProcessId()),
        static_cast<unsigned>(seq)) > 0;
}

[[nodiscard]] uint32_t QueryMonitorDpi(HMONITOR hMon) noexcept {
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static GetDpiForMonitorFn fn = []() noexcept -> GetDpiForMonitorFn {
        HMODULE shcore = GetModuleHandleW(L"shcore.dll");
        if (shcore == nullptr) {
            shcore = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (shcore == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"));
    }();

    if (fn != nullptr) {
        UINT dpiX = 96;
        UINT dpiY = 96;
        if (SUCCEEDED(fn(hMon, 0 /* MDT_EFFECTIVE_DPI */, &dpiX, &dpiY)) && dpiX >= 72U && dpiX <= 480U) {
            return static_cast<uint32_t>(dpiX);
        }
    }

    const HDC hdc = GetDC(nullptr);
    uint32_t fallbackDpi = 96U;
    if (hdc != nullptr) {
        const int px = GetDeviceCaps(hdc, LOGPIXELSX);
        if (px >= 72 && px <= 480) {
            fallbackDpi = static_cast<uint32_t>(px);
        }
        ReleaseDC(nullptr, hdc);
    }
    return fallbackDpi;
}

} // namespace

std::atomic<RemapEngine*> RemapEngine::activeInstance_{nullptr};

RemapEngine::RemapEngine(mask::core::EngineSharedState& sharedState) noexcept
    : sharedState_(sharedState)
    , echoWindowTsc_(Estimate50MsTscCycles()) {
    InitializeSRWLock(&ruleLock_);
    InitializeSRWLock(&snapLock_);
    InitializeSRWLock(&mouseCurveLock_);
    InitializeSRWLock(&monitorLock_);
    InitializeSRWLock(&holdLock_);
    InitializeSRWLock(&rawLock_);
    InitializeSRWLock(&corrLock_);
    InitializeSRWLock(&hookLock_);

    tscFreqHz_.store(echoWindowTsc_.load(std::memory_order_relaxed) * 20ULL, std::memory_order_relaxed);
    for (size_t i = 0; i < mask::core::kMaxRemapRules; ++i) {
        rules_[i].slotIndex = static_cast<uint8_t>(i);
    }
    RefreshMonitors();
    RefreshRawInputDevices();
}

RemapEngine::~RemapEngine() noexcept {
    Stop();
}

void RemapEngine::Start() {
    started_.store(true, std::memory_order_release);
    RefreshMonitors();
    RefreshRawInputDevices();
    RecomputeSuppressedMask();
}

void RemapEngine::Stop() noexcept {
    started_.store(false, std::memory_order_release);
    ResetStateAndSuppression();
    ShutdownHooks();
}

int RemapEngine::EnumMonitors(std::array<MonitorRectInfo, kMaxMonitors>& outMonitors) noexcept {
    struct EnumCtx {
        std::array<MonitorRectInfo, kMaxMonitors> list{};
        int count{0};
    } ctx{};

    auto enumProc = [](HMONITOR hMon, HDC /*hdc*/, LPRECT /*rect*/, LPARAM lParam) -> BOOL {
        auto* c = reinterpret_cast<EnumCtx*>(lParam);
        if (c == nullptr || c->count >= static_cast<int>(kMaxMonitors)) {
            return FALSE;
        }
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi) == FALSE) {
            return TRUE;
        }
        auto& info     = c->list[static_cast<size_t>(c->count)];
        info.left      = mi.rcMonitor.left;
        info.top       = mi.rcMonitor.top;
        info.right     = mi.rcMonitor.right;
        info.bottom    = mi.rcMonitor.bottom;
        info.dpi       = QueryMonitorDpi(hMon);
        info.isPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0U;
        ++c->count;
        return TRUE;
    };

    EnumDisplayMonitors(nullptr, nullptr, enumProc, reinterpret_cast<LPARAM>(&ctx));

    if (ctx.count == 0) {
        ctx.count          = 1;
        ctx.list[0].left   = 0;
        ctx.list[0].top    = 0;
        ctx.list[0].right  = GetSystemMetrics(SM_CXSCREEN);
        ctx.list[0].bottom = GetSystemMetrics(SM_CYSCREEN);
        if (ctx.list[0].right <= 0) {
            ctx.list[0].right = 1920;
        }
        if (ctx.list[0].bottom <= 0) {
            ctx.list[0].bottom = 1080;
        }
        ctx.list[0].dpi       = 96U;
        ctx.list[0].isPrimary = true;
    } else {
        for (int i = 1; i < ctx.count; ++i) {
            if (ctx.list[static_cast<size_t>(i)].isPrimary) {
                std::swap(ctx.list[0], ctx.list[static_cast<size_t>(i)]);
                break;
            }
        }
    }

    for (int i = 0; i < ctx.count; ++i) {
        auto& m = ctx.list[static_cast<size_t>(i)];
        if (m.isPrimary) {
            std::swprintf(m.name, std::size(m.name), L"Monitor %d (Primary)", i + 1);
        } else {
            std::swprintf(m.name, std::size(m.name), L"Monitor %d", i + 1);
        }
    }

    outMonitors = ctx.list;
    return ctx.count;
}

void RemapEngine::RefreshMonitors() noexcept {
    std::array<MonitorRectInfo, kMaxMonitors> list{};
    const int count = EnumMonitors(list);

    AcquireSRWLockExclusive(&monitorLock_);
    monitors_     = list;
    monitorCount_ = count;
    ReleaseSRWLockExclusive(&monitorLock_);

    RefreshRawInputDevices();
}

int RemapEngine::GetMonitors(std::array<MonitorRectInfo, 8>& outMonitors) const noexcept {
    AcquireSRWLockShared(&monitorLock_);
    outMonitors     = monitors_;
    const int count = monitorCount_;
    ReleaseSRWLockShared(&monitorLock_);
    return count;
}

void RemapEngine::ApplyNicknamesLocked() noexcept {
    for (int i = 0; i < rawDeviceCount_; ++i) {
        auto& dev = rawDevices_[static_cast<size_t>(i)];
        const auto& hwName = rawHardwareNames_[static_cast<size_t>(i)];
        dev.nickname[0] = L'\0';
        std::wmemcpy(dev.displayName, hwName.data(), hwName.size());
        dev.displayName[std::size(dev.displayName) - 1] = L'\0';

        const mask::rules::DeviceNickname* matched = nullptr;
        for (const auto& dn : deviceNicknames_) {
            if (!dn.deviceId.empty() && EqualsIgnoreCaseAscii(dn.deviceId, dev.deviceIdHex) && !dn.nickname.empty()) {
                matched = &dn;
                break;
            }
        }
        if (matched == nullptr && (dev.vendorId != 0U || dev.productId != 0U)) {
            for (const auto& dn : deviceNicknames_) {
                if ((dn.vid != 0U || dn.pid != 0U) &&
                    dn.vid == dev.vendorId && dn.pid == dev.productId && !dn.nickname.empty()) {
                    matched = &dn;
                    break;
                }
            }
        }
        if (matched != nullptr) {
            CopyUtf8ToWideCapped(matched->nickname, dev.nickname, std::size(dev.nickname));
            if (dev.nickname[0] != L'\0') {
                wcsncpy_s(dev.displayName, dev.nickname, _TRUNCATE);
            }
        }
    }
}

void RemapEngine::ApplyDeviceNicknames(const std::vector<mask::rules::DeviceNickname>& nicknames) noexcept {
    ApplyDeviceNicknames(nicknames.data(), nicknames.size());
}

void RemapEngine::ApplyDeviceNicknames(const mask::rules::DeviceNickname* nicknames, size_t count) noexcept {
    AcquireSRWLockExclusive(&rawLock_);
    deviceNicknames_.clear();
    if (nicknames != nullptr && count > 0U) {
        deviceNicknames_.assign(nicknames, nicknames + count);
    }
    ApplyNicknamesLocked();
    ReleaseSRWLockExclusive(&rawLock_);
}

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

void RemapEngine::UpdateRule(size_t index, const mask::core::RemapRuleConfig& rule) noexcept {
    if (index >= mask::core::kMaxRemapRules) {
        return;
    }
    mask::core::RemapRuleConfig clean = rule;
    SanitizeRemapRule(clean, index);

    AcquireSRWLockExclusive(&ruleLock_);
    rules_[index] = clean;
    ReleaseSRWLockExclusive(&ruleLock_);

    RecomputeSuppressedMask();
}

void RemapEngine::UpdateAllRules(
    const std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules>& rules
) noexcept {
    AcquireSRWLockExclusive(&ruleLock_);
    for (size_t i = 0; i < mask::core::kMaxRemapRules; ++i) {
        mask::core::RemapRuleConfig clean = rules[i];
        SanitizeRemapRule(clean, i);
        rules_[i] = clean;
    }
    ReleaseSRWLockExclusive(&ruleLock_);

    RecomputeSuppressedMask();
}

void RemapEngine::SetSnapshotHolder(mask::runtime::CompiledSnapshotHolder* holder) noexcept {
    AcquireSRWLockExclusive(&snapLock_);
    snapshotHolder_ = holder;
    std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> acquired;
    uint64_t newGen = 0ULL;
    if (holder != nullptr) {
        acquired = holder->AcquireSnapshot();
        newGen   = holder->PublishedGeneration();
    }
    activeSnapshot_ = acquired;
    cachedSnapshotGen_.store(newGen, std::memory_order_release);
    ReleaseSRWLockExclusive(&snapLock_);

    ResetMouseCurveTracking();
    RecomputeSuppressedMask();
}

void RemapEngine::SetCompiledSnapshot(std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> snapshot) noexcept {
    const uint64_t newGen = (snapshot != nullptr) ? snapshot->generation : 0ULL;
    AcquireSRWLockExclusive(&snapLock_);
    snapshotHolder_ = nullptr;
    activeSnapshot_ = std::move(snapshot);
    cachedSnapshotGen_.store(newGen, std::memory_order_release);
    ReleaseSRWLockExclusive(&snapLock_);

    ResetMouseCurveTracking();
    RecomputeSuppressedMask();
}

void RemapEngine::SyncSnapshotIfChanged() noexcept {
    mask::runtime::CompiledSnapshotHolder* holder = nullptr;
    AcquireSRWLockShared(&snapLock_);
    holder = snapshotHolder_;
    ReleaseSRWLockShared(&snapLock_);
    if (holder == nullptr) {
        return;
    }
    const uint64_t pubGen = holder->PublishedGeneration();
    if (pubGen != cachedSnapshotGen_.load(std::memory_order_acquire)) {
        auto acquired = holder->AcquireSnapshot();
        AcquireSRWLockExclusive(&snapLock_);
        if (snapshotHolder_ == holder) {
            activeSnapshot_ = std::move(acquired);
            cachedSnapshotGen_.store(pubGen, std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&snapLock_);
        ResetMouseCurveTracking();
        RecomputeSuppressedMask();
    }
}

std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> RemapEngine::GetSnapshotCopy() const noexcept {
    AcquireSRWLockShared(&snapLock_);
    std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> copy = activeSnapshot_;
    ReleaseSRWLockShared(&snapLock_);
    return copy;
}

uint32_t RemapEngine::GetActiveLayerMask() const noexcept {
    uint32_t mask = sharedState_.activeLayerMask.load(std::memory_order_acquire) | 1U;
    const uint8_t legacyLayer = sharedState_.activeRemapLayer.load(std::memory_order_acquire);
    if (legacyLayer < mask::core::kMaxLayers) {
        mask |= (1U << legacyLayer);
    }
    return mask;
}

uint8_t RemapEngine::GetHighestActiveLayer() const noexcept {
    const uint32_t mask = GetActiveLayerMask();
    unsigned long highest = 0;
    if (mask != 0U && _BitScanReverse(&highest, mask)) {
        return static_cast<uint8_t>(highest);
    }
    return 0U;
}

bool RemapEngine::IsMouseCurveNonIdentity(const mask::runtime::LayerMouseCurve& curve) noexcept {
    if (!curve.enabled) {
        return false;
    }
    constexpr float kEps = 1e-4f;
    return (std::fabs(curve.sensMultiplier - 1.0f) > kEps) ||
           (std::fabs(curve.accelStrength) > kEps) ||
           (std::fabs(curve.xScale - 1.0f) > kEps) ||
           (std::fabs(curve.yScale - 1.0f) > kEps);
}

void RemapEngine::ResetMouseCurveTracking() noexcept {
    AcquireSRWLockExclusive(&mouseCurveLock_);
    hasLastHookPt_    = false;
    mouseFracAccumX_  = 0.0;
    mouseFracAccumY_  = 0.0;
    lastMouseMoveTsc_ = 0ULL;
    ReleaseSRWLockExclusive(&mouseCurveLock_);
}

void RemapEngine::StampVirtualMouseMoveEcho(uint64_t nowTsc) noexcept {
    if (nowTsc == 0ULL) {
        unsigned int aux = 0;
        nowTsc = __rdtscp(&aux);
    }
    const uint64_t winTsc  = echoWindowTsc_.load(std::memory_order_relaxed);
    const uint64_t prevTsc = virtualMoveEchoTsc_.exchange(nowTsc, std::memory_order_acq_rel);
    if (prevTsc != 0ULL && nowTsc > prevTsc && (nowTsc - prevTsc) > winTsc) {
        virtualMoveEchoCount_.store(1U, std::memory_order_release);
    } else {
        virtualMoveEchoCount_.fetch_add(1U, std::memory_order_acq_rel);
    }
}

bool RemapEngine::ConsumeVirtualMouseMoveEcho(uint64_t nowTsc) noexcept {
    const uint64_t winTsc = echoWindowTsc_.load(std::memory_order_relaxed);
    constexpr uint64_t kMaxCrossCoreSkewTsc = 100'000ULL;
    uint32_t cnt = virtualMoveEchoCount_.load(std::memory_order_acquire);
    while (cnt > 0U) {
        const uint64_t stampTsc = virtualMoveEchoTsc_.load(std::memory_order_acquire);
        const bool fresh = (nowTsc >= stampTsc)
            ? ((nowTsc - stampTsc) <= winTsc)
            : ((stampTsc - nowTsc) <= kMaxCrossCoreSkewTsc);
        if (!fresh) {
            if (virtualMoveEchoTsc_.load(std::memory_order_acquire) == stampTsc) {
                virtualMoveEchoCount_.compare_exchange_strong(cnt, 0U, std::memory_order_acq_rel, std::memory_order_acquire);
            } else {
                cnt = virtualMoveEchoCount_.load(std::memory_order_acquire);
                continue;
            }
            return false;
        }
        if (virtualMoveEchoCount_.compare_exchange_weak(cnt, cnt - 1U, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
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

    CorrelatedDevice corr{};
    if (deviceId != nullptr) {
        corr.hasGiId = true;
        std::memcpy(corr.giIdBytes, deviceId, 32U);
        mask::input::FormatDeviceIdHex(corr.giIdBytes, corr.giIdHex);
        ResolveAliasVidPidFromGi(deviceId, corr.vendorId, corr.productId);
    }

    if (const auto snap = GetSnapshotCopy()) {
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
        unsigned int aux      = 0;
        const uint64_t nowTsc = __rdtscp(&aux);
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

bool RemapEngine::SaveRemaps(
    const wchar_t* path,
    const std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules>& rules
) noexcept {
    std::unique_ptr<RemapsFilePayload> payload(new (std::nothrow) RemapsFilePayload{});
    if (!payload) {
        return false;
    }
    payload->magic    = kRemapRulesMagic;
    payload->version  = kRemapRulesVersion;
    payload->count    = static_cast<uint32_t>(mask::core::kMaxRemapRules);
    payload->reserved = 0U;
    for (size_t i = 0; i < mask::core::kMaxRemapRules; ++i) {
        payload->rules[i] = rules[i];
        SanitizeRemapRule(payload->rules[i], i);
    }
    return WriteFileAtomic(path, payload.get(), sizeof(RemapsFilePayload));
}

bool RemapEngine::LoadRemaps(
    const wchar_t* path,
    std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules>& outRules
) noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return false;
    }
    std::unique_ptr<RemapsFilePayload> payload(new (std::nothrow) RemapsFilePayload{});
    if (!payload) {
        return false;
    }

    bool ok = ReadRemapsFileRaw(path, *payload);
    if (!ok) {
        wchar_t bak[1040]{};
        if (std::swprintf(bak, std::size(bak), L"%ls.bak", path) >= 0) {
            ok = ReadRemapsFileRaw(bak, *payload);
        }
    }
    if (!ok) {
        return false;
    }

    for (size_t i = 0; i < mask::core::kMaxRemapRules; ++i) {
        SanitizeRemapRule(payload->rules[i], i);
        outRules[i] = payload->rules[i];
    }
    return true;
}

bool RemapEngine::RunRemapSelfTest() noexcept {
    std::unique_ptr<mask::core::EngineSharedState> state(new (std::nothrow) mask::core::EngineSharedState{});
    if (!state) {
        return false;
    }
    std::unique_ptr<RemapEngine> engine(new (std::nothrow) RemapEngine(*state));
    if (!engine) {
        return false;
    }

    const uint64_t freqHz  = 3'000'000'000ULL;
    const uint64_t win50Ms = freqHz / 20ULL;
    engine->echoWindowTsc_.store(win50Ms, std::memory_order_release);
    engine->started_.store(true, std::memory_order_release);

    {
        AcquireSRWLockExclusive(&engine->monitorLock_);
        engine->monitorCount_ = 2;
        engine->monitors_[0]  = MonitorRectInfo{ 0, 0, 1920, 1080, 96, true, L"Monitor 1 (Primary)" };
        engine->monitors_[1]  = MonitorRectInfo{ 1920, 0, 3840, 1080, 96, false, L"Monitor 2" };
        ReleaseSRWLockExclusive(&engine->monitorLock_);
    }

    auto drainAux = [&](std::array<mask::core::AuxOutputCommand, 16>& cmds) noexcept -> size_t {
        size_t count = 0U;
        mask::core::AuxOutputCommand cmd{};
        while (state->auxOutputQueue.try_pop(cmd)) {
            if (count < cmds.size()) {
                cmds[count++] = cmd;
            }
        }
        return count;
    };

    auto makeRule = [](uint8_t slot, uint16_t src, uint16_t dst, bool suppress,
                       mask::core::RemapLayerAction act = mask::core::RemapLayerAction::RemapKey,
                       uint8_t layer = 0, uint8_t targetLayer = 0,
                       mask::core::RemapUnlockPolicy pol = mask::core::RemapUnlockPolicy::Always,
                       int8_t monIdx = -1) noexcept {
        mask::core::RemapRuleConfig r{};
        r.slotIndex        = slot;
        r.enabled          = true;
        r.inUse            = true;
        r.suppressOriginal = suppress;
        r.anyDevice        = true;
        r.deviceKind       = 0U;
        r.layerIndex       = layer;
        r.unlockPolicy     = static_cast<uint8_t>(pol);
        r.actionKind       = static_cast<uint8_t>(act);
        r.targetLayer      = targetLayer;
        r.monitorIndex     = monIdx;
        r.sourceVk         = src;
        r.targetVk         = dst;
        return r;
    };

    auto resetRulesAndState = [&]() noexcept {
        std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> blank{};
        for (size_t i = 0; i < blank.size(); ++i) {
            blank[i].slotIndex = static_cast<uint8_t>(i);
        }
        {
            AcquireSRWLockExclusive(&engine->ruleLock_);
            engine->rules_ = blank;
            ReleaseSRWLockExclusive(&engine->ruleLock_);
        }
        {
            AcquireSRWLockExclusive(&engine->holdLock_);
            engine->activeHolds_.fill(ActiveRemapHold{});
            ReleaseSRWLockExclusive(&engine->holdLock_);
        }
        state->activeRemapLayer.store(0U, std::memory_order_release);
        state->remapUnlocked.store(true, std::memory_order_release);
        mask::input::InputDispatcher::ClearVirtualEchoTokens(*state);
        std::array<mask::core::AuxOutputCommand, 16> trash{};
        (void)drainAux(trash);
    };

    auto setRulesOnly = [&](const std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules>& rules) noexcept {
        AcquireSRWLockExclusive(&engine->ruleLock_);
        for (size_t i = 0; i < mask::core::kMaxRemapRules; ++i) {
            engine->rules_[i] = rules[i];
            SanitizeRemapRule(engine->rules_[i], i);
        }
        ReleaseSRWLockExclusive(&engine->ruleLock_);
    };

    std::array<mask::core::AuxOutputCommand, 16> cmds{};
    uint64_t t = 1'000'000'000ULL;

    // 1. KeyDown / AutoRepeat / KeyUp release (both suppressed and non-suppressed)
    {
        resetRulesAndState();
        std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
        rules[0] = makeRule(0, 'Q', 'W', true);
        rules[1] = makeRule(1, 'T', 'U', false);
        setRulesOnly(rules);

        if (!engine->ProcessHookKeyEvent('Q', 0, 0, true, t)) return false;
        if (drainAux(cmds) != 1U || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown) || cmds[0].vk != 'W') return false;

        if (!engine->ProcessHookKeyEvent('Q', 0, 0, true, t + 10'000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;

        if (!engine->ProcessHookKeyEvent('Q', 0, 0, false, t + 20'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp) || cmds[0].vk != 'W') return false;

        if (engine->ProcessHookKeyEvent('T', 0, 0, true, t + 30'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'U') return false;
        if (engine->ProcessHookKeyEvent('T', 0, 0, true, t + 40'000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;
        if (engine->ProcessHookKeyEvent('T', 0, 0, false, t + 50'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp) || cmds[0].vk != 'U') return false;
    }

    // 2. A <-> B bidirectional swap via virtual echo token consumption
    {
        resetRulesAndState();
        std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
        rules[0] = makeRule(0, 'A', 'B', true);
        rules[1] = makeRule(1, 'B', 'A', true);
        setRulesOnly(rules);

        if (!engine->ProcessHookKeyEvent('A', 0, 0, true, t)) return false;
        if (drainAux(cmds) != 1U || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown) || cmds[0].vk != 'B') return false;

        unsigned int auxCpu  = 0;
        const uint64_t realNow = __rdtscp(&auxCpu);
        mask::input::InputDispatcher::StampVirtualEchoToken(*state, 'B', true);
        if (engine->ProcessHookKeyEvent('B', 0, 0, true, realNow)) return false;
        if (drainAux(cmds) != 0U) return false;

        if (!engine->ProcessHookKeyEvent('B', 0, 0, true, realNow + 1000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown) || cmds[0].vk != 'A') return false;

        mask::input::InputDispatcher::StampVirtualEchoToken(*state, 'A', true);
        if (engine->ProcessHookKeyEvent('A', 0, 0, true, realNow + 2000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;

        if (!engine->ProcessHookKeyEvent('A', 0, 0, false, realNow + 3000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp) || cmds[0].vk != 'B') return false;
        mask::input::InputDispatcher::StampVirtualEchoToken(*state, 'B', false);
        if (engine->ProcessHookKeyEvent('B', 0, 0, false, realNow + 4000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;

        if (!engine->ProcessHookKeyEvent('B', 0, 0, false, realNow + 5000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp) || cmds[0].vk != 'A') return false;
        mask::input::InputDispatcher::StampVirtualEchoToken(*state, 'A', false);
        if (engine->ProcessHookKeyEvent('A', 0, 0, false, realNow + 6000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;

        state->virtualEchoDownTsc['B'].store(realNow, std::memory_order_release);
        state->virtualEchoDownCount['B'].store(1U, std::memory_order_release);
        if (!engine->ProcessHookKeyEvent('B', 0, 0, true, realNow + win50Ms + 50'000ULL)) return false;
        if (state->virtualEchoDownCount['B'].load(std::memory_order_acquire) != 0U) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'A') return false;
        if (!engine->ProcessHookKeyEvent('B', 0, 0, false, realNow + win50Ms + 60'000ULL)) return false;
        (void)drainAux(cmds);
    }

    // 3. BlockKey
    {
        resetRulesAndState();
        std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
        rules[0] = makeRule(0, 'X', 0, false, mask::core::RemapLayerAction::BlockKey);
        setRulesOnly(rules);

        if (!engine->ProcessHookKeyEvent('X', 0, 0, true, t)) return false;
        if (!engine->ProcessHookKeyEvent('X', 0, 0, true, t + 1000ULL)) return false;
        if (!engine->ProcessHookKeyEvent('X', 0, 0, false, t + 2000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;
    }

    // 4. ShiftLayerHold + layer 1 remap + base fallback
    {
        resetRulesAndState();
        std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
        rules[0] = makeRule(0, VK_CAPITAL, 0, true, mask::core::RemapLayerAction::ShiftLayerHold, 0, 1);
        rules[1] = makeRule(1, 'E', 'R', true, mask::core::RemapLayerAction::RemapKey, 1, 0);
        setRulesOnly(rules);

        if (engine->ProcessHookKeyEvent('E', 0, 0, true, t)) return false;
        if (engine->ProcessHookKeyEvent('E', 0, 0, false, t + 500ULL)) return false;
        if (drainAux(cmds) != 0U) return false;

        if (!engine->ProcessHookKeyEvent(VK_CAPITAL, 0, 0, true, t + 1000ULL)) return false;
        if (state->activeRemapLayer.load(std::memory_order_acquire) != 1U) return false;

        if (!engine->ProcessHookKeyEvent('E', 0, 0, true, t + 2000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'R' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown)) return false;
        if (!engine->ProcessHookKeyEvent('E', 0, 0, false, t + 3000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'R' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp)) return false;

        if (!engine->ProcessHookKeyEvent(VK_CAPITAL, 0, 0, false, t + 4000ULL)) return false;
        if (state->activeRemapLayer.load(std::memory_order_acquire) != 0U) return false;
    }

    // 5. ToggleLayer
    {
        resetRulesAndState();
        std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
        rules[0] = makeRule(0, VK_F1, 0, true, mask::core::RemapLayerAction::ToggleLayer, 0, 2);
        setRulesOnly(rules);

        if (!engine->ProcessHookKeyEvent(VK_F1, 0, 0, true, t)) return false;
        if (state->activeRemapLayer.load(std::memory_order_acquire) != 2U) return false;
        if (!engine->ProcessHookKeyEvent(VK_F1, 0, 0, true, t + 1000ULL)) return false;
        if (state->activeRemapLayer.load(std::memory_order_acquire) != 2U) return false;
        if (!engine->ProcessHookKeyEvent(VK_F1, 0, 0, false, t + 2000ULL)) return false;
        if (state->activeRemapLayer.load(std::memory_order_acquire) != 2U) return false;

        if (!engine->ProcessHookKeyEvent(VK_F1, 0, 0, true, t + 3000ULL)) return false;
        if (state->activeRemapLayer.load(std::memory_order_acquire) != 0U) return false;
        if (!engine->ProcessHookKeyEvent(VK_F1, 0, 0, false, t + 4000ULL)) return false;
    }

    // 6. ToggleUnlockState + UnlockPolicy
    {
        resetRulesAndState();
        std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
        rules[0] = makeRule(0, VK_F2, 0, true, mask::core::RemapLayerAction::ToggleUnlockState);
        rules[1] = makeRule(1, 'K', 'L', true, mask::core::RemapLayerAction::RemapKey, 0, 0, mask::core::RemapUnlockPolicy::WhenUnlocked);
        rules[2] = makeRule(2, 'K', 'M', true, mask::core::RemapLayerAction::RemapKey, 0, 0, mask::core::RemapUnlockPolicy::WhenLocked);
        setRulesOnly(rules);

        if (!engine->ProcessHookKeyEvent('K', 0, 0, true, t)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'L') return false;
        if (!engine->ProcessHookKeyEvent('K', 0, 0, false, t + 500ULL)) return false;
        (void)drainAux(cmds);

        if (!engine->ProcessHookKeyEvent(VK_F2, 0, 0, true, t + 1000ULL)) return false;
        if (state->remapUnlocked.load(std::memory_order_acquire)) return false;
        if (!engine->ProcessHookKeyEvent(VK_F2, 0, 0, false, t + 1500ULL)) return false;

        if (!engine->ProcessHookKeyEvent('K', 0, 0, true, t + 2000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'M') return false;
        if (!engine->ProcessHookKeyEvent('K', 0, 0, false, t + 2500ULL)) return false;
        (void)drainAux(cmds);
    }

    // 7. WarpToMonitor
    {
        resetRulesAndState();
        std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
        rules[0] = makeRule(0, 'G', 0, true, mask::core::RemapLayerAction::WarpToMonitor, 0, 0,
                            mask::core::RemapUnlockPolicy::Always, 1);
        setRulesOnly(rules);

        if (!engine->ProcessHookKeyEvent('G', 0, 0, true, t)) return false;
        if (drainAux(cmds) != 1U ||
            cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::MouseMoveAbs) ||
            cmds[0].argX != 2880 || cmds[0].argY != 540) {
            return false;
        }
        if (!engine->ProcessHookKeyEvent('G', 0, 0, false, t + 1000ULL)) return false;
    }

    // 8. Safety VK + Generic Modifier Normalization + Mouse Hook Path
    {
        resetRulesAndState();
        std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
        rules[0] = makeRule(0, VK_ESCAPE, 0, true, mask::core::RemapLayerAction::BlockKey);
        rules[1] = makeRule(1, VK_SHIFT, 'Z', true);
        rules[2] = makeRule(2, VK_XBUTTON1, 'V', true);
        setRulesOnly(rules);

        if (engine->ProcessHookKeyEvent(VK_ESCAPE, 0, 0, true, t)) return false;
        if (drainAux(cmds) != 0U) return false;

        if (!engine->ProcessHookKeyEvent(VK_LSHIFT, 0x2A, 0, true, t + 1000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'Z' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown)) return false;
        if (!engine->ProcessHookKeyEvent(VK_LSHIFT, 0x2A, 0, false, t + 2000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'Z' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp)) return false;

        unsigned int auxCpu  = 0;
        const uint64_t realNow = __rdtscp(&auxCpu);
        mask::input::InputDispatcher::StampVirtualEchoToken(*state, VK_SHIFT, true);
        if (engine->ProcessHookKeyEvent(VK_LSHIFT, 0x2A, 0, true, realNow)) return false;
        if (drainAux(cmds) != 0U) return false;

        if (!engine->ProcessHookMouseButtonEvent(VK_XBUTTON1, true, 0, realNow + 1000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'V' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown)) return false;
        if (!engine->ProcessHookMouseButtonEvent(VK_XBUTTON1, false, 0, realNow + 2000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'V' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp)) return false;
    }

    // ---- Test 9: Schema v3 dynamic 40+ rules across 16 layers (0..15) + momentary/toggle layers ----
    {
        cmds = {};
        mask::runtime::CompiledSnapshotHolder holder;
        mask::rules::RuleProfile prof{};
        prof.profileId = "selftest_v3";
        prof.name      = "SelfTest v3";
        for (uint8_t l = 0U; l < 16U; ++l) {
            mask::rules::LayerDef ld{};
            ld.id   = l;
            ld.name = "L" + std::to_string(l);
            if (l == 14U) {
                ld.mouseCurve.enabled        = true;
                ld.mouseCurve.sensMultiplier = 1.0f;
                ld.mouseCurve.accelStrength  = 0.5f;
                ld.mouseCurve.xScale         = 1.0f;
                ld.mouseCurve.yScale         = 1.0f;
            } else if (l == 15U) {
                ld.mouseCurve.enabled        = true;
                ld.mouseCurve.sensMultiplier = 0.5f;
                ld.mouseCurve.accelStrength  = 0.0f;
                ld.mouseCurve.xScale         = 1.0f;
                ld.mouseCurve.yScale         = 1.0f;
            }
            prof.layers.push_back(ld);
        }

        auto addKeyRemap = [&](uint8_t layer, uint16_t srcVk, uint16_t dstVk, std::string dev = "any", bool sup = true) {
            mask::rules::RuleChain rc{};
            rc.enabled                  = true;
            rc.category                 = mask::rules::CategoryHint::Remap;
            rc.settings.suppressTrigger = sup;
            rc.settings.layerGateMask   = (1U << layer);
            rc.settings.deviceId        = std::move(dev);
            rc.trigger.type             = (srcVk == VK_XBUTTON1 || srcVk == VK_XBUTTON2)
                                            ? mask::rules::TriggerType::MouseButton
                                            : mask::rules::TriggerType::Key;
            rc.trigger.vkCode           = srcVk;
            rc.trigger.mode             = mask::rules::TriggerMode::Hold;

            mask::rules::ActionNode an{};
            an.kind               = mask::rules::ActionNodeKind::KeyAction;
            an.keyAction.mode     = mask::rules::KeyActionMode::HoldWhileHeld;
            an.keyAction.vkCode   = dstVk;
            rc.actions.push_back(std::move(an));
            prof.rules.push_back(std::move(rc));
        };

        // 42 dynamic rules spread across all 16 layers (0..15)
        for (uint32_t i = 0U; i < 42U; ++i) {
            const uint8_t layer  = static_cast<uint8_t>(i % 16U);
            const uint16_t srcVk = static_cast<uint16_t>('A' + (i % 20U));
            const uint16_t dstVk = static_cast<uint16_t>('F' + ((i + layer) % 18U));
            addKeyRemap(layer, srcVk, dstVk);
        }

        // Override specific test mappings on layers 0, 7, 15 (higher priority so deterministic over loop above)
        auto addPrioRemap = [&](uint8_t layer, uint16_t srcVk, uint16_t dstVk, std::string dev = "any") {
            addKeyRemap(layer, srcVk, dstVk, std::move(dev), true);
            prof.rules.back().settings.priority = mask::rules::ChainPriority::Realtime;
        };
        addPrioRemap(0U, 'Q', 'W');
        addPrioRemap(7U, 'E', 'R');
        addPrioRemap(15U, 'Q', 'P');
        addPrioRemap(0U, VK_XBUTTON1, 'V');

        // Momentary shift to Layer 15 on VK_TAB
        {
            mask::rules::RuleChain rc{};
            rc.enabled                   = true;
            rc.category                  = mask::rules::CategoryHint::Remap;
            rc.settings.suppressTrigger  = true;
            rc.settings.layerGateMask    = 1U;
            rc.settings.priority         = mask::rules::ChainPriority::Realtime;
            rc.trigger.type              = mask::rules::TriggerType::Key;
            rc.trigger.vkCode            = VK_TAB;
            rc.trigger.mode              = mask::rules::TriggerMode::Hold;
            mask::rules::ActionNode an{};
            an.kind                    = mask::rules::ActionNodeKind::LayerAction;
            an.layerAction.mode        = mask::rules::LayerActionMode::Momentary;
            an.layerAction.targetLayer = 15U;
            rc.actions.push_back(std::move(an));
            prof.rules.push_back(std::move(rc));
        }

        // Safety-key reject test rules (must NEVER suppress or emit)
        {
            auto addSafetyAttempt = [&](uint16_t vk) {
                mask::rules::RuleChain rc{};
                rc.enabled                   = true;
                rc.category                  = mask::rules::CategoryHint::Remap;
                rc.settings.suppressTrigger  = true;
                rc.settings.layerGateMask    = 0xFFFFFFFFU;
                rc.settings.priority         = mask::rules::ChainPriority::Realtime;
                rc.trigger.type              = mask::rules::TriggerType::Key;
                rc.trigger.vkCode            = vk;
                rc.trigger.mode              = mask::rules::TriggerMode::Hold;
                prof.rules.push_back(std::move(rc));
            };
            addSafetyAttempt(VK_ESCAPE);
            addSafetyAttempt(VK_LCONTROL);
            addSafetyAttempt(VK_PAUSE);
        }

        // Device-scoped rule for devA on Layer 0 ('Z' -> 'M')
        uint8_t devA[32]{};
        uint8_t devB[32]{};
        for (size_t i = 0; i < 32U; ++i) {
            devA[i] = static_cast<uint8_t>(0x10U + i);
            devB[i] = static_cast<uint8_t>(0x80U + i);
        }
        char devAHex[65]{};
        mask::input::FormatDeviceIdHex(devA, devAHex);
        addPrioRemap(0U, 'Z', 'M', std::string(devAHex));

        auto snap = mask::runtime::RuleCompiler::Compile(prof, 1ULL);
        if (!snap || snap->rules.size() < 42U) return false;

        engine->ResetStateAndSuppression();
        engine->SetSnapshotHolder(&holder);
        state->globalPauseVk.store(VK_PAUSE, std::memory_order_release);
        state->activeLayerMask.store(1U, std::memory_order_release);
        state->activeRemapLayer.store(0U, std::memory_order_release);
        holder.PublishSnapshot(snap, state.get());
        engine->SyncSnapshotIfChanged();

        // Layer 0 hook should want keyboard & mouse (VK_XBUTTON1 is a mouse rule)
        if (!engine->ShouldInstallKeyboardHook() || !engine->ShouldInstallMouseHook()) return false;

        // Safety keys must never have suppression bits or be intercepted
        auto isSuppressed = [&](uint16_t vk) noexcept -> bool {
            const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
            return ((state->suppressedVkBits[b >> 6U].load(std::memory_order_acquire) >> (b & 63U)) & 1ULL) != 0ULL;
        };
        if (isSuppressed(VK_ESCAPE) || isSuppressed(VK_LCONTROL) || isSuppressed(VK_PAUSE)) {
            return false;
        }
        if (engine->ProcessHookKeyEvent(VK_ESCAPE, 0, 0, true, 10'000'000ULL)) return false;
        if (engine->ProcessHookKeyEvent(VK_LCONTROL, 0, 0, true, 11'000'000ULL)) return false;
        if (engine->ProcessHookKeyEvent(VK_PAUSE, 0, 0, true, 12'000'000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;

        // Layer 0: 'Q' -> 'W'
        if (!engine->ProcessHookKeyEvent('Q', 0, 0, true, 20'000'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'W' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown)) return false;
        if (!engine->ProcessHookKeyEvent('Q', 0, 0, false, 21'000'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'W' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp)) return false;

        // Hold VK_TAB -> momentary layer 15: highest layer becomes 15, 'Q' now -> 'P'
        if (!engine->ProcessHookKeyEvent(VK_TAB, 0, 0, true, 30'000'000ULL)) return false;
        if (engine->GetHighestActiveLayer() != 15U) return false;
        if (!engine->ProcessHookKeyEvent('Q', 0, 0, true, 31'000'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'P' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown)) return false;
        if (!engine->ProcessHookKeyEvent('Q', 0, 0, false, 32'000'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'P' || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp)) return false;

        // ---- Test 10: Layer 15 MouseCurve sub-pixel accumulation + rapid toggle reset + accel + echo ----
        if (!engine->ProcessHookMouseMoveDelta(1, 0, 0, 33'000'000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;
        if (!engine->ProcessHookMouseMoveDelta(1, 0, 0, 34'000'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].kind != static_cast<uint8_t>(mask::core::AuxActionKind::MouseMoveRel) ||
            cmds[0].argX != 1 || cmds[0].argY != 0) return false;
        if (!engine->ProcessHookMouseMoveDelta(0, -3, 0, 35'000'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].argX != 0 || cmds[0].argY != -1) return false;
        if (!engine->ProcessHookMouseMoveDelta(0, -1, 0, 36'000'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].argX != 0 || cmds[0].argY != -1) return false;

        // Accumulate 0.5px on X then rapidly release VK_TAB (toggle off Layer 15 -> Layer 0 identity curve)
        if (!engine->ProcessHookMouseMoveDelta(1, 0, 0, 37'000'000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;
        if (!engine->ProcessHookKeyEvent(VK_TAB, 0, 0, false, 38'000'000ULL)) return false;
        if (engine->GetHighestActiveLayer() != 0U) return false;
        // Identity layer 0 returns false and emits no delta
        if (engine->ProcessHookMouseMoveDelta(5, 5, 0, 39'000'000ULL)) return false;
        // Re-entering Layer 15 must NOT carry stale 0.5px residual (zero jump on rapid toggle!)
        if (!engine->ProcessHookKeyEvent(VK_TAB, 0, 0, true, 40'000'000ULL)) return false;
        if (!engine->ProcessHookMouseMoveDelta(1, 0, 0, 41'000'000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;
        if (!engine->ProcessHookKeyEvent(VK_TAB, 0, 0, false, 42'000'000ULL)) return false;

        // Layer 14 accelStrength test (sens=1.0, accel=0.5 -> rapid burst produces argX > 20)
        state->SetLayerActive(14U, true);
        engine->RecomputeSuppressedMask();
        if (!engine->ShouldInstallMouseHook() || engine->GetHighestActiveLayer() != 14U) return false;
        if (!engine->ProcessHookMouseMoveDelta(1, 0, 0, 42'100'000ULL)) return false;
        (void)drainAux(cmds);
        if (!engine->ProcessHookMouseMoveDelta(20, 0, 0, 45'100'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].argX <= 20) return false;
        state->SetLayerActive(14U, false);
        engine->RecomputeSuppressedMask();

        // Layer 7 check ('E' -> 'R')
        state->SetLayerActive(7U, true);
        engine->RecomputeSuppressedMask();
        if (engine->GetHighestActiveLayer() != 7U) return false;
        if (!engine->ProcessHookKeyEvent('E', 0, 0, true, 46'000'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'R') return false;
        if (!engine->ProcessHookKeyEvent('E', 0, 0, false, 47'000'000ULL)) return false;
        (void)drainAux(cmds);
        state->SetLayerActive(7U, false);
        engine->RecomputeSuppressedMask();

        // ---- Test 11: Per-device ID scoping match vs mismatch + DeviceNickname lookup ----
        engine->RecordGameInputCorrelation(devA, 1U, 'Z', true, 50'000'000ULL);
        if (!engine->ProcessHookKeyEvent('Z', 0, 0, true, 50'001'000ULL)) return false;
        if (drainAux(cmds) != 1U || cmds[0].vk != 'M') return false;
        if (!engine->ProcessHookKeyEvent('Z', 0, 0, false, 50'002'000ULL)) return false;
        (void)drainAux(cmds);

        engine->RecordGameInputCorrelation(devB, 1U, 'Z', true, 55'000'000ULL);
        if (engine->ProcessHookKeyEvent('Z', 0, 0, true, 55'001'000ULL)) return false;
        if (drainAux(cmds) != 0U) return false;

        {
            mask::rules::DeviceNickname nn{};
            nn.deviceId = devAHex;
            nn.nickname = "Custom KB";
            engine->ApplyDeviceNicknames(&nn, 1U);
        }

        // ---- Test 12: Compiled rule virtual echo passthrough + mouse echo passthrough ----
        unsigned int auxCpu2  = 0;
        const uint64_t realNow2 = __rdtscp(&auxCpu2);
        mask::input::InputDispatcher::StampVirtualEchoToken(*state, 'Q', true);
        if (engine->ProcessHookKeyEvent('Q', 0, 0, true, realNow2)) return false;
        if (drainAux(cmds) != 0U) return false;

        mask::input::InputDispatcher::StampVirtualEchoToken(*state, VK_XBUTTON1, true);
        if (engine->ProcessHookMouseButtonEvent(VK_XBUTTON1, true, 0, realNow2)) return false;
        if (drainAux(cmds) != 0U) return false;

        engine->StampVirtualMouseMoveEcho(realNow2);
        if (!engine->ConsumeVirtualMouseMoveEcho(realNow2 + 1000ULL)) return false;
        if (engine->ConsumeVirtualMouseMoveEcho(realNow2 + 2000ULL)) return false;

        // ---- Test 13: Hook necessity check (mouse curve off + no mouse rules -> no mouse hook) ----
        mask::rules::RuleProfile kbOnly{};
        kbOnly.profileId = "kb_only";
        kbOnly.name      = "KB Only";
        {
            mask::rules::RuleChain rc{};
            rc.enabled                  = true;
            rc.category                 = mask::rules::CategoryHint::Remap;
            rc.settings.suppressTrigger = true;
            rc.trigger.vkCode           = 'A';
            mask::rules::ActionNode an{};
            an.kind             = mask::rules::ActionNodeKind::KeyAction;
            an.keyAction.mode   = mask::rules::KeyActionMode::HoldWhileHeld;
            an.keyAction.vkCode = 'B';
            rc.actions.push_back(std::move(an));
            kbOnly.rules.push_back(std::move(rc));
        }
        auto kbSnap = mask::runtime::RuleCompiler::Compile(kbOnly, 2ULL);
        holder.PublishSnapshot(kbSnap, state.get());
        engine->SyncSnapshotIfChanged();
        if (!engine->ShouldInstallKeyboardHook() || engine->ShouldInstallMouseHook()) return false;

        // Identity mouse curve + non-suppressing macro only -> neither hook needed
        mask::rules::RuleProfile macroOnly{};
        macroOnly.profileId = "macro_only";
        macroOnly.name      = "Macro Only";
        {
            mask::rules::RuleChain rc{};
            rc.enabled                  = true;
            rc.category                 = mask::rules::CategoryHint::Macro;
            rc.settings.suppressTrigger = false;
            rc.trigger.vkCode           = 'G';
            mask::rules::ActionNode an{};
            an.kind             = mask::rules::ActionNodeKind::KeyAction;
            an.keyAction.mode   = mask::rules::KeyActionMode::Tap;
            an.keyAction.vkCode = 'H';
            rc.actions.push_back(std::move(an));
            macroOnly.rules.push_back(std::move(rc));
        }
        auto macroSnap = mask::runtime::RuleCompiler::Compile(macroOnly, 3ULL);
        holder.PublishSnapshot(macroSnap, state.get());
        engine->SyncSnapshotIfChanged();
        if (engine->ShouldInstallKeyboardHook() || engine->ShouldInstallMouseHook()) return false;

        engine->SetSnapshotHolder(nullptr);
    }

    return true;
}

bool RemapEngine::RunSaveMigrationSelfTest() noexcept {
    wchar_t path[1040]{};
    if (!BuildUniqueTempFilePath(L"mask_remap_v1", path, std::size(path))) {
        return false;
    }

    struct CleanupGuard {
        const wchar_t* p;
        ~CleanupGuard() noexcept { CleanupTempFileTriplet(p); }
    } cleanup{path};

    std::unique_ptr<RemapsFilePayloadV1> v1(new (std::nothrow) RemapsFilePayloadV1{});
    if (!v1) {
        return false;
    }
    v1->magic    = kRemapRulesMagic;
    v1->version  = kRemapRulesVersionV1;
    v1->count    = static_cast<uint32_t>(mask::core::kMaxRemapRules);
    v1->reserved = 0U;

    {
        auto& r            = v1->rules[0];
        r.slotIndex        = 0U;
        r.enabled          = true;
        r.inUse            = true;
        r.suppressOriginal = true;
        r.anyDevice        = false;
        r.deviceKind       = 1U;
        r.layerIndex       = 2U;
        r.unlockPolicy     = static_cast<uint8_t>(mask::core::RemapUnlockPolicy::WhenUnlocked);
        r.actionKind       = static_cast<uint8_t>(mask::core::RemapLayerAction::RemapKey);
        r.targetLayer      = 0U;
        r.monitorIndex     = 1;
        r.reserved         = 0x7FU; // cleared by SanitizeRemapRule
        r.sourceVk         = 'Q';
        r.targetVk         = 'E';
        r.deviceIdBytes[0] = 0xAAU;
        r.deviceIdBytes[21] = 'M';
        r.deviceIdBytes[22] = 'R';
        r.deviceIdBytes[23] = 'W';
        wcscpy_s(r.deviceLabel, L"Keychron Q6");
        wcscpy_s(r.name, L"Q to E Gaming");
    }

    {
        auto& r            = v1->rules[1];
        r.slotIndex        = 1U;
        r.enabled          = true;
        r.inUse            = true;
        r.suppressOriginal = true;
        r.anyDevice        = true;
        r.actionKind       = static_cast<uint8_t>(mask::core::RemapLayerAction::WarpToMonitor);
        r.monitorIndex     = 2;
        r.sourceVk         = VK_XBUTTON2;
        wcscpy_s(r.name, L"Warp Mon 3");
    }

    if (!WriteFileAtomic(path, v1.get(), sizeof(RemapsFilePayloadV1))) {
        return false;
    }

    std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> loaded{};
    if (!LoadRemaps(path, loaded)) {
        return false;
    }

    const auto& r0 = loaded[0];
    if (!r0.enabled || !r0.inUse || !r0.suppressOriginal || r0.anyDevice ||
        r0.deviceKind != 1U || r0.layerIndex != 2U ||
        r0.unlockPolicy != static_cast<uint8_t>(mask::core::RemapUnlockPolicy::WhenUnlocked) ||
        r0.actionKind != static_cast<uint8_t>(mask::core::RemapLayerAction::RemapKey) ||
        r0.monitorIndex != 1 || r0.reserved != 0U ||
        r0.sourceVk != 'Q' || r0.targetVk != 'E' ||
        r0.deviceIdBytes[0] != 0xAAU ||
        std::wcscmp(r0.deviceLabel, L"Keychron Q6") != 0 ||
        std::wcscmp(r0.name, L"Q to E Gaming") != 0) {
        return false;
    }

    const auto& r1 = loaded[1];
    if (r1.actionKind != static_cast<uint8_t>(mask::core::RemapLayerAction::WarpToMonitor) ||
        r1.monitorIndex != 2 || r1.sourceVk != VK_XBUTTON2) {
        return false;
    }

    if (!SaveRemaps(path, loaded)) {
        return false;
    }
    std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> v2Reloaded{};
    if (!LoadRemaps(path, v2Reloaded) ||
        v2Reloaded[0].sourceVk != 'Q' || v2Reloaded[0].targetVk != 'E' ||
        std::wcscmp(v2Reloaded[0].name, L"Q to E Gaming") != 0 ||
        v2Reloaded[1].monitorIndex != 2) {
        return false;
    }

    return true;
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
            self->HandleRawInputMessage(reinterpret_cast<HRAWINPUT>(lParam));
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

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
    if (self->ProcessHookKeyEvent(static_cast<uint16_t>(kb->vkCode), kb->scanCode, kb->flags, isDown, nowTsc)) {
        return 1;
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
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
            if (evaluateDynamic && snapshotHolder_ != nullptr &&
                cond.screenRoiIndex != mask::runtime::kInvalidIndex) {
                evaluated = true;
                matched   = snapshotHolder_->IsScreenRoiMatched(snap.generation, cond.screenRoiIndex);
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

    for (const auto& r : snap.rules) {
        if (!r.enabled) {
            continue;
        }
        if ((r.layerGateMask & activeLayerMask) == 0U) {
            continue;
        }
        if (r.triggerType != mask::rules::TriggerType::Key &&
            r.triggerType != mask::rules::TriggerType::MouseButton) {
            continue;
        }
        const bool isMouseTrig = IsMouseButtonVk(r.triggerVk) ||
                                 (r.triggerType == mask::rules::TriggerType::MouseButton);
        if (deviceKind == 1U && isMouseTrig) {
            continue;
        }
        if (deviceKind == 2U && !isMouseTrig) {
            continue;
        }

        const bool exactVk = (r.triggerVk == boundedVk);
        if (!exactVk && (fallbackVk == 0U || r.triggerVk != fallbackVk)) {
            continue;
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
            continue;
        }

        if (!EvaluateCompiledRuleConditions(snap, r, activeLayerMask, unlocked, true)) {
            continue;
        }
        if (!MatchesCompiledDevice(snap, r, corr)) {
            continue;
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
        if (self == nullptr) {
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

        if (hasDelta && self->ProcessHookMouseMoveDelta(dx, dy, ms->flags, nowTsc)) {
            if (mask::bridge::HIDMaestroHost::Instance().AreControllersLive()) {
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
    if (self->ProcessHookMouseButtonEvent(vk, isDown, ms->flags, nowTsc)) {
        return 1;
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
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
    // While this thread holds the process's Raw Input registration, the trigger listener receives nothing
    // itself, so hand the event on (see mask::input::StartRawInputListener).
    mask::input::ProcessRawInputData(raw);
    if (raw.header.hDevice == nullptr) {
        return;
    }
    if (raw.header.dwType != RIM_TYPEKEYBOARD && raw.header.dwType != RIM_TYPEMOUSE) {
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

    unsigned int aux      = 0;
    const uint64_t nowTsc = __rdtscp(&aux);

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
    }
    ReleaseSRWLockExclusive(&corrLock_);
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
        if (mostRecentMouseRaw_.valid && isFresh(mostRecentMouseRaw_.timestampTsc)) {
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
