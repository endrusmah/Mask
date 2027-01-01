#include "app/app.hpp"

#include <cstdio>
#include <cwctype>
#include <fcntl.h>
#include <io.h>
#include <memory>
#include <objbase.h>
#include <shellapi.h>

namespace {

[[nodiscard]] bool EqualsIgnoreCase(const wchar_t* a, const wchar_t* b) noexcept {
    if (a == nullptr || b == nullptr) {
        return false;
    }
    return _wcsicmp(a, b) == 0;
}

[[nodiscard]] mask::app::LaunchOptions ParseLaunchArgs() noexcept {
    mask::app::LaunchOptions opts{};
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == nullptr) {
        return opts;
    }
    for (int i = 1; i < argc; ++i) {
        if (EqualsIgnoreCase(argv[i], L"--self-test") || EqualsIgnoreCase(argv[i], L"-selftest")) {
            opts.selfTest = true;
        } else if (EqualsIgnoreCase(argv[i], L"--bench") || EqualsIgnoreCase(argv[i], L"--benchmark")) {
            opts.bench = true;
        } else if (EqualsIgnoreCase(argv[i], L"--bench-latency")) {
            opts.bench = opts.benchLatency = true;
        } else if (EqualsIgnoreCase(argv[i], L"--bench-ring")) {
            opts.bench = opts.benchRing = true;
        } else if (EqualsIgnoreCase(argv[i], L"--probe-delivery")) {
            opts.bench = opts.probeDelivery = true;
        } else if (EqualsIgnoreCase(argv[i], L"--probe-delivery-sim")) {
            opts.bench = opts.probeDelivery = opts.probeSimulated = true;
        } else if (EqualsIgnoreCase(argv[i], L"--relaunched") || EqualsIgnoreCase(argv[i], L"--relaunch")) {
            opts.relaunched = true;
        } else if (EqualsIgnoreCase(argv[i], L"--minimized") || EqualsIgnoreCase(argv[i], L"--tray")) {
            opts.startMinimized = true;
        } else if (EqualsIgnoreCase(argv[i], L"--data-dir") && i + 1 < argc) {
            opts.dataDir = argv[++i];
        } else if (EqualsIgnoreCase(argv[i], L"--ui-state") && i + 1 < argc) {
            opts.uiState = argv[++i];
        }
    }
    LocalFree(argv);
    return opts;
}

void AttachConsoleForCli() noexcept {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    const DWORD outType = (hOut != nullptr && hOut != INVALID_HANDLE_VALUE)
        ? GetFileType(hOut)
        : FILE_TYPE_UNKNOWN;

    SetConsoleOutputCP(CP_UTF8);
    if (outType == FILE_TYPE_PIPE || outType == FILE_TYPE_DISK) {
        if (_fileno(stdout) < 0) {
            FILE* dummy = nullptr;
            (void)freopen_s(&dummy, "NUL", "w", stdout);
            const int fdOut = _open_osfhandle(reinterpret_cast<intptr_t>(hOut), _O_TEXT);
            if (fdOut != -1 && _fileno(stdout) >= 0 && fdOut != _fileno(stdout)) {
                (void)_dup2(fdOut, _fileno(stdout));
                (void)_close(fdOut);
            }
        }
        HANDLE hErr = GetStdHandle(STD_ERROR_HANDLE);
        if (hErr != nullptr && hErr != INVALID_HANDLE_VALUE && _fileno(stderr) < 0) {
            FILE* dummy = nullptr;
            (void)freopen_s(&dummy, "NUL", "w", stderr);
            const int fdErr = _open_osfhandle(reinterpret_cast<intptr_t>(hErr), _O_TEXT);
            if (fdErr != -1 && _fileno(stderr) >= 0 && fdErr != _fileno(stderr)) {
                (void)_dup2(fdErr, _fileno(stderr));
                (void)_close(fdErr);
            }
        }
        (void)setvbuf(stdout, nullptr, _IONBF, 0);
        return;
    }

    if (GetConsoleWindow() == nullptr) {
        if (!AttachConsole(ATTACH_PARENT_PROCESS)) {
            AllocConsole();
        }
    }
    FILE* fOut = nullptr;
    FILE* fErr = nullptr;
    (void)freopen_s(&fOut, "CONOUT$", "w", stdout);
    (void)freopen_s(&fErr, "CONOUT$", "w", stderr);
    (void)setvbuf(stdout, nullptr, _IONBF, 0);
}

void ActivateExistingInstance() noexcept {
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (HWND existing = FindWindowW(mask::app::kWindowClass, nullptr)) {
            PostMessageW(existing, mask::app::WM_APP_RESTORE_WINDOW, 0, 0);
            AllowSetForegroundWindow(ASFW_ANY);
            SetForegroundWindow(existing);
            return;
        }
        Sleep(50);
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // Windows 11 may coarsen the timers of a program whose window is covered or minimized, as Mask's is in a game.
    PROCESS_POWER_THROTTLING_STATE timers{PROCESS_POWER_THROTTLING_CURRENT_VERSION,
                                          PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION, 0U};
    (void)SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &timers, sizeof(timers));

    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const mask::app::LaunchOptions opts = ParseLaunchArgs();

    // A separate data folder is a separate instance: it never reads or writes the normal profiles.
    const bool isolated = !opts.dataDir.empty();
    if (isolated) {
        mask::app::AppModel::SetDataDirOverride(opts.dataDir.c_str());
    }

    HANDLE singleInstanceMutex = nullptr;
    if (!opts.selfTest && !opts.bench && !isolated) {
        singleInstanceMutex = CreateMutexW(nullptr, FALSE, mask::app::kMutexName);
        if (singleInstanceMutex != nullptr && GetLastError() == ERROR_ALREADY_EXISTS) {
            if (!opts.relaunched) {
                ActivateExistingInstance();
                CloseHandle(singleInstanceMutex);
                if (SUCCEEDED(comHr)) {
                    CoUninitialize();
                }
                return 0;
            }
            // If relaunching as elevated, wait briefly for previous instance to release mutex
            for (int wait = 0; wait < 40; ++wait) {
                if (WaitForSingleObject(singleInstanceMutex, 50) == WAIT_OBJECT_0) {
                    break;
                }
            }
        }
    } else if (opts.selfTest || opts.bench) {
        AttachConsoleForCli();
    }

    int exitCode = 1;
    {
        auto app = std::make_unique<mask::app::App>();
        exitCode = app->Run(opts);
    }

    if (singleInstanceMutex != nullptr) {
        ReleaseMutex(singleInstanceMutex);
        CloseHandle(singleInstanceMutex);
    }
    if (SUCCEEDED(comHr)) {
        CoUninitialize();
    }
    return exitCode;
}
