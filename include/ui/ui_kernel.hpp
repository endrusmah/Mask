#pragma once

// UI kernel for the Mask v3 node-graph editor: commands, hit regions and the per-frame
// read-only state handed to every view.
//
// Interaction model (retained hit list, immediate-mode drawing):
// 1. Each frame the App builds a `UiFrame` and every view draws itself, pushing `Hit`s.
// 2. Mouse/keyboard messages are hit-tested against the last frame's `HitList` (top-most =
//    last pushed). Clicking a `Hit` dispatches its `Cmd`; slider hits are dragged generically by
//    the App, which dispatches the same `Cmd` with `value` set; text/number hits open the shared
//    text editor and dispatch on commit with the edited text; key-capture hits arm the capture
//    and dispatch with value = VK.
// 3. The node canvas does its own hit-testing for nodes, ports and wires (it owns geometry),
//    but still pushes a background `Hit` so the rest of the shell can test against it.
//
// Ownership: the App (workspace specialist) owns dispatch; the inspector/settings specialist
// handles every `CmdKind` in the Node*/Link*/Bank*/Settings* groups through
// `HandleInspectorCmd` / `HandleSettingsCmd` (inspector_view.hpp).

#include "graph/graph_types.hpp"
#include "ui/theme_monochrome.hpp"
#include "ui/ui_motion.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <algorithm>
#include <windows.h>
#include <d2d1_1.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace mask::graph {
class GraphDocument;
struct GraphCompileResult;
} // namespace mask::graph

namespace mask::core {
struct GraphTelemetry;
} // namespace mask::core

namespace mask::settings {
struct AppSettings;
} // namespace mask::settings

namespace mask::ui {

class GpuCanvas;

// =====================================================================================
//  Commands
// =====================================================================================

enum class CmdKind : uint16_t {
    None = 0,

    // Backdrops / generic
    ModalBackdrop,          // Click outside a modal/popover: closes it
    DropdownSelect,         // Internal: option chosen in an open dropdown (App re-dispatches target)

    // Top bar
    OpenSettings,
    OpenFileMenu,
    ImportJson,
    ExportJson,
    SelectBank,             // a = bank 0..2
    OpenShortcuts,          // Keyboard shortcut list (F1)
    StatusDetails,          // Status popover: run state, virtual devices, delivery
    RunToggle,              // RUN: start / stop listening for triggers
    PauseToggle,            // PAUSE (F8)
    Panic,                  // Software emergency stop
    WindowMinimize,
    WindowMaximize,
    WindowClose,

    // Left palette
    TogglePalette,
    PaletteFilterEdit,      // Text field commit/edit; text = filter
    PaletteSectionToggle,   // a = NodeCategory
    PaletteSpawn,           // a = NodeKind (double-click: viewport center)
    PaletteDragBegin,       // a = NodeKind (drag a tile onto the canvas)
    PaletteRailCategory,    // a = NodeCategory: expand panel and scroll to the section
    ToggleGridSnap,

    // Canvas toolbar
    FitView,
    AutoLayout,
    Undo,
    Redo,
    ZenMode,                // Hide / show both side panels (F11)
    ZoomIn,
    ZoomOut,
    ZoomReset,              // 100%

    // Context menu (act on the selection)
    EditCopy,
    EditDuplicate,
    EditDelete,

    // Right inspector frame
    ToggleInspector,

    // Quick-add popover
    QuickAddOpen,           // Opens at the canvas center
    QuickAddFilterEdit,     // text = filter
    QuickAddSelect,         // a = NodeKind
    QuickAddClose,

    // ---- Inspector: node (owner: inspector specialist) ----
    NodeParamSet,           // a = NodeId, b = param index, value = number, text = text payload
    NodeParamCapture,       // a = NodeId, b = param index (Key params: arm key capture)
    NodePickColor,          // a = NodeId: global eyedropper for Color Match / Wait For Color / If
    NodeLockCenter,         // a = NodeId: anchor = screen center
    NodeToggleDisabled,     // a = NodeId
    NodeToggleCollapsed,    // a = NodeId
    NodeRename,             // a = NodeId, text = name
    NodeDelete,             // a = NodeId
    NodeDuplicate,          // a = NodeId
    NodeTrustCommand,       // a = NodeId: confirm an imported Launch App / Run Command
    NodeBrowsePath,         // a = NodeId, b = param index (file picker)

    // ---- Inspector: link ----
    LinkSetFlow,            // a = LinkId, value = FlowMode
    LinkSetDelay,           // a = LinkId, value = ms
    LinkSetJitter,          // a = LinkId, value = percent
    LinkSetCondition,       // a = LinkId, value = EdgeCondition
    LinkSetConditionArg,    // a = LinkId, value = arg (layer / vk / percent), text = code string
    LinkCaptureKey,         // a = LinkId: arm key capture for KeyHeld condition
    LinkSetLabel,           // a = LinkId, text = label
    LinkToggleMute,         // a = LinkId
    LinkDelete,             // a = LinkId

    // ---- Inspector: profile / bank (nothing selected) ----
    BankRename,             // text
    BankSetLayerName,       // a = layer, text
    BankSetStartLayer,      // value
    BankSetReleasePolicy,   // value
    BankSetConcurrency,     // value
    BankSetPriority,        // value
    BankToggleAutoSwitch,
    BankSetAutoSwitchExe,   // text
    BankClearGraph,         // Removes every node (undoable)
    BankResetStarter,       // Replaces with the starter graph (undoable)
    LoadTemplate,           // a = template index: adds the ready-made flow (undoable)
    InspectorSectionToggle, // Shows / hides the Layers group

    // ---- Settings modal ----
    SettingsClose,
    SettingsTab,            // a = tab index
    SettingsSetTheme,       // value = ThemeMode
    SettingsSetAnimation,   // value = MotionQuality
    SettingsSetUiScale,     // value = percent 90..125
    SettingsToggle,         // a = SettingsFlag
    SettingsSetValue,       // a = SettingsField, value
    SettingsCaptureHotkey,  // a = 0 pause, 1 stop-all
    SettingsClearHotkey,    // a = 0 pause, 1 stop-all
    SettingsSelectHardware, // a = 0 mouse, 1 keyboard, 2 gamepad; b = preset index
    SettingsToggleDiagnostics,
    SettingsRunSelfTest,
    SettingsRunBenchmark,
    SettingsCopyDiagnostics,
    SettingsRefreshHardware,
    SettingsRestartAsAdmin,
    SettingsOpenDataFolder,
    SettingsResetAll,

    Count
};

/// Boolean settings toggled with CmdKind::SettingsToggle (a = flag).
enum class SettingsFlag : int32_t {
    StartWithWindows = 0,
    StartMinimized,
    MinimizeToTray,
    AlwaysOnTop,
    RememberBounds,
    ConfirmDelete,
    InspectorAutoExpand,
    LowResourceUnfocused,
    TrimMemoryMinimized,
    PanicChord,
    StopOnSessionLock,
    SuppressWhileTyping,
    SoundFeedback,
    AutoElevate,
    PromptUntrusted,
    SimulateOnlyDefault,
    WindowsInput,
    Count
};

/// Numeric settings set with CmdKind::SettingsSetValue (a = field).
enum class SettingsField : int32_t {
    PowerMode = 0,     // 0 balanced, 1 max performance, 2 eco
    PollHz,            // 250 / 500 / 1000
    SpinPolicy,        // 0 auto, 1 max precision, 2 eco
    WatchdogTimeoutMs, // 100..5000
    AutosaveDelayMs,
    RegistrationMode,  // 0 every input counts, 1 frame-safe
    FrameSafeHoldMs,   // 1..100
    FrameSafeGapMs,    // 1..100
    Count
};

struct Cmd {
    CmdKind kind{CmdKind::None};
    int32_t a{-1};
    int32_t b{-1};
    double  value{0.0};

    [[nodiscard]] constexpr bool IsNone() const noexcept { return kind == CmdKind::None; }
    /// Identity used for hover/press/edit matching (ignores value).
    [[nodiscard]] constexpr bool SameTarget(const Cmd& o) const noexcept {
        return kind == o.kind && a == o.a && b == o.b;
    }
};

// =====================================================================================
//  Hit regions
// =====================================================================================

enum class HitKind : uint8_t {
    Click = 0,     // Dispatch on button-up inside
    SliderH,       // Drag horizontally: value = min..max (log if flag), snapped to step
    TextField,     // Opens the text editor; dispatch with text on Enter/blur
    NumberField,   // Same, numeric; also supports wheel/drag-scrub
    KeyCapture,    // Arms capture; dispatch with value = VK (mouse buttons included)
    Dropdown,      // Opens a dropdown popover with `options`
    DragSource,    // Press + drag starts a custom drag (palette tiles, panel dividers)
    Passive        // Blocks hits below (panels, modal surfaces), no action
};

enum class HitCursor : uint8_t {
    Arrow = 0,
    Hand,
    IBeam,
    SizeWE,
    SizeAll,
    Cross
};

inline constexpr uint8_t kHitLogScale = 0x01U;

struct DropdownOption {
    const wchar_t* label;
    double         value;
};

struct Hit {
    D2D1_RECT_F           rect{};
    Cmd                   cmd{};
    HitKind               kind{HitKind::Click};
    HitCursor             cursor{HitCursor::Hand};
    uint8_t               flags{0};
    double                min{0.0};
    double                max{1.0};
    double                step{0.0};
    const DropdownOption* options{nullptr}; // Must outlive the frame (static tables)
    uint16_t              optionCount{0};
    const wchar_t*        tip{nullptr};     // Tooltip; must outlive the frame (static text)
};

class HitList {
public:
    void Clear() noexcept {
        hits_.clear();
        clipped_ = false;
    }
    /// While set, pushed rects are cut to `clip` (scrolling views); nullptr removes it.
    void SetClip(const D2D1_RECT_F* clip) noexcept {
        clipped_ = clip != nullptr;
        if (clipped_) {
            clip_ = *clip;
        }
    }
    void Push(Hit h) {
        if (clipped_) {
            h.rect.left = std::max(h.rect.left, clip_.left);
            h.rect.top = std::max(h.rect.top, clip_.top);
            h.rect.right = std::min(h.rect.right, clip_.right);
            h.rect.bottom = std::min(h.rect.bottom, clip_.bottom);
            if (h.rect.right <= h.rect.left || h.rect.bottom <= h.rect.top) {
                return;
            }
        }
        hits_.push_back(h);
    }
    void PushClick(const D2D1_RECT_F& r, const Cmd& c, HitCursor cur = HitCursor::Hand,
                   const wchar_t* tip = nullptr) {
        Hit h{};
        h.rect = r;
        h.cmd = c;
        h.cursor = cur;
        h.tip = tip;
        Push(h);
    }
    void PushPassive(const D2D1_RECT_F& r) {
        Hit h{};
        h.rect = r;
        h.kind = HitKind::Passive;
        h.cursor = HitCursor::Arrow;
        Push(h);
    }
    /// Top-most (last pushed) hit containing the point, or nullptr.
    [[nodiscard]] const Hit* Test(float x, float y) const noexcept {
        for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
            const D2D1_RECT_F& r = it->rect;
            if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) {
                return &*it;
            }
        }
        return nullptr;
    }
    [[nodiscard]] const std::vector<Hit>& All() const noexcept { return hits_; }

private:
    std::vector<Hit> hits_{};
    D2D1_RECT_F      clip_{};
    bool             clipped_{false};
};

// =====================================================================================
//  Per-frame state
// =====================================================================================

enum class RunState : uint8_t {
    Ready = 0,    // Not running (RUN off)
    Running,      // Listening for triggers
    Paused        // Running but paused (F8)
};

enum class HardwareState : uint8_t {
    Connected = 0,
    Disconnected,
    AdminRequired,
    Starting
};

enum class InspectorMode : uint8_t {
    Profile = 0,  // Nothing selected
    Node,
    Link
};

/// Active text edit (palette filter, node names, numeric fields, ...).
struct TextEditState {
    bool         active{false};
    Cmd          target{};       // Dispatched with the text on commit
    bool         numeric{false};
    std::wstring buffer{};
    size_t       caret{0};
    bool         selectAll{false};
};

/// Open dropdown popover (rendered last, above everything).
struct DropdownState {
    bool                  open{false};
    Cmd                   target{};   // Dispatched with value = chosen option value
    D2D1_RECT_F           anchor{};
    const DropdownOption* options{nullptr};
    uint16_t              optionCount{0};
    double                current{0.0};
};

/// A monitor as shown in the UI ("Monitor 2  2560x1440").
struct MonitorLabel {
    std::wstring label;
    RECT         bounds{};
};

/// A physical input device as shown in the UI.
struct DeviceLabel {
    std::wstring label;   // Friendly name or nickname
    std::string  id;      // Raw Input / GameInput id persisted in Device params
};

/// Live screen sample for the selected color node (the Single Color Island).
struct LoupeSample {
    bool                     valid{false};
    std::array<uint32_t, 225> pixels{}; // 15x15 XRGB
    uint32_t                 centerRgb{0};
    bool                     matched{false};
};

/// Delivery counts in inputs (one press or one release), clicks and keys apart.
struct DeliveryLane {
    uint64_t sent{0};
    uint64_t checkable{0};  // Sent inputs Windows is able to report back
    uint64_t confirmed{0};
    uint64_t lost{0};
    uint64_t refused{0};    // Turned away before sending because the queue was full
    bool     canCheck{false};

    [[nodiscard]] bool operator==(const DeliveryLane&) const noexcept = default;
};

struct UiFrame {
    // Document & selection
    const mask::graph::GraphDocument*      doc{nullptr};
    const mask::graph::GraphCompileResult* compile{nullptr};
    std::vector<mask::graph::NodeId>       selectedNodes{};
    mask::graph::LinkId                    selectedLink{mask::graph::kInvalidLink};
    InspectorMode                          inspectorMode{InspectorMode::Profile};
    int                                    bankIndex{0};
    std::array<std::wstring, 3>            bankNames{};

    // Settings & theme
    const mask::settings::AppSettings* settings{nullptr};
    ThemeMode                          theme{ThemeMode::Obsidian};
    const MonoPalette*                 pal{&kObsidian};
    MotionQuality                      motion{MotionQuality::Full};

    // Status & telemetry
    RunState                           runState{RunState::Ready};
    HardwareState                      hardware{HardwareState::Starting};
    bool                               elevated{false};
    bool                               windowsInput{false}; // mouse and keyboard go through Windows
    uint64_t                           triggersActivated{0};
    uint32_t                           activeInstances{0};
    const mask::core::GraphTelemetry*  telemetry{nullptr};
    uint64_t                           nowTsc{0};
    uint64_t                           tscFreq{1};
    DeliveryLane                       clicks{};
    DeliveryLane                       keys{};
    std::wstring                       panicLabel{L"Left Ctrl + Right Ctrl + Esc"};
    std::wstring                       pauseLabel{L"F8"};
    std::wstring                       toast{};
    float                              toastAlpha{0.0f};

    // Environment
    std::vector<MonitorLabel>          monitors{};
    std::vector<DeviceLabel>           devices{};
    LoupeSample                        loupe{};
    bool                               eyedropperActive{false};

    // Interaction
    float                              cursorX{0.0f};
    float                              cursorY{0.0f};
    bool                               cursorInside{false};
    bool                               mouseDown{false};
    Cmd                                hovered{};
    Cmd                                pressed{};
    TextEditState                      textEdit{};
    Cmd                                captureTarget{};     // Key capture armed for this cmd
    DropdownState                      dropdown{};

    // Overlays
    bool                               settingsOpen{false};
    int                                settingsTab{0};
    bool                               diagnosticsExpanded{false};
    std::wstring                       diagnosticsText{};
    float                              inspectorScroll{0.0f};
    float                              settingsScroll{0.0f};

    // Time
    float                              timeSec{0.0f};
    float                              dtSec{0.0f};
    float                              windowW{1240.0f};
    float                              windowH{800.0f};
    bool                               maximized{false};

    [[nodiscard]] bool IsHovered(const Cmd& c) const noexcept { return !c.IsNone() && hovered.SameTarget(c); }
    [[nodiscard]] bool IsPressed(const Cmd& c) const noexcept { return !c.IsNone() && pressed.SameTarget(c); }
    [[nodiscard]] bool IsEditing(const Cmd& c) const noexcept { return textEdit.active && textEdit.target.SameTarget(c); }
    [[nodiscard]] bool IsCapturing(const Cmd& c) const noexcept { return !c.IsNone() && captureTarget.SameTarget(c); }
    [[nodiscard]] bool IsSelected(mask::graph::NodeId id) const noexcept {
        for (auto n : selectedNodes) {
            if (n == id) {
                return true;
            }
        }
        return false;
    }
};

/// Everything a view needs to draw and register hits.
struct ViewCtx {
    GpuCanvas&         canvas;
    const UiFrame&     frame;
    HitList&           hits;
    MotionSystem&      motion;
    const MonoPalette& pal;
};

} // namespace mask::ui
