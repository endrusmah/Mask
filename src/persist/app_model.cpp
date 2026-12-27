#include "persist/app_model.hpp"
#include "persist/profile_json_v3.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <memory>
#include <shlobj.h>
#include <string>
#include <utility>
#include <vector>

namespace mask::app {

// =====================================================================================
//  Key Naming Helper (`NameOf`)
// =====================================================================================

KeyName NameOf(uint16_t vk) noexcept {
    KeyName out{};
    auto set = [&](const wchar_t* s) noexcept {
        if (s != nullptr) {
            wcsncpy_s(out.text, s, _TRUNCATE);
        }
    };

    if (vk == 0U) {
        set(L"Unbound");
        return out;
    }

    switch (vk) {
        case VK_LBUTTON:   set(L"LMB");       return out;
        case VK_RBUTTON:   set(L"RMB");       return out;
        case VK_MBUTTON:   set(L"MMB");       return out;
        case VK_XBUTTON1:  set(L"M4");        return out;
        case VK_XBUTTON2:  set(L"M5");        return out;
        case VK_BACK:      set(L"Backspace"); return out;
        case VK_TAB:       set(L"Tab");       return out;
        case VK_RETURN:    set(L"Enter");     return out;
        case VK_SHIFT:     set(L"Shift");     return out;
        case VK_LSHIFT:    set(L"LShift");    return out;
        case VK_RSHIFT:    set(L"RShift");    return out;
        case VK_CONTROL:   set(L"Ctrl");      return out;
        case VK_LCONTROL:  set(L"LCtrl");     return out;
        case VK_RCONTROL:  set(L"RCtrl");     return out;
        case VK_MENU:      set(L"Alt");       return out;
        case VK_LMENU:     set(L"LAlt");      return out;
        case VK_RMENU:     set(L"RAlt");      return out;
        case VK_PAUSE:     set(L"Pause");     return out;
        case VK_CAPITAL:   set(L"CapsLock");  return out;
        case VK_ESCAPE:    set(L"Esc");       return out;
        case VK_SPACE:     set(L"Space");     return out;
        case VK_PRIOR:     set(L"PgUp");      return out;
        case VK_NEXT:      set(L"PgDn");      return out;
        case VK_END:       set(L"End");       return out;
        case VK_HOME:      set(L"Home");      return out;
        case VK_LEFT:      set(L"Left");      return out;
        case VK_UP:        set(L"Up");        return out;
        case VK_RIGHT:     set(L"Right");     return out;
        case VK_DOWN:      set(L"Down");      return out;
        case VK_SNAPSHOT:  set(L"PrtSc");     return out;
        case VK_INSERT:    set(L"Insert");    return out;
        case VK_DELETE:    set(L"Delete");    return out;
        case VK_LWIN:      set(L"LWin");      return out;
        case VK_RWIN:      set(L"RWin");      return out;
        case VK_APPS:      set(L"Menu");      return out;
        case VK_NUMLOCK:   set(L"NumLock");   return out;
        case VK_SCROLL:    set(L"ScrLk");     return out;
        case VK_MULTIPLY:  set(L"Num *");     return out;
        case VK_ADD:       set(L"Num +");     return out;
        case VK_SUBTRACT:  set(L"Num -");     return out;
        case VK_DECIMAL:   set(L"Num .");     return out;
        case VK_DIVIDE:    set(L"Num /");     return out;
        case VK_OEM_1:     set(L";");         return out;
        case VK_OEM_PLUS:  set(L"=");         return out;
        case VK_OEM_COMMA: set(L",");         return out;
        case VK_OEM_MINUS: set(L"-");         return out;
        case VK_OEM_PERIOD:set(L".");         return out;
        case VK_OEM_2:     set(L"/");         return out;
        case VK_OEM_3:     set(L"`");         return out;
        case VK_OEM_4:     set(L"[");         return out;
        case VK_OEM_5:     set(L"\\");        return out;
        case VK_OEM_6:     set(L"]");         return out;
        case VK_OEM_7:     set(L"'");         return out;
        default: break;
    }

    if (vk >= '0' && vk <= '9') {
        out.text[0] = static_cast<wchar_t>(vk);
        out.text[1] = L'\0';
        return out;
    }
    if (vk >= 'A' && vk <= 'Z') {
        out.text[0] = static_cast<wchar_t>(vk);
        out.text[1] = L'\0';
        return out;
    }
    if (vk >= VK_F1 && vk <= VK_F24) {
        swprintf_s(out.text, L"F%u", static_cast<unsigned>(vk - VK_F1 + 1U));
        return out;
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        swprintf_s(out.text, L"Num %u", static_cast<unsigned>(vk - VK_NUMPAD0));
        return out;
    }

    const UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    if (scan != 0U) {
        LONG lParam = static_cast<LONG>(scan << 16U);
        if (vk == VK_RCONTROL || vk == VK_RMENU || vk == VK_PRIOR || vk == VK_NEXT ||
            vk == VK_END || vk == VK_HOME || vk == VK_LEFT || vk == VK_UP ||
            vk == VK_RIGHT || vk == VK_DOWN || vk == VK_INSERT || vk == VK_DELETE) {
            lParam |= (1L << 24);
        }
        wchar_t buf[32]{};
        if (GetKeyNameTextW(lParam, buf, static_cast<int>(std::size(buf))) > 0) {
            wcsncpy_s(out.text, buf, _TRUNCATE);
            return out;
        }
    }

    swprintf_s(out.text, L"VK 0x%02X", static_cast<unsigned>(vk));
    return out;
}

// =====================================================================================
//  Legacy Binary Storage Helpers & Self-Test (`mask::app::storage`)
// =====================================================================================

namespace storage {

namespace {

inline constexpr uint32_t kMaxLegacyRepeatCount = 1'000'000U;
inline constexpr uint64_t kMaxLegacyNs          = 60'000'000'000ULL;

struct MacroConfigLegacyV1 {
    uint8_t  slotIndex{0};
    bool     enabled{false};
    uint8_t  mode{0};
    uint16_t triggerVk{0};
    uint16_t outputVk{0};
    uint32_t repeatCount{10};
    uint32_t downMs{5};
    uint32_t upMs{5};
    wchar_t  name[24]{L"Macro Slot"};
};

static_assert(std::is_trivially_copyable_v<MacroConfigLegacyV1>);

} // namespace

bool WriteFileAtomic(const wchar_t* path, const void* data, size_t size) noexcept {
    if (path == nullptr || path[0] == L'\0' || (data == nullptr && size > 0U)) {
        return false;
    }

    std::wstring tmpPath = std::wstring(path) + L".tmp";
    HANDLE hFile = CreateFileW(
        tmpPath.c_str(),
        GENERIC_WRITE,
        0U,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
        nullptr
    );
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }

    bool writeOk = true;
    const auto* bytes = static_cast<const uint8_t*>(data);
    size_t remaining = size;
    size_t offset = 0U;
    while (remaining > 0U) {
        const DWORD chunk = (remaining > 0x40000000ULL)
            ? 0x40000000UL
            : static_cast<DWORD>(remaining);
        DWORD written = 0U;
        if (!WriteFile(hFile, bytes + offset, chunk, &written, nullptr) || written != chunk) {
            writeOk = false;
            break;
        }
        offset += written;
        remaining -= written;
    }

    if (writeOk) {
        (void)FlushFileBuffers(hFile);
    }
    CloseHandle(hFile);

    if (!writeOk) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }

    if (!MoveFileExW(tmpPath.c_str(), path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

void Sanitize(mask::core::MacroConfig& s, int index) noexcept {
    if (index >= 0 && index < static_cast<int>(mask::core::kMaxMacroSlots)) {
        s.slotIndex = static_cast<uint8_t>(index);
    }
    if (s.mode > static_cast<uint8_t>(mask::core::MacroMode::SocdPair)) {
        s.mode = static_cast<uint8_t>(mask::core::MacroMode::HoldToLoop);
    }
    if (s.dwellDurationNs > kMaxLegacyNs) {
        s.dwellDurationNs = kMaxLegacyNs;
    }
    if (s.recoveryDurationNs > kMaxLegacyNs) {
        s.recoveryDurationNs = kMaxLegacyNs;
    }
    if (s.repeatCount > kMaxLegacyRepeatCount) {
        s.repeatCount = kMaxLegacyRepeatCount;
    }
    if (s.triggerVk > 0xFFU) {
        s.triggerVk = 0U;
    }
    if (s.outputVk > 0xFFU) {
        s.outputVk = VK_LBUTTON;
    }
    if (s.stepCount == 0U || s.stepCount > mask::core::kMaxSequenceSteps) {
        s.stepCount = 4U;
    }
    s.name[std::size(s.name) - 1U] = L'\0';
    if (s.name[0] == L'\0') {
        swprintf_s(s.name, L"Rule %d", index + 1);
    }
}

void SanitizeTrigger(mask::core::ColorTriggerConfig& c, int index) noexcept {
    if (index >= 0) {
        c.slotIndex = static_cast<uint8_t>(index & 0xFF);
    }
    if (c.mode > static_cast<uint8_t>(mask::core::ColorTriggerMode::ColorChanged)) {
        c.mode = static_cast<uint8_t>(mask::core::ColorTriggerMode::MatchColor);
    }
    if (c.actionKind > static_cast<uint8_t>(mask::core::ColorTriggerActionKind::RunComplexSeq)) {
        c.actionKind = static_cast<uint8_t>(mask::core::ColorTriggerActionKind::ClickKey);
    }
    if (c.sampleRadius > 32U) {
        c.sampleRadius = 32U;
    }
    if (c.holdMs > 60000U) {
        c.holdMs = 60000U;
    }
    if (c.cooldownMs > 60000U) {
        c.cooldownMs = 60000U;
    }
    if (c.reserved[0] > static_cast<uint8_t>(mask::core::ColorTriggerMatchRule::ZoneAverage)) {
        mask::core::SetTriggerMatchRule(c, mask::core::ColorTriggerMatchRule::AnyPixel);
    }
    c.name[std::size(c.name) - 1U] = L'\0';
}

bool ReadProfileFile(
    const wchar_t* path,
    std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>& out,
    uint32_t* outFileVersion
) noexcept {
    if (outFileVersion != nullptr) {
        *outFileVersion = 0U;
    }
    if (path == nullptr || path[0] == L'\0') {
        return false;
    }

    HANDLE hFile = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart < static_cast<LONGLONG>(kHeaderBytes) ||
        fileSize.QuadPart > static_cast<LONGLONG>(kHeaderBytes + kPayloadBytes * 2U)) {
        CloseHandle(hFile);
        return false;
    }

    std::vector<uint8_t> buf(static_cast<size_t>(fileSize.QuadPart));
    DWORD readBytes = 0U;
    const bool readOk = ReadFile(hFile, buf.data(), static_cast<DWORD>(buf.size()), &readBytes, nullptr) &&
                        readBytes == buf.size();
    CloseHandle(hFile);
    if (!readOk) {
        return false;
    }

    uint32_t hdr[2]{};
    std::memcpy(hdr, buf.data(), kHeaderBytes);
    if (hdr[0] != kMagic || hdr[1] < kVersionV1 || hdr[1] > kVersion) {
        return false;
    }
    if (outFileVersion != nullptr) {
        *outFileVersion = hdr[1];
    }

    if (hdr[1] == kVersionV1) {
        const size_t legacyV1Payload = sizeof(MacroConfigLegacyV1) * mask::core::kMaxMacroSlots;
        if (buf.size() < kHeaderBytes + legacyV1Payload) {
            return false;
        }
        std::array<MacroConfigLegacyV1, mask::core::kMaxMacroSlots> v1{};
        std::memcpy(v1.data(), buf.data() + kHeaderBytes, legacyV1Payload);
        for (int i = 0; i < static_cast<int>(mask::core::kMaxMacroSlots); ++i) {
            mask::core::MacroConfig& dst = out[static_cast<size_t>(i)];
            dst = mask::core::MacroConfig{};
            dst.slotIndex          = v1[static_cast<size_t>(i)].slotIndex;
            dst.enabled            = v1[static_cast<size_t>(i)].enabled;
            dst.mode               = v1[static_cast<size_t>(i)].mode;
            dst.triggerVk          = v1[static_cast<size_t>(i)].triggerVk;
            dst.outputVk           = v1[static_cast<size_t>(i)].outputVk;
            dst.repeatCount        = v1[static_cast<size_t>(i)].repeatCount;
            dst.dwellDurationNs    = static_cast<uint64_t>(v1[static_cast<size_t>(i)].downMs) * 1'000'000ULL;
            dst.recoveryDurationNs = static_cast<uint64_t>(v1[static_cast<size_t>(i)].upMs) * 1'000'000ULL;
            wcsncpy_s(dst.name, v1[static_cast<size_t>(i)].name, _TRUNCATE);
            Sanitize(dst, i);
        }
        return true;
    }

    if (buf.size() < kHeaderBytes + kPayloadBytes) {
        return false;
    }
    std::memcpy(out.data(), buf.data() + kHeaderBytes, kPayloadBytes);
    for (int i = 0; i < static_cast<int>(mask::core::kMaxMacroSlots); ++i) {
        Sanitize(out[static_cast<size_t>(i)], i);
    }
    return true;
}

bool RunProfileMigrationSelfTest() noexcept {
    wchar_t tempDir[MAX_PATH]{};
    if (GetTempPathW(MAX_PATH, tempDir) == 0U) {
        return false;
    }
    wchar_t path[MAX_PATH + 64]{};
    swprintf_s(path, L"%lsmask_legacy_prof_test_%lu.bin",
               tempDir, static_cast<unsigned long>(GetCurrentProcessId()));
    const std::wstring tmpPath = std::wstring(path) + L".tmp";
    DeleteFileW(path);
    DeleteFileW(tmpPath.c_str());

    // 1. V1 round-trip + Sanitize check
    {
        std::array<MacroConfigLegacyV1, mask::core::kMaxMacroSlots> v1{};
        v1[0].slotIndex   = 0U;
        v1[0].enabled     = true;
        v1[0].triggerVk   = VK_F6;
        v1[0].outputVk    = VK_LBUTTON;
        v1[0].downMs      = 0U;
        v1[0].upMs        = 2U;
        v1[0].repeatCount = 99999999U; // Clamps to kMaxLegacyRepeatCount
        wcscpy_s(v1[0].name, L"Legacy V1");

        const size_t total = kHeaderBytes + sizeof(v1);
        std::vector<uint8_t> img(total);
        const uint32_t hdr[2]{kMagic, kVersionV1};
        std::memcpy(img.data(), hdr, kHeaderBytes);
        std::memcpy(img.data() + kHeaderBytes, v1.data(), sizeof(v1));
        if (!WriteFileAtomic(path, img.data(), img.size())) {
            DeleteFileW(path);
            return false;
        }

        auto loaded = std::make_unique<std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>>();
        uint32_t ver = 0U;
        if (!ReadProfileFile(path, *loaded, &ver) ||
            ver != kVersionV1 ||
            !(*loaded)[0].enabled ||
            (*loaded)[0].triggerVk != VK_F6 ||
            (*loaded)[0].dwellDurationNs != 0ULL ||
            (*loaded)[0].recoveryDurationNs != 2'000'000ULL ||
            (*loaded)[0].repeatCount != kMaxLegacyRepeatCount) {
            DeleteFileW(path);
            return false;
        }
    }

    // 2. V3 round-trip preserving sub-ms nanosecond timing
    {
        auto slots = std::make_unique<std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>>();
        (*slots)[0].slotIndex          = 0U;
        (*slots)[0].enabled            = true;
        (*slots)[0].triggerVk          = VK_XBUTTON1;
        (*slots)[0].outputVk           = VK_LBUTTON;
        (*slots)[0].dwellDurationNs    = 0ULL;
        (*slots)[0].recoveryDurationNs = 25'000ULL; // 25 us (0.025 ms)
        wcscpy_s((*slots)[0].name, L"Rapid V3");

        const size_t total = kHeaderBytes + kPayloadBytes;
        std::vector<uint8_t> img(total);
        const uint32_t hdr[2]{kMagic, kVersion};
        std::memcpy(img.data(), hdr, kHeaderBytes);
        std::memcpy(img.data() + kHeaderBytes, slots->data(), kPayloadBytes);
        if (!WriteFileAtomic(path, img.data(), img.size())) {
            DeleteFileW(path);
            return false;
        }

        auto loaded = std::make_unique<std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>>();
        uint32_t ver = 0U;
        if (!ReadProfileFile(path, *loaded, &ver) ||
            ver != kVersion ||
            (*loaded)[0].recoveryDurationNs != 25'000ULL) {
            DeleteFileW(path);
            return false;
        }
    }

    // 3. Reject bad magic
    {
        const uint8_t bad[16]{0x11, 0x22, 0x33, 0x44, 3, 0, 0, 0};
        if (!WriteFileAtomic(path, bad, sizeof(bad))) {
            DeleteFileW(path);
            return false;
        }
        auto loaded = std::make_unique<std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>>();
        if (ReadProfileFile(path, *loaded, nullptr)) {
            DeleteFileW(path);
            return false;
        }
    }

    // 4. SanitizeTrigger clamp verification
    {
        mask::core::ColorTriggerConfig tc{};
        tc.mode         = 99U;
        tc.sampleRadius = 99U;
        tc.reserved[0]  = 77U;
        SanitizeTrigger(tc, 2);
        if (tc.mode != 0U || tc.sampleRadius != 32U ||
            mask::core::GetTriggerMatchRule(tc) != mask::core::ColorTriggerMatchRule::AnyPixel ||
            tc.slotIndex != 2U) {
            DeleteFileW(path);
            return false;
        }
    }

    DeleteFileW(path);
    DeleteFileW(tmpPath.c_str());
    return true;
}

} // namespace storage

// =====================================================================================
//  Internal Helpers
// =====================================================================================

namespace {

[[nodiscard]] bool FileExistsW(const wchar_t* path) noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return false;
    }
    const DWORD attrs = GetFileAttributesW(path);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0U;
}

[[nodiscard]] bool HasAnyLegacyBins(const wchar_t* dir) noexcept {
    if (dir == nullptr || dir[0] == L'\0') {
        return false;
    }
    static constexpr const wchar_t* kLegacyNames[] = {
        L"profiles.bin", L"profiles.bin.bak", L"profiles_2.bin",
        L"sequences.bin", L"triggers.bin", L"remaps.bin"
    };
    for (const wchar_t* name : kLegacyNames) {
        wchar_t full[MAX_PATH]{};
        swprintf_s(full, L"%ls\\%ls", dir, name);
        if (FileExistsW(full)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::string GenerateUniqueRuleId(const mask::rules::RuleWorkspace& ws, const char* prefix) {
    static std::atomic<uint64_t> seq{1ULL};
    char buf[64]{};
    for (;;) {
        const uint64_t idNum = seq.fetch_add(1ULL, std::memory_order_relaxed);
        snprintf(buf, sizeof(buf), "%s-%llu", prefix ? prefix : "rule", static_cast<unsigned long long>(idNum));
        bool clash = false;
        for (const auto& r : ws.globalBase.rules) {
            if (r.id == buf) { clash = true; break; }
        }
        if (!clash) {
            for (const auto& p : ws.profiles) {
                for (const auto& r : p.rules) {
                    if (r.id == buf) { clash = true; break; }
                }
                if (clash) break;
            }
        }
        if (!clash) {
            return std::string(buf);
        }
    }
}

[[nodiscard]] std::string GenerateUniqueProfileId(const mask::rules::RuleWorkspace& ws) {
    static std::atomic<uint64_t> seq{1ULL};
    char buf[64]{};
    for (;;) {
        const uint64_t idNum = seq.fetch_add(1ULL, std::memory_order_relaxed);
        snprintf(buf, sizeof(buf), "prof-%llu", static_cast<unsigned long long>(idNum));
        bool clash = false;
        for (const auto& p : ws.profiles) {
            if (p.profileId == buf) { clash = true; break; }
        }
        if (!clash) {
            return std::string(buf);
        }
    }
}

void MarkRuleCommandsUntrusted(mask::rules::RuleChain& rule, bool& outFound) noexcept {
    for (auto& act : rule.actions) {
        if (act.kind == mask::rules::ActionNodeKind::LaunchProgram ||
            act.kind == mask::rules::ActionNodeKind::RunCommand) {
            if (!act.command.commandText.empty()) {
                act.command.untrustedImport = true;
                outFound = true;
            }
        }
    }
}

void EnsureRuleIdAndTrigger(mask::rules::RuleChain& rule) noexcept {
    if (rule.trigger.vkCode == 0U && !rule.trigger.codeStr.empty()) {
        rule.trigger.vkCode = mask::rules::CodeStringToVk(rule.trigger.codeStr);
    }
    if (rule.trigger.codeStr.empty() && rule.trigger.vkCode != 0U) {
        rule.trigger.codeStr = mask::rules::VkToCodeString(rule.trigger.vkCode);
    }
}

void CopyWcSafe(wchar_t* dst, size_t cap, const wchar_t* src) noexcept {
    if (dst == nullptr || cap == 0U) {
        return;
    }
    if (src == nullptr) {
        dst[0] = L'\0';
        return;
    }
    wcsncpy_s(dst, cap, src, _TRUNCATE);
}

struct EnumMonCtx {
    std::array<mask::remap::MonitorRectInfo, 8>* out{nullptr};
    int count{0};
};

BOOL CALLBACK FallbackMonitorEnumProc(HMONITOR hMon, HDC, LPRECT lprc, LPARAM lParam) noexcept {
    auto* ctx = reinterpret_cast<EnumMonCtx*>(lParam);
    if (ctx == nullptr || ctx->out == nullptr || ctx->count >= 8) {
        return FALSE;
    }
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    mask::remap::MonitorRectInfo info{};
    info.dpi = 96U;
    if (GetMonitorInfoW(hMon, &mi)) {
        info.left      = mi.rcMonitor.left;
        info.top       = mi.rcMonitor.top;
        info.right     = mi.rcMonitor.right;
        info.bottom    = mi.rcMonitor.bottom;
        info.isPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0U;
        wcsncpy_s(info.name, mi.szDevice, _TRUNCATE);
    } else if (lprc != nullptr) {
        info.left      = lprc->left;
        info.top       = lprc->top;
        info.right     = lprc->right;
        info.bottom    = lprc->bottom;
        info.isPrimary = (ctx->count == 0);
        swprintf_s(info.name, L"Monitor %d", ctx->count + 1);
    }
    (*ctx->out)[static_cast<size_t>(ctx->count)] = info;
    ++ctx->count;
    return TRUE;
}

void SetVkBit(std::array<uint64_t, 4>& bits, uint16_t vk) noexcept {
    if (vk == 0U || vk >= 256U) return;
    bits[vk >> 6U] |= (1ULL << (vk & 63U));
}

} // namespace

// =====================================================================================
//  AppModel Construction & Inventory / Inspector
// =====================================================================================

AppModel::AppModel(
    mask::core::EngineSharedState& sharedState,
    mask::runtime::CompiledSnapshotHolder* snapshotHolder
) noexcept
    : sharedState_(sharedState)
    , snapshotHolder_(snapshotHolder) {
    ResolveProfilePaths();
    InitializeDefaults();
}

void AppModel::RefreshDevicesAndMonitors(const mask::remap::RemapEngine* remap) noexcept {
    physicalDeviceCount = mask::input::CopyPhysicalDeviceInventory(physicalDevices);

    if (remap != nullptr) {
        monitorCount = remap->GetMonitors(monitors);
    } else {
        monitorCount = 0;
    }

    if (monitorCount <= 0) {
        EnumMonCtx ctx{&monitors, 0};
        EnumDisplayMonitors(nullptr, nullptr, FallbackMonitorEnumProc, reinterpret_cast<LPARAM>(&ctx));
        monitorCount = ctx.count;
    }
}

void AppModel::RefreshRunningApps(HWND ownHwnd) noexcept {
    runningApps.clear();
    (void)mask::switcher::AppSwitcher::EnumerateRunningApps(runningApps, ownHwnd);
}

void AppModel::DrainInspectorEvents() noexcept {
    const uint64_t writeSeq = sharedState_.inspectorRing.WriteSeq();
    if (inspectorPaused) {
        inspectorCursor = writeSeq;
        return;
    }
    if (writeSeq <= inspectorCursor) {
        return;
    }

    std::array<mask::core::InspectorEvent, 64> tmp{};
    const size_t drained = sharedState_.inspectorRing.DrainSince(inspectorCursor, tmp.data(), tmp.size());
    for (size_t i = 0U; i < drained; ++i) {
        inspectorHistory.push_back(tmp[i]);
    }

    constexpr size_t kMaxHistory = 512U;
    if (inspectorHistory.size() > kMaxHistory) {
        const size_t excess = inspectorHistory.size() - kMaxHistory;
        inspectorHistory.erase(inspectorHistory.begin(), inspectorHistory.begin() + static_cast<ptrdiff_t>(excess));
        if (inspectorSelectedRow >= 0) {
            inspectorSelectedRow = (std::max)(-1, inspectorSelectedRow - static_cast<int32_t>(excess));
        }
    }
}

void AppModel::ClearInspectorHistory() noexcept {
    inspectorHistory.clear();
    inspectorSelectedRow = -1;
    inspectorScrollY     = 0.0f;
    inspectorCursor      = sharedState_.inspectorRing.WriteSeq();
}

// =====================================================================================
//  Effective Profile & Editable Rule Access
// =====================================================================================

mask::rules::RuleProfile& AppModel::EditableTargetProfile() noexcept {
    if (editingGlobalBase || workspace.profiles.empty()) {
        return workspace.globalBase;
    }
    const size_t idx = (std::min)(workspace.activeProfileIdx, workspace.profiles.size() - 1U);
    return workspace.profiles[idx];
}

const mask::rules::RuleProfile& AppModel::EditableTargetProfile() const noexcept {
    if (editingGlobalBase || workspace.profiles.empty()) {
        return workspace.globalBase;
    }
    const size_t idx = (std::min)(workspace.activeProfileIdx, workspace.profiles.size() - 1U);
    return workspace.profiles[idx];
}

mask::rules::RuleChain* AppModel::MutableRule(int32_t effectiveRuleIdx) noexcept {
    if (effectiveRuleIdx < 0 ||
        static_cast<size_t>(effectiveRuleIdx) >= effectiveProfile.rules.size()) {
        return nullptr;
    }

    const std::string& targetId = effectiveProfile.rules[static_cast<size_t>(effectiveRuleIdx)].id;
    if (editingGlobalBase) {
        for (auto& r : workspace.globalBase.rules) {
            if (r.id == targetId) {
                return &r;
            }
        }
        if (static_cast<size_t>(effectiveRuleIdx) < workspace.globalBase.rules.size()) {
            return &workspace.globalBase.rules[static_cast<size_t>(effectiveRuleIdx)];
        }
        return nullptr;
    }

    if (!workspace.profiles.empty()) {
        const size_t profIdx = (std::min)(workspace.activeProfileIdx, workspace.profiles.size() - 1U);
        auto& prof = workspace.profiles[profIdx];
        for (auto& r : prof.rules) {
            if (r.id == targetId) {
                return &r;
            }
        }
    }

    for (auto& r : workspace.globalBase.rules) {
        if (r.id == targetId) {
            return &r;
        }
    }
    return nullptr;
}

const mask::rules::RuleChain* AppModel::GetRule(int32_t effectiveRuleIdx) const noexcept {
    if (effectiveRuleIdx < 0 ||
        static_cast<size_t>(effectiveRuleIdx) >= effectiveProfile.rules.size()) {
        return nullptr;
    }
    return &effectiveProfile.rules[static_cast<size_t>(effectiveRuleIdx)];
}

void AppModel::RefreshEffectiveProfile() noexcept {
    if (workspace.profiles.empty()) {
        mask::rules::RuleProfile def{};
        def.profileId = "prof-default";
        def.name      = "Default";
        def.inheritsGlobal = true;
        workspace.profiles.push_back(std::move(def));
        workspace.activeProfileIdx = 0U;
    }
    if (workspace.activeProfileIdx >= workspace.profiles.size()) {
        workspace.activeProfileIdx = 0U;
    }

    if (editingGlobalBase) {
        effectiveProfile = workspace.globalBase;
    } else {
        effectiveProfile = workspace.ResolveEffectiveProfile(workspace.activeProfileIdx);
    }

    if (effectiveProfile.layers.empty()) {
        mask::rules::LayerDef base{};
        base.id       = 0U;
        base.name     = "Base Layer";
        base.colorRgb = 0xA855F7U;
        effectiveProfile.layers.push_back(base);
    }

    actionRailScrollX.resize(effectiveProfile.rules.size(), 0.0f);
    EnsureValidSelection();
}

// =====================================================================================
//  Workspace Defaults & Mutations
// =====================================================================================

void AppModel::InitializeDefaults() noexcept {
    settings = mask::settings::AppSettings{};
    mask::settings::SanitizeSettings(settings);

    workspace = mask::rules::RuleWorkspace{};
    editingGlobalBase = false;

    // Global Base profile (shared layers + CapsLock navigation layer)
    workspace.globalBase.profileId      = "global-base";
    workspace.globalBase.name           = "Global Base";
    workspace.globalBase.inheritsGlobal = false;
    {
        mask::rules::LayerDef l0{};
        l0.id       = 0U;
        l0.name     = "Base Layer";
        l0.colorRgb = 0xA855F7U;

        mask::rules::LayerDef l1{};
        l1.id       = 1U;
        l1.name     = "Precision";
        l1.colorRgb = 0x38BDF8U;

        mask::rules::LayerDef l2{};
        l2.id       = 2U;
        l2.name     = "Navigation";
        l2.colorRgb = 0xF59E0BU;

        workspace.globalBase.layers = {l0, l1, l2};

        auto navRule = mask::rules::CreateRuleFromTemplate(mask::rules::TemplateKind::SimpleRemap);
        navRule.id              = "global-capslock-nav";
        navRule.name            = "CapsLock -> Navigation Layer";
        navRule.enabled         = false;
        navRule.expanded        = false;
        navRule.category        = mask::rules::CategoryHint::Auto;
        navRule.trigger.vkCode  = VK_CAPITAL;
        navRule.trigger.codeStr = "VK_CAPITAL";
        navRule.trigger.mode    = mask::rules::TriggerMode::Hold;
        navRule.actions.clear();
        mask::rules::ActionNode la{};
        la.kind = mask::rules::ActionNodeKind::LayerAction;
        la.layerAction.targetLayer = 2U;
        la.layerAction.mode        = mask::rules::LayerActionMode::Momentary;
        navRule.actions.push_back(la);
        workspace.globalBase.rules.push_back(std::move(navRule));
    }

    // Active Default Profile with crisp starter rules
    mask::rules::RuleProfile def{};
    def.profileId      = "prof-default";
    def.name           = "FPS & Desktop";
    def.inheritsGlobal = true;
    def.autoSwitch     = mask::rules::AutoSwitchConfig{};

    {
        auto r1 = mask::rules::CreateRuleFromTemplate(mask::rules::TemplateKind::RapidFireRepeat);
        r1.id                              = "starter-rapid-left-click";
        r1.name                            = "Rapid Left Click";
        r1.enabled                         = true;
        r1.pinned                          = true;
        r1.expanded                        = true;
        r1.category                        = mask::rules::CategoryHint::Macro;
        r1.trigger.type                    = mask::rules::TriggerType::MouseButton;
        r1.trigger.vkCode                  = VK_XBUTTON1;
        r1.trigger.codeStr                 = "M4";
        r1.trigger.mode                    = mask::rules::TriggerMode::Hold;
        r1.settings.suppressTrigger        = false;
        r1.settings.releaseToAbort         = true;
        if (!r1.actions.empty() && r1.actions[0].kind == mask::rules::ActionNodeKind::RepeatOutput) {
            r1.actions[0].repeatOutput.vkCode     = VK_LBUTTON;
            r1.actions[0].repeatOutput.codeStr    = "LMB";
            r1.actions[0].repeatOutput.timingMode = mask::rules::RepeatTimingMode::CpsDuty;
            r1.actions[0].repeatOutput.cps        = 20.0;
            r1.actions[0].repeatOutput.dutyPct    = 50.0;
            r1.actions[0].repeatOutput.SyncDownUpFromCpsDuty();
        }
        def.rules.push_back(std::move(r1));
    }

    {
        auto r2 = mask::rules::CreateRuleFromTemplate(mask::rules::TemplateKind::MultiStepSequence);
        r2.id                              = "starter-double-interact";
        r2.name                            = "Quick Interact Burst";
        r2.enabled                         = false;
        r2.expanded                        = false;
        r2.category                        = mask::rules::CategoryHint::Sequence;
        r2.trigger.type                    = mask::rules::TriggerType::Key;
        r2.trigger.vkCode                  = VK_F6;
        r2.trigger.codeStr                 = "F6";
        r2.trigger.mode                    = mask::rules::TriggerMode::Tap;
        def.rules.push_back(std::move(r2));
    }

    {
        auto r3 = mask::rules::CreateRuleFromTemplate(mask::rules::TemplateKind::SimpleRemap);
        r3.id                              = "starter-m5-reload";
        r3.name                            = "Side Button -> Reload";
        r3.enabled                         = false;
        r3.expanded                        = false;
        r3.category                        = mask::rules::CategoryHint::Remap;
        r3.trigger.type                    = mask::rules::TriggerType::MouseButton;
        r3.trigger.vkCode                  = VK_XBUTTON2;
        r3.trigger.codeStr                 = "M5";
        r3.trigger.mode                    = mask::rules::TriggerMode::Hold;
        if (!r3.actions.empty() && r3.actions[0].kind == mask::rules::ActionNodeKind::KeyAction) {
            r3.actions[0].keyAction.vkCode  = 'R';
            r3.actions[0].keyAction.codeStr = "R";
            r3.actions[0].keyAction.mode    = mask::rules::KeyActionMode::HoldWhileHeld;
        }
        def.rules.push_back(std::move(r3));
    }

    workspace.profiles.push_back(std::move(def));
    workspace.activeProfileIdx = 0U;

    mask::rules::SanitizeRuleWorkspace(workspace);
    RefreshEffectiveProfile();
    selectedRuleIdx = effectiveProfile.rules.empty() ? -1 : 0;
    selectedNodeIdx = -1;
}

void AppModel::EnsureValidSelection() noexcept {
    if (effectiveProfile.rules.empty()) {
        selectedRuleIdx = -1;
        selectedNodeIdx = -1;
        return;
    }
    if (selectedRuleIdx < 0) {
        selectedRuleIdx = 0;
    } else if (static_cast<size_t>(selectedRuleIdx) >= effectiveProfile.rules.size()) {
        selectedRuleIdx = static_cast<int32_t>(effectiveProfile.rules.size() - 1U);
    }

    const auto& rule = effectiveProfile.rules[static_cast<size_t>(selectedRuleIdx)];
    if (selectedNodeIdx >= static_cast<int32_t>(rule.actions.size())) {
        selectedNodeIdx = rule.actions.empty() ? -1 : static_cast<int32_t>(rule.actions.size() - 1U);
    }
}

int32_t AppModel::ApplyTemplate(mask::rules::TemplateKind kind) noexcept {
    return AddRuleFromTemplate(kind);
}

int32_t AppModel::AddRuleFromTemplate(mask::rules::TemplateKind kind) noexcept {
    mask::rules::RuleChain rule = mask::rules::CreateRuleFromTemplate(kind);
    rule.id = GenerateUniqueRuleId(workspace, "rule");
    rule.enabled  = true;
    rule.expanded = true;
    return AddRule(std::move(rule));
}

int32_t AppModel::AddRule(mask::rules::RuleChain rule) noexcept {
    if (rule.id.empty()) {
        rule.id = GenerateUniqueRuleId(workspace, "rule");
    }
    EnsureRuleIdAndTrigger(rule);

    auto& target = EditableTargetProfile();
    for (const auto& existing : target.rules) {
        if (existing.id == rule.id) {
            rule.id = GenerateUniqueRuleId(workspace, "rule");
            break;
        }
    }

    target.rules.push_back(std::move(rule));
    const std::string addedId = target.rules.back().id;

    RefreshEffectiveProfile();
    int32_t effIdx = static_cast<int32_t>(effectiveProfile.rules.size()) - 1;
    for (size_t i = 0U; i < effectiveProfile.rules.size(); ++i) {
        if (effectiveProfile.rules[i].id == addedId) {
            effIdx = static_cast<int32_t>(i);
            break;
        }
    }
    selectedRuleIdx = effIdx;
    selectedNodeIdx = -1;
    MarkDirty();
    SyncAndCompileToEngine();
    return effIdx;
}

bool AppModel::ReorderRule(int32_t fromEffectiveIdx, int32_t toEffectiveIdx) noexcept {
    if (fromEffectiveIdx < 0 || toEffectiveIdx < 0 ||
        fromEffectiveIdx == toEffectiveIdx ||
        static_cast<size_t>(fromEffectiveIdx) >= effectiveProfile.rules.size() ||
        static_cast<size_t>(toEffectiveIdx) >= effectiveProfile.rules.size()) {
        return false;
    }

    const std::string fromId = effectiveProfile.rules[static_cast<size_t>(fromEffectiveIdx)].id;
    const std::string toId   = effectiveProfile.rules[static_cast<size_t>(toEffectiveIdx)].id;

    auto reorderVec = [&](std::vector<mask::rules::RuleChain>& vec) -> bool {
        ptrdiff_t fi = -1;
        ptrdiff_t ti = -1;
        for (size_t i = 0U; i < vec.size(); ++i) {
            if (vec[i].id == fromId) fi = static_cast<ptrdiff_t>(i);
            if (vec[i].id == toId)   ti = static_cast<ptrdiff_t>(i);
        }
        if (fi < 0 || ti < 0 || fi == ti) {
            return false;
        }
        mask::rules::RuleChain moved = std::move(vec[static_cast<size_t>(fi)]);
        vec.erase(vec.begin() + fi);
        vec.insert(vec.begin() + ti, std::move(moved));
        return true;
    };

    bool movedOk = false;
    if (editingGlobalBase) {
        movedOk = reorderVec(workspace.globalBase.rules);
    } else {
        auto& prof = EditableTargetProfile();
        movedOk = reorderVec(prof.rules);
        if (!movedOk) {
            movedOk = reorderVec(workspace.globalBase.rules);
        }
    }

    if (!movedOk) {
        return false;
    }

    RefreshEffectiveProfile();
    for (size_t i = 0U; i < effectiveProfile.rules.size(); ++i) {
        if (effectiveProfile.rules[i].id == fromId) {
            selectedRuleIdx = static_cast<int32_t>(i);
            break;
        }
    }
    MarkDirty();
    SyncAndCompileToEngine();
    return true;
}

int32_t AppModel::DuplicateRule(int32_t effectiveRuleIdx) noexcept {
    const auto* src = GetRule(effectiveRuleIdx);
    if (src == nullptr) {
        return -1;
    }
    mask::rules::RuleChain copy = *src;
    copy.id = GenerateUniqueRuleId(workspace, "rule");
    if (copy.name.size() < 56U) {
        copy.name += " (Copy)";
    }
    copy.expanded = true;

    auto& target = EditableTargetProfile();
    size_t insertPos = target.rules.size();
    for (size_t i = 0U; i < target.rules.size(); ++i) {
        if (target.rules[i].id == src->id) {
            insertPos = i + 1U;
            break;
        }
    }
    const std::string newId = copy.id;
    target.rules.insert(target.rules.begin() + static_cast<ptrdiff_t>(insertPos), std::move(copy));

    RefreshEffectiveProfile();
    int32_t newEffIdx = effectiveRuleIdx;
    for (size_t i = 0U; i < effectiveProfile.rules.size(); ++i) {
        if (effectiveProfile.rules[i].id == newId) {
            newEffIdx = static_cast<int32_t>(i);
            break;
        }
    }
    selectedRuleIdx = newEffIdx;
    selectedNodeIdx = -1;
    MarkDirty();
    SyncAndCompileToEngine();
    return newEffIdx;
}

bool AppModel::DeleteRule(int32_t effectiveRuleIdx) noexcept {
    if (effectiveRuleIdx < 0 ||
        static_cast<size_t>(effectiveRuleIdx) >= effectiveProfile.rules.size()) {
        return false;
    }
    const std::string targetId = effectiveProfile.rules[static_cast<size_t>(effectiveRuleIdx)].id;

    auto eraseFrom = [&](std::vector<mask::rules::RuleChain>& vec, bool isGlobal) -> bool {
        for (size_t i = 0U; i < vec.size(); ++i) {
            if (vec[i].id == targetId) {
                hasUndo           = true;
                undoRule          = vec[i];
                undoRuleIndex     = i;
                undoWasGlobalBase = isGlobal;
                vec.erase(vec.begin() + static_cast<ptrdiff_t>(i));
                return true;
            }
        }
        return false;
    };

    bool removed = false;
    if (editingGlobalBase) {
        removed = eraseFrom(workspace.globalBase.rules, true);
    } else {
        auto& active = EditableTargetProfile();
        removed = eraseFrom(active.rules, false);
        if (!removed) {
            removed = eraseFrom(workspace.globalBase.rules, true);
        }
    }

    if (!removed) {
        return false;
    }

    RefreshEffectiveProfile();
    EnsureValidSelection();
    MarkDirty();
    SyncAndCompileToEngine();
    return true;
}

bool AppModel::RestoreLastDeletedRule() noexcept {
    if (!hasUndo) {
        return false;
    }
    auto& targetVec = undoWasGlobalBase
        ? workspace.globalBase.rules
        : EditableTargetProfile().rules;
    const size_t pos = (std::min)(undoRuleIndex, targetVec.size());
    const std::string restoredId = undoRule.id;
    targetVec.insert(targetVec.begin() + static_cast<ptrdiff_t>(pos), std::move(undoRule));
    hasUndo = false;

    RefreshEffectiveProfile();
    for (size_t i = 0U; i < effectiveProfile.rules.size(); ++i) {
        if (effectiveProfile.rules[i].id == restoredId) {
            selectedRuleIdx = static_cast<int32_t>(i);
            break;
        }
    }
    selectedNodeIdx = -1;
    MarkDirty();
    SyncAndCompileToEngine();
    return true;
}

bool AppModel::ToggleRuleEnabled(int32_t effectiveRuleIdx) noexcept {
    auto* r = MutableRule(effectiveRuleIdx);
    if (r == nullptr) {
        return false;
    }
    r->enabled = !r->enabled;
    RefreshEffectiveProfile();
    MarkDirty();
    SyncAndCompileToEngine();
    return true;
}

bool AppModel::RenameRule(int32_t effectiveRuleIdx, std::string_view utf8Name) noexcept {
    auto* r = MutableRule(effectiveRuleIdx);
    if (r == nullptr) {
        return false;
    }
    std::string trimmed(utf8Name);
    while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && (trimmed.back()  == ' ' || trimmed.back()  == '\t')) trimmed.pop_back();
    if (trimmed.empty()) {
        return false;
    }
    if (trimmed.size() > 64U) {
        trimmed.resize(64U);
    }
    r->name = std::move(trimmed);
    RefreshEffectiveProfile();
    MarkDirty();
    SyncAndCompileToEngine();
    return true;
}

bool AppModel::MoveRuleToProfile(int32_t effectiveRuleIdx, size_t targetProfileIdx) noexcept {
    if (effectiveRuleIdx < 0 ||
        static_cast<size_t>(effectiveRuleIdx) >= effectiveProfile.rules.size()) {
        return false;
    }
    const bool toGlobalBase = (targetProfileIdx == SIZE_MAX);
    if (!toGlobalBase && targetProfileIdx >= workspace.profiles.size()) {
        return false;
    }

    const std::string targetId = effectiveProfile.rules[static_cast<size_t>(effectiveRuleIdx)].id;
    mask::rules::RuleProfile& destProf = toGlobalBase
        ? workspace.globalBase
        : workspace.profiles[targetProfileIdx];

    mask::rules::RuleChain extracted{};
    bool foundSrc = false;

    auto extractFrom = [&](std::vector<mask::rules::RuleChain>& vec) -> bool {
        for (size_t i = 0U; i < vec.size(); ++i) {
            if (vec[i].id == targetId) {
                extracted = std::move(vec[i]);
                vec.erase(vec.begin() + static_cast<ptrdiff_t>(i));
                return true;
            }
        }
        return false;
    };

    if (!editingGlobalBase && !workspace.profiles.empty()) {
        const size_t activeIdx = (std::min)(workspace.activeProfileIdx, workspace.profiles.size() - 1U);
        if (!toGlobalBase && activeIdx == targetProfileIdx) {
            return false;
        }
        foundSrc = extractFrom(workspace.profiles[activeIdx].rules);
    }
    if (!foundSrc) {
        if (toGlobalBase) {
            return false;
        }
        foundSrc = extractFrom(workspace.globalBase.rules);
    }
    if (!foundSrc) {
        return false;
    }

    for (size_t i = 0U; i < destProf.rules.size(); ++i) {
        if (destProf.rules[i].id == extracted.id) {
            destProf.rules[i] = std::move(extracted);
            foundSrc = false;
            break;
        }
    }
    if (foundSrc) {
        destProf.rules.push_back(std::move(extracted));
    }

    RefreshEffectiveProfile();
    MarkDirty();
    SyncAndCompileToEngine();
    return true;
}

bool AppModel::SetActiveProfile(size_t profileIdx) noexcept {
    if (workspace.profiles.empty()) {
        return false;
    }
    if (profileIdx == SIZE_MAX) {
        editingGlobalBase = true;
        RefreshEffectiveProfile();
        canvasScrollY = 0.0f;
        SyncAndCompileToEngine();
        return true;
    }
    if (profileIdx >= workspace.profiles.size()) {
        return false;
    }
    editingGlobalBase = false;
    workspace.activeProfileIdx = profileIdx;
    RefreshEffectiveProfile();
    canvasScrollY = 0.0f;
    MarkDirty();
    SyncAndCompileToEngine();
    return true;
}

size_t AppModel::CreateNewProfile(
    std::string_view name,
    std::string_view matchExe,
    bool autoSwitch
) noexcept {
    mask::rules::RuleProfile prof{};
    prof.profileId           = GenerateUniqueProfileId(workspace);
    prof.name                = name.empty() ? "New Profile" : std::string(name);
    prof.inheritsGlobal      = true;
    prof.autoSwitch.enabled  = autoSwitch;
    prof.autoSwitch.matchExe = std::string(matchExe);

    workspace.profiles.push_back(std::move(prof));
    editingGlobalBase = false;
    workspace.activeProfileIdx = workspace.profiles.size() - 1U;
    RefreshEffectiveProfile();
    MarkDirty();
    SyncAndCompileToEngine();
    return workspace.activeProfileIdx;
}

size_t AppModel::DuplicateProfile(size_t profileIdx) noexcept {
    if (profileIdx >= workspace.profiles.size()) {
        return workspace.activeProfileIdx;
    }
    mask::rules::RuleProfile copy = workspace.profiles[profileIdx];
    copy.profileId = GenerateUniqueProfileId(workspace);
    if (copy.name.size() < 48U) {
        copy.name += " (Copy)";
    }
    for (auto& r : copy.rules) {
        r.id = GenerateUniqueRuleId(workspace, "rule");
    }

    workspace.profiles.push_back(std::move(copy));
    editingGlobalBase = false;
    workspace.activeProfileIdx = workspace.profiles.size() - 1U;
    RefreshEffectiveProfile();
    MarkDirty();
    SyncAndCompileToEngine();
    return workspace.activeProfileIdx;
}

bool AppModel::DeleteProfile(size_t profileIdx) noexcept {
    if (workspace.profiles.size() <= 1U || profileIdx >= workspace.profiles.size()) {
        return false;
    }
    workspace.profiles.erase(workspace.profiles.begin() + static_cast<ptrdiff_t>(profileIdx));
    if (workspace.activeProfileIdx >= workspace.profiles.size()) {
        workspace.activeProfileIdx = workspace.profiles.size() - 1U;
    }
    editingGlobalBase = false;
    RefreshEffectiveProfile();
    MarkDirty();
    SyncAndCompileToEngine();
    return true;
}

// =====================================================================================
//  Compile & Engine Sync
// =====================================================================================

void AppModel::PublishWatchedKeys() noexcept {
    std::array<uint64_t, 4> bits{};

    if (snapshotHolder_ != nullptr) {
        if (auto snap = snapshotHolder_->AcquireSnapshot()) {
            bits = snap->watchedVkMask;
        }
    }

    for (const auto& rule : effectiveProfile.rules) {
        if (!rule.enabled) {
            continue;
        }
        if (rule.trigger.vkCode != 0U) {
            SetVkBit(bits, rule.trigger.vkCode);
        } else if (!rule.trigger.codeStr.empty()) {
            SetVkBit(bits, mask::rules::CodeStringToVk(rule.trigger.codeStr));
        }
        for (const auto& sc : rule.trigger.secondaryCodes) {
            const uint16_t vk = (sc.vkCode != 0U) ? sc.vkCode : mask::rules::CodeStringToVk(sc.codeStr);
            SetVkBit(bits, vk);
        }
        for (const auto& cond : rule.conditions.nodes) {
            if (cond.kind == mask::rules::ConditionKind::StateCheck &&
                cond.stateCheck.vkCode != 0U) {
                SetVkBit(bits, cond.stateCheck.vkCode);
            }
        }
    }

    // Always watch global safety & panic hotkeys
    SetVkBit(bits, settings.pauseHotkeyVk);
    SetVkBit(bits, settings.stopAllHotkeyVk);
    SetVkBit(bits, VK_LCONTROL);
    SetVkBit(bits, VK_RCONTROL);
    SetVkBit(bits, VK_ESCAPE);

    for (size_t w = 0U; w < 4U; ++w) {
        sharedState_.watchedVkBits[w].store(bits[w], std::memory_order_release);
    }
}

void AppModel::MarkDirty() noexcept {
    saveState      = SaveState::Pending;
    lastChangeTick = GetTickCount64();
}

void AppModel::SyncAndCompileToEngine() noexcept {
    RefreshEffectiveProfile();

    mask::rules::RuleWorkspace compileWs = workspace;
    if (editingGlobalBase) {
        compileWs.profiles.clear();
        compileWs.profiles.push_back(workspace.globalBase);
        compileWs.activeProfileIdx = 0U;
    }

    const uint64_t gen = nextSnapshotGen++;
    auto snap = mask::runtime::RuleCompiler::CompileWorkspace(compileWs, gen);
    if (snapshotHolder_ != nullptr && snap != nullptr) {
        snapshotHolder_->PublishSnapshot(snap, &sharedState_);
    }

    PublishWatchedKeys();
}

void AppModel::ApplySettings() noexcept {
    mask::settings::SanitizeSettings(settings);
    const uint32_t hz = (settings.armedPollHz >= 250U) ? settings.armedPollHz : 1000U;
    sharedState_.armedPollIntervalUs.store(
        static_cast<uint32_t>(std::clamp(1'000'000U / hz, 250U, 16'000U)),
        std::memory_order_release
    );
    sharedState_.spinPolicy.store(settings.spinPolicy, std::memory_order_release);
    sharedState_.registrationMode.store(settings.registrationMode, std::memory_order_release);
    sharedState_.frameSafeHoldMs.store(settings.frameSafeHoldMs, std::memory_order_release);
    sharedState_.frameSafeGapMs.store(settings.frameSafeGapMs, std::memory_order_release);
    sharedState_.globalStopAllVk.store(settings.stopAllHotkeyVk, std::memory_order_release);
    sharedState_.globalPauseVk.store(settings.pauseHotkeyVk, std::memory_order_release);
    sharedState_.panicChordEnabled.store(settings.panicChordEnabled, std::memory_order_release);
    sharedState_.soundFeedbackEnabled.store(settings.soundFeedback, std::memory_order_release);

    CopyWcSafe(mouseProfileId,    std::size(mouseProfileId),    settings.mouseProfileId);
    CopyWcSafe(keyboardProfileId, std::size(keyboardProfileId), settings.keyboardProfileId);
    CopyWcSafe(gamepadProfileId,  std::size(gamepadProfileId),  settings.gamepadProfileId);

    PublishWatchedKeys();
}

// =====================================================================================
//  Toast Helpers
// =====================================================================================

void AppModel::SetToast(const wchar_t* message) noexcept {
    if (message == nullptr || message[0] == L'\0') {
        ClearToast();
        return;
    }
    CopyWcSafe(toast, std::size(toast), message);
    toastTick = GetTickCount64();
}

void AppModel::ClearToast() noexcept {
    toast[0]  = L'\0';
    toastTick = 0;
}

// =====================================================================================
//  Persistence, Migration & JSON Import/Export
// =====================================================================================

namespace {
wchar_t g_dataDirOverride[MAX_PATH]{};
} // namespace

void AppModel::SetDataDirOverride(const wchar_t* dir) noexcept {
    if (dir == nullptr || GetFullPathNameW(dir, MAX_PATH, g_dataDirOverride, nullptr) == 0U) {
        g_dataDirOverride[0] = L'\0';
    }
}

const wchar_t* AppModel::DataDirOverride() noexcept {
    return g_dataDirOverride;
}

void AppModel::ResolveProfilePaths() noexcept {
    if (g_dataDirOverride[0] != L'\0') {
        CopyWcSafe(dataDir, std::size(dataDir), g_dataDirOverride);
        CopyWcSafe(fallbackDir, std::size(fallbackDir), g_dataDirOverride);
        CreateDirectoryW(dataDir, nullptr);
        UpdateWorkspacePaths();
        return;
    }
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    if (wchar_t* slash = wcsrchr(exePath, L'\\')) {
        *slash = L'\0';
    }
    swprintf_s(fallbackDir, L"%ls\\Data", exePath);

    PWSTR localAppData = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &localAppData)) &&
        localAppData != nullptr) {
        swprintf_s(dataDir, L"%ls\\Mask", localAppData);
        CoTaskMemFree(localAppData);
    } else {
        CopyWcSafe(dataDir, std::size(dataDir), fallbackDir);
    }

    CreateDirectoryW(dataDir, nullptr);
    UpdateWorkspacePaths();
}

void AppModel::UpdateWorkspacePaths() noexcept {
    wchar_t portableFlag[MAX_PATH]{};
    swprintf_s(portableFlag, L"%ls\\portable.flag", fallbackDir);
    wchar_t portableWs[MAX_PATH]{};
    swprintf_s(portableWs, L"%ls\\workspace.v3.json", fallbackDir);
    const bool usePortable = FileExistsW(portableFlag) || FileExistsW(portableWs);

    const wchar_t* primaryDir   = (usePortable && fallbackDir[0] != L'\0') ? fallbackDir : dataDir;
    const wchar_t* secondaryDir = (usePortable && dataDir[0] != L'\0')     ? dataDir     : fallbackDir;

    swprintf_s(workspaceJsonPath, L"%ls\\workspace.v3.json", primaryDir);
    swprintf_s(fallbackWorkspaceJsonPath, L"%ls\\workspace.v3.json", secondaryDir);
}

bool AppModel::SaveSettingsOnly() noexcept {
    UpdateWorkspacePaths();
    wchar_t portableFlag[MAX_PATH]{};
    swprintf_s(portableFlag, L"%ls\\portable.flag", fallbackDir);
    const bool usePortable = FileExistsW(portableFlag);
    const wchar_t* targetDir = usePortable ? fallbackDir : dataDir;
    CreateDirectoryW(targetDir, nullptr);

    wchar_t path[MAX_PATH]{};
    swprintf_s(path, L"%ls\\settings.bin", targetDir);
    return mask::settings::SaveSettings(path, settings);
}

bool AppModel::LoadSettingsFromDisk() noexcept {
    UpdateWorkspacePaths();
    wchar_t path1[MAX_PATH]{};
    wchar_t path2[MAX_PATH]{};
    swprintf_s(path1, L"%ls\\settings.bin", dataDir);
    swprintf_s(path2, L"%ls\\settings.bin", fallbackDir);

    mask::settings::AppSettings loaded{};
    if (mask::settings::LoadSettings(path1, loaded) ||
        (wcscmp(path1, path2) != 0 && mask::settings::LoadSettings(path2, loaded))) {
        settings = loaded;
        mask::settings::SanitizeSettings(settings);
        sharedState_.simulateOnly.store(settings.simulateOnlyDefault, std::memory_order_release);
        UpdateWorkspacePaths();
        ApplySettings();
        return true;
    }

    ApplySettings();
    return false;
}

bool AppModel::SaveToDisk() noexcept {
    UpdateWorkspacePaths();
    wchar_t portableFlag[MAX_PATH]{};
    swprintf_s(portableFlag, L"%ls\\portable.flag", fallbackDir);
    const wchar_t* primaryDir = FileExistsW(portableFlag) ? fallbackDir : dataDir;
    CreateDirectoryW(primaryDir, nullptr);

    const bool wsOk = mask::profile_json_v3::SaveWorkspaceToJsonFile(workspaceJsonPath, workspace);
    const bool stOk = SaveSettingsOnly();
    if (!wsOk || !stOk) {
        saveState = SaveState::Failed;
        return false;
    }
    saveState = SaveState::Saved;
    return true;
}

int AppModel::LoadFromDisk() noexcept {
    UpdateWorkspacePaths();

    mask::rules::RuleWorkspace loadedWs{};
    if (mask::profile_json_v3::LoadWorkspaceFromJsonFile(workspaceJsonPath, loadedWs)) {
        workspace = std::move(loadedWs);
        editingGlobalBase = false;
        RefreshEffectiveProfile();
        saveState = SaveState::Saved;
        return 1;
    }

    if (wcscmp(workspaceJsonPath, fallbackWorkspaceJsonPath) != 0 &&
        mask::profile_json_v3::LoadWorkspaceFromJsonFile(fallbackWorkspaceJsonPath, loadedWs)) {
        workspace = std::move(loadedWs);
        editingGlobalBase = false;
        RefreshEffectiveProfile();
        saveState = SaveState::Saved;
        return 2;
    }

    if (MigrateLegacyBinsNow()) {
        return 3;
    }

    InitializeDefaults();
    saveState = SaveState::Saved;
    return 0;
}

bool AppModel::MigrateLegacyBinsNow() noexcept {
    const wchar_t* srcDir = nullptr;
    if (HasAnyLegacyBins(dataDir)) {
        srcDir = dataDir;
    } else if (HasAnyLegacyBins(fallbackDir)) {
        srcDir = fallbackDir;
    }
    if (srcDir == nullptr) {
        return false;
    }

    mask::rules::RuleWorkspace migrated{};
    if (!mask::rules::MigrateLegacyBinsToWorkspace(srcDir, migrated)) {
        return false;
    }

    mask::rules::SanitizeRuleWorkspace(migrated);
    workspace         = std::move(migrated);
    editingGlobalBase = false;
    RefreshEffectiveProfile();
    selectedRuleIdx = effectiveProfile.rules.empty() ? -1 : 0;
    selectedNodeIdx = -1;

    (void)SaveToDisk();
    return true;
}

bool AppModel::ExportActiveProfileToJson(const wchar_t* path) const noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return false;
    }
    const auto& prof = EditableTargetProfile();
    return mask::profile_json_v3::ExportProfileToJsonFile(path, prof);
}

bool AppModel::ImportProfileFromJson(const wchar_t* path, bool& outHasImportedCommands) noexcept {
    outHasImportedCommands = false;
    if (path == nullptr || path[0] == L'\0') {
        return false;
    }

    mask::rules::RuleProfile imported{};
    if (!mask::profile_json_v3::ImportProfileFromJsonFile(path, imported, outHasImportedCommands)) {
        return false;
    }

    imported.profileId = GenerateUniqueProfileId(workspace);
    for (auto& r : imported.rules) {
        r.id = GenerateUniqueRuleId(workspace, "imp");
        EnsureRuleIdAndTrigger(r);
        MarkRuleCommandsUntrusted(r, outHasImportedCommands);
    }

    workspace.profiles.push_back(std::move(imported));
    editingGlobalBase          = false;
    workspace.activeProfileIdx = workspace.profiles.size() - 1U;
    RefreshEffectiveProfile();
    MarkDirty();
    SyncAndCompileToEngine();
    return true;
}

bool AppModel::ExportWorkspaceToJson(const wchar_t* path) const noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return false;
    }
    return mask::profile_json_v3::SaveWorkspaceToJsonFile(path, workspace);
}

bool AppModel::ImportWorkspaceFromJson(const wchar_t* path, bool& outHasImportedCommands) noexcept {
    outHasImportedCommands = false;
    if (path == nullptr || path[0] == L'\0') {
        return false;
    }

    mask::rules::RuleWorkspace imported{};
    if (!mask::profile_json_v3::LoadWorkspaceFromJsonFile(path, imported)) {
        return false;
    }

    for (auto& r : imported.globalBase.rules) {
        EnsureRuleIdAndTrigger(r);
        MarkRuleCommandsUntrusted(r, outHasImportedCommands);
    }
    for (auto& prof : imported.profiles) {
        for (auto& r : prof.rules) {
            EnsureRuleIdAndTrigger(r);
            MarkRuleCommandsUntrusted(r, outHasImportedCommands);
        }
    }

    mask::rules::SanitizeRuleWorkspace(imported);
    workspace         = std::move(imported);
    editingGlobalBase = false;
    RefreshEffectiveProfile();
    MarkDirty();
    SyncAndCompileToEngine();
    return true;
}

} // namespace mask::app
