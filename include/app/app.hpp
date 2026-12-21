#pragma once

// Modular Application Coordinator for Mask v3 (`mask::app::App`).
// Owns all Schema v3 runtime subsystems, worker threads, borderless cosmic glass Win32 window/tray
// lifecycle, O(1) UiAction dispatch table, persistence/migration, and self-test/benchmark runners.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "core/core_contracts.hpp"
#include "core/timing_engine.hpp"
#include "hid/native_hid_transport.hpp"
#include "hid/hidmaestro_bridge.hpp"
#include "input/input_pipeline.hpp"
#include "input/gamepad_engine.hpp"
#include "engine/macro_runtime.hpp"
#include "engine/parallel_output_hub.hpp"
#include "engine/parallel_rule_scheduler.hpp"
#include "engine/rule_model.hpp"
#include "engine/rule_compiler.hpp"
#include "persist/profile_json_v3.hpp"
#include "core/watchdog.hpp"
#include "persist/app_settings.hpp"
#include "sensing/pixel_trigger_engine.hpp"
#include "sensing/audio_trigger_engine.hpp"
#include "engine/complex_sequence_engine.hpp"
#include "input/remap_engine.hpp"
#include "engine/macro_recorder.hpp"
#include "input/app_switcher.hpp"
#include "ui/radial_overlay.hpp"
#include "sensing/eyedropper_overlay.hpp"
#include "ui/ui_anim.hpp"
#include "app/ui_actions.hpp"
#include "persist/app_model.hpp"
#include "ui/app_view.hpp"
#include "resource.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <thread>

namespace mask::app {

struct LaunchOptions {
    bool selfTest{false};
    bool bench{false};
    bool relaunched{false};
    bool startMinimized{false};
};

struct PendingCommandApproval {
    uint8_t  slotIdx{0};
    uint16_t stepIdx{0};
    bool     isShell{false};
    wchar_t  text[512]{};
};

inline constexpr UINT_PTR kUiTimerId             = 1001;
inline constexpr UINT_PTR kBindGraceTimerId      = 1002;
inline constexpr UINT_PTR kAnimTimerId           = 1003; // 16ms ONLY while focused & NeedsTick()
inline constexpr UINT_PTR kTrimMemTimerId        = 1004; // 5s one-shot working-set trim when minimized
inline constexpr UINT_PTR kTriggerPreviewTimerId = 1005; // 16/50ms ONLY when visible & previewing ROI/eyedropper
inline constexpr UINT_PTR kRadialTickTimerId     = 1006; // 16ms ONLY while RadialOverlay visible & animating

inline constexpr UINT     kUiFocusedIntervalMs    = 120;
inline constexpr UINT     kUiBackgroundIntervalMs = 1000;
inline constexpr UINT     kAnimIntervalMs         = 16;
inline constexpr UINT     kTrimMemDelayMs         = 5000;
inline constexpr UINT     kTrigLiveIntervalMs     = 50;
inline constexpr UINT     kTrigDropperIntervalMs  = 16;

inline constexpr UINT     WM_APP_ENGINE_STATE         = WM_APP + 43;
inline constexpr UINT     WM_APP_OUTPUT_STATE         = WM_APP + 44;
inline constexpr UINT     WM_APP_TRAY_ICON            = WM_APP + 45;
inline constexpr UINT     WM_APP_TOGGLE_MACRO_SLOT    = WM_APP + 46;
inline constexpr UINT     WM_APP_RESTORE_WINDOW       = WM_APP + 47;
inline constexpr UINT     WM_APP_APPROVE_IMPORTED_CMD = WM_APP + 48;
inline constexpr UINT     WM_APP_BRIDGE_NOTIFY        = WM_APP + 49;

inline constexpr UINT     kTrayIconId     = 1;
inline constexpr UINT     kTrayCmdOpen    = 40001;
inline constexpr UINT     kTrayCmdPause   = 40003;
inline constexpr UINT     kTrayCmdStopAll = 40004;
inline constexpr UINT     kTrayCmdExit    = 40005;

inline constexpr ULONGLONG kToastLifetimeMs    = 5500;
inline constexpr uint32_t  kOutputFailureLimit = 5;
inline constexpr const wchar_t* kWindowClass   = L"MaskMacroEngineWindow";
inline constexpr const wchar_t* kWindowTitle   = L"Mask";
inline constexpr const wchar_t* kMutexName     = L"Local\\MaskMacroEngine.SingleInstance";

inline constexpr float kDefaultWidthDip  = 1240.0f;
inline constexpr float kDefaultHeightDip = 800.0f;
inline constexpr float kMinWidthDip      = 980.0f;
inline constexpr float kMinHeightDip     = 690.0f;

class App {
public:
    App() noexcept = default;
    ~App() noexcept = default;

    App(const App&) = delete;
    App& operator=(const App&) = delete;

    [[nodiscard]] int Run(const LaunchOptions& opts) noexcept;

private:
    // Owned Schema v3 runtime subsystems (zero global singletons)
    mask::core::EngineSharedState           sharedState_{};
    mask::timing::TimingEngine              timingEngine_{};
    mask::hid::ParallelOutputHub            outputHub_{sharedState_, timingEngine_};
    mask::runtime::ParallelRuleScheduler    ruleScheduler_{sharedState_, timingEngine_, outputHub_};
    mask::runtime::CompiledSnapshotHolder   snapshotHolder_{};
    mask::app::AppModel                     model_{sharedState_, &snapshotHolder_};
    mask::ui::UiAnimator                    animator_{};
    mask::app::UiRenderer                   renderer_{};
    mask::triggers::PixelTriggerEngine      pixelEngine_{sharedState_};
    mask::triggers::AudioTriggerEngine      audioEngine_{sharedState_};
    mask::workflows::ComplexSequenceEngine  seqEngine_{sharedState_, &mask::triggers::PixelTriggerEngine::SamplePixelAt};
    mask::remap::RemapEngine                remapEngine_{sharedState_};
    mask::gamepad::GamepadEngine            gamepadEngine_{sharedState_};
    mask::recorder::MacroRecorder           recorder_{};
    mask::switcher::AppSwitcher             appSwitcher_{};
    mask::ui::RadialOverlay                 radialOverlay_{};
    mask::ui::GlobalEyedropperOverlay       eyedropperOverlay_{};
    std::unique_ptr<mask::safety::Watchdog> watchdog_{};

    // Worker threads
    std::thread gameInputThread_{};
    std::thread engineThread_{};
    std::thread outputWorker_{};

    // Cross-thread coordination flags
    std::atomic<bool>     uiNotifyPending_{false};
    std::atomic<bool>     settingsHwTabOpen_{false};
    std::atomic<bool>     outputWorkerBusy_{false};
    std::atomic<uint64_t> activeRuleMask_{0ULL};
    std::atomic<uint64_t> controlEpoch_{1ULL};

    // Thread-safe pending imported command approval mailbox (fixed 32-slot ring)
    SRWLOCK                                approvalLock_ = SRWLOCK_INIT;
    std::array<PendingCommandApproval, 32> approvalQueue_{};
    size_t                                 approvalHead_{0};
    size_t                                 approvalTail_{0};
    size_t                                 approvalCount_{0};
    bool                                   commandApprovalDialogActive_{false};

    // Thread-safe bridge notification mailbox (SwitchProfile, RadialMenu, FeedbackAudio/Toast)
    struct PendingBridgeUiMsg {
        mask::runtime::RuntimeBridgeKind kind{mask::runtime::RuntimeBridgeKind::FeedbackToast};
        uint32_t                         ruleIndex{mask::runtime::kInvalidIndex};
        uint32_t                         resourceIndex{mask::runtime::kInvalidIndex};
        char                             text[128]{};
    };
    SRWLOCK                            bridgeUiLock_ = SRWLOCK_INIT;
    std::array<PendingBridgeUiMsg, 32> bridgeUiQueue_{};
    size_t                             bridgeUiHead_{0};
    size_t                             bridgeUiTail_{0};
    size_t                             bridgeUiCount_{0};

    // Window, tray, focus, timer, hover, drag & UI sync state
    HWND        hwnd_{nullptr};
    HICON       iconLarge_{nullptr};
    HICON       iconSmall_{nullptr};
    bool        trayAdded_{false};
    bool        hiddenToTray_{false};
    bool        windowFocused_{true};
    bool        animTimerActive_{false};
    bool        trimTimerActive_{false};
    bool        radialTimerActive_{false};
    UINT        uiTimerMs_{0};
    UINT        triggerPreviewTimerMs_{0};
    bool        previewActiveSent_{false};
    int32_t     previewCondSent_{-1};
    bool        audioPreviewSent_{false};
    float       cursorDipX_{0.0f};
    float       cursorDipY_{0.0f};
    bool        cursorInside_{false};
    D2D1_RECT_F lastClickedRect_{};
    int32_t     radialMenuRuleIdx_{-1};
    int32_t     radialMenuActionIdx_{-1};
    int32_t     dragRailRuleIdx_{-1};
    float       dragRailStartX_{0.0f};
    float       dragRailStartScroll_{0.0f};
    int32_t     panRailRuleIdx_{-1};
    float       panRailStartX_{0.0f};
    float       panRailStartScroll_{0.0f};

    uint64_t    lastUiTelemetrySeq_{0};
    bool        lastObservedPaused_{false};
    uint32_t    lastObservedLayerMask_{1U};
    uint64_t    lastInspectorWriteSeq_{0ULL};
    size_t      lastRecordedCount_{0U};

    std::vector<uint8_t> activeRuleFlagsBuf_{};
    std::vector<uint8_t> matchedCondFlagsBuf_{};

    int         autoReconnectAttempts_{0};
    ULONGLONG   nextAutoReconnectTick_{0};
    ULONGLONG   suppressKeyNavUntil_{0};
    uint16_t    bindGraceVk_{0};
    ULONGLONG   bindGraceUntil_{0};

    // ONLY for OS/engine static callback trampolines (HWND dispatch uses GWLP_USERDATA)
    static App* activeInstance_;

    // ---- Static OS & Engine Trampolines -------------------------------------------
    static LRESULT CALLBACK MainWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;
    static void OnWatchdogSafeStopStatic(mask::core::SafeStopReason reason) noexcept;
    static void OnWatchdogAuxCleanupStatic() noexcept;
    static void OnPhysicalDeviceTransitionStatic(
        const uint8_t deviceId[32], uint8_t deviceKind, uint16_t vk, bool isDown, uint64_t nowTsc) noexcept;
    static void OnTriggerComplexSeqStatic(uint8_t sequenceIndex) noexcept;
    static void OnToggleMacroSlotFromSeqStatic(uint8_t slotIndex) noexcept;
    static void OnCommandApprovalStatic(
        uint8_t sequenceIndex, uint16_t stepIndex, bool isShellCommand, const wchar_t* commandText) noexcept;
    static void OnRuntimeBridgeNotifyStatic(
        const mask::runtime::RuntimeBridgeCommand& cmd, const char* resolvedText) noexcept;

    // ---- Window & Timers (`src/app_window.cpp`) -----------------------------------
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;
    void EnsureAnimTimer(HWND hwnd) noexcept;
    void UpdateUiTimerCadence(HWND hwnd) noexcept;
    void UpdateTriggerPreviewState(HWND hwnd) noexcept;
    void OnAnimTimer(HWND hwnd) noexcept;
    void OnUiTimer(HWND hwnd) noexcept;
    void SaveCurrentWindowBounds(HWND hwnd) noexcept;
    [[nodiscard]] UiFrameState BuildFrameState(HWND hwnd) noexcept;
    void PasteClipboardIntoActiveText(HWND hwnd) noexcept;
    void SampleTriggerEyedropperLoupe(int32_t cx, int32_t cy) noexcept;
    void CancelTriggerEyedropper(HWND hwnd) noexcept;
    void FinishTriggerEyedropperPick(HWND hwnd) noexcept;
    void QueueCommandApproval(uint8_t slotIdx, uint16_t stepIdx, bool isShell, const wchar_t* text) noexcept;
    void ProcessPendingCommandApprovals(HWND hwnd) noexcept;
    void QueueBridgeUiNotification(const mask::runtime::RuntimeBridgeCommand& cmd, const char* resolvedText) noexcept;
    void ProcessPendingBridgeNotifications(HWND hwnd) noexcept;
    [[nodiscard]] int RunGuiLoop(const LaunchOptions& opts) noexcept;

    // ---- Chrome & System Tray (`src/app_tray.cpp`) --------------------------------
    void ApplyWin11Chrome(HWND hwnd) noexcept;
    void ApplyAlwaysOnTop(HWND hwnd) noexcept;
    void RefreshAppIcons(HWND hwnd) noexcept;
    void DestroyAppIcons() noexcept;
    void UpdateTrayTooltip(HWND hwnd) noexcept;
    void AddTrayIcon(HWND hwnd) noexcept;
    void RemoveTrayIcon(HWND hwnd) noexcept;
    void StartTrimTimerIfEnabled(HWND hwnd) noexcept;
    void CancelTrimTimer(HWND hwnd) noexcept;
    void HideToTray(HWND hwnd) noexcept;
    void RestoreFromTray(HWND hwnd) noexcept;
    void ShowTrayContextMenu(HWND hwnd) noexcept;

    // ---- Settings & Engine Sync (`src/app_settings_io.cpp`) -----------------------
    void NotifyUi() noexcept;
    void PlayFeedbackTone(bool high) noexcept;
    void ShowToast(HWND hwnd, const wchar_t* message, UiAction action = UiAction{},
                   const wchar_t* actionLabel = L"") noexcept;
    void SyncAllEnginesFromModel() noexcept;
    void SyncMonitorBoundsToEngine() noexcept;
    void OnForegroundAppChanged(const wchar_t* exeName, const wchar_t* windowTitle) noexcept;
    void StopEverythingRunning() noexcept;
    void UpdateTriggerSuppression() noexcept;
    void StartOutputWorker() noexcept;
    void RestartAsAdministrator(HWND hwnd) noexcept;
    void CopyTextToClipboard(HWND hwnd, std::wstring_view text) noexcept;
    [[nodiscard]] std::wstring ReadTextFromClipboard() noexcept;

    // ---- O(1) Command Dispatch & Editing (`src/app_commands.cpp`) -----------------
    using CommandFn = void (App::*)(HWND, UiAction, bool, bool) noexcept;
    [[nodiscard]] static const std::array<CommandFn, static_cast<size_t>(ActionKind::Count)>& DispatchTable() noexcept;

    void DispatchAction(HWND hwnd, UiAction act, bool shift, bool ctrl,
                        const D2D1_RECT_F* anchorRect = nullptr, bool rightClick = false) noexcept;
    void ClosePopoversAndEdits(bool commitEdits = true) noexcept;
    void BeginInlineTextEdit(int32_t targetKind, int32_t ruleOrIdx, std::wstring initialText) noexcept;
    void CommitInlineTextEdit(HWND hwnd) noexcept;
    void CancelInlineTextEdit() noexcept;
    void BeginInlineNumberEdit(int32_t fieldId, int32_t ruleIdx, int32_t nodeIdx, double initialVal) noexcept;
    void CommitInlineNumberEdit(HWND hwnd) noexcept;
    void CancelInlineNumberEdit() noexcept;
    void StartBindingListen(HWND hwnd, int32_t ruleIdx, int32_t nodeIdx, int32_t subId, const wchar_t* toastMsg) noexcept;
    void CancelBindingListen() noexcept;
    void BeginBindGrace(HWND hwnd, uint16_t vk) noexcept;
    void OnBindGraceTimer(HWND hwnd) noexcept;
    void AssignCapturedKey(HWND hwnd, uint16_t vk) noexcept;
    void OnKeyCaptured(HWND hwnd, uint16_t vk, bool fromMouse) noexcept;
    void OpenAnchoredPopover(PopoverKind kind, int32_t ruleIdx, int32_t nodeIdx) noexcept;
    void OpenSettingsAtTab(HWND hwnd, int tab) noexcept;
    void JumpToAndExpandRule(HWND hwnd, int32_t ruleIdx) noexcept;
    void OpenRadialForRuleAction(HWND hwnd, int32_t ruleIdx, int32_t actionIdx) noexcept;

    // Command Handlers
    void CmdNoOp(HWND, UiAction, bool, bool) noexcept;
    void CmdBackdrop(HWND, UiAction, bool, bool) noexcept;
    void CmdTogglePause(HWND, UiAction, bool, bool) noexcept;
    void CmdStopAll(HWND, UiAction, bool, bool) noexcept;
    void CmdToggleSimulateOnly(HWND, UiAction, bool, bool) noexcept;
    void CmdToggleRecord(HWND, UiAction, bool, bool) noexcept;
    void CmdToggleInspector(HWND, UiAction, bool, bool) noexcept;
    void CmdOpenProfilePopover(HWND, UiAction, bool, bool) noexcept;
    void CmdOpenNewRulePicker(HWND, UiAction, bool, bool) noexcept;
    void CmdToggleSettings(HWND, UiAction, bool, bool) noexcept;
    void CmdOpenHardwareTab(HWND, UiAction, bool, bool) noexcept;
    void CmdOutputAction(HWND, UiAction, bool, bool) noexcept;
    void CmdToastAction(HWND, UiAction, bool, bool) noexcept;
    void CmdToastDismiss(HWND, UiAction, bool, bool) noexcept;
    void CmdCycleTopLayer(HWND, UiAction, bool, bool) noexcept;
    void CmdToggleTopLock(HWND, UiAction, bool, bool) noexcept;

    // Profile Popover & Auto-Switch
    void CmdSelectProfile(HWND, UiAction, bool, bool) noexcept;
    void CmdCreateProfile(HWND, UiAction, bool, bool) noexcept;
    void CmdDuplicateProfile(HWND, UiAction, bool, bool) noexcept;
    void CmdRenameProfile(HWND, UiAction, bool, bool) noexcept;
    void CmdDeleteProfile(HWND, UiAction, bool, bool) noexcept;
    void CmdToggleProfileInheritsGlobal(HWND, UiAction, bool, bool) noexcept;
    void CmdToggleProfileAutoSwitch(HWND, UiAction, bool, bool) noexcept;
    void CmdEditProfileMatchExe(HWND, UiAction, bool, bool) noexcept;
    void CmdEditProfileMatchTitle(HWND, UiAction, bool, bool) noexcept;
    void CmdExportProfileJson(HWND, UiAction, bool, bool) noexcept;
    void CmdImportProfileJson(HWND, UiAction, bool, bool) noexcept;
    void CmdExportWorkspaceJson(HWND, UiAction, bool, bool) noexcept;
    void CmdImportWorkspaceJson(HWND, UiAction, bool, bool) noexcept;

    // New Rule Picker & Filter Strip
    void CmdCloseNewRulePicker(HWND, UiAction, bool, bool) noexcept;
    void CmdCreateRuleFromTemplate(HWND, UiAction, bool, bool) noexcept;
    void CmdPasteRuleFromJson(HWND, UiAction, bool, bool) noexcept;
    void CmdFilterCategory(HWND, UiAction, bool, bool) noexcept;
    void CmdFilterLayer(HWND, UiAction, bool, bool) noexcept;
    void CmdFilterEnabledOnly(HWND, UiAction, bool, bool) noexcept;
    void CmdFilterDevice(HWND, UiAction, bool, bool) noexcept;
    void CmdSearchFocus(HWND, UiAction, bool, bool) noexcept;
    void CmdSearchClear(HWND, UiAction, bool, bool) noexcept;

    // Keymap Grid & Layers
    void CmdSelectLayer(HWND, UiAction, bool, bool) noexcept;
    void CmdAddLayer(HWND, UiAction, bool, bool) noexcept;
    void CmdDeleteLayer(HWND, UiAction, bool, bool) noexcept;
    void CmdRenameLayer(HWND, UiAction, bool, bool) noexcept;
    void CmdKeymapToggleGrid(HWND, UiAction, bool, bool) noexcept;
    void CmdKeymapSelectKey(HWND, UiAction, bool, bool) noexcept;
    void CmdKeymapJumpRule(HWND, UiAction, bool, bool) noexcept;
    void CmdKeymapLayerCurveEdit(HWND, UiAction, bool, bool) noexcept;
    void CmdKeymapGamepadProfileEdit(HWND, UiAction, bool, bool) noexcept;

    // Rule Cards & Settings
    void CmdRuleSelect(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleToggleEnabled(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleToggleExpand(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleTogglePin(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleToggleWrapRows(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleTogglePopOut(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleOpenSettings(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleDuplicate(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleDelete(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleCopyJson(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleMove(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleDragDrop(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleRename(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleEditSetting(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleCyclePriority(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleCycleConcurrency(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleCycleFeedback(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleCycleJitterMode(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleToggleSuppress(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleToggleReleaseToAbort(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleToggleLayerGateBit(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleCycleDevice(HWND, UiAction, bool, bool) noexcept;
    void CmdActionRailScrollStep(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleSetPriority(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleSetConcurrency(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleSetFeedback(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleEditAppOverride(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleSelectRunningApp(HWND, UiAction, bool, bool) noexcept;
    void CmdRuleToggleExclusiveMouse(HWND, UiAction, bool, bool) noexcept;

    // Trigger Node & Popover
    void CmdTriggerOpenPopover(HWND, UiAction, bool, bool) noexcept;
    void CmdTriggerListen(HWND, UiAction, bool, bool) noexcept;
    void CmdTriggerClear(HWND, UiAction, bool, bool) noexcept;
    void CmdTriggerSetType(HWND, UiAction, bool, bool) noexcept;
    void CmdTriggerSetMode(HWND, UiAction, bool, bool) noexcept;
    void CmdTriggerSetSocdMode(HWND, UiAction, bool, bool) noexcept;
    void CmdTriggerToggleFlag(HWND, UiAction, bool, bool) noexcept;
    void CmdTriggerSecondaryCode(HWND, UiAction, bool, bool) noexcept;
    void CmdTriggerFieldEdit(HWND, UiAction, bool, bool) noexcept;

    // Condition Group & Nodes
    void CmdConditionCycleOp(HWND, UiAction, bool, bool) noexcept;
    void CmdConditionAdd(HWND, UiAction, bool, bool) noexcept;
    void CmdConditionOpenPopover(HWND, UiAction, bool, bool) noexcept;
    void CmdConditionDelete(HWND, UiAction, bool, bool) noexcept;
    void CmdConditionToggleInvert(HWND, UiAction, bool, bool) noexcept;
    void CmdConditionCycleFailPolicy(HWND, UiAction, bool, bool) noexcept;
    void CmdConditionSetKind(HWND, UiAction, bool, bool) noexcept;
    void CmdConditionPickPixel(HWND, UiAction, bool, bool) noexcept;
    void CmdConditionLockCenter(HWND, UiAction, bool, bool) noexcept;
    void CmdConditionCaptureTemplate(HWND, UiAction, bool, bool) noexcept;
    void CmdConditionFieldEdit(HWND, UiAction, bool, bool) noexcept;
    void CmdConditionSliderTol(HWND, UiAction, bool, bool) noexcept;

    // Action Nodes & Popovers
    void CmdActionOpenPopover(HWND, UiAction, bool, bool) noexcept;
    void CmdActionOpenInsertMenu(HWND, UiAction, bool, bool) noexcept;
    void CmdActionInsertKind(HWND, UiAction, bool, bool) noexcept;
    void CmdActionDelete(HWND, UiAction, bool, bool) noexcept;
    void CmdActionDuplicate(HWND, UiAction, bool, bool) noexcept;
    void CmdActionMove(HWND, UiAction, bool, bool) noexcept;
    void CmdActionDragDrop(HWND, UiAction, bool, bool) noexcept;
    void CmdActionListenKey(HWND, UiAction, bool, bool) noexcept;
    void CmdActionToggleTimingMode(HWND, UiAction, bool, bool) noexcept;
    void CmdActionDutySlider(HWND, UiAction, bool, bool) noexcept;
    void CmdActionCurveEdit(HWND, UiAction, bool, bool) noexcept;
    void CmdActionPickColor(HWND, UiAction, bool, bool) noexcept;
    void CmdActionFieldEdit(HWND, UiAction, bool, bool) noexcept;
    void CmdActionRadialEditSlice(HWND, UiAction, bool, bool) noexcept;

    // Modifiers, Recorder, Inspector, Radial, Inline Field Steppers
    void CmdModifierPillToggle(HWND, UiAction, bool, bool) noexcept;
    void CmdModifierPillCycle(HWND, UiAction, bool, bool) noexcept;
    void CmdRecorderAction(HWND, UiAction, bool, bool) noexcept;
    void CmdInspectorAction(HWND, UiAction, bool, bool) noexcept;
    void CmdRadialAction(HWND, UiAction, bool, bool) noexcept;
    void CmdFieldAction(HWND, UiAction, bool, bool) noexcept;

    // Settings Modal
    void CmdSettingsTab(HWND, UiAction, bool, bool) noexcept;
    void CmdSetToggleFlag(HWND, UiAction, bool, bool) noexcept;
    void CmdSetAnimQuality(HWND, UiAction, bool, bool) noexcept;
    void CmdSetShaderQuality(HWND, UiAction, bool, bool) noexcept;
    void CmdSetUiScalePct(HWND, UiAction, bool, bool) noexcept;
    void CmdSetAccent(HWND, UiAction, bool, bool) noexcept;
    void CmdSetPowerMode(HWND, UiAction, bool, bool) noexcept;
    void CmdSetPollHz(HWND, UiAction, bool, bool) noexcept;
    void CmdSetSpinPolicy(HWND, UiAction, bool, bool) noexcept;
    void CmdSetWatchdogTimeoutMs(HWND, UiAction, bool, bool) noexcept;
    void CmdSetBindHotkey(HWND, UiAction, bool, bool) noexcept;
    void CmdSetSelectHwProfile(HWND, UiAction, bool, bool) noexcept;
    void CmdSetCycleDeviceNickname(HWND, UiAction, bool, bool) noexcept;
    void CmdSetRefreshHw(HWND, UiAction, bool, bool) noexcept;
    void CmdSetOpenDataFolder(HWND, UiAction, bool, bool) noexcept;
    void CmdSetResetAll(HWND, UiAction, bool, bool) noexcept;

    // ---- Engine & Input Threads (`src/app_engine_threads.cpp`) --------------------
    void RunStartupPacingSelfTest() noexcept;
    void EngineThreadMain(bool selfTest, std::atomic<bool>* engineReadyFlag = nullptr) noexcept;
    void GameInputThreadMain(std::atomic<bool>* inputReadyFlag) noexcept;

    // ---- Self-test & Benchmark (`src/app_selftest.cpp`) ---------------------------
    [[nodiscard]] int RunSelfTest() noexcept;
    [[nodiscard]] int RunBenchmark() noexcept;
    void RunSelfTestInUi(HWND hwnd) noexcept;
    void RunBenchmarkInUi(HWND hwnd) noexcept;
};

} // namespace mask::app
