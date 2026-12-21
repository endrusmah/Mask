#include "app/app.hpp"

#include <shellapi.h>
#include <windowsx.h>
#include <wtsapi32.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

namespace mask::app {

namespace {

[[nodiscard]] bool IsKeyDown(int vk) noexcept {
    return (GetKeyState(vk) & 0x8000) != 0;
}

[[nodiscard]] uint16_t RefineExtendedVk(WPARAM wParam, LPARAM lParam) noexcept {
    const uint16_t vk = static_cast<uint16_t>(wParam & 0xFFU);
    const UINT scan = static_cast<UINT>((lParam >> 16U) & 0xFFU);
    const bool ext  = (lParam & (1LL << 24U)) != 0;
    if (vk == VK_SHIFT) {
        const UINT mapped = MapVirtualKeyW(scan, MAPVK_VSC_TO_VK_EX);
        return (mapped != 0U) ? static_cast<uint16_t>(mapped) : VK_LSHIFT;
    }
    if (vk == VK_CONTROL) {
        return ext ? VK_RCONTROL : VK_LCONTROL;
    }
    if (vk == VK_MENU) {
        return ext ? VK_RMENU : VK_LMENU;
    }
    return vk;
}

[[nodiscard]] bool ComputeMonitorWorkAreaForWindow(HWND hwnd, RECT& outWork) noexcept {
    HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (hMon != nullptr && GetMonitorInfoW(hMon, &mi)) {
        outWork = mi.rcWork;
        return true;
    }
    return SystemParametersInfoW(SPI_GETWORKAREA, 0U, &outWork, 0U) != FALSE;
}

} // namespace

// =====================================================================================
//  Top-Level Entry & Lifecycle
// =====================================================================================

int App::Run(const LaunchOptions& opts) noexcept {
    activeInstance_ = this;

    int rc = 1;
    if (opts.selfTest) {
        rc = RunSelfTest();
    } else if (opts.bench) {
        rc = RunBenchmark();
    } else {
        rc = RunGuiLoop(opts);
    }

    activeInstance_ = nullptr;
    return rc;
}

int App::RunGuiLoop(const LaunchOptions& opts) noexcept {
    // 1. Ensure lock-free worker wake events exist before spawning threads
    if (mask::input::GameInputGlobalContext::engineWakeEvent == nullptr) {
        mask::input::GameInputGlobalContext::engineWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (mask::input::GameInputGlobalContext::outputWakeEvent == nullptr) {
        mask::input::GameInputGlobalContext::outputWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (mask::input::GameInputGlobalContext::watchdogWakeEvent == nullptr) {
        mask::input::GameInputGlobalContext::watchdogWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    // 2. Load persistent Settings + Schema v3 Workspace (or migrate legacy v1/v2 .bin banks)
    (void)model_.LoadSettingsFromDisk();
    sharedState_.simulateOnly.store(model_.settings.simulateOnlyDefault, std::memory_order_release);
    sharedState_.inspectorEnabled.store(false, std::memory_order_release);

    const int loadStatus = model_.LoadFromDisk();
    model_.ApplySettings();
    model_.SyncAndCompileToEngine();

    // 3. Register window class
    const HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_DBLCLKS;
    wc.lpfnWndProc   = &App::MainWindowProc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&wc)) {
        const DWORD err = GetLastError();
        if (err != ERROR_CLASS_ALREADY_EXISTS) {
            return 1;
        }
    }

    // 4. Determine initial DPI & window bounds
    const HDC screenDc = GetDC(nullptr);
    const UINT initialDpi = (screenDc != nullptr)
        ? static_cast<UINT>(GetDeviceCaps(screenDc, LOGPIXELSX))
        : 96U;
    if (screenDc != nullptr) {
        ReleaseDC(nullptr, screenDc);
    }
    const float dpiScale = static_cast<float>((std::max)(96U, initialDpi)) / 96.0f;

    int winW = static_cast<int>(std::lround(kDefaultWidthDip * dpiScale));
    int winH = static_cast<int>(std::lround(kDefaultHeightDip * dpiScale));
    int winX = CW_USEDEFAULT;
    int winY = CW_USEDEFAULT;

    if (model_.settings.rememberWindowBounds &&
        model_.settings.windowW >= static_cast<int>(kMinWidthDip) &&
        model_.settings.windowH >= static_cast<int>(kMinHeightDip)) {
        winW = model_.settings.windowW;
        winH = model_.settings.windowH;
        if (model_.settings.windowX != -1 && model_.settings.windowY != -1) {
            POINT testPt{ model_.settings.windowX + winW / 2, model_.settings.windowY + 32 };
            HMONITOR mon = MonitorFromPoint(testPt, MONITOR_DEFAULTTONULL);
            if (mon != nullptr) {
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (GetMonitorInfoW(mon, &mi)) {
                    const int maxW = mi.rcWork.right - mi.rcWork.left;
                    const int maxH = mi.rcWork.bottom - mi.rcWork.top;
                    winW = (std::min)(winW, maxW);
                    winH = (std::min)(winH, maxH);
                    winX = std::clamp<int>(model_.settings.windowX, mi.rcWork.left, mi.rcWork.right - winW);
                    winY = std::clamp<int>(model_.settings.windowY, mi.rcWork.top, mi.rcWork.bottom - winH);
                }
            }
        }
    }
    if (winX == CW_USEDEFAULT) {
        RECT wa{};
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0U, &wa, 0U)) {
            winW = (std::min)(winW, static_cast<int>(wa.right - wa.left));
            winH = (std::min)(winH, static_cast<int>(wa.bottom - wa.top));
            winX = wa.left + ((wa.right - wa.left) - winW) / 2;
            winY = wa.top + ((wa.bottom - wa.top) - winH) / 2;
        }
    }

    HWND hwnd = CreateWindowExW(
        WS_EX_APPWINDOW,
        kWindowClass,
        kWindowTitle,
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        winX, winY, winW, winH,
        nullptr,
        nullptr,
        hInst,
        this
    );
    if (hwnd == nullptr) {
        return 1;
    }
    hwnd_ = hwnd;

    RefreshAppIcons(hwnd);
    ApplyWin11Chrome(hwnd);
    ApplyAlwaysOnTop(hwnd);
    (void)WTSRegisterSessionNotification(hwnd, NOTIFY_FOR_THIS_SESSION);

    // 5. Initialize D2D/DWrite/Shader Cosmic Glass Renderer
    if (!renderer_.Initialize(hwnd)) {
        MessageBoxW(hwnd, L"Failed to initialize Direct2D GPU UI renderer.", L"Mask", MB_ICONERROR | MB_OK);
        WTSUnRegisterSessionNotification(hwnd);
        DestroyWindow(hwnd);
        return 1;
    }
    renderer_.SetDpi(static_cast<float>(GetDpiForWindow(hwnd)));
    renderer_.SetUiScale(static_cast<float>(model_.settings.uiScalePct) / 100.0f);
    renderer_.SetShaderQuality(static_cast<uint8_t>(model_.settings.shaderQuality));
    animator_.SetReducedMotion(model_.settings.reducedMotion ||
                               model_.settings.animationQuality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off));

    // 6. Start all Schema v3 Runtime Subsystems (zero globals)
    sharedState_.engineRunning.store(true, std::memory_order_release);
    pixelEngine_.SetSnapshotHolder(&snapshotHolder_);
    pixelEngine_.Start();

    audioEngine_.SetSnapshotHolder(&snapshotHolder_);
    audioEngine_.Start();

    remapEngine_.SetSnapshotHolder(&snapshotHolder_);
    remapEngine_.Start();
    if (!model_.workspace.deviceNicknames.empty()) {
        remapEngine_.ApplyDeviceNicknames(
            model_.workspace.deviceNicknames.data(),
            model_.workspace.deviceNicknames.size()
        );
    }

    gamepadEngine_.SetSnapshotHolder(&snapshotHolder_);
    gamepadEngine_.SetDispatcher(nullptr);
    gamepadEngine_.SyncFromActiveLayer(timingEngine_.ReadTsc());

    seqEngine_.SetSnapshotHolder(&snapshotHolder_);
    seqEngine_.SetCommandApprovalCallback(&App::OnCommandApprovalStatic);
    seqEngine_.SetBridgeNotifyCallback(&App::OnRuntimeBridgeNotifyStatic);
    seqEngine_.Start();

    radialOverlay_.SetReducedMotion(model_.settings.reducedMotion);

    watchdog_ = std::make_unique<mask::safety::Watchdog>(
        sharedState_,
        &App::OnWatchdogSafeStopStatic,
        model_.settings.watchdogTimeoutMs
    );
    watchdog_->SetAuxCleanupCallback(&App::OnWatchdogAuxCleanupStatic);

    // 7. Start Real-Time Worker Threads (OutputHub & ParallelRuleScheduler start inside EngineThreadMain)
    std::atomic<bool> engReady{false};
    std::atomic<bool> inReady{false};

    engineThread_    = std::thread([this, &engReady]() noexcept { EngineThreadMain(false, &engReady); });
    gameInputThread_ = std::thread([this, &inReady]() noexcept { GameInputThreadMain(&inReady); });
    watchdog_->Start();

    // Non-blocking provisioner / loopback attach off UI thread
    StartOutputWorker();

    // Foreground app auto-profile switcher
    (void)appSwitcher_.Start(hwnd, [this](const wchar_t* exe, const wchar_t* title) noexcept {
        OnForegroundAppChanged(exe, title);
    });

    model_.RefreshDevicesAndMonitors(&remapEngine_);
    model_.RefreshRunningApps(hwnd);
    SyncMonitorBoundsToEngine();
    pixelEngine_.NotifySnapshotUpdated();
    audioEngine_.NotifySnapshotUpdated();

    // 8. Show or Tray-Minimize Window
    if (opts.startMinimized || model_.settings.startMinimized) {
        HideToTray(hwnd);
    } else {
        if (model_.settings.minimizeToTray) {
            AddTrayIcon(hwnd);
        }
        ShowWindow(hwnd, SW_SHOWNORMAL);
        UpdateWindow(hwnd);
        windowFocused_ = (GetForegroundWindow() == hwnd);
        UpdateUiTimerCadence(hwnd);
        EnsureAnimTimer(hwnd);
    }

    if (loadStatus == 3) {
        ShowToast(hwnd, L"Migrated legacy v1/v2 workspace & archived .bin.bak backups.");
    } else if (loadStatus == 2) {
        ShowToast(hwnd, L"Recovered workspace from backup directory.");
    }

    // 9. Standard Win32 Message Loop
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0U, 0U) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // 10. Deterministic Tear-Down
    appSwitcher_.Stop();
    radialOverlay_.Shutdown();
    if (model_.recordingActive) {
        recorder_.DiscardRecording();
        model_.recordingActive = false;
    }

    sharedState_.engineRunning.store(false, std::memory_order_release);
    sharedState_.engineWakeSeq.fetch_add(1U, std::memory_order_release);

    if (HANDLE ew = mask::input::GameInputGlobalContext::engineWakeEvent)   SetEvent(ew);
    if (HANDLE ow = mask::input::GameInputGlobalContext::outputWakeEvent)   SetEvent(ow);
    if (HANDLE ww = mask::input::GameInputGlobalContext::watchdogWakeEvent) SetEvent(ww);

    if (gameInputThread_.joinable()) gameInputThread_.join();
    if (engineThread_.joinable())    engineThread_.join();
    if (outputWorker_.joinable())    outputWorker_.join();

    if (watchdog_) {
        watchdog_->Stop(true);
        watchdog_.reset();
    }
    seqEngine_.Stop();
    remapEngine_.Stop();
    audioEngine_.Stop();
    pixelEngine_.Stop();

    mask::hid::NativeHidTransport::Instance().Shutdown(false);
    RemoveTrayIcon(hwnd);
    WTSUnRegisterSessionNotification(hwnd);
    renderer_.Shutdown();
    DestroyAppIcons();
    hwnd_ = nullptr;

    return static_cast<int>(msg.wParam);
}

// =====================================================================================
//  Window Procedure & Message Dispatch
// =====================================================================================

LRESULT CALLBACK App::MainWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* self = static_cast<App*>(cs ? cs->lpCreateParams : nullptr);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self != nullptr) {
            self->hwnd_ = hwnd;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    auto* self = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self == nullptr) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    return self->HandleMessage(hwnd, msg, wParam, lParam);
}

LRESULT App::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
    switch (msg) {
        case WM_NCCALCSIZE: {
            if (wParam != 0) {
                auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
                if (params != nullptr && IsZoomed(hwnd)) {
                    RECT work{};
                    if (ComputeMonitorWorkAreaForWindow(hwnd, work)) {
                        params->rgrc[0] = work;
                    }
                }
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        case WM_NCACTIVATE: {
            if (IsIconic(hwnd)) {
                return DefWindowProcW(hwnd, msg, wParam, lParam);
            }
            return TRUE;
        }

        case WM_NCHITTEST: {
            const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            RECT wr{};
            GetWindowRect(hwnd, &wr);
            const float scale = static_cast<float>((std::max)(96U, static_cast<UINT>(GetDpiForWindow(hwnd)))) / 96.0f;

            if (!IsZoomed(hwnd)) {
                const int kBorder = (std::max)(6, static_cast<int>(std::lround(6.0f * scale)));
                const bool onLeft   = pt.x >= wr.left && pt.x < wr.left + kBorder;
                const bool onRight  = pt.x <= wr.right && pt.x > wr.right - kBorder;
                const bool onTop    = pt.y >= wr.top && pt.y < wr.top + kBorder;
                const bool onBottom = pt.y <= wr.bottom && pt.y > wr.bottom - kBorder;

                if (onTop && onLeft)     return HTTOPLEFT;
                if (onTop && onRight)    return HTTOPRIGHT;
                if (onBottom && onLeft)  return HTBOTTOMLEFT;
                if (onBottom && onRight) return HTBOTTOMRIGHT;
                if (onLeft)              return HTLEFT;
                if (onRight)             return HTRIGHT;
                if (onTop)               return HTTOP;
                if (onBottom)            return HTBOTTOM;
            }

            POINT cli = pt;
            ScreenToClient(hwnd, &cli);
            const float dipX = static_cast<float>(cli.x) / scale;
            const float dipY = static_cast<float>(cli.y) / scale;

            if (const auto* hit = renderer_.HitTestRegion(dipX, dipY)) {
                if (hit->role == HitRole::CaptionDrag) {
                    return HTCAPTION;
                }
                return HTCLIENT;
            }
            if (renderer_.IsCaptionDragZone(dipX, dipY)) {
                return HTCAPTION;
            }
            return HTCLIENT;
        }

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            if (mmi != nullptr) {
                const UINT dpi = (hwnd != nullptr) ? GetDpiForWindow(hwnd) : 96U;
                const float scale = static_cast<float>((std::max)(96U, dpi)) / 96.0f;
                mmi->ptMinTrackSize.x = static_cast<LONG>(std::lround(kMinWidthDip * scale));
                mmi->ptMinTrackSize.y = static_cast<LONG>(std::lround(kMinHeightDip * scale));
                RECT work{};
                if (ComputeMonitorWorkAreaForWindow(hwnd, work)) {
                    mmi->ptMaxPosition.x = 0;
                    mmi->ptMaxPosition.y = 0;
                    mmi->ptMaxSize.x = work.right - work.left;
                    mmi->ptMaxSize.y = work.bottom - work.top;
                }
            }
            return 0;
        }

        case WM_DPICHANGED: {
            const UINT newDpi = HIWORD(wParam);
            renderer_.SetDpi(static_cast<float>((std::max)(96U, newDpi)));
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            if (suggested != nullptr) {
                SetWindowPos(
                    hwnd, nullptr,
                    suggested->left, suggested->top,
                    suggested->right - suggested->left,
                    suggested->bottom - suggested->top,
                    SWP_NOZORDER | SWP_NOACTIVATE
                );
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_DISPLAYCHANGE: {
            model_.RefreshDevicesAndMonitors(&remapEngine_);
            SyncMonitorBoundsToEngine();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_SIZE: {
            const UINT w = LOWORD(lParam);
            const UINT h = HIWORD(lParam);
            if (wParam == SIZE_MINIMIZED) {
                windowFocused_ = false;
                model_.searchFocused = false;
                model_.inspectorFilterFocused = false;
                CancelInlineTextEdit();
                CancelInlineNumberEdit();
                UpdateTriggerSuppression();
                if (model_.settings.minimizeToTray) {
                    HideToTray(hwnd);
                } else {
                    if (animTimerActive_) {
                        KillTimer(hwnd, kAnimTimerId);
                        animTimerActive_ = false;
                    }
                    renderer_.TrimGpu();
                    StartTrimTimerIfEnabled(hwnd);
                    UpdateUiTimerCadence(hwnd);
                    UpdateTriggerPreviewState(hwnd);
                }
                return 0;
            }

            CancelTrimTimer(hwnd);
            if (w > 0U && h > 0U) {
                renderer_.Resize(w, h);
                model_.canvasScrollY    = std::clamp(model_.canvasScrollY, 0.0f, renderer_.CanvasMaxScroll());
                model_.inspectorScrollY = std::clamp(model_.inspectorScrollY, 0.0f, renderer_.InspectorMaxScroll());
            }
            if (wParam == SIZE_RESTORED && model_.settings.rememberWindowBounds) {
                SaveCurrentWindowBounds(hwnd);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_MOVE: {
            if (!IsIconic(hwnd) && !IsZoomed(hwnd) && model_.settings.rememberWindowBounds) {
                SaveCurrentWindowBounds(hwnd);
            }
            return 0;
        }

        case WM_ACTIVATE: {
            const bool active = (LOWORD(wParam) != WA_INACTIVE);
            windowFocused_ = active;
            if (!active) {
                if (model_.bindingListenRuleIdx >= 0) {
                    CancelBindingListen();
                }
                model_.searchFocused          = false;
                model_.inspectorFilterFocused = false;
                CancelInlineTextEdit();
                CancelInlineNumberEdit();
            }
            UpdateTriggerSuppression();
            UpdateUiTimerCadence(hwnd);
            UpdateTriggerPreviewState(hwnd);
            EnsureAnimTimer(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            (void)BeginPaint(hwnd, &ps);
            const UiFrameState frame = BuildFrameState(hwnd);
            renderer_.Render(frame, animator_);
            EndPaint(hwnd, &ps);
            EnsureAnimTimer(hwnd);
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (!cursorInside_) {
                cursorInside_ = true;
                TRACKMOUSEEVENT tme{ sizeof(TRACKMOUSEEVENT), TME_LEAVE, hwnd, 0 };
                (void)TrackMouseEvent(&tme);
            }
            const float scale = static_cast<float>((std::max)(96U, static_cast<UINT>(GetDpiForWindow(hwnd)))) / 96.0f;
            cursorDipX_ = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
            cursorDipY_ = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;

            if (model_.eyedropperActive) {
                eyedropperOverlay_.RefreshAtCursor();
                model_.eyedropperPreview = eyedropperOverlay_.GetLastPreviewSnapshot();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }

            if (dragRailRuleIdx_ >= 0 &&
                static_cast<size_t>(dragRailRuleIdx_) < model_.actionRailScrollX.size()) {
                const float maxRail = renderer_.ActionRailMaxScroll(dragRailRuleIdx_);
                D2D1_RECT_F sbTrack{};
                if (maxRail > 1.0f &&
                    renderer_.GetActionRailScrollbarRect(dragRailRuleIdx_, sbTrack) &&
                    sbTrack.right > sbTrack.left + 8.0f) {
                    const float trackW = sbTrack.right - sbTrack.left;
                    const float viewW = renderer_.ActionRailViewportWidth(dragRailRuleIdx_);
                    const float contentW = renderer_.ActionRailContentWidth(dragRailRuleIdx_);
                    const float ratio = (contentW > 1.0f) ? std::clamp(viewW / contentW, 0.08f, 1.0f) : 0.25f;
                    const float thumbW = (std::max)(24.0f, trackW * ratio);
                    const float travel = (std::max)(1.0f, trackW - thumbW);
                    const float t = std::clamp((cursorDipX_ - sbTrack.left - thumbW * 0.5f) / travel, 0.0f, 1.0f);
                    model_.actionRailScrollX[static_cast<size_t>(dragRailRuleIdx_)] = t * maxRail;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }

            if (panRailRuleIdx_ >= 0 &&
                static_cast<size_t>(panRailRuleIdx_) < model_.actionRailScrollX.size()) {
                const float maxRail = renderer_.ActionRailMaxScroll(panRailRuleIdx_);
                const float desired = std::clamp(panRailStartScroll_ - (cursorDipX_ - panRailStartX_), 0.0f, maxRail);
                model_.actionRailScrollX[static_cast<size_t>(panRailRuleIdx_)] = desired;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }

            if (model_.dragRuleIdx >= 0) {
                int32_t newTarget = model_.dragRuleIdx;
                for (int32_t i = 0; i < static_cast<int32_t>(model_.effectiveProfile.rules.size()); ++i) {
                    D2D1_RECT_F rc{};
                    if (renderer_.GetRuleCardRect(i, rc) &&
                        rc.bottom > rc.top &&
                        cursorDipY_ >= rc.top && cursorDipY_ <= rc.bottom) {
                        newTarget = i;
                        break;
                    }
                }
                if (newTarget != model_.dragRuleTargetIdx) {
                    model_.dragRuleTargetIdx = newTarget;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }

            if (model_.dragNodeIdx >= 0 && model_.selectedRuleIdx >= 0) {
                const auto* rule = model_.GetRule(model_.selectedRuleIdx);
                if (rule != nullptr) {
                    int32_t newNodeTarget = model_.dragNodeIdx;
                    for (int32_t i = 0; i < static_cast<int32_t>(rule->actions.size()); ++i) {
                        D2D1_RECT_F rc{};
                        if (renderer_.GetActionNodeRect(model_.selectedRuleIdx, i, rc) &&
                            rc.right > rc.left &&
                            cursorDipX_ >= rc.left && cursorDipX_ <= rc.right) {
                            newNodeTarget = i;
                            break;
                        }
                    }
                    if (newNodeTarget != model_.dragNodeTargetIdx) {
                        model_.dragNodeTargetIdx = newNodeTarget;
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                }
                return 0;
            }

            if (const auto* hit = renderer_.HitTestRegion(cursorDipX_, cursorDipY_)) {
                const bool changed = (hit->action.kind != model_.hoveredAction.kind ||
                                      hit->action.primary != model_.hoveredAction.primary ||
                                      hit->action.secondary != model_.hoveredAction.secondary ||
                                      hit->role != model_.hoveredRole);
                model_.hoveredAction = hit->action;
                model_.hoveredRole   = hit->role;
                if (changed) {
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                SetCursor(LoadCursorW(nullptr, hit->pointerCursor ? IDC_HAND : IDC_ARROW));
            } else {
                if (model_.hoveredAction.kind != ActionKind::None) {
                    model_.hoveredAction = UiAction{};
                    model_.hoveredRole   = HitRole::Action;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            }
            return 0;
        }

        case WM_MOUSELEAVE: {
            cursorInside_ = false;
            if (model_.hoveredAction.kind != ActionKind::None) {
                model_.hoveredAction = UiAction{};
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        case WM_LBUTTONDBLCLK: {
            const float scale = static_cast<float>((std::max)(96U, static_cast<UINT>(GetDpiForWindow(hwnd)))) / 96.0f;
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;

            if (const auto* hit = renderer_.HitTestRegion(dipX, dipY)) {
                if (hit->action.kind == ActionKind::RuleSelect && hit->action.primary >= 0) {
                    if (const auto* r = model_.GetRule(hit->action.primary)) {
                        BeginInlineTextEdit(0, hit->action.primary, mask::rules::Utf8ToWide(r->name));
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                }
            }
            return HandleMessage(hwnd, WM_LBUTTONDOWN, wParam, lParam);
        }

        case WM_LBUTTONDOWN: {
            SetFocus(hwnd);
            if (model_.eyedropperActive) {
                FinishTriggerEyedropperPick(hwnd);
                return 0;
            }

            const float scale = static_cast<float>((std::max)(96U, static_cast<UINT>(GetDpiForWindow(hwnd)))) / 96.0f;
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;
            const bool shift = IsKeyDown(VK_SHIFT);
            const bool ctrl  = IsKeyDown(VK_CONTROL);

            const auto* hit = renderer_.HitTestRegion(dipX, dipY);

            if (model_.bindingListenRuleIdx >= 0) {
                if (hit == nullptr ||
                    (hit->role != HitRole::CaptionClose && hit->role != HitRole::CaptionMinimize)) {
                    OnKeyCaptured(hwnd, VK_LBUTTON, true);
                    return 0;
                }
            }

            if (hit == nullptr) {
                if (model_.activePopover != PopoverKind::None) {
                    ClosePopoversAndEdits(true);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }

            lastClickedRect_ = hit->rect;

            if (hit->role == HitRole::CaptionMinimize) {
                if (model_.settings.minimizeToTray) {
                    HideToTray(hwnd);
                } else {
                    ShowWindow(hwnd, SW_MINIMIZE);
                }
                return 0;
            }
            if (hit->role == HitRole::CaptionClose) {
                DestroyWindow(hwnd);
                return 0;
            }
            if (hit->role == HitRole::SaveWorkspace) {
                if (model_.SaveToDisk()) {
                    ShowToast(hwnd, L"Workspace saved to disk.");
                } else {
                    ShowToast(hwnd, L"Failed to save workspace.v3.json.");
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (hit->role == HitRole::InspectorFilterFocus) {
                CancelInlineTextEdit();
                CancelInlineNumberEdit();
                model_.searchFocused = false;
                model_.inspectorFilterFocused = true;
                UpdateTriggerSuppression();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (hit->role == HitRole::ScrollbarActionRail && hit->action.primary >= 0) {
                const int32_t ruleIdx = hit->action.primary;
                const float maxRail = renderer_.ActionRailMaxScroll(ruleIdx);
                D2D1_RECT_F sbTrack{};
                if (maxRail > 1.0f &&
                    static_cast<size_t>(ruleIdx) < model_.actionRailScrollX.size() &&
                    renderer_.GetActionRailScrollbarRect(ruleIdx, sbTrack) &&
                    sbTrack.right > sbTrack.left + 8.0f) {
                    const float trackW = sbTrack.right - sbTrack.left;
                    const float viewW = renderer_.ActionRailViewportWidth(ruleIdx);
                    const float contentW = renderer_.ActionRailContentWidth(ruleIdx);
                    const float ratio = (contentW > 1.0f) ? std::clamp(viewW / contentW, 0.08f, 1.0f) : 0.25f;
                    const float thumbW = (std::max)(24.0f, trackW * ratio);
                    const float travel = (std::max)(1.0f, trackW - thumbW);
                    const float t = std::clamp((dipX - sbTrack.left - thumbW * 0.5f) / travel, 0.0f, 1.0f);
                    model_.actionRailScrollX[static_cast<size_t>(ruleIdx)] = t * maxRail;
                    dragRailRuleIdx_     = ruleIdx;
                    dragRailStartX_      = dipX;
                    dragRailStartScroll_ = model_.actionRailScrollX[static_cast<size_t>(ruleIdx)];
                    SetCapture(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            if (hit->role == HitRole::OpenSortFilterPopover) {
                OpenAnchoredPopover(PopoverKind::SortFilter, -1, -1);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (hit->role == HitRole::OpenAddModifierPopover) {
                model_.RefreshRunningApps(hwnd);
                OpenAnchoredPopover(PopoverKind::AddModifier, hit->action.primary, -1);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }

            if (hit->action.kind == ActionKind::RuleDragBegin && hit->action.primary >= 0) {
                model_.dragRuleIdx       = hit->action.primary;
                model_.dragRuleTargetIdx = hit->action.primary;
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (hit->action.kind == ActionKind::ActionDragBegin && hit->action.secondary >= 0) {
                model_.selectedRuleIdx   = hit->action.primary;
                model_.dragNodeIdx       = hit->action.secondary;
                model_.dragNodeTargetIdx = hit->action.secondary;
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }

            DispatchAction(hwnd, hit->action, shift, ctrl, &hit->rect, false);
            return 0;
        }

        case WM_LBUTTONUP: {
            if (dragRailRuleIdx_ >= 0) {
                dragRailRuleIdx_ = -1;
                ReleaseCapture();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (model_.dragRuleIdx >= 0) {
                const int32_t from = model_.dragRuleIdx;
                const int32_t to   = model_.dragRuleTargetIdx;
                model_.dragRuleIdx       = -1;
                model_.dragRuleTargetIdx = -1;
                ReleaseCapture();
                if (to >= 0 && from != to) {
                    DispatchAction(hwnd, UiAction{ActionKind::RuleDragDrop, from, to}, false, false);
                } else {
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            if (model_.dragNodeIdx >= 0) {
                const int32_t ruleIdx = model_.selectedRuleIdx;
                const int32_t from    = model_.dragNodeIdx;
                const int32_t to      = model_.dragNodeTargetIdx;
                model_.dragNodeIdx       = -1;
                model_.dragNodeTargetIdx = -1;
                ReleaseCapture();
                if (ruleIdx >= 0 && to >= 0 && from != to) {
                    DispatchAction(hwnd, UiAction{ActionKind::ActionDragDrop, from, to}, false, false);
                } else {
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            return 0;
        }

        case WM_RBUTTONDOWN: {
            SetFocus(hwnd);
            if (model_.eyedropperActive) {
                CancelTriggerEyedropper(hwnd);
                return 0;
            }
            if (model_.bindingListenRuleIdx >= 0) {
                OnKeyCaptured(hwnd, VK_RBUTTON, true);
                return 0;
            }
            const float scale = static_cast<float>((std::max)(96U, static_cast<UINT>(GetDpiForWindow(hwnd)))) / 96.0f;
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;
            if (const auto* hit = renderer_.HitTestRegion(dipX, dipY)) {
                lastClickedRect_ = hit->rect;
                DispatchAction(hwnd, hit->action, IsKeyDown(VK_SHIFT), IsKeyDown(VK_CONTROL), &hit->rect, true);
            } else if (model_.activePopover != PopoverKind::None) {
                ClosePopoversAndEdits(true);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        case WM_MBUTTONDOWN: {
            if (model_.bindingListenRuleIdx >= 0) {
                OnKeyCaptured(hwnd, VK_MBUTTON, true);
                return 0;
            }
            const float scale = static_cast<float>((std::max)(96U, static_cast<UINT>(GetDpiForWindow(hwnd)))) / 96.0f;
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;
            const int32_t railRule = renderer_.ActionRailRuleAt(dipX, dipY);
            if (railRule >= 0 && static_cast<size_t>(railRule) < model_.actionRailScrollX.size()) {
                const float maxRail = renderer_.ActionRailMaxScroll(railRule);
                if (maxRail > 1.0f) {
                    panRailRuleIdx_     = railRule;
                    panRailStartX_      = dipX;
                    panRailStartScroll_ = model_.actionRailScrollX[static_cast<size_t>(railRule)];
                    SetCapture(hwnd);
                }
            }
            return 0;
        }

        case WM_MBUTTONUP: {
            if (panRailRuleIdx_ >= 0) {
                panRailRuleIdx_ = -1;
                ReleaseCapture();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        case WM_CAPTURECHANGED: {
            dragRailRuleIdx_ = -1;
            panRailRuleIdx_  = -1;
            return 0;
        }

        case WM_XBUTTONDOWN: {
            if (model_.bindingListenRuleIdx >= 0) {
                const WORD xb = GET_XBUTTON_WPARAM(wParam);
                OnKeyCaptured(hwnd, (xb == XBUTTON1) ? VK_XBUTTON1 : VK_XBUTTON2, true);
                return 1;
            }
            return 0;
        }

        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            const float steps = static_cast<float>(delta) / static_cast<float>(WHEEL_DELTA);
            POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ScreenToClient(hwnd, &pt);
            const float scale = static_cast<float>((std::max)(96U, static_cast<UINT>(GetDpiForWindow(hwnd)))) / 96.0f;
            const float dipX = static_cast<float>(pt.x) / scale;
            const float dipY = static_cast<float>(pt.y) / scale;

            if (model_.inspectorOpen && renderer_.PointInInspector(dipX, dipY)) {
                model_.inspectorScrollY = std::clamp(
                    model_.inspectorScrollY - steps * 48.0f,
                    0.0f,
                    renderer_.InspectorMaxScroll()
                );
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }

            const int32_t railRule = renderer_.ActionRailRuleAt(dipX, dipY);
            if (railRule >= 0 && static_cast<size_t>(railRule) < model_.actionRailScrollX.size()) {
                const float maxRail = renderer_.ActionRailMaxScroll(railRule);
                if (maxRail > 1.0f) {
                    const float cur = model_.actionRailScrollX[static_cast<size_t>(railRule)];
                    const float desired = std::clamp(cur - steps * 72.0f, 0.0f, maxRail);
                    if (msg == WM_MOUSEHWHEEL || IsKeyDown(VK_SHIFT) || std::fabs(desired - cur) > 0.5f) {
                        model_.actionRailScrollX[static_cast<size_t>(railRule)] = desired;
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                }
            }

            model_.canvasScrollY = std::clamp(
                model_.canvasScrollY - steps * 56.0f,
                0.0f,
                renderer_.CanvasMaxScroll()
            );
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            const uint16_t rawVk = static_cast<uint16_t>(wParam & 0xFFU);
            if (model_.eyedropperActive && rawVk == VK_ESCAPE) {
                CancelTriggerEyedropper(hwnd);
                return 0;
            }
            if (model_.bindingListenRuleIdx >= 0) {
                if (rawVk == VK_ESCAPE) {
                    CancelBindingListen();
                    ShowToast(hwnd, L"Key capture cancelled.");
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else {
                    const uint16_t resolved = RefineExtendedVk(wParam, lParam);
                    OnKeyCaptured(hwnd, resolved, false);
                }
                return 0;
            }

            const bool ctrl = IsKeyDown(VK_CONTROL);
            const bool anyTextActive =
                (model_.inlineEditRuleIdx >= 0 || model_.searchFocused || model_.inspectorFilterFocused);
            if (anyTextActive) {
                std::wstring* buf = nullptr;
                size_t* caret     = nullptr;
                size_t dummyCaret = 0U;
                if (model_.inlineEditRuleIdx >= 0) {
                    buf   = &model_.inlineEditBuffer;
                    caret = &model_.inlineEditCaret;
                } else if (model_.searchFocused) {
                    buf   = &model_.searchQuery;
                    dummyCaret = buf->size();
                    caret = &dummyCaret;
                } else if (model_.inspectorFilterFocused) {
                    buf   = &model_.inspectorFilterText;
                    dummyCaret = buf->size();
                    caret = &dummyCaret;
                }

                if (rawVk == VK_ESCAPE) {
                    if (model_.inlineEditRuleIdx >= 0) CancelInlineTextEdit();
                    if (model_.searchFocused) { model_.searchQuery.clear(); model_.searchFocused = false; }
                    if (model_.inspectorFilterFocused) { model_.inspectorFilterText.clear(); model_.inspectorFilterFocused = false; }
                    UpdateTriggerSuppression();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (rawVk == VK_RETURN) {
                    if (model_.inlineEditRuleIdx >= 0) {
                        CommitInlineTextEdit(hwnd);
                    } else {
                        model_.searchFocused = false;
                        model_.inspectorFilterFocused = false;
                        UpdateTriggerSuppression();
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (ctrl && rawVk == 'V') {
                    PasteClipboardIntoActiveText(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (rawVk == VK_BACK && buf != nullptr && caret != nullptr && *caret > 0U && !buf->empty()) {
                    const size_t delPos = (std::min)(*caret, buf->size()) - 1U;
                    buf->erase(delPos, 1U);
                    *caret = delPos;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (rawVk == VK_DELETE && buf != nullptr && caret != nullptr && *caret < buf->size()) {
                    buf->erase(*caret, 1U);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (rawVk == VK_LEFT && caret != nullptr && *caret > 0U) {
                    --(*caret);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (rawVk == VK_RIGHT && buf != nullptr && caret != nullptr && *caret < buf->size()) {
                    ++(*caret);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                return 0;
            }

            if (model_.inlineNumberFieldId != 0) {
                if (rawVk == VK_ESCAPE) {
                    CancelInlineNumberEdit();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (rawVk == VK_RETURN || rawVk == VK_TAB) {
                    CommitInlineNumberEdit(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (rawVk == VK_BACK) {
                    if (model_.inlineNumberSelectAll) {
                        model_.inlineNumberBuffer.clear();
                        model_.inlineNumberCaret     = 0U;
                        model_.inlineNumberSelectAll = false;
                    } else if (model_.inlineNumberCaret > 0U && !model_.inlineNumberBuffer.empty()) {
                        const size_t pos = (std::min)(model_.inlineNumberCaret, model_.inlineNumberBuffer.size()) - 1U;
                        model_.inlineNumberBuffer.erase(pos, 1U);
                        model_.inlineNumberCaret = pos;
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (rawVk == VK_DELETE) {
                    if (model_.inlineNumberSelectAll) {
                        model_.inlineNumberBuffer.clear();
                        model_.inlineNumberCaret     = 0U;
                        model_.inlineNumberSelectAll = false;
                    } else if (model_.inlineNumberCaret < model_.inlineNumberBuffer.size()) {
                        model_.inlineNumberBuffer.erase(model_.inlineNumberCaret, 1U);
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (rawVk == VK_LEFT) {
                    model_.inlineNumberSelectAll = false;
                    if (model_.inlineNumberCaret > 0U) {
                        --model_.inlineNumberCaret;
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (rawVk == VK_RIGHT) {
                    model_.inlineNumberSelectAll = false;
                    if (model_.inlineNumberCaret < model_.inlineNumberBuffer.size()) {
                        ++model_.inlineNumberCaret;
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (rawVk == VK_HOME) {
                    model_.inlineNumberSelectAll = false;
                    model_.inlineNumberCaret     = 0U;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (rawVk == VK_END) {
                    model_.inlineNumberSelectAll = false;
                    model_.inlineNumberCaret     = model_.inlineNumberBuffer.size();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (ctrl && rawVk == 'A') {
                    model_.inlineNumberSelectAll = true;
                    model_.inlineNumberCaret     = model_.inlineNumberBuffer.size();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (ctrl && rawVk == 'V') {
                    const std::wstring clip = ReadTextFromClipboard();
                    std::wstring numClip;
                    numClip.reserve((std::min<size_t>)(clip.size(), 18U));
                    for (wchar_t c : clip) {
                        if ((c >= L'0' && c <= L'9') || c == L'.' || c == L'-') {
                            numClip.push_back(c);
                            if (numClip.size() >= 18U) {
                                break;
                            }
                        }
                    }
                    if (!numClip.empty()) {
                        if (model_.inlineNumberSelectAll) {
                            model_.inlineNumberBuffer    = numClip;
                            model_.inlineNumberCaret     = model_.inlineNumberBuffer.size();
                            model_.inlineNumberSelectAll = false;
                        } else {
                            const size_t pos = (std::min)(model_.inlineNumberCaret, model_.inlineNumberBuffer.size());
                            const size_t avail = (model_.inlineNumberBuffer.size() < 18U)
                                ? (18U - model_.inlineNumberBuffer.size())
                                : 0U;
                            if (avail > 0U) {
                                const std::wstring ins = numClip.substr(0U, avail);
                                model_.inlineNumberBuffer.insert(pos, ins);
                                model_.inlineNumberCaret = pos + ins.size();
                            }
                        }
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                }
                return 0;
            }

            // Global UI Keyboard Shortcuts
            if (ctrl && rawVk == 'F') {
                DispatchAction(hwnd, UiAction{ActionKind::SearchFocus, 0, 0}, false, true);
                return 0;
            }
            if (ctrl && rawVk == 'N') {
                DispatchAction(hwnd, UiAction{ActionKind::OpenNewRulePicker, 0, 0}, false, true);
                return 0;
            }
            if (ctrl && rawVk == 'S') {
                if (model_.SaveToDisk()) {
                    ShowToast(hwnd, L"Workspace saved to disk.");
                } else {
                    ShowToast(hwnd, L"Failed to write workspace.v3.json.");
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (ctrl && rawVk == 'Z' && model_.hasUndo) {
                if (model_.RestoreLastDeletedRule()) {
                    SyncAllEnginesFromModel();
                    ShowToast(hwnd, L"Restored deleted rule.");
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            if (rawVk == VK_ESCAPE) {
                if (model_.activePopover != PopoverKind::None || model_.showSettings ||
                    !model_.searchQuery.empty() || model_.roiPreviewRuleIdx >= 0) {
                    model_.roiPreviewRuleIdx = -1;
                    model_.roiPreviewCondIdx = -1;
                    if (model_.activePopover != PopoverKind::None) {
                        model_.activePopover = PopoverKind::None;
                    } else if (model_.showSettings) {
                        model_.showSettings = false;
                        settingsHwTabOpen_.store(false, std::memory_order_release);
                    } else {
                        model_.searchQuery.clear();
                    }
                    UpdateTriggerPreviewState(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            return 0;
        }

        case WM_CHAR: {
            const wchar_t ch = static_cast<wchar_t>(wParam);
            if (ch < 32 || ch == 127) {
                return 0;
            }
            if (model_.bindingListenRuleIdx >= 0) {
                return 0;
            }
            if (model_.inlineEditRuleIdx >= 0) {
                if (model_.inlineEditBuffer.size() < 120U) {
                    const size_t pos = (std::min)(model_.inlineEditCaret, model_.inlineEditBuffer.size());
                    model_.inlineEditBuffer.insert(pos, 1U, ch);
                    model_.inlineEditCaret = pos + 1U;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            if (model_.inlineNumberFieldId != 0) {
                if ((ch >= L'0' && ch <= L'9') || ch == L'.' || ch == L'-') {
                    if (model_.inlineNumberSelectAll) {
                        model_.inlineNumberBuffer.clear();
                        model_.inlineNumberCaret     = 0U;
                        model_.inlineNumberSelectAll = false;
                    }
                    if (model_.inlineNumberBuffer.size() < 18U) {
                        const size_t pos = (std::min)(model_.inlineNumberCaret, model_.inlineNumberBuffer.size());
                        model_.inlineNumberBuffer.insert(pos, 1U, ch);
                        model_.inlineNumberCaret = pos + 1U;
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                }
                return 0;
            }
            if (model_.searchFocused) {
                if (model_.searchQuery.size() < 64U) {
                    model_.searchQuery.push_back(ch);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            if (model_.inspectorFilterFocused) {
                if (model_.inspectorFilterText.size() < 64U) {
                    model_.inspectorFilterText.push_back(ch);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            return 0;
        }

        case WM_TIMER: {
            if (wParam == kUiTimerId) {
                OnUiTimer(hwnd);
            } else if (wParam == kAnimTimerId) {
                OnAnimTimer(hwnd);
            } else if (wParam == kBindGraceTimerId) {
                OnBindGraceTimer(hwnd);
            } else if (wParam == kTrimMemTimerId) {
                KillTimer(hwnd, kTrimMemTimerId);
                trimTimerActive_ = false;
                if (hiddenToTray_ || IsIconic(hwnd)) {
                    renderer_.TrimGpu();
                    (void)SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
                }
            } else if (wParam == kTriggerPreviewTimerId) {
                if (model_.eyedropperActive) {
                    eyedropperOverlay_.RefreshAtCursor();
                    model_.eyedropperPreview = eyedropperOverlay_.GetLastPreviewSnapshot();
                } else {
                    model_.eyedropperPreview = pixelEngine_.GetPreviewSnapshot();
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (wParam == kRadialTickTimerId) {
                if (radialOverlay_.IsVisible()) {
                    const bool keepAnimating = radialOverlay_.Tick(1.0f / 60.0f);
                    POINT pt{};
                    GetCursorPos(&pt);
                    (void)radialOverlay_.UpdatePointer(pt.x, pt.y);
                    if (!keepAnimating && !radialOverlay_.IsVisible()) {
                        KillTimer(hwnd, kRadialTickTimerId);
                        radialTimerActive_ = false;
                    }
                } else {
                    KillTimer(hwnd, kRadialTickTimerId);
                    radialTimerActive_ = false;
                }
            }
            return 0;
        }

        case WM_APP_ENGINE_STATE: {
            uiNotifyPending_.store(false, std::memory_order_release);
            UpdateTrayTooltip(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_APP_OUTPUT_STATE: {
            UpdateTrayTooltip(hwnd);
            if (model_.outputState == OutputState::Ready) {
                autoReconnectAttempts_ = 0;
                ShowToast(hwnd, L"UMDF2 virtual controllers online.");
            } else if (model_.outputState == OutputState::NotResponding) {
                ShowToast(hwnd, L"HID transport not responding — retrying...");
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_APP_TOGGLE_MACRO_SLOT: {
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_APP_RESTORE_WINDOW: {
            RestoreFromTray(hwnd);
            return 0;
        }

        case WM_APP_APPROVE_IMPORTED_CMD: {
            ProcessPendingCommandApprovals(hwnd);
            return 0;
        }

        case WM_APP_BRIDGE_NOTIFY: {
            ProcessPendingBridgeNotifications(hwnd);
            return 0;
        }

        case mask::ui::WM_APP_EYEDROPPER_PICK: {
            FinishTriggerEyedropperPick(hwnd);
            return 0;
        }

        case mask::ui::WM_APP_EYEDROPPER_CANCEL: {
            CancelTriggerEyedropper(hwnd);
            return 0;
        }

        case mask::ui::WM_APP_EYEDROPPER_PREVIEW: {
            if (model_.eyedropperActive) {
                eyedropperOverlay_.RefreshAtCursor();
                model_.eyedropperPreview = eyedropperOverlay_.GetLastPreviewSnapshot();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        case WM_APP_TRAY_ICON: {
            const UINT eventMsg = LOWORD(lParam);
            if (eventMsg == WM_LBUTTONDBLCLK || eventMsg == NIN_SELECT || eventMsg == NIN_KEYSELECT) {
                RestoreFromTray(hwnd);
            } else if (eventMsg == WM_RBUTTONUP || eventMsg == WM_CONTEXTMENU) {
                ShowTrayContextMenu(hwnd);
            }
            return 0;
        }

        case WM_WTSSESSION_CHANGE: {
            if (wParam == WTS_SESSION_LOCK && model_.settings.stopOnSessionLock) {
                sharedState_.automationPaused.store(true, std::memory_order_release);
                StopEverythingRunning();
                UpdateTrayTooltip(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        case WM_CLOSE: {
            if (model_.settings.rememberWindowBounds) {
                SaveCurrentWindowBounds(hwnd);
            }
            (void)model_.SaveToDisk();
            DestroyWindow(hwnd);
            return 0;
        }

        case WM_DESTROY: {
            eyedropperOverlay_.Stop();
            KillTimer(hwnd, kUiTimerId);
            KillTimer(hwnd, kAnimTimerId);
            KillTimer(hwnd, kBindGraceTimerId);
            KillTimer(hwnd, kTrimMemTimerId);
            KillTimer(hwnd, kTriggerPreviewTimerId);
            KillTimer(hwnd, kRadialTickTimerId);
            PostQuitMessage(0);
            return 0;
        }

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

// =====================================================================================
//  Timers, Eyedropper, Approval Mailboxes & Frame State Assembly
// =====================================================================================

void App::EnsureAnimTimer(HWND hwnd) noexcept {
    if (hwnd == nullptr || hiddenToTray_) {
        return;
    }
    const bool allowAmbient = windowFocused_ || !model_.settings.lowResourceWhenUnfocused;
    const bool transientPending = (animator_.AppOpenAlpha() < 0.999f) || animator_.HasTransientMotion();
    const bool wantsTick = allowAmbient
        ? animator_.NeedsTick(windowFocused_, !hiddenToTray_)
        : (transientPending && animator_.NeedsTick(false, !hiddenToTray_));
    if (wantsTick && !animTimerActive_) {
        animTimerActive_ = (SetTimer(hwnd, kAnimTimerId, kAnimIntervalMs, nullptr) != 0);
    } else if (!wantsTick && animTimerActive_) {
        KillTimer(hwnd, kAnimTimerId);
        animTimerActive_ = false;
    }
}

void App::UpdateUiTimerCadence(HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return;
    }
    const UINT wantMs = hiddenToTray_
        ? 0U
        : ((windowFocused_ || !model_.settings.lowResourceWhenUnfocused)
            ? kUiFocusedIntervalMs
            : kUiBackgroundIntervalMs);
    if (wantMs == uiTimerMs_) {
        return;
    }
    if (uiTimerMs_ != 0U) {
        KillTimer(hwnd, kUiTimerId);
    }
    uiTimerMs_ = wantMs;
    if (wantMs != 0U) {
        (void)SetTimer(hwnd, kUiTimerId, wantMs, nullptr);
    }
}

void App::UpdateTriggerPreviewState(HWND hwnd) noexcept {
    const bool canPreview = !hiddenToTray_ && (windowFocused_ || !model_.settings.lowResourceWhenUnfocused);
    const bool wantRoi    = canPreview && (model_.eyedropperActive || model_.roiPreviewRuleIdx >= 0);
    const bool wantAudio  = canPreview && (model_.activePopover == PopoverKind::NodeCondition || model_.inspectorOpen);

    if (wantRoi) {
        const int32_t ruleIdx = model_.eyedropperActive ? model_.eyedropperRuleIdx : model_.roiPreviewRuleIdx;
        int32_t condIdx = model_.eyedropperActive ? model_.eyedropperCondIdx : model_.roiPreviewCondIdx;
        if (condIdx < 0) condIdx = 0;

        bool sentDirectRoi = false;
        if (const auto* rule = model_.GetRule(ruleIdx)) {
            if (static_cast<size_t>(condIdx) < rule->conditions.nodes.size()) {
                const auto& cond = rule->conditions.nodes[static_cast<size_t>(condIdx)];
                if (cond.kind == mask::rules::ConditionKind::ScreenRoi) {
                    const auto& src = cond.screenRoi;
                    mask::runtime::CompiledScreenRoi previewRoi{};
                    previewRoi.roiIndex          = static_cast<uint32_t>(condIdx);
                    previewRoi.ruleIndex         = (ruleIdx >= 0) ? static_cast<uint32_t>(ruleIdx) : mask::runtime::kInvalidIndex;
                    previewRoi.colorSpace        = src.colorSpace;
                    previewRoi.matchMode         = src.matchMode;
                    previewRoi.matchRule         = src.matchRule;
                    previewRoi.anchor            = src.anchor;
                    previewRoi.offsetX           = src.offsetX;
                    previewRoi.offsetY           = src.offsetY;
                    previewRoi.radiusPx          = (std::min<uint8_t>)(src.radiusPx, 16U);
                    previewRoi.monitorIndex      = (std::min<uint8_t>)(src.monitorIndex, 7U);
                    previewRoi.templateSize      = (src.templateSize == 32U) ? 32U : 16U;
                    previewRoi.persistenceFrames = (std::max<uint32_t>)(src.persistenceFrames, 1U);
                    const double dMs = (std::isfinite(src.reactionDelayMs) && src.reactionDelayMs > 0.0) ? src.reactionDelayMs : 0.0;
                    const double jMs = (std::isfinite(src.reactionJitterMs) && src.reactionJitterMs > 0.0) ? src.reactionJitterMs : 0.0;
                    previewRoi.reactionDelayUs   = static_cast<uint64_t>(std::llround(std::clamp(dMs * 1000.0, 0.0, 3'600'000'000.0)));
                    previewRoi.reactionJitterUs  = static_cast<uint64_t>(std::llround(std::clamp(jMs * 1000.0, 0.0, 3'600'000'000.0)));
                    for (int c = 0; c < 3; ++c) {
                        previewRoi.targetColor[c] = std::isfinite(src.targetColor[c]) ? src.targetColor[c] : 0.0f;
                        previewRoi.tolerance[c]   = (std::isfinite(src.tolerance[c]) && src.tolerance[c] >= 0.0f)
                            ? src.tolerance[c] : 0.0f;
                    }
                    pixelEngine_.SetPreviewRoiTarget(true, previewRoi);
                    previewActiveSent_ = true;
                    previewCondSent_   = condIdx;
                    sentDirectRoi      = true;
                }
            }
        }
        if (!sentDirectRoi && previewActiveSent_) {
            pixelEngine_.SetPreviewRoiTarget(false, mask::runtime::CompiledScreenRoi{});
            previewActiveSent_ = false;
            previewCondSent_   = -1;
        }
    } else if (previewActiveSent_) {
        pixelEngine_.SetPreviewRoiTarget(false, mask::runtime::CompiledScreenRoi{});
        previewActiveSent_ = false;
        previewCondSent_   = -1;
    }

    if (wantAudio != audioPreviewSent_) {
        audioEngine_.SetPreviewActive(wantAudio);
        audioPreviewSent_ = wantAudio;
    }

    const UINT wantMs = (!canPreview)
        ? 0U
        : (model_.eyedropperActive ? kTrigDropperIntervalMs : (wantRoi || wantAudio ? kTrigLiveIntervalMs : 0U));
    if (hwnd != nullptr && wantMs != triggerPreviewTimerMs_) {
        if (triggerPreviewTimerMs_ != 0U) {
            KillTimer(hwnd, kTriggerPreviewTimerId);
        }
        triggerPreviewTimerMs_ = wantMs;
        if (wantMs != 0U) {
            (void)SetTimer(hwnd, kTriggerPreviewTimerId, wantMs, nullptr);
        }
    }
}

void App::OnAnimTimer(HWND hwnd) noexcept {
    const bool allowAmbient = windowFocused_ || !model_.settings.lowResourceWhenUnfocused;
    const bool transientPending = (animator_.AppOpenAlpha() < 0.999f) || animator_.HasTransientMotion();
    if (hiddenToTray_ || (!allowAmbient && !transientPending)) {
        KillTimer(hwnd, kAnimTimerId);
        animTimerActive_ = false;
        return;
    }
    const double nowSec = static_cast<double>(GetTickCount64()) * 0.001;
    const bool anyActive = animator_.Tick(nowSec, allowAmbient, !hiddenToTray_);
    int32_t finishedRule = -1;
    if (animator_.ConsumeFinishedDelete(finishedRule)) {
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    if (anyActive) {
        InvalidateRect(hwnd, nullptr, FALSE);
    } else {
        KillTimer(hwnd, kAnimTimerId);
        animTimerActive_ = false;
    }
}

void App::OnUiTimer(HWND hwnd) noexcept {
    bool needsPaint = false;

    const size_t prevInspSize = model_.inspectorHistory.size();
    model_.DrainInspectorEvents();
    if (model_.inspectorOpen && !model_.inspectorPaused && model_.inspectorHistory.size() != prevInspSize) {
        needsPaint = true;
    }

    const bool pausedNow = sharedState_.automationPaused.load(std::memory_order_acquire);
    if (pausedNow != lastObservedPaused_) {
        lastObservedPaused_ = pausedNow;
        UpdateTrayTooltip(hwnd);
        needsPaint = true;
    }

    const uint32_t layerMaskNow = sharedState_.activeLayerMask.load(std::memory_order_acquire);
    if (layerMaskNow != lastObservedLayerMask_) {
        lastObservedLayerMask_ = layerMaskNow;
        needsPaint = true;
    }

    if (model_.recordingActive) {
        const size_t recCnt = recorder_.CapturedEventCount();
        if (recCnt != lastRecordedCount_) {
            lastRecordedCount_ = recCnt;
            needsPaint = true;
        }
    }

    const uint64_t activeSlotNow = activeRuleMask_.load(std::memory_order_acquire);
    if (activeSlotNow != lastUiTelemetrySeq_) {
        lastUiTelemetrySeq_ = activeSlotNow;
        needsPaint = true;
    }

    const ULONGLONG now = GetTickCount64();
    if (model_.toast[0] != L'\0' && model_.toastTick != 0 && (now - model_.toastTick) >= kToastLifetimeMs) {
        model_.ClearToast();
        needsPaint = true;
    }

    if (model_.saveState == SaveState::Pending &&
        model_.lastChangeTick != 0 &&
        (now - model_.lastChangeTick) >= model_.settings.autosaveDelayMs) {
        (void)model_.SaveToDisk();
        needsPaint = true;
    }

    if (model_.outputState == OutputState::NotResponding &&
        autoReconnectAttempts_ < 3 &&
        now >= nextAutoReconnectTick_ &&
        !outputWorkerBusy_.load(std::memory_order_acquire)) {
        ++autoReconnectAttempts_;
        nextAutoReconnectTick_ = now + 4000ULL;
        StartOutputWorker();
    }

    if (needsPaint && !hiddenToTray_) {
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void App::SaveCurrentWindowBounds(HWND hwnd) noexcept {
    if (hwnd == nullptr || IsIconic(hwnd) || IsZoomed(hwnd)) {
        return;
    }
    RECT wr{};
    if (GetWindowRect(hwnd, &wr)) {
        model_.settings.windowX = wr.left;
        model_.settings.windowY = wr.top;
        model_.settings.windowW = wr.right - wr.left;
        model_.settings.windowH = wr.bottom - wr.top;
    }
}

UiFrameState App::BuildFrameState(HWND hwnd) noexcept {
    UiFrameState fs{};
    fs.workspace        = &model_.workspace;
    fs.effectiveProfile = &model_.effectiveProfile;
    fs.settings         = &model_.settings;
    fs.sharedState      = &sharedState_;

    const size_t ruleCount = model_.effectiveProfile.rules.size();
    activeRuleFlagsBuf_.resize(ruleCount, 0U);
    matchedCondFlagsBuf_.resize(ruleCount, 0U);
    const uint64_t firingMask = activeRuleMask_.load(std::memory_order_acquire);
    for (size_t i = 0U; i < ruleCount; ++i) {
        activeRuleFlagsBuf_[i]  = (i < 64U && ((firingMask >> i) & 1ULL) != 0ULL) ? 1U : 0U;
        matchedCondFlagsBuf_[i] = 0U;
    }

    if (const auto snap = snapshotHolder_.AcquireSnapshot()) {
        for (const auto& rule : snap->rules) {
            if (rule.sourceRuleIndex >= matchedCondFlagsBuf_.size()) {
                continue;
            }
            const uint32_t condCount = (std::min<uint32_t>)(rule.conditionCount, 8U);
            for (uint32_t ci = 0U; ci < condCount; ++ci) {
                const uint32_t absCondIdx = rule.firstConditionIdx + ci;
                if (absCondIdx >= snap->conditions.size()) {
                    break;
                }
                const auto& cc = snap->conditions[absCondIdx];
                if (cc.kind == mask::rules::ConditionKind::ScreenRoi &&
                    cc.screenRoiIndex != mask::runtime::kInvalidIndex &&
                    snapshotHolder_.IsScreenRoiMatched(snap->generation, cc.screenRoiIndex)) {
                    matchedCondFlagsBuf_[rule.sourceRuleIndex] = static_cast<uint8_t>(
                        matchedCondFlagsBuf_[rule.sourceRuleIndex] | static_cast<uint8_t>(1U << ci));
                }
            }
        }
    }

    fs.enginePaused          = sharedState_.automationPaused.load(std::memory_order_acquire);
    fs.safeStopReason        = sharedState_.safeStopReason.load(std::memory_order_acquire);
    fs.isElevated            = model_.processElevated;
    fs.umdf2Installed        = model_.driverInstalled;
    fs.umdf2Live             = (model_.outputState == OutputState::Ready);
    fs.mouseTransportIdx     = model_.mouseTransportIdx;
    fs.kbTransportIdx        = model_.kbTransportIdx;
    fs.gamepadTransportIdx   = model_.gamepadTransportIdx;
    fs.activeLayerMask       = sharedState_.activeLayerMask.load(std::memory_order_acquire);
    fs.tscFreqHz             = timingEngine_.GetTscFrequencyHz();
    fs.watchdogArmed         = (watchdog_ != nullptr);
    fs.simulateOnly          = sharedState_.simulateOnly.load(std::memory_order_acquire);
    fs.recordingActive       = model_.recordingActive;
    fs.recordingRuleIdx      = model_.recordingRuleIdx;
    fs.recordedEventCount    = recorder_.CapturedEventCount();
    fs.eyedropperActive      = model_.eyedropperActive;
    fs.pauseHotkeyLabel      = NameOf(model_.settings.pauseHotkeyVk).text;
    fs.activeRuleMask        = firingMask;
    fs.activeRuleFlags       = activeRuleFlagsBuf_.empty() ? nullptr : activeRuleFlagsBuf_.data();
    fs.activeRuleFlagCount   = activeRuleFlagsBuf_.size();
    fs.matchedCondFlags      = matchedCondFlagsBuf_.empty() ? nullptr : matchedCondFlagsBuf_.data();
    fs.matchedCondFlagCount  = matchedCondFlagsBuf_.size();

    fs.roiPreview          = model_.eyedropperPreview;
    fs.roiPreviewRuleIdx   = model_.roiPreviewRuleIdx;
    fs.roiPreviewCondIdx   = model_.roiPreviewCondIdx;
    for (size_t i = 0U; i < 4U; ++i) {
        fs.audioDbX100[i] = sharedState_.audioPeakDbX100[i].load(std::memory_order_relaxed);
    }

    fs.inspectorEvents        = model_.inspectorHistory.empty() ? nullptr : model_.inspectorHistory.data();
    fs.inspectorEventCount    = model_.inspectorHistory.size();
    fs.physicalDevices        = model_.physicalDevices.data();
    fs.physicalDeviceCount    = static_cast<size_t>((std::max)(0, model_.physicalDeviceCount));
    fs.monitors               = model_.monitors.data();
    fs.monitorCount           = static_cast<size_t>((std::max)(0, model_.monitorCount));
    fs.runningApps            = model_.runningApps.empty() ? nullptr : model_.runningApps.data();
    fs.runningAppCount        = model_.runningApps.size();
    fs.lastSelfTestOutput     = model_.lastSelfTestOutput;
    fs.lastBenchOutput        = model_.lastBenchOutput;
    fs.unsavedChanges         = (model_.saveState == SaveState::Pending);
    fs.saveFailed             = (model_.saveState == SaveState::Failed);
    fs.statusToast            = model_.toast;
    fs.statusToastAction      = model_.toastAction;
    fs.statusToastActionLabel = model_.toastActionLabel;
    fs.toastAlpha             = (model_.toast[0] != L'\0') ? 1.0f : 0.0f;

    fs.filterCategory      = model_.filterCategory;
    fs.sortOrder           = model_.sortOrder;
    fs.filterEnabledOnly   = model_.filterEnabledOnly;
    fs.filterDeviceId      = model_.filterDeviceId;
    fs.searchQuery         = model_.searchQuery;
    fs.searchFocused       = model_.searchFocused;
    fs.layerFilterIdx      = model_.layerFilterIdx;
    fs.ruleViewMode        = model_.ruleViewMode;
    fs.keymapSelectedLayer = model_.keymapSelectedLayer;
    fs.keymapSelectedVk    = model_.keymapSelectedVk;

    fs.inspectorOpen          = model_.inspectorOpen;
    fs.inspectorPaused        = model_.inspectorPaused;
    fs.inspectorMatchedOnly   = model_.inspectorMatchedOnly;
    fs.inspectorFilterText    = model_.inspectorFilterText;
    fs.inspectorFilterFocused = model_.inspectorFilterFocused;
    fs.inspectorSelectedRow   = model_.inspectorSelectedRow;

    fs.settingsOpen        = model_.showSettings;
    fs.settingsActiveTab   = model_.settingsTab;

    fs.activePopover       = model_.activePopover;
    fs.popoverRuleIdx      = model_.popoverRuleIdx;
    fs.popoverNodeIdx      = model_.popoverNodeIdx;
    fs.popoverAnchorRect   = model_.popoverAnchorRect;
    fs.selectedRuleIdx     = model_.selectedRuleIdx;
    fs.selectedNodeIdx     = model_.selectedNodeIdx;

    fs.inlineEditRuleIdx    = model_.inlineEditRuleIdx;
    fs.inlineEditTargetKind = model_.inlineEditTargetKind;
    fs.inlineEditBuffer     = model_.inlineEditBuffer;
    fs.inlineEditCaret      = model_.inlineEditCaret;

    fs.inlineNumberFieldId   = model_.inlineNumberFieldId;
    fs.inlineNumberRuleIdx   = model_.inlineNumberRuleIdx;
    fs.inlineNumberNodeIdx   = model_.inlineNumberNodeIdx;
    fs.inlineNumberBuffer    = model_.inlineNumberBuffer;
    fs.inlineNumberCaret     = model_.inlineNumberCaret;
    fs.inlineNumberSelectAll = model_.inlineNumberSelectAll;

    fs.bindingListenRuleIdx = model_.bindingListenRuleIdx;
    fs.bindingListenNodeIdx = model_.bindingListenNodeIdx;

    fs.dragRuleIdx         = model_.dragRuleIdx;
    fs.dragRuleTargetIdx   = model_.dragRuleTargetIdx;
    fs.dragNodeIdx         = model_.dragNodeIdx;
    fs.dragNodeTargetIdx   = model_.dragNodeTargetIdx;

    fs.hoveredAction       = model_.hoveredAction;
    fs.hoveredRole         = model_.hoveredRole;
    fs.cursorX             = cursorDipX_;
    fs.cursorY             = cursorDipY_;
    fs.cursorInside        = cursorInside_;
    fs.windowFocused       = windowFocused_;

    RECT cli{};
    if (hwnd != nullptr && GetClientRect(hwnd, &cli)) {
        fs.windowPixelW = static_cast<UINT>((std::max)(1L, cli.right - cli.left));
        fs.windowPixelH = static_cast<UINT>((std::max)(1L, cli.bottom - cli.top));
    }
    fs.windowDpi           = renderer_.Dpi();

    fs.canvasScrollY       = model_.canvasScrollY;
    fs.actionRailScrollX   = model_.actionRailScrollX;
    fs.inspectorScrollY    = model_.inspectorScrollY;

    fs.pendingDeleteConfirm = model_.pendingDeleteConfirm;
    fs.pendingResetConfirm  = model_.pendingResetConfirm;
    fs.radialHoverSlice     = model_.radialHoverSlice;
    return fs;
}

void App::PasteClipboardIntoActiveText(HWND hwnd) noexcept {
    (void)hwnd;
    const std::wstring clip = ReadTextFromClipboard();
    if (clip.empty()) {
        return;
    }

    std::wstring clean;
    clean.reserve((std::min<size_t>)(clip.size(), 96U));
    for (wchar_t c : clip) {
        if (c == L'\r' || c == L'\n') break;
        if (c >= 32 && c != 127) clean.push_back(c);
        if (clean.size() >= 96U) break;
    }
    if (clean.empty()) {
        return;
    }

    if (model_.inlineEditRuleIdx >= 0) {
        const size_t pos = (std::min)(model_.inlineEditCaret, model_.inlineEditBuffer.size());
        model_.inlineEditBuffer.insert(pos, clean);
        model_.inlineEditCaret = pos + clean.size();
    } else if (model_.searchFocused) {
        model_.searchQuery += clean;
        if (model_.searchQuery.size() > 64U) model_.searchQuery.resize(64U);
    } else if (model_.inspectorFilterFocused) {
        model_.inspectorFilterText += clean;
        if (model_.inspectorFilterText.size() > 64U) model_.inspectorFilterText.resize(64U);
    }
}

void App::SampleTriggerEyedropperLoupe(int32_t cx, int32_t cy) noexcept {
    mask::triggers::ColorTriggerPreviewSnapshot snap{};
    snap.isArmed = true;
    snap.sampleX = cx;
    snap.sampleY = cy;

    HDC hdc = GetDC(nullptr);
    if (hdc != nullptr) {
        HDC memDc = CreateCompatibleDC(hdc);
        if (memDc != nullptr) {
            constexpr int kLoupe = mask::triggers::ColorTriggerPreviewSnapshot::kLoupeSize;
            constexpr int kHalf  = kLoupe / 2;
            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth       = kLoupe;
            bmi.bmiHeader.biHeight      = -kLoupe;
            bmi.bmiHeader.biPlanes      = 1;
            bmi.bmiHeader.biBitCount    = 32;
            bmi.bmiHeader.biCompression = BI_RGB;

            uint32_t* pixels = nullptr;
            HBITMAP bmp = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, reinterpret_cast<void**>(&pixels), nullptr, 0U);
            if (bmp != nullptr && pixels != nullptr) {
                HGDIOBJ oldBmp = SelectObject(memDc, bmp);
                (void)BitBlt(memDc, 0, 0, kLoupe, kLoupe, hdc, cx - kHalf, cy - kHalf, SRCCOPY);
                for (int y = 0; y < kLoupe; ++y) {
                    for (int x = 0; x < kLoupe; ++x) {
                        const uint32_t bgra = pixels[y * kLoupe + x];
                        snap.loupePixels[y * kLoupe + x]    = bgra & 0x00FFFFFFU;
                        snap.loupeMatchMask[y * kLoupe + x] = 1U;
                    }
                }
                const uint32_t centerRgb = snap.loupePixels[kHalf * kLoupe + kHalf];
                snap.sampledR = static_cast<uint8_t>((centerRgb >> 16U) & 0xFFU);
                snap.sampledG = static_cast<uint8_t>((centerRgb >> 8U) & 0xFFU);
                snap.sampledB = static_cast<uint8_t>(centerRgb & 0xFFU);
                SelectObject(memDc, oldBmp);
                DeleteObject(bmp);
            }
            DeleteDC(memDc);
        }
        ReleaseDC(nullptr, hdc);
    }
    model_.eyedropperPreview = snap;
}

void App::CancelTriggerEyedropper(HWND hwnd) noexcept {
    eyedropperOverlay_.Stop();
    model_.eyedropperActive          = false;
    model_.eyedropperRuleIdx         = -1;
    model_.eyedropperCondIdx         = -1;
    model_.eyedropperCaptureTemplate = false;
    UpdateTriggerSuppression();
    UpdateTriggerPreviewState(hwnd);
    if (hwnd != nullptr && IsWindow(hwnd)) {
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void App::FinishTriggerEyedropperPick(HWND hwnd) noexcept {
    int32_t px = 0;
    int32_t py = 0;
    uint8_t r  = 0U;
    uint8_t g  = 0U;
    uint8_t b  = 0U;
    if (eyedropperOverlay_.GetLastPickResult(px, py, r, g, b)) {
        model_.eyedropperPreview = eyedropperOverlay_.GetLastPreviewSnapshot();
    } else {
        POINT pt{};
        GetCursorPos(&pt);
        px = pt.x;
        py = pt.y;
        SampleTriggerEyedropperLoupe(px, py);
        r = model_.eyedropperPreview.sampledR;
        g = model_.eyedropperPreview.sampledG;
        b = model_.eyedropperPreview.sampledB;
    }
    eyedropperOverlay_.Stop();

    const int32_t rIdx = model_.eyedropperRuleIdx;
    const int32_t cIdx = model_.eyedropperCondIdx;
    const bool isTpl   = model_.eyedropperCaptureTemplate;

    if (auto* rule = model_.MutableRule(rIdx)) {
        if (cIdx >= 0 && static_cast<size_t>(cIdx) < rule->conditions.nodes.size()) {
            auto& cond = rule->conditions.nodes[static_cast<size_t>(cIdx)];
            if (cond.kind == mask::rules::ConditionKind::ScreenRoi) {
                cond.screenRoi.anchor         = mask::rules::RoiAnchor::Fixed;
                cond.screenRoi.offsetX        = px;
                cond.screenRoi.offsetY        = py;
                mask::triggers::PixelTriggerEngine::RgbToTargetColor(
                    cond.screenRoi.colorSpace, r, g, b, cond.screenRoi.targetColor);

                std::array<mask::triggers::MonitorInfoEntry, 8> mons{};
                const int monCount = mask::triggers::PixelTriggerEngine::EnumerateMonitors(mons);
                int monIdx = 0;
                if (monCount > 0) {
                    int64_t bestDistSq = (std::numeric_limits<int64_t>::max)();
                    for (int i = 0; i < monCount; ++i) {
                        const auto& m = mons[static_cast<size_t>(i)];
                        const int32_t right  = m.left + m.width;
                        const int32_t bottom = m.top + m.height;
                        if (px >= m.left && px < right && py >= m.top && py < bottom) {
                            monIdx = i;
                            break;
                        }
                        const int32_t cx = std::clamp(px, m.left, (std::max)(m.left, right - 1));
                        const int32_t cy = std::clamp(py, m.top, (std::max)(m.top, bottom - 1));
                        const int64_t dx = static_cast<int64_t>(px) - cx;
                        const int64_t dy = static_cast<int64_t>(py) - cy;
                        const int64_t distSq = dx * dx + dy * dy;
                        if (distSq < bestDistSq) {
                            bestDistSq = distSq;
                            monIdx = i;
                        }
                    }
                }
                cond.screenRoi.monitorIndex = static_cast<uint8_t>(std::clamp(monIdx, 0, 7));

                if (isTpl) {
                    const uint8_t tplSz = (cond.screenRoi.templateSize == 32U) ? 32U : 16U;
                    cond.screenRoi.matchMode    = mask::rules::RoiMatchMode::TemplateSad;
                    cond.screenRoi.templateSize = tplSz;
                    (void)pixelEngine_.CaptureGrayscaleTemplateFromScreen(
                        px, py, tplSz, cond.screenRoi.templatePixels);
                }
            }
        }
    }

    model_.eyedropperActive          = false;
    model_.eyedropperRuleIdx         = -1;
    model_.eyedropperCondIdx         = -1;
    model_.eyedropperCaptureTemplate = false;
    UpdateTriggerSuppression();
    model_.MarkDirty();
    SyncAllEnginesFromModel();
    UpdateTriggerPreviewState(hwnd);

    wchar_t msg[128]{};
    swprintf_s(msg, L"%ls at (%ld, %ld)",
               isTpl ? L"Captured template ROI" : L"Captured target pixel",
               static_cast<long>(px), static_cast<long>(py));
    ShowToast(hwnd, msg);
    InvalidateRect(hwnd, nullptr, FALSE);
}

void App::QueueCommandApproval(
    uint8_t slotIdx,
    uint16_t stepIdx,
    bool isShell,
    const wchar_t* text
) noexcept {
    PendingCommandApproval item{};
    item.slotIdx = slotIdx;
    item.stepIdx = stepIdx;
    item.isShell = isShell;
    if (text != nullptr) {
        wcsncpy_s(item.text, text, _TRUNCATE);
    }

    AcquireSRWLockExclusive(&approvalLock_);
    if (approvalCount_ < approvalQueue_.size()) {
        approvalQueue_[approvalTail_] = item;
        approvalTail_ = (approvalTail_ + 1U) % approvalQueue_.size();
        ++approvalCount_;
    }
    ReleaseSRWLockExclusive(&approvalLock_);

    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        PostMessageW(hwnd_, WM_APP_APPROVE_IMPORTED_CMD, 0, 0);
    }
}

void App::ProcessPendingCommandApprovals(HWND hwnd) noexcept {
    if (commandApprovalDialogActive_) {
        return;
    }
    commandApprovalDialogActive_ = true;

    for (;;) {
        PendingCommandApproval item{};
        bool hasItem = false;
        AcquireSRWLockExclusive(&approvalLock_);
        if (approvalCount_ > 0U) {
            item = approvalQueue_[approvalHead_];
            approvalHead_ = (approvalHead_ + 1U) % approvalQueue_.size();
            --approvalCount_;
            hasItem = true;
        }
        ReleaseSRWLockExclusive(&approvalLock_);
        if (!hasItem) {
            break;
        }

        if (!model_.settings.promptUntrustedCommands) {
            seqEngine_.ResolveCommandApproval(item.slotIdx, true);
            continue;
        }

        wchar_t body[768]{};
        swprintf_s(
            body,
            L"An imported rule wants to execute an unverified %ls:\n\n%ls\n\nAllow and mark trusted?",
            item.isShell ? L"command" : L"application",
            item.text[0] != L'\0' ? item.text : L"(empty)"
        );
        const int res = MessageBoxW(
            hwnd,
            body,
            L"Mask Security Check \u2014 Untrusted Imported Command",
            MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_TOPMOST
        );
        const bool approved = (res == IDYES);
        seqEngine_.ResolveCommandApproval(item.slotIdx, approved);
    }

    commandApprovalDialogActive_ = false;
}

void App::QueueBridgeUiNotification(
    const mask::runtime::RuntimeBridgeCommand& cmd,
    const char* resolvedText
) noexcept {
    PendingBridgeUiMsg msg{};
    msg.kind          = cmd.kind;
    msg.ruleIndex     = cmd.ruleIndex;
    msg.resourceIndex = cmd.resourceIndex;
    if (resolvedText != nullptr) {
        strncpy_s(msg.text, resolvedText, _TRUNCATE);
    }

    AcquireSRWLockExclusive(&bridgeUiLock_);
    if (bridgeUiCount_ < bridgeUiQueue_.size()) {
        bridgeUiQueue_[bridgeUiTail_] = msg;
        bridgeUiTail_ = (bridgeUiTail_ + 1U) % bridgeUiQueue_.size();
        ++bridgeUiCount_;
    }
    ReleaseSRWLockExclusive(&bridgeUiLock_);

    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        PostMessageW(hwnd_, WM_APP_BRIDGE_NOTIFY, 0, 0);
    }
}

void App::ProcessPendingBridgeNotifications(HWND hwnd) noexcept {
    for (;;) {
        PendingBridgeUiMsg item{};
        bool hasItem = false;
        AcquireSRWLockExclusive(&bridgeUiLock_);
        if (bridgeUiCount_ > 0U) {
            item = bridgeUiQueue_[bridgeUiHead_];
            bridgeUiHead_ = (bridgeUiHead_ + 1U) % bridgeUiQueue_.size();
            --bridgeUiCount_;
            hasItem = true;
        }
        ReleaseSRWLockExclusive(&bridgeUiLock_);
        if (!hasItem) {
            break;
        }

        switch (item.kind) {
            case mask::runtime::RuntimeBridgeKind::SwitchProfile: {
                const std::string target(item.text);
                for (size_t i = 0U; i < model_.workspace.profiles.size(); ++i) {
                    if (model_.workspace.profiles[i].profileId == target ||
                        model_.workspace.profiles[i].name == target) {
                        if (model_.SetActiveProfile(i)) {
                            SyncAllEnginesFromModel();
                            const std::wstring wname = mask::rules::Utf8ToWide(model_.workspace.profiles[i].name);
                            wchar_t tmsg[128]{};
                            swprintf_s(tmsg, L"Switched profile: %ls", wname.c_str());
                            ShowToast(hwnd, tmsg);
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                        break;
                    }
                }
                break;
            }
            case mask::runtime::RuntimeBridgeKind::RadialMenu: {
                const int32_t rIdx = (item.ruleIndex != mask::runtime::kInvalidIndex)
                    ? static_cast<int32_t>(item.ruleIndex)
                    : model_.selectedRuleIdx;
                if (const auto* r = model_.GetRule(rIdx)) {
                    for (int32_t ai = 0; ai < static_cast<int32_t>(r->actions.size()); ++ai) {
                        if (r->actions[static_cast<size_t>(ai)].kind == mask::rules::ActionNodeKind::RadialMenu) {
                            OpenRadialForRuleAction(hwnd, rIdx, ai);
                            break;
                        }
                    }
                }
                break;
            }
            case mask::runtime::RuntimeBridgeKind::FeedbackAudio: {
                PlayFeedbackTone(true);
                break;
            }
            case mask::runtime::RuntimeBridgeKind::FeedbackToast: {
                const std::wstring wtext = mask::rules::Utf8ToWide(item.text);
                ShowToast(hwnd, wtext.empty() ? L"Rule executed." : wtext.c_str());
                break;
            }
            default:
                break;
        }
    }
}

} // namespace mask::app
