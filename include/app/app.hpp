#pragma once

// Modular Application Coordinator for Mask v3 (`mask::app::App`).
// Owns all Schema v3 runtime subsystems, worker threads, borderless monochrome Win32 window/tray
// lifecycle, 3 node-graph profile banks, EditorServices adapter, command dispatch, persistence /
// legacy migration, and self-test/benchmark runners.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "core/core_contracts.hpp"
#include "core/timing_engine.hpp"
#include "core/watchdog.hpp"
#include "engine/complex_sequence_engine.hpp"
#include "engine/macro_recorder.hpp"
#include "engine/macro_runtime.hpp"
#include "engine/parallel_output_hub.hpp"
#include "engine/parallel_rule_scheduler.hpp"
#include "engine/rule_compiler.hpp"
#include "engine/rule_model.hpp"
#include "graph/graph_compiler.hpp"
#include "graph/graph_document.hpp"
#include "graph/graph_store.hpp"
#include "hid/hidmaestro_bridge.hpp"
#include "hid/native_hid_transport.hpp"
#include "input/app_switcher.hpp"
#include "input/gamepad_engine.hpp"
#include "input/input_pipeline.hpp"
#include "input/remap_engine.hpp"
#include "persist/app_model.hpp"
#include "persist/app_settings.hpp"
#include "persist/profile_json_v3.hpp"
#include "resource.h"
#include "sensing/audio_trigger_engine.hpp"
#include "sensing/eyedropper_overlay.hpp"
#include "sensing/pixel_trigger_engine.hpp"
#include "ui/canvas_view.hpp"
#include "ui/inspector_view.hpp"
#include "ui/radial_overlay.hpp"
#include "ui/shell_view.hpp"
#include "ui/theme_monochrome.hpp"
#include "ui/ui_gpu_renderer.hpp"
#include "ui/ui_kernel.hpp"
#include "ui/ui_motion.hpp"

#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace mask::app {

struct LaunchOptions {
    bool selfTest{false};
    bool bench{false};
    bool benchLatency{false};
    bool benchRing{false};
    bool probeDelivery{false};  // --probe-delivery: real virtual devices, needs administrator
    bool probeSimulated{false}; // --probe-delivery-sim: the same on the loopback device with a pretend reader
    bool relaunched{false};
    bool startMinimized{false};
    std::wstring dataDir{};  // --data-dir <path>: isolated settings and profiles (development)
    std::wstring uiState{};  // --ui-state <tokens>: opens a given screen (needs --data-dir)
};

struct PendingCommandApproval {
    uint8_t  slotIdx{0};
    uint16_t stepIdx{0};
    bool     isShell{false};
    wchar_t  text[512]{};
};

inline constexpr UINT_PTR kUiTimerId          = 1001;
inline constexpr UINT_PTR kAnimTimerId        = 1003; // 16ms ONLY while focused & Motion/loupe/telemetry active
inline constexpr UINT_PTR kTrimMemTimerId     = 1004; // 5s one-shot working-set trim when minimized
inline constexpr UINT_PTR kRadialTickTimerId  = 1006; // 16ms ONLY while RadialOverlay visible & animating

inline constexpr UINT     kUiFocusedIntervalMs    = 120;
inline constexpr UINT     kUiBackgroundIntervalMs = 1000;
inline constexpr UINT     kAnimIntervalMs         = 16;
inline constexpr UINT     kTrimMemDelayMs         = 5000;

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

inline constexpr ULONGLONG kToastLifetimeMs    = 4500;
inline constexpr const wchar_t* kWindowClass   = L"MaskMacroEngineWindow";
inline constexpr const wchar_t* kWindowTitle   = L"Mask";
inline constexpr const wchar_t* kMutexName     = L"Local\\MaskMacroEngine.SingleInstance";

// app_delivery_probe.cpp
[[nodiscard]] int RunDeliveryProbe(bool simulated) noexcept;

inline constexpr float kDefaultWidthDip  = 1280.0f;
inline constexpr float kDefaultHeightDip = 820.0f;
inline constexpr float kMinWidthDip      = 720.0f;
inline constexpr float kMinHeightDip     = 480.0f;

class App {
public:
    App() noexcept = default;
    ~App() noexcept = default;

    App(const App&) = delete;
    App& operator=(const App&) = delete;

    [[nodiscard]] int Run(const LaunchOptions& opts) noexcept;

private:
    class ServicesAdapter;
    friend class ServicesAdapter;

    // Owned Schema v3 runtime subsystems (zero global singletons)
    mask::core::EngineSharedState           sharedState_{};
    mask::timing::TimingEngine              timingEngine_{};
    mask::hid::ParallelOutputHub            outputHub_{sharedState_, timingEngine_};
    mask::runtime::ParallelRuleScheduler    ruleScheduler_{sharedState_, timingEngine_, outputHub_};
    mask::runtime::CompiledSnapshotHolder   snapshotHolder_{};
    mask::app::AppModel                     model_{sharedState_, &snapshotHolder_};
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

    // Node-graph documents (3 banks) & compiled output
    std::array<mask::graph::GraphDocument, mask::graph::kBankCount> banks_{};
    std::array<std::wstring, mask::graph::kBankCount>               bankPaths_{};
    std::array<uint64_t, mask::graph::kBankCount>                   savedBankRev_{};
    std::array<uint64_t, mask::graph::kBankCount>                   savedBankViewRev_{};
    int                                                             bankIndex_{0};
    mask::graph::GraphCompileResult                                 compileResult_{};
    int                                                             compiledBank_{-1};
    uint64_t                                                        compiledRev_{0ULL};
    bool                                                            runActive_{false};
    bool                                                            graphSavePending_{false};
    ULONGLONG                                                       graphLastChangeTick_{0ULL};

    // Monochrome v3 UI engine & immediate-mode shell/canvas state
    mask::ui::GpuCanvas        canvas_{};
    mask::ui::MotionSystem     motion_{};
    mask::ui::CanvasState      canvasState_{};
    mask::ui::ShellState       shellState_{};
    mask::ui::ShellLayout      lastLayout_{};
    mask::ui::HitList          hits_{};
    mask::ui::TextEditState    textEdit_{};
    mask::ui::DropdownState    dropdown_{};
    mask::ui::Cmd              hoveredCmd_{};
    mask::ui::Cmd              pressedCmd_{};
    mask::ui::Cmd              captureTarget_{};
    ULONGLONG                  captureArmTick_{0ULL};

    // Selection & scroll
    std::vector<mask::graph::NodeId> selectedNodes_{};
    mask::graph::LinkId              selectedLink_{mask::graph::kInvalidLink};
    float                            inspectorScroll_{0.0f};
    float                            settingsScroll_{0.0f};

    // Generic slider drag state
    bool        sliderDragging_{false};
    mask::ui::Cmd activeSliderCmd_{};
    D2D1_RECT_F activeSliderRect_{};
    double      activeSliderMin_{0.0};
    double      activeSliderMax_{1.0};
    double      activeSliderStep_{0.0};
    bool        activeSliderLog_{false};

    // Divider drag state (1 = left, 2 = right)
    int   dividerDragging_{0};
    float dividerStartX_{0.0f};
    float dividerStartW_{0.0f};

    // Palette tile drag-to-canvas state
    bool                  paletteDragActive_{false};
    bool                  paletteDragMoved_{false};
    mask::graph::NodeKind paletteDragKind_{mask::graph::NodeKind::MouseTrigger};
    float                 paletteDragStartX_{0.0f};
    float                 paletteDragStartY_{0.0f};

    // Overlays, diagnostics, eyedropper & toast
    bool                  settingsOpen_{false};
    int                   settingsTab_{0};
    bool                  diagnosticsExpanded_{false};
    std::wstring          diagnosticsText_{};
    bool                  pendingResetSettingsConfirm_{false};
    bool                  eyedropperActive_{false};
    mask::graph::NodeId   eyedropperNodeId_{mask::graph::kInvalidNode};
    mask::ui::LoupeSample loupeSample_{};
    std::wstring          toastText_{};
    ULONGLONG             toastStartTick_{0ULL};
    bool                  lastFrameTelemetryActive_{false};

    // Worker threads
    std::thread gameInputThread_{};
    std::thread engineThread_{};
    std::thread outputWorker_{};

    // Cross-thread coordination flags
    std::atomic<bool>     uiNotifyPending_{false};
    std::atomic<bool>     outputWorkerBusy_{false};
    std::atomic<uint64_t> activeRuleMask_{0ULL};
    std::atomic<uint64_t> controlEpoch_{1ULL};
    uint64_t engineSeenEpoch_{0ULL}; // engine thread, or whoever borrows its pass
    uint64_t engineSeenSim_{0ULL};
    [[nodiscard]] bool RunBorrowedEnginePass() noexcept;

    // Thread-safe pending imported command approval mailbox (fixed 32-slot ring)
    SRWLOCK                                approvalLock_ = SRWLOCK_INIT;
    std::array<PendingCommandApproval, 32> approvalQueue_{};
    size_t                                 approvalHead_{0};
    size_t                                 approvalTail_{0};
    size_t                                 approvalCount_{0};
    bool                                   commandApprovalDialogActive_{false};

    // Thread-safe bridge notification mailbox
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

    // Window, tray, focus, timer & input state
    HWND      hwnd_{nullptr};
    HICON     iconLarge_{nullptr};
    HICON     iconSmall_{nullptr};
    bool      trayAdded_{false};
    bool      hiddenToTray_{false};
    bool      windowFocused_{true};
    bool      animTimerActive_{false};
    bool      trimTimerActive_{false};
    bool      radialTimerActive_{false};
    UINT      uiTimerMs_{0};
    float     cursorDipX_{0.0f};
    float     cursorDipY_{0.0f};
    bool      cursorInside_{false};
    bool      leftMouseDown_{false};
    bool      spaceHeld_{false};
    bool      lastObservedPaused_{false};
    uint64_t  lastObservedTriggers_{0ULL};
    uint32_t  lastObservedInstances_{0U};
    bool      fitPending_{false}; // Fit the graph to the canvas on the next frame
    bool      occludedSkip_{false};   // A frame was skipped while the window was covered
    mask::ui::DeliveryLane clicks_{}; // Refreshed once per drawn frame
    mask::ui::DeliveryLane keys_{};
    uint8_t   devLook_{0};   // --ui-state look:N appearance only: 1 running, 2 paused, 3 lost inputs, 4 needs administrator
    float     devDpi_{0.0f}; // --ui-state dpi:N render scale, 0 = the real one
    double    frameStartSec_{0.0};
    double    lastFrameSec_{0.0};
    int       autoReconnectAttempts_{0};
    ULONGLONG nextAutoReconnectTick_{0};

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

    // ---- Graph Banks & Compilation (`src/app/app_graph_ops.cpp`) ------------------
    [[nodiscard]] mask::graph::GraphDocument& ActiveDoc() noexcept;
    [[nodiscard]] const mask::graph::GraphDocument& ActiveDoc() const noexcept;
    void ResolveBankPaths() noexcept;
    [[nodiscard]] int LoadGraphBanksFromDisk() noexcept;
    [[nodiscard]] bool SaveBankToDisk(int idx) noexcept;
    [[nodiscard]] bool SaveAllBanksAndSettings() noexcept;
    void MarkGraphDirty() noexcept;
    void SwitchToBank(HWND hwnd, int idx) noexcept;
    void CompileAndPublishActiveGraph() noexcept;
    void SyncShellUndoFlags() noexcept;
    void PruneSelectionToDoc() noexcept;
    void HandleCanvasAction(HWND hwnd, const mask::ui::CanvasAction& act) noexcept;
    void ImportGraphFromDialog(HWND hwnd) noexcept;
    void ExportGraphFromDialog(HWND hwnd) noexcept;
    void CopySelectedNodes(HWND hwnd) noexcept;
    void PasteNodesFromClipboard(HWND hwnd) noexcept;
    void DuplicateSelectedNodes(HWND hwnd) noexcept;
    void DeleteSelection(HWND hwnd) noexcept;
    void UpdateLoupeSample() noexcept;
    [[nodiscard]] bool IsLoupeActive() const noexcept;
    [[nodiscard]] bool ConfirmTrustCommandNode(HWND hwnd, mask::graph::NodeId id) noexcept;
    void BrowsePathForNode(HWND hwnd, mask::graph::NodeId id, uint16_t paramIdx) noexcept;

    // ---- Command Dispatch & Editing (`src/app/app_commands.cpp`) ------------------
    void DispatchCmd(HWND hwnd, const mask::ui::Cmd& cmd, const std::wstring* text) noexcept;
    void ApplySliderValueFromCursor(HWND hwnd, float dipX) noexcept;
    [[nodiscard]] std::wstring InitialTextForCmd(const mask::ui::Cmd& cmd) const;
    void BeginTextEdit(HWND hwnd, const mask::ui::Cmd& target, const std::wstring& initial, bool numeric) noexcept;
    void CommitTextEdit(HWND hwnd) noexcept;
    void CancelTextEdit(HWND hwnd) noexcept;
    void BeginKeyCapture(HWND hwnd, const mask::ui::Cmd& target) noexcept;
    void CancelKeyCapture(HWND hwnd) noexcept;
    void CompleteKeyCapture(HWND hwnd, uint16_t vk) noexcept;
    void PasteIntoTextEdit() noexcept;
    void HandleSettingsChanged(HWND hwnd) noexcept;
    void OpenSettings(HWND hwnd, int tab = 0) noexcept;
    void CloseSettings(HWND hwnd) noexcept;
    void ResetAllSettingsWithConfirm(HWND hwnd) noexcept;
    void OpenDataFolder(HWND hwnd) noexcept;

    // ---- Window Lifecycle & Rendering (`src/app/app_window.cpp`) ------------------
    [[nodiscard]] int RunGuiLoop(const LaunchOptions& opts) noexcept;
    void ApplyDevUiState(HWND hwnd, const std::wstring& tokens) noexcept;
    void RenderFrame(HWND hwnd) noexcept;
    void RefreshDeliveryCounts() noexcept;
    void ApplyDevLook(mask::ui::UiFrame& frame) const noexcept;
    [[nodiscard]] mask::ui::UiFrame BuildUiFrame(HWND hwnd, float nowSec, float dtSec) noexcept;
    void EnsureAnimTimer(HWND hwnd) noexcept;
    void UpdateUiTimerCadence(HWND hwnd) noexcept;
    void OnAnimTimer(HWND hwnd) noexcept;
    void OnUiTimer(HWND hwnd) noexcept;
    void SaveCurrentWindowBounds(HWND hwnd) noexcept;
    void StartEyedropper(HWND hwnd, mask::graph::NodeId nodeId) noexcept;
    void CancelTriggerEyedropper(HWND hwnd) noexcept;
    void FinishTriggerEyedropperPick(HWND hwnd) noexcept;
    void QueueCommandApproval(uint8_t slotIdx, uint16_t stepIdx, bool isShell, const wchar_t* text) noexcept;
    void ProcessPendingCommandApprovals(HWND hwnd) noexcept;
    void QueueBridgeUiNotification(const mask::runtime::RuntimeBridgeCommand& cmd, const char* resolvedText) noexcept;
    void ProcessPendingBridgeNotifications(HWND hwnd) noexcept;
    void OpenRadialForRuleIndex(HWND hwnd, int32_t ruleIdx) noexcept;

    // ---- Win32 Message & Input Routing (`src/app/app_window_input.cpp`) -----------
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;
    LRESULT HandleMouseMove(HWND hwnd, LPARAM lParam) noexcept;
    LRESULT HandleMouseDown(HWND hwnd, int button, LPARAM lParam) noexcept;
    LRESULT HandleMouseUp(HWND hwnd, int button, LPARAM lParam) noexcept;
    LRESULT HandleDoubleClick(HWND hwnd, LPARAM lParam) noexcept;
    LRESULT HandleMouseWheel(HWND hwnd, WPARAM wParam, LPARAM lParam) noexcept;
    LRESULT HandleKeyDown(HWND hwnd, WPARAM wParam, LPARAM lParam) noexcept;
    LRESULT HandleKeyUp(HWND hwnd, WPARAM wParam) noexcept;
    LRESULT HandleChar(HWND hwnd, WPARAM wParam) noexcept;
    void MoveFocus(HWND hwnd, int dir) noexcept;
    void ActivateFocus(HWND hwnd) noexcept;

    // ---- Chrome & System Tray (`src/app/app_tray.cpp`) ----------------------------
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

    // ---- Settings & Engine Sync (`src/app/app_settings_io.cpp`) -------------------
    void NotifyUi() noexcept;
    void PlayFeedbackTone(bool high) noexcept;
    void ShowToast(HWND hwnd, const wchar_t* message) noexcept;
    void SyncAllEnginesFromModel() noexcept;
    void SyncMonitorBoundsToEngine() noexcept;
    void OnForegroundAppChanged(const wchar_t* exeName, const wchar_t* windowTitle) noexcept;
    void StopEverythingRunning() noexcept;
    void UpdateTriggerSuppression() noexcept;
    void StartOutputWorker() noexcept;
    void RestartAsAdministrator(HWND hwnd) noexcept;
    void CopyTextToClipboard(HWND hwnd, std::wstring_view text) noexcept;
    [[nodiscard]] std::wstring ReadTextFromClipboard() noexcept;

    // ---- Engine & Input Threads (`src/app/app_engine_threads.cpp`) ----------------
    void RunStartupPacingSelfTest() noexcept;
    void EngineThreadMain(bool selfTest, std::atomic<bool>* engineReadyFlag = nullptr) noexcept;
    void GameInputThreadMain(std::atomic<bool>* inputReadyFlag) noexcept;

    // ---- Self-test & Benchmark (`src/app/app_selftest.cpp`) -----------------------
    [[nodiscard]] int RunSelfTest() noexcept;
    [[nodiscard]] int RunBenchmark() noexcept;
    [[nodiscard]] bool RunHandoffSelfTest() noexcept; // app_handoff_selftest.cpp
    [[nodiscard]] int RunLatencyBenchmark() noexcept;
    void RunSelfTestInUi(HWND hwnd) noexcept;
    void RunBenchmarkInUi(HWND hwnd) noexcept;
};

} // namespace mask::app
