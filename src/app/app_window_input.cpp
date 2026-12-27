// Win32 message procedure, pointer hit-testing, divider/slider/palette drags,
// keyboard shortcuts, and IME/text-edit input routing for mask::app::App.

#include "app/app.hpp"

#include <windowsx.h>
#include <shellapi.h>
#include <wtsapi32.h>

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <cwctype>
#include <string_view>

namespace mask::app {

namespace {

[[nodiscard]] bool IsKeyDown(int vk) noexcept {
    return (GetKeyState(vk) & 0x8000) != 0;
}

[[nodiscard]] bool PointInRect(float x, float y, const D2D1_RECT_F& r) noexcept {
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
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

void ApplyWinCursor(mask::ui::HitCursor cur) noexcept {
    const wchar_t* id = IDC_ARROW;
    switch (cur) {
        case mask::ui::HitCursor::Hand:    id = IDC_HAND; break;
        case mask::ui::HitCursor::IBeam:   id = IDC_IBEAM; break;
        case mask::ui::HitCursor::SizeWE:  id = IDC_SIZEWE; break;
        case mask::ui::HitCursor::SizeAll: id = IDC_SIZEALL; break;
        case mask::ui::HitCursor::Cross:   id = IDC_CROSS; break;
        default:                           id = IDC_ARROW; break;
    }
    SetCursor(LoadCursorW(nullptr, id));
}

[[nodiscard]] bool MatchesQuickAdd(const mask::graph::NodeDesc& d, const std::wstring& needleLower) {
    if (needleLower.empty()) {
        return true;
    }
    auto contains = [&](std::wstring_view hay) -> bool {
        std::wstring low;
        low.reserve(hay.size());
        for (wchar_t c : hay) {
            low.push_back(static_cast<wchar_t>(std::towlower(c)));
        }
        return low.find(needleLower) != std::wstring::npos;
    };
    if (d.paletteName != nullptr && contains(d.paletteName)) return true;
    if (d.titlePrefix != nullptr && contains(d.titlePrefix)) return true;
    if (d.blurb != nullptr && contains(d.blurb)) return true;
    if (contains(mask::graph::CategoryLabel(d.category))) return true;
    if (d.typeKey != nullptr) {
        std::wstring wk;
        for (const char* p = d.typeKey; *p != '\0'; ++p) {
            wk.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*p)));
        }
        if (contains(wk)) return true;
    }
    return false;
}

} // namespace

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

        case WM_NCACTIVATE:
            return IsIconic(hwnd) ? DefWindowProcW(hwnd, msg, wParam, lParam) : TRUE;

        case WM_NCHITTEST: {
            const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            RECT wr{};
            GetWindowRect(hwnd, &wr);
            const float effScale = (std::max)(0.5f, canvas_.EffectiveScale());

            if (!IsZoomed(hwnd)) {
                const int border = (std::max)(6, static_cast<int>(std::lround(6.0f * effScale)));
                const bool onL = pt.x >= wr.left && pt.x < wr.left + border;
                const bool onR = pt.x <= wr.right && pt.x > wr.right - border;
                const bool onT = pt.y >= wr.top && pt.y < wr.top + border;
                const bool onB = pt.y <= wr.bottom && pt.y > wr.bottom - border;
                if (onT && onL) return HTTOPLEFT;
                if (onT && onR) return HTTOPRIGHT;
                if (onB && onL) return HTBOTTOMLEFT;
                if (onB && onR) return HTBOTTOMRIGHT;
                if (onL)        return HTLEFT;
                if (onR)        return HTRIGHT;
                if (onT)        return HTTOP;
                if (onB)        return HTBOTTOM;
            }

            POINT cli = pt;
            ScreenToClient(hwnd, &cli);
            const float dipX = static_cast<float>(cli.x) / effScale;
            const float dipY = static_cast<float>(cli.y) / effScale;

            if (!settingsOpen_ && !dropdown_.open && shellState_.popover == mask::ui::Popover::None &&
                dipY >= 0.0f && dipY < mask::ui::metrics::kTopBarH) {
                const auto* hit = hits_.Test(dipX, dipY);
                if (hit == nullptr || hit->kind == mask::ui::HitKind::Passive) {
                    return HTCAPTION;
                }
            }
            return HTCLIENT;
        }

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            if (mmi != nullptr) {
                const float effScale = (std::max)(0.5f, canvas_.EffectiveScale());
                mmi->ptMinTrackSize.x = static_cast<LONG>(std::lround(kMinWidthDip * effScale));
                mmi->ptMinTrackSize.y = static_cast<LONG>(std::lround(kMinHeightDip * effScale));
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
            canvas_.SetDpi(static_cast<float>((std::max)(96U, static_cast<UINT>(HIWORD(wParam)))));
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            if (suggested != nullptr) {
                SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                             suggested->right - suggested->left,
                             suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_DISPLAYCHANGE:
            model_.RefreshDevicesAndMonitors(&remapEngine_);
            SyncMonitorBoundsToEngine();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;

        case WM_SIZE: {
            const UINT w = LOWORD(lParam);
            const UINT h = HIWORD(lParam);
            if (wParam == SIZE_MINIMIZED) {
                windowFocused_ = false;
                CancelTextEdit(hwnd);
                CancelKeyCapture(hwnd);
                if (model_.settings.minimizeToTray) {
                    HideToTray(hwnd);
                } else {
                    if (animTimerActive_) {
                        KillTimer(hwnd, kAnimTimerId);
                        animTimerActive_ = false;
                    }
                    canvas_.TrimGpu();
                    StartTrimTimerIfEnabled(hwnd);
                    UpdateUiTimerCadence(hwnd);
                }
                return 0;
            }
            CancelTrimTimer(hwnd);
            if (w > 0U && h > 0U) {
                canvas_.Resize(w, h);
            }
            if (wParam == SIZE_RESTORED && model_.settings.rememberWindowBounds) {
                SaveCurrentWindowBounds(hwnd);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_MOVE:
            if (!IsIconic(hwnd) && !IsZoomed(hwnd) && model_.settings.rememberWindowBounds) {
                SaveCurrentWindowBounds(hwnd);
            }
            return 0;

        case WM_ACTIVATE: {
            const bool active = (LOWORD(wParam) != WA_INACTIVE);
            windowFocused_ = active;
            if (!active) {
                spaceHeld_ = false;
                CancelKeyCapture(hwnd);
                CancelTextEdit(hwnd);
                if (animTimerActive_) {
                    KillTimer(hwnd, kAnimTimerId);
                    animTimerActive_ = false;
                }
            }
            UpdateTriggerSuppression();
            UpdateUiTimerCadence(hwnd);
            EnsureAnimTimer(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            (void)BeginPaint(hwnd, &ps);
            RenderFrame(hwnd);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_MOUSEMOVE:     return HandleMouseMove(hwnd, lParam);
        case WM_MOUSELEAVE:
            cursorInside_ = false;
            if (!hoveredCmd_.IsNone()) {
                hoveredCmd_ = {};
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONDBLCLK: return HandleDoubleClick(hwnd, lParam);
        case WM_LBUTTONDOWN:   return HandleMouseDown(hwnd, 0, lParam);
        case WM_LBUTTONUP:     return HandleMouseUp(hwnd, 0, lParam);
        case WM_MBUTTONDOWN:   return HandleMouseDown(hwnd, 1, lParam);
        case WM_MBUTTONUP:     return HandleMouseUp(hwnd, 1, lParam);
        case WM_RBUTTONDOWN:   return HandleMouseDown(hwnd, 2, lParam);
        case WM_RBUTTONUP:     return HandleMouseUp(hwnd, 2, lParam);
        case WM_XBUTTONDOWN:
            if (!captureTarget_.IsNone()) {
                const WORD xb = GET_XBUTTON_WPARAM(wParam);
                CompleteKeyCapture(hwnd, (xb == XBUTTON1) ? VK_XBUTTON1 : VK_XBUTTON2);
                return 1;
            }
            return 0;
        case WM_CAPTURECHANGED:
            sliderDragging_    = false;
            dividerDragging_   = 0;
            shellState_.dividerDragging = 0;
            paletteDragActive_ = false;
            paletteDragMoved_  = false;
            shellState_.dragKind = -1;
            pressedCmd_        = {};
            leftMouseDown_     = false;
            return 0;
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:   return HandleMouseWheel(hwnd, wParam, lParam);
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:    return HandleKeyDown(hwnd, wParam, lParam);
        case WM_KEYUP:
        case WM_SYSKEYUP:      return HandleKeyUp(hwnd, wParam);
        case WM_CHAR:          return HandleChar(hwnd, wParam);

        case WM_TIMER: {
            if (wParam == kUiTimerId) {
                OnUiTimer(hwnd);
            } else if (wParam == kAnimTimerId) {
                OnAnimTimer(hwnd);
            } else if (wParam == kTrimMemTimerId) {
                KillTimer(hwnd, kTrimMemTimerId);
                trimTimerActive_ = false;
                if (hiddenToTray_ || IsIconic(hwnd)) {
                    canvas_.TrimGpu();
                    (void)SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
                }
            } else if (wParam == kRadialTickTimerId) {
                if (radialOverlay_.IsVisible()) {
                    const bool keep = radialOverlay_.Tick(1.0f / 60.0f);
                    POINT pt{};
                    GetCursorPos(&pt);
                    (void)radialOverlay_.UpdatePointer(pt.x, pt.y);
                    if (!keep && !radialOverlay_.IsVisible()) {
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

        case WM_APP_ENGINE_STATE:
            uiNotifyPending_.store(false, std::memory_order_release);
            UpdateTrayTooltip(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;

        case WM_APP_OUTPUT_STATE:
            UpdateTrayTooltip(hwnd);
            if (model_.outputState == OutputState::Ready) {
                autoReconnectAttempts_ = 0;
                ShowToast(hwnd, L"Virtual mouse and keyboard are ready");
            } else if (model_.outputState == OutputState::NotResponding) {
                ShowToast(hwnd, L"The virtual devices are not answering. Trying again");
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;

        case WM_APP_TOGGLE_MACRO_SLOT:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;

        case WM_APP_RESTORE_WINDOW:
            RestoreFromTray(hwnd);
            return 0;

        case WM_APP_APPROVE_IMPORTED_CMD:
            ProcessPendingCommandApprovals(hwnd);
            return 0;

        case WM_APP_BRIDGE_NOTIFY:
            ProcessPendingBridgeNotifications(hwnd);
            return 0;

        case mask::ui::WM_APP_EYEDROPPER_PICK:
            FinishTriggerEyedropperPick(hwnd);
            return 0;

        case mask::ui::WM_APP_EYEDROPPER_CANCEL:
            CancelTriggerEyedropper(hwnd);
            return 0;

        case mask::ui::WM_APP_EYEDROPPER_PREVIEW:
            if (eyedropperActive_) {
                UpdateLoupeSample();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;

        case WM_APP_TRAY_ICON: {
            const UINT eventMsg = LOWORD(lParam);
            if (eventMsg == WM_LBUTTONDBLCLK || eventMsg == NIN_SELECT || eventMsg == NIN_KEYSELECT) {
                RestoreFromTray(hwnd);
            } else if (eventMsg == WM_RBUTTONUP || eventMsg == WM_CONTEXTMENU) {
                ShowTrayContextMenu(hwnd);
            }
            return 0;
        }

        case WM_WTSSESSION_CHANGE:
            if (wParam == WTS_SESSION_LOCK && model_.settings.stopOnSessionLock) {
                runActive_ = false;
                sharedState_.automationPaused.store(true, std::memory_order_release);
                StopEverythingRunning();
                CompileAndPublishActiveGraph();
                UpdateTrayTooltip(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;

        case WM_CLOSE:
            if (model_.settings.rememberWindowBounds) {
                SaveCurrentWindowBounds(hwnd);
            }
            (void)SaveAllBanksAndSettings();
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            eyedropperOverlay_.Stop();
            KillTimer(hwnd, kUiTimerId);
            KillTimer(hwnd, kAnimTimerId);
            KillTimer(hwnd, kTrimMemTimerId);
            KillTimer(hwnd, kRadialTickTimerId);
            PostQuitMessage(0);
            return 0;

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

LRESULT App::HandleMouseMove(HWND hwnd, LPARAM lParam) noexcept {
    if (!cursorInside_) {
        cursorInside_ = true;
        TRACKMOUSEEVENT tme{ sizeof(TRACKMOUSEEVENT), TME_LEAVE, hwnd, 0 };
        (void)TrackMouseEvent(&tme);
    }
    const float effScale = (std::max)(0.5f, canvas_.EffectiveScale());
    cursorDipX_ = static_cast<float>(GET_X_LPARAM(lParam)) / effScale;
    cursorDipY_ = static_cast<float>(GET_Y_LPARAM(lParam)) / effScale;

    if (eyedropperActive_) {
        UpdateLoupeSample();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    if (sliderDragging_) {
        ApplySliderValueFromCursor(hwnd, cursorDipX_);
        return 0;
    }

    if (dividerDragging_ != 0) {
        const float dx = cursorDipX_ - dividerStartX_;
        if (dividerDragging_ == 1) {
            shellState_.leftExpandedW = dividerStartW_ + dx;
        } else {
            shellState_.rightExpandedW = dividerStartW_ - dx;
        }
        shellState_.ClampExpandedWidths();
        ApplyWinCursor(mask::ui::HitCursor::SizeWE);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    if (paletteDragActive_) {
        if (std::fabs(cursorDipX_ - paletteDragStartX_) > 4.0f ||
            std::fabs(cursorDipY_ - paletteDragStartY_) > 4.0f) {
            paletteDragMoved_ = true;
        }
        if (paletteDragMoved_) {
            shellState_.dragKind = static_cast<int>(paletteDragKind_);
            ApplyWinCursor(PointInRect(cursorDipX_, cursorDipY_, lastLayout_.canvasBody) ? mask::ui::HitCursor::Cross
                                                                                         : mask::ui::HitCursor::SizeAll);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }

    // Check canvas active drags even if cursor momentarily leaves canvas body.
    if (canvasState_.panning || canvasState_.draggingNodes || canvasState_.wireDragging || canvasState_.marqueeActive) {
        const float nowSec = static_cast<float>(lastFrameSec_ - frameStartSec_);
        const auto frame = BuildUiFrame(hwnd, nowSec, 1.0f / 60.0f);
        const auto act = mask::ui::HandleCanvasMouseMove(
            canvasState_, frame, ActiveDoc(), lastLayout_.canvasBody,
            cursorDipX_, cursorDipY_, IsKeyDown(VK_SHIFT), spaceHeld_,
            selectedNodes_, selectedLink_);
        HandleCanvasAction(hwnd, act);
        ApplyWinCursor(canvasState_.panning ? mask::ui::HitCursor::SizeAll : mask::ui::HitCursor::Arrow);
        return 0;
    }

    const auto* hit = hits_.Test(cursorDipX_, cursorDipY_);
    const mask::ui::Cmd newHover = (hit != nullptr && hit->kind != mask::ui::HitKind::Passive)
        ? hit->cmd : mask::ui::Cmd{};
    if (!newHover.SameTarget(hoveredCmd_) || newHover.value != hoveredCmd_.value) {
        hoveredCmd_ = newHover;
        motion_.RequestFrames(0.15f);
        EnsureAnimTimer(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    if (hit != nullptr && hit->kind != mask::ui::HitKind::Passive) {
        ApplyWinCursor(hit->cursor);
        return 0;
    }

    if (!settingsOpen_ && !dropdown_.open && shellState_.popover == mask::ui::Popover::None &&
        PointInRect(cursorDipX_, cursorDipY_, lastLayout_.canvasBody)) {
        const float nowSec = static_cast<float>(lastFrameSec_ - frameStartSec_);
        const auto frame = BuildUiFrame(hwnd, nowSec, 1.0f / 60.0f);
        const auto act = mask::ui::HandleCanvasMouseMove(
            canvasState_, frame, ActiveDoc(), lastLayout_.canvasBody,
            cursorDipX_, cursorDipY_, IsKeyDown(VK_SHIFT), spaceHeld_,
            selectedNodes_, selectedLink_);
        HandleCanvasAction(hwnd, act);
        if (canvasState_.hoveredPort.Valid()) {
            ApplyWinCursor(mask::ui::HitCursor::Cross);
        } else if (canvasState_.hoveredNode != mask::graph::kInvalidNode) {
            ApplyWinCursor(spaceHeld_ ? mask::ui::HitCursor::SizeAll : mask::ui::HitCursor::Hand);
        } else {
            ApplyWinCursor(spaceHeld_ ? mask::ui::HitCursor::SizeAll : mask::ui::HitCursor::Arrow);
        }
        return 0;
    }

    ApplyWinCursor(mask::ui::HitCursor::Arrow);
    return 0;
}

LRESULT App::HandleMouseDown(HWND hwnd, int button, LPARAM lParam) noexcept {
    SetFocus(hwnd);
    shellState_.focus = {};
    shellState_.tipTarget = {};
    shellState_.tipSince = static_cast<float>(lastFrameSec_ - frameStartSec_) + 0.5f; // No tooltip right after a click
    const float effScale = (std::max)(0.5f, canvas_.EffectiveScale());
    cursorDipX_ = static_cast<float>(GET_X_LPARAM(lParam)) / effScale;
    cursorDipY_ = static_cast<float>(GET_Y_LPARAM(lParam)) / effScale;
    if (button == 0) {
        leftMouseDown_ = true;
    }

    if (eyedropperActive_) {
        if (button == 0) {
            FinishTriggerEyedropperPick(hwnd);
        } else if (button == 2) {
            CancelTriggerEyedropper(hwnd);
        }
        return 0;
    }

    // Complete armed key capture with mouse button (skip the immediate click that armed it).
    if (!captureTarget_.IsNone() && (GetTickCount64() - captureArmTick_) > 80ULL) {
        const uint16_t vk = (button == 0) ? VK_LBUTTON : ((button == 1) ? VK_MBUTTON : VK_RBUTTON);
        CompleteKeyCapture(hwnd, vk);
        return 0;
    }

    const auto* hit = hits_.Test(cursorDipX_, cursorDipY_);

    // Commit open text edit if clicking outside it.
    if (textEdit_.active) {
        if (hit == nullptr || !hit->cmd.SameTarget(textEdit_.target)) {
            CommitTextEdit(hwnd);
            hit = hits_.Test(cursorDipX_, cursorDipY_);
        }
    }

    // Clicking outside an open dropdown closes it first.
    if (dropdown_.open && (hit == nullptr || hit->cmd.kind != mask::ui::CmdKind::DropdownSelect)) {
        dropdown_.open = false;
        if (hit != nullptr && hit->kind == mask::ui::HitKind::Dropdown &&
            hit->cmd.SameTarget(dropdown_.target)) {
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        if (hit == nullptr || hit->kind == mask::ui::HitKind::Passive) {
            return 0;
        }
    }

    if (hit != nullptr && hit->kind != mask::ui::HitKind::Passive) {
        if (button != 0) {
            return 0;
        }
        switch (hit->kind) {
            case mask::ui::HitKind::Click:
                pressedCmd_ = hit->cmd;
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            case mask::ui::HitKind::SliderH:
                sliderDragging_   = true;
                activeSliderCmd_  = hit->cmd;
                activeSliderRect_ = hit->rect;
                activeSliderMin_  = hit->min;
                activeSliderMax_  = hit->max;
                activeSliderStep_ = hit->step;
                activeSliderLog_  = (hit->flags & mask::ui::kHitLogScale) != 0U;
                pressedCmd_       = hit->cmd;
                SetCapture(hwnd);
                ApplySliderValueFromCursor(hwnd, cursorDipX_);
                return 0;
            case mask::ui::HitKind::TextField:
            case mask::ui::HitKind::NumberField:
                BeginTextEdit(hwnd, hit->cmd, InitialTextForCmd(hit->cmd),
                              hit->kind == mask::ui::HitKind::NumberField);
                return 0;
            case mask::ui::HitKind::KeyCapture:
                DispatchCmd(hwnd, hit->cmd, nullptr);
                return 0;
            case mask::ui::HitKind::Dropdown: {
                dropdown_.open        = true;
                dropdown_.target      = hit->cmd;
                dropdown_.anchor      = hit->rect;
                dropdown_.options     = hit->options;
                dropdown_.optionCount = hit->optionCount;
                dropdown_.current     = 0.0;
                const auto& doc = ActiveDoc();
                switch (hit->cmd.kind) {
                    case mask::ui::CmdKind::NodeParamSet:
                        if (const auto* n = doc.FindNode(static_cast<mask::graph::NodeId>((std::max)(0, hit->cmd.a)))) {
                            dropdown_.current = mask::graph::ParamNum(*n, static_cast<uint16_t>((std::max)(0, hit->cmd.b)));
                        }
                        break;
                    case mask::ui::CmdKind::LinkSetFlow:
                        if (const auto* l = doc.FindLink(static_cast<mask::graph::LinkId>((std::max)(0, hit->cmd.a)))) {
                            dropdown_.current = static_cast<double>(l->flow);
                        }
                        break;
                    case mask::ui::CmdKind::LinkSetCondition:
                        if (const auto* l = doc.FindLink(static_cast<mask::graph::LinkId>((std::max)(0, hit->cmd.a)))) {
                            dropdown_.current = static_cast<double>(l->condition);
                        }
                        break;
                    case mask::ui::CmdKind::LinkSetConditionArg:
                        if (const auto* l = doc.FindLink(static_cast<mask::graph::LinkId>((std::max)(0, hit->cmd.a)))) {
                            dropdown_.current = static_cast<double>(l->condArg);
                        }
                        break;
                    case mask::ui::CmdKind::BankSetStartLayer:
                        dropdown_.current = static_cast<double>(doc.Data().bank.startLayer);
                        break;
                    case mask::ui::CmdKind::BankSetReleasePolicy:
                        dropdown_.current = static_cast<double>(doc.Data().bank.releasePolicy);
                        break;
                    case mask::ui::CmdKind::BankSetConcurrency:
                        dropdown_.current = static_cast<double>(doc.Data().bank.concurrency);
                        break;
                    case mask::ui::CmdKind::BankSetPriority:
                        dropdown_.current = static_cast<double>(doc.Data().bank.priority);
                        break;
                    case mask::ui::CmdKind::SettingsSelectHardware: {
                        const wchar_t* id = (hit->cmd.a == 0) ? model_.settings.mouseProfileId
                                          : ((hit->cmd.a == 1) ? model_.settings.keyboardProfileId : model_.settings.gamepadProfileId);
                        if (hit->cmd.a == 0) {
                            for (int i = 0; i < kMouseProfileCount; ++i) {
                                if (std::wcscmp(kMouseProfiles[i].id, id) == 0) { dropdown_.current = static_cast<double>(i); break; }
                            }
                        } else if (hit->cmd.a == 1) {
                            for (int i = 0; i < kKbProfileCount; ++i) {
                                if (std::wcscmp(kKbProfiles[i].id, id) == 0) { dropdown_.current = static_cast<double>(i); break; }
                            }
                        } else {
                            for (int i = 0; i < kGamepadProfileCount; ++i) {
                                if (std::wcscmp(kGamepadProfiles[i].id, id) == 0) { dropdown_.current = static_cast<double>(i); break; }
                            }
                        }
                        break;
                    }
                    default:
                        break;
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case mask::ui::HitKind::DragSource:
                if (hit->cmd.kind == mask::ui::CmdKind::None && (hit->cmd.a == 1 || hit->cmd.a == 2)) {
                    dividerDragging_ = hit->cmd.a;
                    shellState_.dividerDragging = hit->cmd.a;
                    dividerStartX_   = cursorDipX_;
                    dividerStartW_   = (hit->cmd.a == 1) ? shellState_.leftExpandedW : shellState_.rightExpandedW;
                    SetCapture(hwnd);
                    return 0;
                }
                if (hit->cmd.kind == mask::ui::CmdKind::PaletteDragBegin) {
                    paletteDragActive_ = true;
                    paletteDragMoved_  = false;
                    paletteDragKind_   = static_cast<mask::graph::NodeKind>(hit->cmd.a);
                    paletteDragStartX_ = cursorDipX_;
                    paletteDragStartY_ = cursorDipY_;
                    pressedCmd_        = hit->cmd;
                    SetCapture(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                return 0;
            default:
                break;
        }
    }

    // Route canvas clicks (including empty-area Quick-Add on right-click and pan on middle-click).
    if (!settingsOpen_ && shellState_.popover == mask::ui::Popover::None &&
        PointInRect(cursorDipX_, cursorDipY_, lastLayout_.canvasBody)) {
        const float nowSec = static_cast<float>(lastFrameSec_ - frameStartSec_);
        const auto frame = BuildUiFrame(hwnd, nowSec, 1.0f / 60.0f);
        const auto act = mask::ui::HandleCanvasMouseDown(
            canvasState_, frame, ActiveDoc(), lastLayout_.canvasBody,
            cursorDipX_, cursorDipY_, button, IsKeyDown(VK_SHIFT), spaceHeld_,
            selectedNodes_, selectedLink_);
        if (canvasState_.panning || canvasState_.draggingNodes ||
            canvasState_.wireDragging || canvasState_.marqueeActive) {
            SetCapture(hwnd);
        }
        HandleCanvasAction(hwnd, act);
    }
    return 0;
}

LRESULT App::HandleMouseUp(HWND hwnd, int button, LPARAM lParam) noexcept {
    const float effScale = (std::max)(0.5f, canvas_.EffectiveScale());
    cursorDipX_ = static_cast<float>(GET_X_LPARAM(lParam)) / effScale;
    cursorDipY_ = static_cast<float>(GET_Y_LPARAM(lParam)) / effScale;
    if (button == 0) {
        leftMouseDown_ = false;
    }

    if (sliderDragging_) {
        sliderDragging_ = false;
        pressedCmd_ = {};
        ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    if (dividerDragging_ != 0) {
        dividerDragging_ = 0;
        shellState_.dividerDragging = 0;
        auto& view = ActiveDoc().MutableView();
        shellState_.SyncToViewState(view);
        ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    if (paletteDragActive_) {
        const bool moved = paletteDragMoved_;
        const auto kind  = paletteDragKind_;
        paletteDragActive_ = false;
        paletteDragMoved_  = false;
        shellState_.dragKind = -1;
        pressedCmd_        = {};
        ReleaseCapture();
        if (!moved) {
            DispatchCmd(hwnd, mask::ui::Cmd{mask::ui::CmdKind::PaletteSpawn, static_cast<int32_t>(kind), -1, 0.0}, nullptr);
            return 0;
        }
        if (PointInRect(cursorDipX_, cursorDipY_, lastLayout_.canvasBody)) {
            mask::graph::NodeId created = mask::graph::kInvalidNode;
            if (SpawnPaletteNodeAtScreen(canvasState_, ActiveDoc(), kind,
                                         lastLayout_.canvasBody, cursorDipX_, cursorDipY_, created)) {
                selectedNodes_ = {created};
                selectedLink_ = mask::graph::kInvalidLink;
                MarkGraphDirty();
            }
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    if (!pressedCmd_.IsNone()) {
        const mask::ui::Cmd target = pressedCmd_;
        pressedCmd_ = {};
        ReleaseCapture();
        const auto* hit = hits_.Test(cursorDipX_, cursorDipY_);
        if (hit != nullptr && hit->kind == mask::ui::HitKind::Click && hit->cmd.SameTarget(target)) {
            DispatchCmd(hwnd, hit->cmd, nullptr);
        } else {
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }

    if (canvasState_.panning || canvasState_.draggingNodes ||
        canvasState_.wireDragging || canvasState_.marqueeActive) {
        const float nowSec = static_cast<float>(lastFrameSec_ - frameStartSec_);
        const auto frame = BuildUiFrame(hwnd, nowSec, 1.0f / 60.0f);
        const auto act = mask::ui::HandleCanvasMouseUp(
            canvasState_, frame, ActiveDoc(), lastLayout_.canvasBody,
            cursorDipX_, cursorDipY_, button, selectedNodes_, selectedLink_);
        ReleaseCapture();
        HandleCanvasAction(hwnd, act);
    }
    return 0;
}

LRESULT App::HandleDoubleClick(HWND hwnd, LPARAM lParam) noexcept {
    const float effScale = (std::max)(0.5f, canvas_.EffectiveScale());
    cursorDipX_ = static_cast<float>(GET_X_LPARAM(lParam)) / effScale;
    cursorDipY_ = static_cast<float>(GET_Y_LPARAM(lParam)) / effScale;

    if (const auto* hit = hits_.Test(cursorDipX_, cursorDipY_)) {
        if (hit->cmd.kind == mask::ui::CmdKind::PaletteDragBegin) {
            return 0; // The first click already added the node
        }
        if (hit->kind != mask::ui::HitKind::Passive) {
            return HandleMouseDown(hwnd, 0, lParam);
        }
    }

    if (!settingsOpen_ && !dropdown_.open &&
        PointInRect(cursorDipX_, cursorDipY_, lastLayout_.canvasBody)) {
        const float nowSec = static_cast<float>(lastFrameSec_ - frameStartSec_);
        const auto frame = BuildUiFrame(hwnd, nowSec, 1.0f / 60.0f);
        const auto act = mask::ui::HandleCanvasDoubleClick(
            canvasState_, frame, ActiveDoc(), lastLayout_.canvasBody,
            cursorDipX_, cursorDipY_, selectedNodes_, selectedLink_);
        HandleCanvasAction(hwnd, act);
    }
    return 0;
}

LRESULT App::HandleMouseWheel(HWND hwnd, WPARAM wParam, LPARAM lParam) noexcept {
    const float delta = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wParam));
    POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
    ScreenToClient(hwnd, &pt);
    const float effScale = (std::max)(0.5f, canvas_.EffectiveScale());
    const float dipX = static_cast<float>(pt.x) / effScale;
    const float dipY = static_cast<float>(pt.y) / effScale;

    if (dropdown_.open || shellState_.popover != mask::ui::Popover::None) {
        return 0;
    }
    if (settingsOpen_) {
        settingsScroll_ = std::clamp(settingsScroll_ - (delta / 120.0f) * 48.0f, 0.0f, shellState_.settingsMaxScroll);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    if (PointInRect(dipX, dipY, lastLayout_.leftPanel) && !shellState_.leftRail) {
        shellState_.paletteScroll = (std::max)(0.0f, shellState_.paletteScroll - (delta / 120.0f) * 56.0f);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    if (PointInRect(dipX, dipY, lastLayout_.rightPanel) && !shellState_.rightRail) {
        const float bodyH = (std::max)(1.0f,
            lastLayout_.rightPanel.bottom -
            (lastLayout_.rightPanel.top + mask::ui::metrics::kPanelHeaderH));
        const float maxScroll = (std::max)(0.0f, shellState_.inspectorContentH - bodyH);
        inspectorScroll_ = std::clamp(inspectorScroll_ - (delta / 120.0f) * 60.0f, 0.0f, maxScroll);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    if (PointInRect(dipX, dipY, lastLayout_.canvasBody)) {
        const auto act = mask::ui::HandleCanvasWheel(canvasState_, lastLayout_.canvasBody, dipX, dipY, delta);
        HandleCanvasAction(hwnd, act);
        motion_.RequestFrames(0.35f);
        EnsureAnimTimer(hwnd);
        return 0;
    }
    return 0;
}

LRESULT App::HandleKeyDown(HWND hwnd, WPARAM wParam, LPARAM lParam) noexcept {
    const uint16_t rawVk = static_cast<uint16_t>(wParam & 0xFFU);
    if (rawVk == VK_SPACE) {
        spaceHeld_ = true;
    }

    if (eyedropperActive_ && rawVk == VK_ESCAPE) {
        CancelTriggerEyedropper(hwnd);
        return 0;
    }

    if (!captureTarget_.IsNone()) {
        if (rawVk == VK_ESCAPE) {
            CancelKeyCapture(hwnd);
            ShowToast(hwnd, L"Key capture cancelled");
        } else {
            CompleteKeyCapture(hwnd, RefineExtendedVk(wParam, lParam));
        }
        return 0;
    }

    const bool ctrl  = IsKeyDown(VK_CONTROL);
    const bool shift = IsKeyDown(VK_SHIFT);

    if (textEdit_.active) {
        const bool isQuickAdd = (textEdit_.target.kind == mask::ui::CmdKind::QuickAddFilterEdit);
        if (isQuickAdd && (rawVk == VK_UP || rawVk == VK_DOWN)) {
            const auto act = mask::ui::HandleCanvasKeyDown(canvasState_, wParam, ctrl, shift);
            HandleCanvasAction(hwnd, act);
            return 0;
        }
        if (rawVk == VK_ESCAPE) {
            if (isQuickAdd) {
                CloseQuickAdd(canvasState_);
            }
            CancelTextEdit(hwnd);
            return 0;
        }
        if (rawVk == VK_RETURN) {
            if (isQuickAdd) {
                std::wstring needle;
                needle.reserve(textEdit_.buffer.size());
                for (wchar_t c : textEdit_.buffer) {
                    needle.push_back(static_cast<wchar_t>(std::towlower(c)));
                }
                std::vector<const mask::graph::NodeDesc*> matches;
                for (const auto& d : mask::graph::AllNodeDescs()) {
                    if (MatchesQuickAdd(d, needle)) {
                        matches.push_back(&d);
                    }
                }
                if (!matches.empty()) {
                    const int idx = std::clamp(canvasState_.quickAdd.selectedIndex, 0, static_cast<int>(matches.size()) - 1);
                    const auto kind = matches[static_cast<size_t>(idx)]->kind;
                    CancelTextEdit(hwnd);
                    DispatchCmd(hwnd, mask::ui::Cmd{mask::ui::CmdKind::QuickAddSelect, static_cast<int32_t>(kind), -1, 0.0}, nullptr);
                } else {
                    CloseQuickAdd(canvasState_);
                    CancelTextEdit(hwnd);
                }
            } else {
                CommitTextEdit(hwnd);
            }
            return 0;
        }
        if (ctrl && rawVk == 'V') {
            PasteIntoTextEdit();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (ctrl && rawVk == 'A') {
            textEdit_.selectAll = true;
            textEdit_.caret = textEdit_.buffer.size();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (rawVk == VK_BACK) {
            if (textEdit_.selectAll) {
                textEdit_.buffer.clear();
                textEdit_.caret = 0U;
                textEdit_.selectAll = false;
            } else if (textEdit_.caret > 0U && !textEdit_.buffer.empty()) {
                const size_t pos = (std::min)(textEdit_.caret, textEdit_.buffer.size()) - 1U;
                textEdit_.buffer.erase(pos, 1U);
                textEdit_.caret = pos;
            }
            if (textEdit_.target.kind == mask::ui::CmdKind::PaletteFilterEdit) {
                shellState_.paletteFilter = textEdit_.buffer;
                shellState_.paletteScroll = 0.0f;
            } else if (isQuickAdd) {
                QuickAddFilterChanged(canvasState_, textEdit_.buffer);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (rawVk == VK_DELETE) {
            if (textEdit_.selectAll) {
                textEdit_.buffer.clear();
                textEdit_.caret = 0U;
                textEdit_.selectAll = false;
            } else if (textEdit_.caret < textEdit_.buffer.size()) {
                textEdit_.buffer.erase(textEdit_.caret, 1U);
            }
            if (textEdit_.target.kind == mask::ui::CmdKind::PaletteFilterEdit) {
                shellState_.paletteFilter = textEdit_.buffer;
                shellState_.paletteScroll = 0.0f;
            } else if (isQuickAdd) {
                QuickAddFilterChanged(canvasState_, textEdit_.buffer);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (rawVk == VK_LEFT) {
            textEdit_.selectAll = false;
            if (textEdit_.caret > 0U) --textEdit_.caret;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (rawVk == VK_RIGHT) {
            textEdit_.selectAll = false;
            if (textEdit_.caret < textEdit_.buffer.size()) ++textEdit_.caret;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (rawVk == VK_HOME) {
            textEdit_.selectAll = false;
            textEdit_.caret = 0U;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (rawVk == VK_END) {
            textEdit_.selectAll = false;
            textEdit_.caret = textEdit_.buffer.size();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        return 0;
    }

    // Protected hotkeys
    if (model_.settings.pauseHotkeyVk != 0U && rawVk == model_.settings.pauseHotkeyVk) {
        DispatchCmd(hwnd, mask::ui::Cmd{mask::ui::CmdKind::PauseToggle}, nullptr);
        return 0;
    }
    if (model_.settings.stopAllHotkeyVk != 0U && rawVk == model_.settings.stopAllHotkeyVk) {
        DispatchCmd(hwnd, mask::ui::Cmd{mask::ui::CmdKind::Panic}, nullptr);
        return 0;
    }

    if (rawVk == VK_ESCAPE) {
        if (dropdown_.open) {
            dropdown_.open = false;
        } else if (canvasState_.quickAdd.open) {
            CloseQuickAdd(canvasState_);
        } else if (shellState_.popover != mask::ui::Popover::None) {
            shellState_.popover = mask::ui::Popover::None;
        } else if (settingsOpen_) {
            CloseSettings(hwnd);
        } else if (!shellState_.focus.IsNone()) {
            shellState_.focus = {};
        } else if (!selectedNodes_.empty() || selectedLink_ != mask::graph::kInvalidLink) {
            selectedNodes_.clear();
            selectedLink_ = mask::graph::kInvalidLink;
        } else {
            return 0;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    // Keyboard focus: Tab moves the ring, Enter or Space presses the control.
    if (!ctrl && rawVk == VK_TAB) {
        MoveFocus(hwnd, shift ? -1 : 1);
        return 0;
    }
    if (dropdown_.open && (rawVk == VK_UP || rawVk == VK_DOWN)) {
        MoveFocus(hwnd, rawVk == VK_UP ? -1 : 1);
        return 0;
    }
    if (!shellState_.focus.IsNone() && (rawVk == VK_RETURN || rawVk == VK_SPACE)) {
        spaceHeld_ = false;
        ActivateFocus(hwnd);
        return 0;
    }
    if (rawVk == VK_F1 || (shift && rawVk == VK_OEM_2)) {
        DispatchCmd(hwnd, mask::ui::Cmd{mask::ui::CmdKind::OpenShortcuts}, nullptr);
        return 0;
    }

    if (settingsOpen_ || shellState_.popover != mask::ui::Popover::None) {
        return 0;
    }

    // Workspace panel & save shortcuts
    if ((!ctrl && rawVk == VK_OEM_4 /* '[' */) || (ctrl && rawVk == 'B')) {
        DispatchCmd(hwnd, mask::ui::Cmd{mask::ui::CmdKind::TogglePalette}, nullptr);
        return 0;
    }
    if ((!ctrl && rawVk == VK_OEM_6 /* ']' */) || (ctrl && rawVk == 'I')) {
        DispatchCmd(hwnd, mask::ui::Cmd{mask::ui::CmdKind::ToggleInspector}, nullptr);
        return 0;
    }
    if (rawVk == VK_F11) {
        DispatchCmd(hwnd, mask::ui::Cmd{mask::ui::CmdKind::ZenMode}, nullptr);
        return 0;
    }
    if (ctrl && rawVk == 'A') {
        selectedNodes_.clear();
        for (const auto& n : ActiveDoc().Data().nodes) {
            selectedNodes_.push_back(n.id);
        }
        selectedLink_ = mask::graph::kInvalidLink;
        inspectorScroll_ = 0.0f;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    if (ctrl && rawVk == 'S') {
        ShowToast(hwnd, SaveAllBanksAndSettings() ? L"Saved" : L"Save failed");
        return 0;
    }

    // Graph canvas shortcuts (F, G, L, Ctrl+Z/Y/C/V/D, Shift+A, Del/Backspace)
    const auto act = mask::ui::HandleCanvasKeyDown(canvasState_, wParam, ctrl, shift);
    HandleCanvasAction(hwnd, act);
    return 0;
}

void App::MoveFocus(HWND hwnd, int dir) noexcept {
    // Reachable controls, in drawing order: everything not covered by something above it.
    std::vector<mask::ui::Cmd> order;
    for (const auto& h : hits_.All()) {
        if (h.kind == mask::ui::HitKind::Passive || h.kind == mask::ui::HitKind::SliderH || h.cmd.IsNone() ||
            h.cmd.kind == mask::ui::CmdKind::ModalBackdrop ||
            (dropdown_.open && h.cmd.kind != mask::ui::CmdKind::DropdownSelect)) {
            continue;
        }
        const auto* top = hits_.Test((h.rect.left + h.rect.right) * 0.5f, (h.rect.top + h.rect.bottom) * 0.5f);
        if (top != nullptr && top->cmd.SameTarget(h.cmd)) {
            order.push_back(h.cmd);
        }
    }
    if (order.empty()) {
        return;
    }
    const int n = static_cast<int>(order.size());
    int at = dir > 0 ? -1 : n;
    for (int i = 0; i < n; ++i) {
        const auto& c = order[static_cast<size_t>(i)];
        if (c.SameTarget(shellState_.focus) && c.value == shellState_.focus.value) {
            at = i;
            break;
        }
    }
    shellState_.focus = order[static_cast<size_t>((at + dir + n) % n)];
    InvalidateRect(hwnd, nullptr, FALSE);
}

void App::ActivateFocus(HWND hwnd) noexcept {
    const mask::ui::Cmd target = shellState_.focus;
    for (auto it = hits_.All().rbegin(); it != hits_.All().rend(); ++it) {
        if (it->kind == mask::ui::HitKind::Passive || !it->cmd.SameTarget(target) || it->cmd.value != target.value) {
            continue;
        }
        if (it->kind == mask::ui::HitKind::Click) {
            DispatchCmd(hwnd, it->cmd, nullptr);
        } else if (it->cmd.kind == mask::ui::CmdKind::PaletteDragBegin) {
            DispatchCmd(hwnd, mask::ui::Cmd{mask::ui::CmdKind::PaletteSpawn, it->cmd.a, -1, 0.0}, nullptr);
        } else {
            // Fields and dropdowns open exactly as with a click in their middle.
            const float scale = (std::max)(0.5f, canvas_.EffectiveScale());
            const float cx = cursorDipX_;
            const float cy = cursorDipY_;
            const int px = static_cast<int>((it->rect.left + it->rect.right) * 0.5f * scale);
            const int py = static_cast<int>((it->rect.top + it->rect.bottom) * 0.5f * scale);
            HandleMouseDown(hwnd, 0, MAKELPARAM(px, py));
            HandleMouseUp(hwnd, 0, MAKELPARAM(px, py));
            cursorDipX_ = cx;
            cursorDipY_ = cy;
            shellState_.focus = target;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    shellState_.focus = {};
}

LRESULT App::HandleKeyUp(HWND, WPARAM wParam) noexcept {
    if ((wParam & 0xFFU) == VK_SPACE) {
        spaceHeld_ = false;
    }
    return 0;
}

LRESULT App::HandleChar(HWND hwnd, WPARAM wParam) noexcept {
    const wchar_t ch = static_cast<wchar_t>(wParam);
    if (ch < 32 || ch == 127 || !textEdit_.active || !captureTarget_.IsNone()) {
        return 0;
    }
    if (textEdit_.numeric && !((ch >= L'0' && ch <= L'9') || ch == L'.' || ch == L'-')) {
        return 0;
    }
    if (textEdit_.selectAll) {
        textEdit_.buffer.clear();
        textEdit_.caret = 0U;
        textEdit_.selectAll = false;
    }
    if (textEdit_.buffer.size() < 260U) {
        const size_t pos = (std::min)(textEdit_.caret, textEdit_.buffer.size());
        textEdit_.buffer.insert(pos, 1U, ch);
        textEdit_.caret = pos + 1U;
        if (textEdit_.target.kind == mask::ui::CmdKind::PaletteFilterEdit) {
            shellState_.paletteFilter = textEdit_.buffer;
            shellState_.paletteScroll = 0.0f;
        } else if (textEdit_.target.kind == mask::ui::CmdKind::QuickAddFilterEdit) {
            QuickAddFilterChanged(canvasState_, textEdit_.buffer);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return 0;
}

} // namespace mask::app
