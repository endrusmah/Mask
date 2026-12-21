#include "app/app.hpp"

#include <dwmapi.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdio>

namespace mask::app {

void App::ApplyWin11Chrome(HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return;
    }
    const BOOL darkMode = TRUE;
    (void)DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &darkMode, sizeof(darkMode));

    const DWORD cornerPref = 2U; /* DWMWCP_ROUND */
    (void)DwmSetWindowAttribute(hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &cornerPref, sizeof(cornerPref));

    const COLORREF borderClr = RGB(0x28, 0x31, 0x45);
    (void)DwmSetWindowAttribute(hwnd, 34 /* DWMWA_BORDER_COLOR */, &borderClr, sizeof(borderClr));

    const COLORREF captionClr = RGB(0x09, 0x0C, 0x14);
    (void)DwmSetWindowAttribute(hwnd, 35 /* DWMWA_CAPTION_COLOR */, &captionClr, sizeof(captionClr));

    // Extend 1px at top so Win11 DWM keeps borderless drop-shadow & crisp frame
    const MARGINS shadow{0, 0, 1, 0};
    (void)DwmExtendFrameIntoClientArea(hwnd, &shadow);
    SetWindowPos(
        hwnd,
        nullptr,
        0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED
    );
}

void App::ApplyAlwaysOnTop(HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return;
    }
    SetWindowPos(
        hwnd,
        model_.settings.alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST,
        0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE
    );
}

void App::RefreshAppIcons(HWND hwnd) noexcept {
    DestroyAppIcons();
    const HINSTANCE hInst = GetModuleHandleW(nullptr);
    const int cxLarge = (std::max)(32, GetSystemMetrics(SM_CXICON));
    const int cyLarge = (std::max)(32, GetSystemMetrics(SM_CYICON));
    const int cxSmall = (std::max)(16, GetSystemMetrics(SM_CXSMICON));
    const int cySmall = (std::max)(16, GetSystemMetrics(SM_CYSMICON));

    iconLarge_ = static_cast<HICON>(LoadImageW(
        hInst, MAKEINTRESOURCEW(IDI_MASK_ICON), IMAGE_ICON, cxLarge, cyLarge, LR_DEFAULTCOLOR
    ));
    iconSmall_ = static_cast<HICON>(LoadImageW(
        hInst, MAKEINTRESOURCEW(IDI_MASK_ICON), IMAGE_ICON, cxSmall, cySmall, LR_DEFAULTCOLOR
    ));

    if (hwnd != nullptr) {
        if (iconLarge_ != nullptr) {
            SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(iconLarge_));
        }
        if (iconSmall_ != nullptr) {
            SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(iconSmall_));
        }
    }
}

void App::DestroyAppIcons() noexcept {
    if (iconLarge_ != nullptr) {
        DestroyIcon(iconLarge_);
        iconLarge_ = nullptr;
    }
    if (iconSmall_ != nullptr) {
        DestroyIcon(iconSmall_);
        iconSmall_ = nullptr;
    }
}

void App::UpdateTrayTooltip(HWND hwnd) noexcept {
    if (!trayAdded_ || hwnd == nullptr) {
        return;
    }
    NOTIFYICONDATAW nid{};
    nid.cbSize           = sizeof(nid);
    nid.hWnd             = hwnd;
    nid.uID              = kTrayIconId;
    nid.uFlags           = NIF_TIP;

    const std::wstring profName = mask::rules::Utf8ToWide(model_.EditableTargetProfile().name);
    const bool paused = sharedState_.automationPaused.load(std::memory_order_acquire);
    const bool sim    = sharedState_.simulateOnly.load(std::memory_order_acquire);

    const wchar_t* stateLabel = paused ? L"Paused" : L"Active";
    if (sim && paused) {
        stateLabel = L"SIM | Paused";
    } else if (sim) {
        stateLabel = L"SIM | Active";
    }

    swprintf_s(
        nid.szTip,
        L"Mask \u2014 %.*ls [%ls]",
        48,
        profName.empty() ? L"Default" : profName.c_str(),
        stateLabel
    );
    (void)Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void App::AddTrayIcon(HWND hwnd) noexcept {
    if (trayAdded_ || hwnd == nullptr) {
        return;
    }
    NOTIFYICONDATAW nid{};
    nid.cbSize           = sizeof(nid);
    nid.hWnd             = hwnd;
    nid.uID              = kTrayIconId;
    nid.uFlags           = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_APP_TRAY_ICON;
    nid.hIcon            = (iconSmall_ != nullptr) ? iconSmall_ : LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(nid.szTip, L"Mask");

    if (Shell_NotifyIconW(NIM_ADD, &nid)) {
        nid.uVersion = NOTIFYICON_VERSION_4;
        (void)Shell_NotifyIconW(NIM_SETVERSION, &nid);
        trayAdded_ = true;
        UpdateTrayTooltip(hwnd);
    }
}

void App::RemoveTrayIcon(HWND hwnd) noexcept {
    if (!trayAdded_ || hwnd == nullptr) {
        return;
    }
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd   = hwnd;
    nid.uID    = kTrayIconId;
    (void)Shell_NotifyIconW(NIM_DELETE, &nid);
    trayAdded_ = false;
}

void App::StartTrimTimerIfEnabled(HWND hwnd) noexcept {
    if (hwnd != nullptr && model_.settings.trimMemoryWhenMinimized && !trimTimerActive_) {
        trimTimerActive_ = (SetTimer(hwnd, kTrimMemTimerId, kTrimMemDelayMs, nullptr) != 0);
    }
}

void App::CancelTrimTimer(HWND hwnd) noexcept {
    if (hwnd != nullptr && trimTimerActive_) {
        KillTimer(hwnd, kTrimMemTimerId);
        trimTimerActive_ = false;
    }
}

void App::HideToTray(HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return;
    }
    AddTrayIcon(hwnd);
    UpdateTrayTooltip(hwnd);
    hiddenToTray_  = true;
    windowFocused_ = false;

    if (animTimerActive_) {
        KillTimer(hwnd, kAnimTimerId);
        animTimerActive_ = false;
    }
    renderer_.TrimGpu();
    ShowWindow(hwnd, SW_HIDE);
    StartTrimTimerIfEnabled(hwnd);
    UpdateUiTimerCadence(hwnd);
    UpdateTriggerPreviewState(hwnd);
}

void App::RestoreFromTray(HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return;
    }
    CancelTrimTimer(hwnd);
    hiddenToTray_ = false;
    if (IsIconic(hwnd)) {
        ShowWindow(hwnd, SW_RESTORE);
    } else {
        ShowWindow(hwnd, SW_SHOW);
    }
    SetForegroundWindow(hwnd);
    if (!model_.settings.minimizeToTray) {
        RemoveTrayIcon(hwnd);
    }
    windowFocused_ = true;
    UpdateUiTimerCadence(hwnd);
    EnsureAnimTimer(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
}

void App::ShowTrayContextMenu(HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return;
    }
    HMENU menu = CreatePopupMenu();
    if (menu == nullptr) {
        return;
    }
    const bool paused = sharedState_.automationPaused.load(std::memory_order_acquire);
    AppendMenuW(menu, MF_STRING, kTrayCmdOpen, L"Open Mask");
    AppendMenuW(menu, MF_STRING, kTrayCmdPause, paused ? L"Resume Engine" : L"Pause Engine");
    AppendMenuW(menu, MF_STRING, kTrayCmdStopAll, L"Stop All Rules");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kTrayCmdExit, L"Exit");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    const UINT cmd = static_cast<UINT>(TrackPopupMenu(
        menu,
        TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
        pt.x,
        pt.y,
        0,
        hwnd,
        nullptr
    ));
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);

    switch (cmd) {
        case kTrayCmdOpen:
            RestoreFromTray(hwnd);
            break;
        case kTrayCmdPause:
            CmdTogglePause(hwnd, UiAction{}, false, false);
            break;
        case kTrayCmdStopAll:
            CmdStopAll(hwnd, UiAction{}, false, false);
            break;
        case kTrayCmdExit:
            DestroyWindow(hwnd);
            break;
        default:
            break;
    }
}

} // namespace mask::app
