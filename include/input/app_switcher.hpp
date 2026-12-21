#pragma once

// Per-App Auto-Switching (`SetWinEventHook`) & Running-Window Picker (`EnumWindows`)
// for Mask Schema v3 RuleWorkspace Profiles.

#include "engine/rule_model.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <vector>

namespace mask::switcher {

/// Sentinel index returned by `MatchBestProfile` when falling back to pinned `RuleWorkspace::globalBase`.
/// Passing this value to `RuleWorkspace::ResolveEffectiveProfile` returns `globalBase`.
inline constexpr size_t kGlobalBaseProfileIdx = (std::numeric_limits<size_t>::max)();

struct RunningAppInfo {
    std::wstring exeName;     // Lower/original basename, e.g. L"notepad.exe"
    std::wstring windowTitle; // Foreground/top-level window caption
    std::wstring fullExePath; // Full image path when accessible
    uint32_t     processId{0};
    HWND         hwnd{nullptr};
};

/**
 * @brief Monitors Win32 foreground window changes via `SetWinEventHook(EVENT_SYSTEM_FOREGROUND)`
 *        on the UI thread, extracts `.exe` basename and window title (ignoring Mask's own HWND),
 *        resolves the best matching `RuleProfile`, and enumerates visible desktop apps.
 */
class AppSwitcher {
public:
    using ForegroundCallback = std::function<void(const wchar_t* exeName, const wchar_t* windowTitle)>;

    AppSwitcher() noexcept = default;
    ~AppSwitcher() noexcept;

    AppSwitcher(const AppSwitcher&) = delete;
    AppSwitcher& operator=(const AppSwitcher&) = delete;

    /// Installs `SetWinEventHook(EVENT_SYSTEM_FOREGROUND)` on the calling UI thread.
    /// Mask's own `ownHwnd` (and any windows owned by Mask's process) are ignored.
    bool Start(HWND ownHwnd, ForegroundCallback callback) noexcept;

    /// Unhooks the active WinEvent hook cleanly (safe to call repeatedly or from destructor).
    void Stop() noexcept;

    [[nodiscard]] bool IsRunning() const noexcept {
        return hook_ != nullptr;
    }

    [[nodiscard]] HWND OwnHwnd() const noexcept {
        return ownHwnd_;
    }

    [[nodiscard]] const std::wstring& LastExeName() const noexcept {
        return lastExeName_;
    }

    [[nodiscard]] const std::wstring& LastWindowTitle() const noexcept {
        return lastWindowTitle_;
    }

    /// Queries the current OS foreground window once and invokes the callback if non-Mask.
    bool PollCurrentForeground() noexcept;

    /// Extracts `.exe` basename, full path, and window title from an arbitrary HWND.
    [[nodiscard]] static bool QueryWindowAppInfo(HWND hwnd, RunningAppInfo& outInfo) noexcept;

    /// Finds the best matching enabled `autoSwitch` profile by exact case-insensitive `.exe` match
    /// and optional case-insensitive substring window-title match, falling back cleanly to the
    /// active/first explicit non-auto profile or pinned `globalBase` (`kGlobalBaseProfileIdx`).
    static bool MatchBestProfile(
        const mask::rules::RuleWorkspace& ws,
        const wchar_t* exeName,
        const wchar_t* windowTitle,
        size_t& outProfileIdx,
        bool* outIsAutoMatch = nullptr
    ) noexcept;

    /// Enumerates visible, non-cloaked desktop application windows deduplicated by `.exe` basename
    /// (excluding Mask's own process) for the `+ New Profile` running-window picker.
    static bool EnumerateRunningApps(std::vector<RunningAppInfo>& outApps, HWND ownHwnd = nullptr);

    /// Offline verification of profile matching specificity, title matching, and fallbacks.
    [[nodiscard]] static bool RunAppSwitcherSelfTest() noexcept;

private:
    static void CALLBACK WinEventProc(
        HWINEVENTHOOK hWinEventHook,
        DWORD event,
        HWND hwnd,
        LONG idObject,
        LONG idChild,
        DWORD idEventThread,
        DWORD dwmsEventTime
    ) noexcept;

    void HandleForegroundEvent(HWND hwnd) noexcept;

    HWND               ownHwnd_{nullptr};
    HWINEVENTHOOK      hook_{nullptr};
    ForegroundCallback callback_{};
    std::wstring       lastExeName_{};
    std::wstring       lastWindowTitle_{};
};

// Namespace-level forwarding wrappers
inline bool MatchBestProfile(
    const mask::rules::RuleWorkspace& ws,
    const wchar_t* exeName,
    const wchar_t* windowTitle,
    size_t& outProfileIdx,
    bool* outIsAutoMatch = nullptr
) noexcept {
    return AppSwitcher::MatchBestProfile(ws, exeName, windowTitle, outProfileIdx, outIsAutoMatch);
}

inline bool EnumerateRunningApps(std::vector<RunningAppInfo>& outApps, HWND ownHwnd = nullptr) {
    return AppSwitcher::EnumerateRunningApps(outApps, ownHwnd);
}

[[nodiscard]] inline bool RunAppSwitcherSelfTest() noexcept {
    return AppSwitcher::RunAppSwitcherSelfTest();
}

} // namespace mask::switcher
