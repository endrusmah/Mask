#include "persist/app_settings.hpp"

#include "core/delivery_stats.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>

namespace mask::settings {

namespace {

// Exact binary layout shared by settings.bin v1 and v2 prior to v3 extension.
struct AppSettingsLegacyV1V2 {
    uint32_t magic{kSettingsMagic};
    uint32_t version{kSettingsVersionV1};

    bool     startWithWindows{false};
    bool     startMinimized{false};
    bool     minimizeToTray{true};
    bool     alwaysOnTop{false};
    bool     rememberWindowBounds{true};
    bool     confirmDelete{false};
    uint32_t autosaveDelayMs{1200};
    int32_t  windowX{-1};
    int32_t  windowY{-1};
    int32_t  windowW{1160};
    int32_t  windowH{760};

    uint8_t  animationQuality{static_cast<uint8_t>(AnimationQuality::Full)};
    uint8_t  accentPreset{static_cast<uint8_t>(AccentPreset::CosmicCyan)};
    bool     compactSidebar{false};
    bool     showSignalView{true};
    bool     showLiveKeyIndicators{true};

    bool     lowResourceWhenUnfocused{true};
    bool     trimMemoryWhenMinimized{true};
    uint8_t  powerMode{static_cast<uint8_t>(EnginePowerMode::Balanced)};
    uint32_t armedPollHz{1000};
    uint8_t  spinPolicy{0};

    uint16_t pauseHotkeyVk{VK_F8};
    uint16_t stopAllHotkeyVk{0};
    bool     panicChordEnabled{true};
    bool     stopOnSessionLock{true};
    bool     suppressWhileTypingInApp{true};
    bool     soundFeedback{false};

    uint8_t  activeProfileBank{0};
    wchar_t  mouseProfileId[64]{L"logitech-g502-hero"};
    wchar_t  keyboardProfileId[64]{L"keychron-q6"};
};

static_assert(std::is_trivially_copyable_v<AppSettingsLegacyV1V2>,
              "AppSettingsLegacyV1V2 must remain trivially copyable.");
static_assert(sizeof(AppSettings) > sizeof(AppSettingsLegacyV1V2),
              "AppSettings v3 must be distinguishable from v1/v2 binary image.");

[[nodiscard]] bool SanitizeBool(const bool& value) noexcept {
    uint8_t raw = 0;
    std::memcpy(&raw, &value, 1);
    return raw != 0;
}

[[nodiscard]] uint32_t SnapArmedPollHz(uint32_t hz) noexcept {
    if (hz <= 375U) {
        return 250U;
    }
    if (hz <= 750U) {
        return 500U;
    }
    return 1000U;
}

[[nodiscard]] AppSettings MigrateLegacyV1V2ToV3(const AppSettingsLegacyV1V2& leg) noexcept {
    AppSettings out{}; // Default-initializes all v3 fields cleanly
    out.magic                    = kSettingsMagic;
    out.version                  = kSettingsVersion;
    out.startWithWindows         = leg.startWithWindows;
    out.startMinimized           = leg.startMinimized;
    out.minimizeToTray           = leg.minimizeToTray;
    out.alwaysOnTop              = leg.alwaysOnTop;
    out.rememberWindowBounds     = leg.rememberWindowBounds;
    out.confirmDelete            = leg.confirmDelete;
    out.autosaveDelayMs          = leg.autosaveDelayMs;
    out.windowX                  = leg.windowX;
    out.windowY                  = leg.windowY;
    out.windowW                  = leg.windowW;
    out.windowH                  = leg.windowH;
    out.animationQuality         = leg.animationQuality;
    out.accentPreset             = leg.accentPreset;
    if (leg.version == kSettingsVersionV1 &&
        out.accentPreset > static_cast<uint8_t>(AccentPreset::AuroraTeal)) {
        out.accentPreset = static_cast<uint8_t>(AccentPreset::CosmicCyan);
    }
    out.compactSidebar           = leg.compactSidebar;
    out.showSignalView           = leg.showSignalView;
    out.showLiveKeyIndicators    = leg.showLiveKeyIndicators;
    out.lowResourceWhenUnfocused = leg.lowResourceWhenUnfocused;
    out.trimMemoryWhenMinimized  = leg.trimMemoryWhenMinimized;
    out.powerMode                = leg.powerMode;
    out.armedPollHz              = leg.armedPollHz;
    out.spinPolicy               = leg.spinPolicy;
    out.pauseHotkeyVk            = leg.pauseHotkeyVk;
    out.stopAllHotkeyVk          = leg.stopAllHotkeyVk;
    out.panicChordEnabled        = leg.panicChordEnabled;
    out.stopOnSessionLock        = leg.stopOnSessionLock;
    out.suppressWhileTypingInApp = leg.suppressWhileTypingInApp;
    out.soundFeedback            = leg.soundFeedback;
    out.activeProfileBank        = leg.activeProfileBank;
    std::memcpy(out.mouseProfileId, leg.mouseProfileId, sizeof(out.mouseProfileId));
    std::memcpy(out.keyboardProfileId, leg.keyboardProfileId, sizeof(out.keyboardProfileId));
    return out;
}

[[nodiscard]] bool ReadSettingsFileRaw(const wchar_t* path, AppSettings& out) noexcept {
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
    const bool sizeOk = GetFileSizeEx(h, &fileSize) != FALSE;

    bool ok = false;
    if (sizeOk && (fileSize.QuadPart == static_cast<LONGLONG>(sizeof(AppSettings)) ||
                   fileSize.QuadPart == static_cast<LONGLONG>(kSettingsV3BaseBytes))) {
        const DWORD want = static_cast<DWORD>(fileSize.QuadPart);
        AppSettings loaded{};
        DWORD bytesRead = 0;
        if (ReadFile(h, &loaded, want, &bytesRead, nullptr) != FALSE &&
            bytesRead == want &&
            loaded.magic == kSettingsMagic &&
            loaded.version == kSettingsVersion) {
            if (want == kSettingsV3BaseBytes) {
                // The older file's tail padding may have landed on the new fields.
                const AppSettings fresh{};
                loaded.registrationMode = fresh.registrationMode;
                loaded.frameSafeHoldMs  = fresh.frameSafeHoldMs;
                loaded.frameSafeGapMs   = fresh.frameSafeGapMs;
            }
            out = loaded;
            ok  = true;
        }
    } else if (sizeOk && fileSize.QuadPart == static_cast<LONGLONG>(sizeof(AppSettingsLegacyV1V2))) {
        AppSettingsLegacyV1V2 leg{};
        DWORD bytesRead = 0;
        if (ReadFile(h, &leg, static_cast<DWORD>(sizeof(AppSettingsLegacyV1V2)), &bytesRead, nullptr) != FALSE &&
            bytesRead == static_cast<DWORD>(sizeof(AppSettingsLegacyV1V2)) &&
            leg.magic == kSettingsMagic &&
            (leg.version == kSettingsVersionV1 || leg.version == kSettingsVersionV2)) {
            out = MigrateLegacyV1V2ToV3(leg);
            ok  = true;
        }
    }

    CloseHandle(h);
    return ok;
}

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

    // Best-effort creation of the immediate parent directory if it does not yet exist.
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

[[nodiscard]] bool RunSchtasksHidden(const wchar_t* arguments, DWORD& outExitCode) noexcept {
    outExitCode = 1U;
    wchar_t sysDir[MAX_PATH]{};
    const UINT sysLen = GetSystemDirectoryW(sysDir, static_cast<UINT>(std::size(sysDir)));
    if (sysLen == 0U || sysLen >= static_cast<UINT>(std::size(sysDir))) {
        return false;
    }

    wchar_t exePath[MAX_PATH + 32]{};
    if (std::swprintf(exePath, std::size(exePath), L"%ls\\schtasks.exe", sysDir) <= 0) {
        return false;
    }

    wchar_t cmdLine[1536]{};
    if (std::swprintf(cmdLine, std::size(cmdLine), L"\"%ls\" %ls", exePath, arguments ? arguments : L"") <= 0) {
        return false;
    }

    STARTUPINFOW si{};
    si.cb          = sizeof(si);
    si.dwFlags     = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi{};
    if (CreateProcessW(
            exePath,
            cmdLine,
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW,
            nullptr,
            nullptr,
            &si,
            &pi) == FALSE) {
        return false;
    }

    const DWORD waitRes = WaitForSingleObject(pi.hProcess, 5000U);
    bool gotExit = false;
    if (waitRes == WAIT_OBJECT_0) {
        gotExit = (GetExitCodeProcess(pi.hProcess, &outExitCode) != FALSE);
    } else {
        TerminateProcess(pi.hProcess, 1U);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return gotExit;
}

} // namespace

void SanitizeSettings(AppSettings& s) noexcept {
    s.magic   = kSettingsMagic;
    s.version = kSettingsVersion;

    // General
    s.startWithWindows     = SanitizeBool(s.startWithWindows);
    s.startMinimized       = SanitizeBool(s.startMinimized);
    s.minimizeToTray       = SanitizeBool(s.minimizeToTray);
    s.alwaysOnTop          = SanitizeBool(s.alwaysOnTop);
    s.rememberWindowBounds = SanitizeBool(s.rememberWindowBounds);
    s.confirmDelete        = SanitizeBool(s.confirmDelete);
    s.autosaveDelayMs      = std::clamp(s.autosaveDelayMs, 200U, 30'000U);
    if (s.windowX != -1) {
        s.windowX = std::clamp(s.windowX, -16384, 16384);
    }
    if (s.windowY != -1) {
        s.windowY = std::clamp(s.windowY, -16384, 16384);
    }
    s.windowW = std::clamp(s.windowW, 640, 7680);
    s.windowH = std::clamp(s.windowH, 480, 4320);

    // Appearance & Animations
    if (s.animationQuality > static_cast<uint8_t>(AnimationQuality::Off)) {
        s.animationQuality = static_cast<uint8_t>(AnimationQuality::Full);
    }
    if (s.accentPreset > static_cast<uint8_t>(AccentPreset::AuroraTeal)) {
        s.accentPreset = static_cast<uint8_t>(AccentPreset::CosmicCyan);
    }
    s.compactSidebar        = SanitizeBool(s.compactSidebar);
    s.showSignalView        = SanitizeBool(s.showSignalView);
    s.showLiveKeyIndicators = SanitizeBool(s.showLiveKeyIndicators);

    // Performance & Background
    s.lowResourceWhenUnfocused = SanitizeBool(s.lowResourceWhenUnfocused);
    s.trimMemoryWhenMinimized  = SanitizeBool(s.trimMemoryWhenMinimized);
    if (s.powerMode > static_cast<uint8_t>(EnginePowerMode::Eco)) {
        s.powerMode = static_cast<uint8_t>(EnginePowerMode::Balanced);
    }
    s.armedPollHz = SnapArmedPollHz(s.armedPollHz);
    if (s.spinPolicy > 2U) {
        s.spinPolicy = 0U;
    }
    if (s.registrationMode > static_cast<uint8_t>(mask::core::RegistrationMode::FrameSafe)) {
        s.registrationMode = static_cast<uint8_t>(mask::core::RegistrationMode::EveryClick);
    }
    s.frameSafeHoldMs = (std::clamp<uint8_t>)(s.frameSafeHoldMs, 1U, mask::core::kFrameSafeMaxMs);
    s.frameSafeGapMs  = (std::clamp<uint8_t>)(s.frameSafeGapMs, 1U, mask::core::kFrameSafeMaxMs);
    s.windowsInput = s.windowsInput == 1U ? 1U : 0U;

    // Hotkeys & Safety
    s.pauseHotkeyVk            = static_cast<uint16_t>(s.pauseHotkeyVk & 0xFFU);
    s.stopAllHotkeyVk          = static_cast<uint16_t>(s.stopAllHotkeyVk & 0xFFU);
    s.panicChordEnabled        = SanitizeBool(s.panicChordEnabled);
    s.stopOnSessionLock        = SanitizeBool(s.stopOnSessionLock);
    s.suppressWhileTypingInApp = SanitizeBool(s.suppressWhileTypingInApp);
    s.soundFeedback            = SanitizeBool(s.soundFeedback);

    // Hardware & Profiles
    if (s.activeProfileBank >= kProfileBankCount) {
        s.activeProfileBank = 0U;
    }
    s.mouseProfileId[std::size(s.mouseProfileId) - 1] = L'\0';
    if (s.mouseProfileId[0] == L'\0') {
        wcscpy_s(s.mouseProfileId, L"logitech-g502-hero");
    }
    s.keyboardProfileId[std::size(s.keyboardProfileId) - 1] = L'\0';
    if (s.keyboardProfileId[0] == L'\0') {
        wcscpy_s(s.keyboardProfileId, L"keychron-q6");
    }

    // Schema v3 Extensions
    s.uiScalePct = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(s.uiScalePct), 90, 125));
    if (s.shaderQuality > static_cast<uint8_t>(ShaderQuality::Static)) {
        s.shaderQuality = static_cast<uint8_t>(ShaderQuality::Full);
    }
    s.reducedMotion           = SanitizeBool(s.reducedMotion);
    s.autoElevateTask         = SanitizeBool(s.autoElevateTask);
    s.promptUntrustedCommands = SanitizeBool(s.promptUntrustedCommands);
    s.simulateOnlyDefault     = SanitizeBool(s.simulateOnlyDefault);
    s.watchdogTimeoutMs       = std::clamp(s.watchdogTimeoutMs, 100U, 5000U);
    s.gamepadProfileId[std::size(s.gamepadProfileId) - 1] = L'\0';
    if (s.gamepadProfileId[0] == L'\0') {
        wcscpy_s(s.gamepadProfileId, L"xbox-360");
    }
}

bool SaveSettings(const wchar_t* path, const AppSettings& settings) noexcept {
    AppSettings clean = settings;
    SanitizeSettings(clean);
    return WriteFileAtomic(path, &clean, sizeof(AppSettings));
}

bool LoadSettings(const wchar_t* path, AppSettings& out) noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return false;
    }

    AppSettings loaded{};
    bool ok = ReadSettingsFileRaw(path, loaded);
    if (!ok) {
        wchar_t bak[1040]{};
        if (std::swprintf(bak, std::size(bak), L"%ls.bak", path) >= 0) {
            ok = ReadSettingsFileRaw(bak, loaded);
        }
    }
    if (!ok) {
        return false;
    }

    SanitizeSettings(loaded);
    out = loaded;
    return true;
}

bool SetStartWithWindows(bool enable, bool startMinimized) noexcept {
    HKEY hKey = nullptr;
    const LONG openStatus = RegOpenKeyExW(
        HKEY_CURRENT_USER,
        kRunRegistrySubKey,
        0,
        KEY_SET_VALUE,
        &hKey
    );
    if (openStatus != ERROR_SUCCESS || hKey == nullptr) {
        return false;
    }

    bool ok = false;
    if (!enable) {
        const LONG delStatus = RegDeleteValueW(hKey, kRunRegistryValue);
        ok = (delStatus == ERROR_SUCCESS || delStatus == ERROR_FILE_NOT_FOUND);
    } else {
        wchar_t exePath[1024]{};
        const DWORD len = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
        if (len > 0U && len < static_cast<DWORD>(std::size(exePath))) {
            wchar_t cmdLine[1088]{};
            const int written = startMinimized
                ? std::swprintf(cmdLine, std::size(cmdLine), L"\"%ls\" --minimized", exePath)
                : std::swprintf(cmdLine, std::size(cmdLine), L"\"%ls\"", exePath);
            if (written > 0) {
                const DWORD byteCount = static_cast<DWORD>((std::wcslen(cmdLine) + 1U) * sizeof(wchar_t));
                const LONG setStatus = RegSetValueExW(
                    hKey,
                    kRunRegistryValue,
                    0,
                    REG_SZ,
                    reinterpret_cast<const BYTE*>(cmdLine),
                    byteCount
                );
                ok = (setStatus == ERROR_SUCCESS);
            }
        }
    }

    RegCloseKey(hKey);
    return ok;
}

bool QueryStartWithWindows() noexcept {
    HKEY hKey = nullptr;
    const LONG openStatus = RegOpenKeyExW(
        HKEY_CURRENT_USER,
        kRunRegistrySubKey,
        0,
        KEY_QUERY_VALUE,
        &hKey
    );
    if (openStatus != ERROR_SUCCESS || hKey == nullptr) {
        return false;
    }

    DWORD type = 0;
    DWORD bytes = 0;
    const LONG queryStatus = RegQueryValueExW(
        hKey,
        kRunRegistryValue,
        nullptr,
        &type,
        nullptr,
        &bytes
    );
    RegCloseKey(hKey);

    return queryStatus == ERROR_SUCCESS &&
           (type == REG_SZ || type == REG_EXPAND_SZ) &&
           bytes > sizeof(wchar_t);
}

bool ConfigureAutoElevateScheduledTask(bool enable) noexcept {
    DWORD exitCode = 1U;
    if (!enable) {
        if (!QueryAutoElevateScheduledTask()) {
            return true;
        }
        wchar_t args[256]{};
        if (std::swprintf(args, std::size(args), L"/Delete /TN \"%ls\" /F", kAutoElevateTaskName) <= 0) {
            return false;
        }
        return RunSchtasksHidden(args, exitCode) && exitCode == 0U;
    }

    wchar_t exePath[1024]{};
    const DWORD len = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    if (len == 0U || len >= static_cast<DWORD>(std::size(exePath))) {
        return false;
    }

    wchar_t args[1400]{};
    if (std::swprintf(
            args,
            std::size(args),
            L"/Create /TN \"%ls\" /TR \"\\\"%ls\\\"\" /SC ONLOGON /RL HIGHEST /F",
            kAutoElevateTaskName,
            exePath) <= 0) {
        return false;
    }
    return RunSchtasksHidden(args, exitCode) && exitCode == 0U;
}

bool QueryAutoElevateScheduledTask() noexcept {
    wchar_t args[256]{};
    if (std::swprintf(args, std::size(args), L"/Query /TN \"%ls\"", kAutoElevateTaskName) <= 0) {
        return false;
    }
    DWORD exitCode = 1U;
    return RunSchtasksHidden(args, exitCode) && exitCode == 0U;
}

void ApplySettingsToSharedState(const AppSettings& s, mask::core::EngineSharedState& shared) noexcept {
    const uint32_t hz = SnapArmedPollHz(s.armedPollHz);
    uint32_t pollIntervalUs = 1'000'000U / hz; // 1000Hz->1000us, 500Hz->2000us, 250Hz->4000us
    uint32_t effectiveSpin = (s.spinPolicy <= 2U) ? static_cast<uint32_t>(s.spinPolicy) : 0U;

    const auto power = static_cast<EnginePowerMode>(s.powerMode);
    if (power == EnginePowerMode::MaxPerformance) {
        if (effectiveSpin == 0U) {
            effectiveSpin = 1U; // MaxPrecision
        }
        pollIntervalUs = std::min(pollIntervalUs, 1000U);
    } else if (power == EnginePowerMode::Eco) {
        if (effectiveSpin == 0U) {
            effectiveSpin = 2U; // Eco
        }
        pollIntervalUs = std::max(pollIntervalUs, 2000U);
    }

    shared.globalPauseVk.store(static_cast<uint16_t>(s.pauseHotkeyVk & 0xFFU), std::memory_order_release);
    shared.globalStopAllVk.store(static_cast<uint16_t>(s.stopAllHotkeyVk & 0xFFU), std::memory_order_release);
    shared.armedPollIntervalUs.store(pollIntervalUs, std::memory_order_release);
    shared.spinPolicy.store(effectiveSpin, std::memory_order_release);
    shared.registrationMode.store(s.registrationMode, std::memory_order_release);
    shared.frameSafeHoldMs.store(s.frameSafeHoldMs, std::memory_order_release);
    shared.frameSafeGapMs.store(s.frameSafeGapMs, std::memory_order_release);
    shared.panicChordEnabled.store(s.panicChordEnabled, std::memory_order_release);
    shared.soundFeedbackEnabled.store(s.soundFeedback, std::memory_order_release);

    if (!s.lowResourceWhenUnfocused) {
        shared.lowPowerUiMode.store(false, std::memory_order_release);
    }
}

bool RunSettingsMigrationSelfTest() noexcept {
    wchar_t path1[1040]{};
    wchar_t path2[1040]{};
    wchar_t path3[1040]{};
    if (!BuildUniqueTempFilePath(L"mask_set_v1_clamp", path1, std::size(path1)) ||
        !BuildUniqueTempFilePath(L"mask_set_v2_valid", path2, std::size(path2)) ||
        !BuildUniqueTempFilePath(L"mask_set_v3_clamp", path3, std::size(path3))) {
        return false;
    }

    struct CleanupGuard {
        const wchar_t* p1;
        const wchar_t* p2;
        const wchar_t* p3;
        ~CleanupGuard() noexcept {
            CleanupTempFileTriplet(p1);
            CleanupTempFileTriplet(p2);
            CleanupTempFileTriplet(p3);
        }
    } cleanup{path1, path2, path3};

    // Case 1: v1 file with out-of-range accentPreset -> clamps to CosmicCyan (0), upgrades version -> 3 with v3 defaults
    {
        AppSettingsLegacyV1V2 v1{};
        v1.magic                    = kSettingsMagic;
        v1.version                  = kSettingsVersionV1;
        v1.accentPreset             = 42U;
        v1.animationQuality         = static_cast<uint8_t>(AnimationQuality::Reduced);
        v1.powerMode                = static_cast<uint8_t>(EnginePowerMode::Eco);
        v1.armedPollHz              = 500U;
        v1.pauseHotkeyVk            = VK_F9;
        v1.stopAllHotkeyVk          = VK_F10;
        v1.activeProfileBank        = 2U;
        v1.windowW                  = 1440;
        v1.windowH                  = 900;
        wcscpy_s(v1.mouseProfileId, L"razer-viper-v2");
        wcscpy_s(v1.keyboardProfileId, L"wooting-60he");

        if (!WriteFileAtomic(path1, &v1, sizeof(AppSettingsLegacyV1V2))) {
            return false;
        }

        AppSettings loaded{};
        if (!LoadSettings(path1, loaded)) {
            return false;
        }
        if (loaded.magic != kSettingsMagic ||
            loaded.version != kSettingsVersion ||
            loaded.accentPreset != static_cast<uint8_t>(AccentPreset::CosmicCyan) ||
            loaded.animationQuality != static_cast<uint8_t>(AnimationQuality::Reduced) ||
            loaded.powerMode != static_cast<uint8_t>(EnginePowerMode::Eco) ||
            loaded.armedPollHz != 500U ||
            loaded.pauseHotkeyVk != VK_F9 ||
            loaded.stopAllHotkeyVk != VK_F10 ||
            loaded.activeProfileBank != 2U ||
            loaded.windowW != 1440 ||
            loaded.windowH != 900 ||
            std::wcscmp(loaded.mouseProfileId, L"razer-viper-v2") != 0 ||
            std::wcscmp(loaded.keyboardProfileId, L"wooting-60he") != 0 ||
            loaded.uiScalePct != 100U ||
            loaded.shaderQuality != static_cast<uint8_t>(ShaderQuality::Full) ||
            loaded.reducedMotion != false ||
            loaded.watchdogTimeoutMs != 400U ||
            loaded.autoElevateTask != false ||
            loaded.promptUntrustedCommands != true ||
            loaded.simulateOnlyDefault != false ||
            std::wcscmp(loaded.gamepadProfileId, L"xbox-360") != 0) {
            return false;
        }

        // Save as v3 and verify round-trip reload
        loaded.uiScalePct = 115U;
        loaded.shaderQuality = static_cast<uint8_t>(ShaderQuality::Reduced);
        loaded.watchdogTimeoutMs = 750U;
        loaded.reducedMotion = true;
        loaded.simulateOnlyDefault = true;
        wcscpy_s(loaded.gamepadProfileId, L"dualsense-edge");
        if (!SaveSettings(path1, loaded)) {
            return false;
        }
        AppSettings v3Reloaded{};
        if (!LoadSettings(path1, v3Reloaded) ||
            v3Reloaded.version != kSettingsVersion ||
            v3Reloaded.pauseHotkeyVk != VK_F9 ||
            v3Reloaded.activeProfileBank != 2U ||
            v3Reloaded.uiScalePct != 115U ||
            v3Reloaded.shaderQuality != static_cast<uint8_t>(ShaderQuality::Reduced) ||
            v3Reloaded.watchdogTimeoutMs != 750U ||
            !v3Reloaded.reducedMotion ||
            !v3Reloaded.simulateOnlyDefault ||
            std::wcscmp(v3Reloaded.gamepadProfileId, L"dualsense-edge") != 0) {
            return false;
        }
    }

    // Case 2: v2 file migration preserves valid accentPreset (NebulaViolet = 3) & settings -> upgrades to v3
    {
        AppSettingsLegacyV1V2 v2{};
        v2.magic          = kSettingsMagic;
        v2.version        = kSettingsVersionV2;
        v2.accentPreset   = static_cast<uint8_t>(AccentPreset::NebulaViolet);
        v2.compactSidebar = true;
        v2.soundFeedback  = true;
        v2.autosaveDelayMs = 2500U;
        wcscpy_s(v2.mouseProfileId, L"logitech-gpx2");

        if (!WriteFileAtomic(path2, &v2, sizeof(AppSettingsLegacyV1V2))) {
            return false;
        }

        AppSettings loaded{};
        if (!LoadSettings(path2, loaded) ||
            loaded.version != kSettingsVersion ||
            loaded.accentPreset != static_cast<uint8_t>(AccentPreset::NebulaViolet) ||
            !loaded.compactSidebar ||
            !loaded.soundFeedback ||
            loaded.autosaveDelayMs != 2500U ||
            std::wcscmp(loaded.mouseProfileId, L"logitech-gpx2") != 0 ||
            loaded.uiScalePct != 100U ||
            loaded.watchdogTimeoutMs != 400U ||
            !loaded.promptUntrustedCommands) {
            return false;
        }
    }

    // Case 3: v3 field sanitization clamps out-of-range uiScalePct / shaderQuality / watchdogTimeoutMs
    {
        AppSettings dirty{};
        dirty.uiScalePct = 200U;
        dirty.shaderQuality = 99U;
        dirty.watchdogTimeoutMs = 12U;
        dirty.gamepadProfileId[0] = L'\0';
        if (!SaveSettings(path3, dirty)) {
            return false;
        }
        AppSettings loaded{};
        if (!LoadSettings(path3, loaded) ||
            loaded.uiScalePct != 125U ||
            loaded.shaderQuality != static_cast<uint8_t>(ShaderQuality::Full) ||
            loaded.watchdogTimeoutMs != 100U ||
            std::wcscmp(loaded.gamepadProfileId, L"xbox-360") != 0) {
            return false;
        }
    }

    // Case 4: a v3 file from before registrationMode loads with defaults; the new fields round-trip.
    {
        AppSettings v3{};
        v3.uiScalePct = 110U;
        v3.registrationMode = 1U;
        v3.frameSafeHoldMs = 33U;
        AppSettings loaded{};
        if (!WriteFileAtomic(path3, &v3, kSettingsV3BaseBytes) || !LoadSettings(path3, loaded) ||
            loaded.uiScalePct != 110U || loaded.registrationMode != 0U || loaded.frameSafeHoldMs != 20U) {
            return false;
        }
        if (!SaveSettings(path3, v3) || !LoadSettings(path3, loaded) ||
            loaded.registrationMode != 1U || loaded.frameSafeHoldMs != 33U || loaded.frameSafeGapMs != 20U) {
            return false;
        }
        v3.registrationMode = 9U;
        v3.frameSafeGapMs = 0U;
        if (!SaveSettings(path3, v3) || !LoadSettings(path3, loaded) ||
            loaded.registrationMode != 0U || loaded.frameSafeGapMs != 1U) {
            return false;
        }
    }

    return true;
}

} // namespace mask::settings
