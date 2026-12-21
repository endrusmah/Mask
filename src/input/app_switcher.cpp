#include "input/app_switcher.hpp"

#include <dwmapi.h>

#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "dwmapi.lib")
#endif

#include <algorithm>
#include <cwchar>
#include <string_view>
#include <unordered_map>

namespace mask::switcher {

namespace {

SRWLOCK g_hookMapLock = SRWLOCK_INIT;
std::unordered_map<HWINEVENTHOOK, AppSwitcher*> g_hookMap;

[[nodiscard]] std::wstring_view ExtractExeBasename(std::wstring_view path) noexcept {
    while (!path.empty() && (path.back() == L' ' || path.back() == L'\t')) {
        path.remove_suffix(1U);
    }
    while (!path.empty() && (path.front() == L' ' || path.front() == L'\t')) {
        path.remove_prefix(1U);
    }
    for (size_t i = path.size(); i > 0U; --i) {
        const wchar_t ch = path[i - 1U];
        if (ch == L'\\' || ch == L'/') {
            return (i < path.size()) ? path.substr(i) : std::wstring_view{};
        }
    }
    return path;
}

[[nodiscard]] std::wstring_view TrimWs(std::wstring_view s) noexcept {
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t')) {
        s.remove_prefix(1U);
    }
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t')) {
        s.remove_suffix(1U);
    }
    return s;
}

[[nodiscard]] bool EqualsOrdinalIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    if (a.empty()) {
        return true;
    }
    return CompareStringOrdinal(
               a.data(), static_cast<int>(a.size()),
               b.data(), static_cast<int>(b.size()),
               TRUE) == CSTR_EQUAL;
}

[[nodiscard]] bool ContainsOrdinalIgnoreCase(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0U; i <= limit; ++i) {
        if (CompareStringOrdinal(
                haystack.data() + i, static_cast<int>(needle.size()),
                needle.data(), static_cast<int>(needle.size()),
                TRUE) == CSTR_EQUAL) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool QueryProcessImagePaths(DWORD pid, std::wstring& outFullPath, std::wstring& outExeName) noexcept {
    outFullPath.clear();
    outExeName.clear();
    if (pid == 0U) {
        return false;
    }
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hProc == nullptr) {
        return false;
    }

    WCHAR stackBuf[1024]{};
    DWORD size = static_cast<DWORD>(std::size(stackBuf));
    BOOL ok = QueryFullProcessImageNameW(hProc, 0U, stackBuf, &size);
    if (ok != FALSE && size > 0U) {
        outFullPath.assign(stackBuf, size);
    } else if (GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
        std::wstring dynBuf(4096U, L'\0');
        DWORD dynSize = static_cast<DWORD>(dynBuf.size());
        if (QueryFullProcessImageNameW(hProc, 0U, dynBuf.data(), &dynSize) != FALSE && dynSize > 0U) {
            dynBuf.resize(dynSize);
            outFullPath = std::move(dynBuf);
        }
    }
    CloseHandle(hProc);

    if (outFullPath.empty()) {
        return false;
    }
    const std::wstring_view base = ExtractExeBasename(outFullPath);
    outExeName.assign(base.data(), base.size());
    return !outExeName.empty();
}

[[nodiscard]] std::wstring ReadWindowTitle(HWND hwnd) {
    if (hwnd == nullptr || !IsWindow(hwnd)) {
        return {};
    }
    const int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) {
        return {};
    }
    std::wstring title(static_cast<size_t>(len) + 1U, L'\0');
    const int copied = GetWindowTextW(hwnd, title.data(), static_cast<int>(title.size()));
    if (copied <= 0) {
        return {};
    }
    title.resize(static_cast<size_t>(copied));
    return title;
}

[[nodiscard]] bool IsOwnMaskWindow(HWND hwnd, HWND ownHwnd) noexcept {
    if (hwnd == nullptr) {
        return false;
    }
    if (ownHwnd != nullptr && (hwnd == ownHwnd || GetAncestor(hwnd, GA_ROOTOWNER) == ownHwnd)) {
        return true;
    }
    DWORD pid = 0U;
    GetWindowThreadProcessId(hwnd, &pid);
    return pid == GetCurrentProcessId();
}

[[nodiscard]] bool IsEligibleAppWindow(HWND hwnd, HWND ownHwnd) noexcept {
    if (hwnd == nullptr || !IsWindow(hwnd) || !IsWindowVisible(hwnd)) {
        return false;
    }
    if (IsOwnMaskWindow(hwnd, ownHwnd)) {
        return false;
    }

    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((exStyle & WS_EX_NOACTIVATE) != 0) {
        return false;
    }
    if ((exStyle & WS_EX_TOOLWINDOW) != 0 && (exStyle & WS_EX_APPWINDOW) == 0) {
        return false;
    }
    if (GetWindow(hwnd, GW_OWNER) != nullptr && (exStyle & WS_EX_APPWINDOW) == 0) {
        return false;
    }

    DWORD cloaked = 0U;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0U) {
        return false;
    }

    WCHAR classBuf[64]{};
    if (GetClassNameW(hwnd, classBuf, static_cast<int>(std::size(classBuf))) > 0) {
        if (EqualsOrdinalIgnoreCase(classBuf, L"Shell_TrayWnd") ||
            EqualsOrdinalIgnoreCase(classBuf, L"Shell_SecondaryTrayWnd") ||
            EqualsOrdinalIgnoreCase(classBuf, L"Progman") ||
            EqualsOrdinalIgnoreCase(classBuf, L"WorkerW") ||
            EqualsOrdinalIgnoreCase(classBuf, L"Windows.UI.Core.CoreWindow")) {
            return false;
        }
    }

    return GetWindowTextLengthW(hwnd) > 0;
}

} // namespace

AppSwitcher::~AppSwitcher() noexcept {
    Stop();
}

bool AppSwitcher::Start(HWND ownHwnd, ForegroundCallback callback) noexcept {
    Stop();

    ownHwnd_  = ownHwnd;
    callback_ = std::move(callback);

    HWINEVENTHOOK h = SetWinEventHook(
        EVENT_SYSTEM_FOREGROUND,
        EVENT_SYSTEM_FOREGROUND,
        nullptr,
        &AppSwitcher::WinEventProc,
        0U,
        0U,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (h == nullptr) {
        ownHwnd_ = nullptr;
        callback_ = nullptr;
        return false;
    }

    AcquireSRWLockExclusive(&g_hookMapLock);
    g_hookMap[h] = this;
    ReleaseSRWLockExclusive(&g_hookMapLock);

    hook_ = h;
    return true;
}

void AppSwitcher::Stop() noexcept {
    if (hook_ != nullptr) {
        HWINEVENTHOOK h = hook_;
        hook_ = nullptr;

        AcquireSRWLockExclusive(&g_hookMapLock);
        g_hookMap.erase(h);
        ReleaseSRWLockExclusive(&g_hookMapLock);

        UnhookWinEvent(h);
    }
    ownHwnd_ = nullptr;
    callback_ = nullptr;
}

bool AppSwitcher::PollCurrentForeground() noexcept {
    HWND fg = GetForegroundWindow();
    if (fg == nullptr || !IsWindow(fg) || IsOwnMaskWindow(fg, ownHwnd_)) {
        return false;
    }
    HandleForegroundEvent(fg);
    return true;
}

void CALLBACK AppSwitcher::WinEventProc(
    HWINEVENTHOOK hWinEventHook,
    DWORD event,
    HWND hwnd,
    LONG idObject,
    LONG /*idChild*/,
    DWORD /*idEventThread*/,
    DWORD /*dwmsEventTime*/
) noexcept {
    if (event != EVENT_SYSTEM_FOREGROUND || idObject != OBJID_WINDOW) {
        return;
    }
    if (hwnd == nullptr || !IsWindow(hwnd)) {
        return;
    }

    AppSwitcher* self = nullptr;
    AcquireSRWLockShared(&g_hookMapLock);
    const auto it = g_hookMap.find(hWinEventHook);
    if (it != g_hookMap.end()) {
        self = it->second;
    }
    ReleaseSRWLockShared(&g_hookMapLock);

    if (self != nullptr) {
        self->HandleForegroundEvent(hwnd);
    }
}

void AppSwitcher::HandleForegroundEvent(HWND hwnd) noexcept {
    if (IsOwnMaskWindow(hwnd, ownHwnd_)) {
        return;
    }

    RunningAppInfo info{};
    if (!QueryWindowAppInfo(hwnd, info)) {
        return;
    }
    if (info.exeName.empty() && info.windowTitle.empty()) {
        return;
    }

    lastExeName_     = info.exeName;
    lastWindowTitle_ = info.windowTitle;

    if (callback_) {
        ForegroundCallback cbCopy = callback_;
        cbCopy(lastExeName_.c_str(), lastWindowTitle_.c_str());
    }
}

bool AppSwitcher::QueryWindowAppInfo(HWND hwnd, RunningAppInfo& outInfo) noexcept {
    outInfo = RunningAppInfo{};
    if (hwnd == nullptr || !IsWindow(hwnd)) {
        return false;
    }

    DWORD pid = 0U;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0U) {
        return false;
    }

    outInfo.hwnd        = hwnd;
    outInfo.processId   = static_cast<uint32_t>(pid);
    outInfo.windowTitle = ReadWindowTitle(hwnd);
    (void)QueryProcessImagePaths(pid, outInfo.fullExePath, outInfo.exeName);

    return !outInfo.exeName.empty() || !outInfo.windowTitle.empty();
}

bool AppSwitcher::MatchBestProfile(
    const mask::rules::RuleWorkspace& ws,
    const wchar_t* exeName,
    const wchar_t* windowTitle,
    size_t& outProfileIdx,
    bool* outIsAutoMatch
) noexcept {
    const std::wstring_view rawExe   = (exeName != nullptr) ? std::wstring_view(exeName) : std::wstring_view{};
    const std::wstring_view exeBase  = ExtractExeBasename(rawExe);
    const std::wstring_view titleSv  = (windowTitle != nullptr) ? std::wstring_view(windowTitle) : std::wstring_view{};

    bool   foundAuto = false;
    size_t bestIdx   = 0U;
    size_t bestScore = 0U;

    for (size_t i = 0U; i < ws.profiles.size(); ++i) {
        const auto& prof = ws.profiles[i];
        if (!prof.autoSwitch.enabled) {
            continue;
        }

        const std::wstring matchExeW   = mask::rules::Utf8ToWide(prof.autoSwitch.matchExe);
        const std::wstring matchTitleW = mask::rules::Utf8ToWide(prof.autoSwitch.matchWindowTitle);

        const std::wstring_view targetExe   = ExtractExeBasename(matchExeW);
        const std::wstring_view targetTitle = TrimWs(matchTitleW);

        if (targetExe.empty() && targetTitle.empty()) {
            continue;
        }

        if (!targetExe.empty()) {
            if (exeBase.empty() || !EqualsOrdinalIgnoreCase(exeBase, targetExe)) {
                continue;
            }
        }

        if (!targetTitle.empty()) {
            if (titleSv.empty() || !ContainsOrdinalIgnoreCase(titleSv, targetTitle)) {
                continue;
            }
        }

        const size_t score =
            (!targetExe.empty() ? 10000U : 0U) +
            (!targetTitle.empty() ? (100U + targetTitle.size()) : 0U);

        if (!foundAuto || score > bestScore) {
            foundAuto = true;
            bestScore = score;
            bestIdx   = i;
        }
    }

    if (foundAuto) {
        outProfileIdx = bestIdx;
        if (outIsAutoMatch != nullptr) {
            *outIsAutoMatch = true;
        }
        return true;
    }

    if (outIsAutoMatch != nullptr) {
        *outIsAutoMatch = false;
    }

    // Fallback 1: Currently active explicit non-auto profile, if any.
    if (ws.activeProfileIdx < ws.profiles.size() &&
        !ws.profiles[ws.activeProfileIdx].autoSwitch.enabled) {
        outProfileIdx = ws.activeProfileIdx;
        return true;
    }

    // Fallback 2: First explicit non-auto profile in workspace.
    for (size_t i = 0U; i < ws.profiles.size(); ++i) {
        if (!ws.profiles[i].autoSwitch.enabled) {
            outProfileIdx = i;
            return true;
        }
    }

    // Fallback 3: Pinned Global Base when no non-auto profile exists.
    outProfileIdx = kGlobalBaseProfileIdx;
    return true;
}

bool AppSwitcher::EnumerateRunningApps(std::vector<RunningAppInfo>& outApps, HWND ownHwnd) {
    outApps.clear();

    struct EnumContext {
        HWND                         ownHwnd{nullptr};
        std::vector<RunningAppInfo>* apps{nullptr};
    } ctx{ ownHwnd, &outApps };

    EnumWindows([](HWND hwnd, LPARAM lParam) -> BOOL {
        auto* c = reinterpret_cast<EnumContext*>(lParam);
        if (c == nullptr || c->apps == nullptr) {
            return FALSE;
        }
        if (!IsEligibleAppWindow(hwnd, c->ownHwnd)) {
            return TRUE;
        }

        RunningAppInfo info{};
        if (!QueryWindowAppInfo(hwnd, info)) {
            return TRUE;
        }
        if (info.exeName.empty() || TrimWs(info.windowTitle).empty()) {
            return TRUE;
        }

        // Deduplicate by exeName (case-insensitive), keeping highest Z-order window first.
        for (const auto& existing : *c->apps) {
            if (EqualsOrdinalIgnoreCase(existing.exeName, info.exeName)) {
                return TRUE;
            }
        }

        c->apps->push_back(std::move(info));
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    return true;
}

bool AppSwitcher::RunAppSwitcherSelfTest() noexcept {
    mask::rules::RuleWorkspace ws{};
    ws.profiles.clear();

    mask::rules::RuleProfile pDefault{};
    pDefault.profileId = "default";
    pDefault.name = "Default";
    pDefault.autoSwitch.enabled = false;
    ws.profiles.push_back(pDefault);

    mask::rules::RuleProfile pChrome{};
    pChrome.profileId = "chrome";
    pChrome.name = "Chrome";
    pChrome.autoSwitch.enabled = true;
    pChrome.autoSwitch.matchExe = "chrome.exe";
    ws.profiles.push_back(pChrome);

    mask::rules::RuleProfile pChromeYt{};
    pChromeYt.profileId = "chrome-yt";
    pChromeYt.name = "YouTube";
    pChromeYt.autoSwitch.enabled = true;
    pChromeYt.autoSwitch.matchExe = "CHROME.EXE";
    pChromeYt.autoSwitch.matchWindowTitle = "YouTube";
    ws.profiles.push_back(pChromeYt);

    mask::rules::RuleProfile pValorant{};
    pValorant.profileId = "valorant";
    pValorant.name = "Valorant";
    pValorant.autoSwitch.enabled = true;
    pValorant.autoSwitch.matchExe = "VALORANT-Win64-Shipping.exe";
    ws.profiles.push_back(pValorant);

    ws.activeProfileIdx = 0U;

    size_t outIdx = 999U;
    bool isAuto = false;

    // 1. Exact case-insensitive exe + title substring beats exe-only match
    if (!MatchBestProfile(ws, L"Chrome.exe", L"Music Video - YouTube - Google Chrome", outIdx, &isAuto) ||
        !isAuto || outIdx != 2U) {
        return false;
    }

    // 2. Exe-only match when title doesn't match specific profile
    if (!MatchBestProfile(ws, L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe",
                          L"Docs - Google Chrome", outIdx, &isAuto) ||
        !isAuto || outIdx != 1U) {
        return false;
    }

    // 3. Exact exe match must NOT match partial exe name ("mychrome.exe" != "chrome.exe")
    if (!MatchBestProfile(ws, L"mychrome.exe", L"YouTube", outIdx, &isAuto) ||
        isAuto || outIdx != 0U) {
        return false;
    }

    // 4. Case-insensitive game exe match
    if (!MatchBestProfile(ws, L"valorant-win64-shipping.exe", L"VALORANT  ", outIdx, &isAuto) ||
        !isAuto || outIdx != 3U) {
        return false;
    }

    // 5. Fallback when activeProfileIdx currently points to an auto-switch profile
    ws.activeProfileIdx = 3U;
    if (!MatchBestProfile(ws, L"notepad.exe", L"notes.txt", outIdx, &isAuto) ||
        isAuto || outIdx != 0U) {
        return false;
    }

    // 6. Fallback to pinned globalBase when all profiles are auto-switch
    ws.profiles[0].autoSwitch.enabled = true;
    ws.profiles[0].autoSwitch.matchExe = "other.exe";
    if (!MatchBestProfile(ws, L"notepad.exe", L"notes.txt", outIdx, &isAuto) ||
        isAuto || outIdx != kGlobalBaseProfileIdx) {
        return false;
    }
    const auto resolvedGlobal = ws.ResolveEffectiveProfile(outIdx);
    if (resolvedGlobal.profileId != "global-base") {
        return false;
    }

    // 7. Live EnumerateRunningApps sanity check (no crashes, no duplicate exes)
    std::vector<RunningAppInfo> running;
    if (!EnumerateRunningApps(running)) {
        return false;
    }
    for (size_t i = 0U; i < running.size(); ++i) {
        if (running[i].exeName.empty() || running[i].windowTitle.empty()) {
            return false;
        }
        for (size_t j = i + 1U; j < running.size(); ++j) {
            if (EqualsOrdinalIgnoreCase(running[i].exeName, running[j].exeName)) {
                return false;
            }
        }
    }

    return true;
}

} // namespace mask::switcher
