#pragma once

// GPU-accelerated Full-Width Horizontal Rule Chain Canvas UI Renderer for Mask v3.
//
// Pipeline:
// - Backed by `mask::ui::GpuCanvas` (Direct3D 11 + DXGI Flip-Model + Direct2D 1.1 + DirectWrite
//   + live Cosmic Nebula & Starfield HLSL shader) and `mask::ui::UiAnimator`.
// - Zero global singletons: `UiRenderer::Render(const UiFrameState&, mask::ui::UiAnimator&)` receives
//   all workspace, settings, engine telemetry, sensing previews, and interactive state per frame.
// - Modular free-function sub-views (`RenderKeymapGrid`, `RenderSettingsModal`,
//   `RenderPopoversAndMenus`) are forward-declared here and implemented in `app_view_editors.cpp`.

#include "core/core_contracts.hpp"
#include "engine/rule_model.hpp"
#include "persist/app_settings.hpp"
#include "app/ui_actions.hpp"
#include "ui/ui_gpu_renderer.hpp"
#include "ui/ui_anim.hpp"
#include "input/input_pipeline.hpp"
#include "sensing/pixel_trigger_engine.hpp"
#include "input/remap_engine.hpp"
#include "input/app_switcher.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mask::app {

// =====================================================================================
//  Cosmic Obsidian / Cyan / Violet Design Tokens (`UiTheme` + `theme`)
// =====================================================================================

struct UiTheme {
    // 0xRRGGBB Base Colors
    static constexpr UINT32 VoidBg        = 0x040712U; // Deep cosmic void
    static constexpr UINT32 GlassRgb      = 0x0E111AU; // Obsidian glass base
    static constexpr UINT32 Panel         = 0x0A0E19U; // Slightly deeper panel
    static constexpr UINT32 Raised        = 0x12192BU; // Elevated dark glass
    static constexpr UINT32 RaisedHi      = 0x1A2540U; // Hovered glass surface
    static constexpr UINT32 Inset         = 0x060A13U; // Deep inset well
    static constexpr UINT32 Subtle        = 0x183862U; // Subtle sapphire border
    static constexpr UINT32 SubtleHi      = 0x2A5EA0U; // Illuminated border
    static constexpr UINT32 SlateLine     = 0x28354CU; // Slate hairline

    static constexpr UINT32 Ice           = 0xE8F4FFU; // Primary ice-white text
    static constexpr UINT32 IceCore       = 0xECFEFFU; // Incandescent starlight
    static constexpr UINT32 Muted         = 0x88A4C7U; // Slate blue secondary text
    static constexpr UINT32 Faint         = 0x556E90U; // Tertiary/caption text
    static constexpr UINT32 White         = 0xFFFFFFU;

    static constexpr UINT32 Cyan          = 0x38BDF8U; // Electric cosmic cyan
    static constexpr UINT32 CyanHi        = 0x7DD3FCU; // Luminous cyan highlight
    static constexpr UINT32 PlasmaCyan    = 0x22D3EEU; // Plasma cyan
    static constexpr UINT32 OnCyan        = 0x03111EU; // Deep abyssal text on cyan
    static constexpr UINT32 Violet        = 0xA855F7U; // Nebula violet
    static constexpr UINT32 VioletHi      = 0xC084FCU; // Soft violet highlight
    static constexpr UINT32 Magenta       = 0xC026D3U; // Outer filament magenta

    static constexpr UINT32 PrimaryTop    = 0x3B82F6U; // Vivid azure primary CTA top
    static constexpr UINT32 PrimaryBot    = 0x2563EBU; // Vivid azure primary CTA bottom

    static constexpr UINT32 Emerald       = 0x34D399U; // Aurora emerald
    static constexpr UINT32 Amber         = 0xF59E0BU; // Stellar amber / Admin gold
    static constexpr UINT32 Crimson       = 0xF43F5EU; // Cosmic crimson alert

    // 0xRRGGBBAA Translucent Glass Surfaces
    static constexpr UINT32 GlassFill     = 0x0E111AB8U; // Standard translucent obsidian glass (~72%)
    static constexpr UINT32 GlassModal    = 0x0E111AE8U; // Elevated modal/popover glass (~91%)
    static constexpr UINT32 GlassCardTop  = 0x111624C4U;
    static constexpr UINT32 GlassCardBot  = 0x0B0F1AC0U;
    static constexpr UINT32 GlassInnerTop = 0x070B14D0U;
    static constexpr UINT32 GlassInnerBot = 0x0A101DC8U;
    static constexpr UINT32 GlassBorder   = 0x183862D8U;
    static constexpr UINT32 GlassBorderHi = 0x38BDF8C0U;

    // Layout Constants (Logical DIPs)
    static constexpr float TopBarHeightPx     = 50.0f;
    static constexpr float FilterStripHeightPx= 44.0f;
    static constexpr float FooterHeightPx     = 36.0f;
    static constexpr float InspectorDefaultPx = 200.0f;
    static constexpr float CollapsedCardH     = 48.0f;
    static constexpr float OuterMarginPx      = 14.0f;
    static constexpr float CardGapPx          = 10.0f;
    static constexpr float CardRadiusPx       = 11.0f;
    static constexpr float NodeRadiusPx       = 8.0f;
};

namespace theme {
inline constexpr UINT32 Window        = UiTheme::VoidBg;
inline constexpr UINT32 Panel         = UiTheme::GlassRgb;
inline constexpr UINT32 Raised        = UiTheme::Raised;
inline constexpr UINT32 RaisedHi      = UiTheme::RaisedHi;
inline constexpr UINT32 Inset         = UiTheme::Inset;
inline constexpr UINT32 Line          = UiTheme::Subtle;
inline constexpr UINT32 LineHi        = UiTheme::SubtleHi;
inline constexpr UINT32 Text          = UiTheme::Ice;
inline constexpr UINT32 Muted         = UiTheme::Muted;
inline constexpr UINT32 Faint         = UiTheme::Faint;
inline constexpr UINT32 Signal        = UiTheme::Cyan;
inline constexpr UINT32 SignalHi      = UiTheme::CyanHi;
inline constexpr UINT32 OnSignal      = UiTheme::OnCyan;
inline constexpr UINT32 Cyan          = UiTheme::PlasmaCyan;
inline constexpr UINT32 IceCore       = UiTheme::IceCore;
inline constexpr UINT32 Violet        = UiTheme::Violet;
inline constexpr UINT32 Danger        = UiTheme::Crimson;
inline constexpr UINT32 Warn          = UiTheme::Amber;
inline constexpr UINT32 Ok            = UiTheme::Emerald;
inline constexpr UINT32 White         = UiTheme::White;
inline constexpr UINT32 GlassFill     = UiTheme::GlassFill;
inline constexpr UINT32 GlassModal    = UiTheme::GlassModal;
inline constexpr UINT32 GlassTop      = UiTheme::GlassCardTop;
inline constexpr UINT32 GlassBot      = UiTheme::GlassCardBot;
inline constexpr UINT32 GlassInnerTop = UiTheme::GlassInnerTop;
inline constexpr UINT32 GlassInnerBot = UiTheme::GlassInnerBot;
inline constexpr UINT32 GlassBorder   = UiTheme::GlassBorder;
inline constexpr UINT32 GlassBorderHi = UiTheme::GlassBorderHi;

[[nodiscard]] constexpr COLORREF ToColorRef(UINT32 rgb) noexcept {
    return RGB((rgb >> 16) & 0xFFU, (rgb >> 8) & 0xFFU, rgb & 0xFFU);
}
} // namespace theme

// =====================================================================================
//  UI Enums, Popovers, Hit Regions & Frame State
// =====================================================================================

enum class PopoverKind : uint8_t {
    None = 0,
    ProfilePicker,
    NewProfile,
    TemplatePicker,
    SortFilter,
    LayerFilter,
    NodeTrigger,
    NodeCondition,
    NodeKeyAction,
    NodeRepeat,
    NodePointerDelta,
    NodeWaitLoop,
    ChainSettings,
    AddModifier,
    RunningWindowPicker,
    ContextMenuCard,
    ContextMenuNode,
    PopOutSequence
};

enum class RuleSortOrder : uint8_t {
    Priority = 0,
    ActiveFirst,
    Name,
    Category
};

enum class RuleCategoryFilter : uint8_t {
    All = 0,
    Remaps,
    Macros,
    Triggers,
    Sequences
};

enum class RuleViewMode : uint8_t {
    Chains = 0,
    KeymapGrid
};

/// Optional semantic tag complementing `UiAction` for OS-level or layout-level controls
/// (e.g., custom window caption drag/min/close, Sort/Filter popover, Save button).
enum class HitRole : uint8_t {
    Action = 0,
    CaptionDrag,
    CaptionMinimize,
    CaptionClose,
    OpenSortFilterPopover,
    OpenAddModifierPopover,
    SaveWorkspace,
    InspectorFilterFocus,
    ScrollbarCanvas,
    ScrollbarActionRail
};

struct UiHitRegion {
    D2D1_RECT_F rect{};
    UiAction    action{};
    bool        pointerCursor{true};
    bool        draggable{false};
    HitRole     role{HitRole::Action};
};

enum class UiBtnStyle : uint8_t {
    Secondary = 0,
    Primary,
    Ghost,
    Danger,
    Chip,
    ChipOn,
    Success,
    AmberPill
};

enum class UiGlyph : uint8_t {
    ShieldBadge = 0,
    Gear,
    Search,
    SortBars,
    Minimize,
    Close,
    Check,
    Warning,
    Pin,
    ChevronDown,
    ChevronUp,
    ChevronLeft,
    ChevronRight,
    DragGrip,
    VerticalGrip,
    MenuDots,
    RecordDot,
    StopSquare,
    PopOut,
    WrapRows,
    Mouse,
    Keyboard,
    Gamepad,
    Wheel,
    Monitor,
    Camera,
    Eyedropper,
    AudioWave,
    StateLogic,
    Repeat,
    Curve,
    Clock,
    Loop,
    Branch,
    Layers,
    Terminal,
    VarTag,
    Plus,
    Cross,
    Pause,
    Play
};

// Modifier pill secondary IDs emitted by ModifierPillToggle / ModifierPillCycle
enum class ChainModifierId : int32_t {
    Priority       = 0,
    Concurrency    = 1,
    CooldownMs     = 2,
    Suppress       = 3,
    SpeedScale     = 4,
    ReleaseToAbort = 5,
    Feedback       = 6,
    Device         = 7,
    LayerGate      = 8,
    AppOverride    = 9,
    ExclusiveMouse = 10
};

/// Complete immutable snapshot passed to `UiRenderer::Render` each frame (zero UI globals).
struct UiFrameState {
    // Core Workspace & Settings
    const mask::rules::RuleWorkspace*     workspace{nullptr};
    const mask::rules::RuleProfile*       effectiveProfile{nullptr};
    const mask::settings::AppSettings*    settings{nullptr};
    const mask::core::EngineSharedState*  sharedState{nullptr};

    // Engine & Transport Telemetry
    bool         enginePaused{false};
    uint8_t      safeStopReason{0U}; // mask::core::SafeStopReason
    bool         isElevated{false};
    bool         umdf2Installed{false};
    bool         umdf2Live{false};
    int32_t      mouseTransportIdx{-1};
    int32_t      kbTransportIdx{-1};
    int32_t      gamepadTransportIdx{-1};
    uint32_t     activeLayerMask{1U}; // Bit i = Layer i active (0..31)
    float        lastLatencyUs{0.0f};
    uint64_t     tscFreqHz{0ULL};
    bool         watchdogArmed{true};
    bool         simulateOnly{false};
    bool         recordingActive{false};
    int32_t      recordingRuleIdx{-1};
    size_t       recordedEventCount{0U};
    bool         eyedropperActive{false};
    std::wstring panicChordLabel{L"L-Ctrl + R-Ctrl + Esc"};
    std::wstring pauseHotkeyLabel{L"F8"};
    uint64_t     activeRuleMask{0ULL};         // Live firing bitmask for rules 0..63
    const uint8_t* activeRuleFlags{nullptr};   // Optional per-rule firing flags (rules 0..N-1)
    size_t         activeRuleFlagCount{0U};
    const uint8_t* matchedCondFlags{nullptr};  // Optional bitmask per rule (bit c = cond c matched)
    size_t         matchedCondFlagCount{0U};

    // Sensing, Hardware & Inspector Slices
    mask::triggers::ColorTriggerPreviewSnapshot roiPreview{};
    int32_t                                     roiPreviewRuleIdx{-1};
    int32_t                                     roiPreviewCondIdx{-1};
    int32_t                                     audioDbX100[4]{-9600, -9600, -9600, -9600};
    const mask::core::InspectorEvent*           inspectorEvents{nullptr};
    size_t                                      inspectorEventCount{0U};
    const mask::input::PhysicalDeviceInfo*      physicalDevices{nullptr};
    size_t                                      physicalDeviceCount{0U};
    const mask::remap::MonitorRectInfo*         monitors{nullptr};
    size_t                                      monitorCount{0U};
    const mask::switcher::RunningAppInfo*       runningApps{nullptr};
    size_t                                      runningAppCount{0U};
    std::wstring                                lastSelfTestOutput{};
    std::wstring                                lastBenchOutput{};
    bool                                        unsavedChanges{false};
    bool                                        saveFailed{false};
    std::wstring                                statusToast{};
    UiAction                                    statusToastAction{};
    std::wstring                                statusToastActionLabel{};
    float                                       toastAlpha{0.0f};

    // Interactive Filter, View, Popover & Editing State
    RuleCategoryFilter filterCategory{RuleCategoryFilter::All};
    RuleSortOrder      sortOrder{RuleSortOrder::Priority};
    bool               filterEnabledOnly{false};
    std::string        filterDeviceId{};
    std::wstring       searchQuery{};
    bool               searchFocused{false};
    int32_t            layerFilterIdx{-1}; // -1 = All Layers
    RuleViewMode       ruleViewMode{RuleViewMode::Chains};
    uint8_t            keymapSelectedLayer{0U};
    uint16_t           keymapSelectedVk{0U};

    bool               inspectorOpen{false};
    bool               inspectorPaused{false};
    bool               inspectorMatchedOnly{false};
    std::wstring       inspectorFilterText{};
    bool               inspectorFilterFocused{false};
    int32_t            inspectorSelectedRow{-1};

    bool               settingsOpen{false};
    int32_t            settingsActiveTab{0}; // 0..4

    PopoverKind        activePopover{PopoverKind::None};
    int32_t            popoverRuleIdx{-1};
    int32_t            popoverNodeIdx{-1}; // -1 = trigger, >=0 = condition/action idx
    D2D1_RECT_F        popoverAnchorRect{};

    int32_t            selectedRuleIdx{-1};
    int32_t            selectedNodeIdx{-1};

    int32_t            inlineEditTargetKind{0}; // 0=RuleName, 8=AppOverrideExe, etc.
    int32_t            inlineEditRuleIdx{-1}; // >= 0 when inline text editing is active
    std::wstring       inlineEditBuffer{};
    size_t             inlineEditCaret{0U};

    int32_t            inlineNumberFieldId{0};
    int32_t            inlineNumberRuleIdx{-1};
    int32_t            inlineNumberNodeIdx{-1};
    std::wstring       inlineNumberBuffer{};
    size_t             inlineNumberCaret{0U};
    bool               inlineNumberSelectAll{false};

    int32_t            bindingListenRuleIdx{-1};
    int32_t            bindingListenNodeIdx{-1}; // -1 = trigger, >=0 = action, -2 = hotkey, -3 = secondary

    int32_t            dragRuleIdx{-1};
    int32_t            dragRuleTargetIdx{-1};
    int32_t            dragNodeIdx{-1};
    int32_t            dragNodeTargetIdx{-1};

    UiAction           hoveredAction{};
    HitRole            hoveredRole{HitRole::Action};
    float              cursorX{0.0f};
    float              cursorY{0.0f};
    bool               cursorInside{false};
    bool               windowFocused{true};
    UINT               windowPixelW{1280U};
    UINT               windowPixelH{800U};
    float              windowDpi{96.0f};

    float              canvasScrollY{0.0f};
    std::vector<float> actionRailScrollX{};
    float              inspectorScrollY{0.0f};

    bool               pendingDeleteConfirm{false};
    bool               pendingResetConfirm{false};
    int32_t            radialHoverSlice{-1};

    // Query Helpers
    [[nodiscard]] const mask::rules::RuleProfile* ActiveProfilePtr() const noexcept {
        if (effectiveProfile != nullptr) {
            return effectiveProfile;
        }
        if (workspace != nullptr && !workspace->profiles.empty()) {
            const size_t idx = std::min(workspace->activeProfileIdx, workspace->profiles.size() - 1U);
            return &workspace->profiles[idx];
        }
        if (workspace != nullptr) {
            return &workspace->globalBase;
        }
        return nullptr;
    }

    [[nodiscard]] bool IsRuleFiring(size_t ruleIdx) const noexcept {
        if (activeRuleFlags != nullptr && ruleIdx < activeRuleFlagCount) {
            return activeRuleFlags[ruleIdx] != 0U;
        }
        if (ruleIdx < 64U) {
            return (activeRuleMask & (1ULL << ruleIdx)) != 0ULL;
        }
        return false;
    }

    [[nodiscard]] bool IsConditionMatched(size_t ruleIdx, size_t condIdx) const noexcept {
        if (matchedCondFlags != nullptr && ruleIdx < matchedCondFlagCount && condIdx < 8U) {
            return (matchedCondFlags[ruleIdx] & static_cast<uint8_t>(1U << condIdx)) != 0U;
        }
        if (static_cast<int32_t>(ruleIdx) == roiPreviewRuleIdx &&
            static_cast<int32_t>(condIdx) == roiPreviewCondIdx) {
            return roiPreview.isMatched;
        }
        return false;
    }

    [[nodiscard]] bool IsHovered(UiAction a) const noexcept {
        return !a.IsNone() && hoveredAction == a;
    }

    [[nodiscard]] bool IsRoleHovered(HitRole r, UiAction a = {}) const noexcept {
        return hoveredRole == r && (a.IsNone() || hoveredAction == a);
    }

    [[nodiscard]] float ActionRailScroll(size_t ruleIdx) const noexcept {
        return (ruleIdx < actionRailScrollX.size()) ? std::max(0.0f, actionRailScrollX[ruleIdx]) : 0.0f;
    }

    [[nodiscard]] uint8_t AccentPreset() const noexcept {
        return (settings != nullptr) ? settings->accentPreset : 0U;
    }
};

// =====================================================================================
//  Modular Sub-View Free Functions (Implemented in app_view_editors.cpp)
// =====================================================================================

void RenderKeymapGrid(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const D2D1_RECT_F& contentRect
) noexcept;

void RenderSettingsModal(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    float winW,
    float winH
) noexcept;

void RenderPopoversAndMenus(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    float winW,
    float winH
) noexcept;

// =====================================================================================
//  Shared Canvas Helpers & Formatting Utilities (Implemented in app_view.cpp / _canvas.cpp)
// =====================================================================================

[[nodiscard]] constexpr int EncodeUiActionKey(UiAction a) noexcept {
    if (a.kind == ActionKind::None) {
        return 0;
    }
    return (static_cast<int>(static_cast<uint16_t>(a.kind)) << 16) ^
           (static_cast<int>(static_cast<uint16_t>(a.primary & 0xFFFF)) * 257) ^
           static_cast<int>(static_cast<uint16_t>(a.secondary & 0xFFFF));
}

[[nodiscard]] inline uint64_t RuleEntityKey(const mask::rules::RuleChain& rule, int32_t fallbackIdx) noexcept {
    if (!rule.id.empty()) {
        return mask::ui::HashEntityStr8(
            static_cast<uint32_t>(mask::ui::AnimEntityCategory::RuleCard),
            rule.id.c_str(),
            0U);
    }
    return mask::ui::HashEntityKey(
        mask::ui::AnimEntityCategory::RuleCard,
        static_cast<uint64_t>(fallbackIdx >= 0 ? fallbackIdx : 0),
        0U);
}

[[nodiscard]] inline uint64_t NodeEntityKey(uint64_t ruleKey, int32_t nodeIdx) noexcept {
    return mask::ui::HashEntityKey(
        mask::ui::AnimEntityCategory::RuleNode,
        ruleKey,
        static_cast<uint32_t>(nodeIdx + 10));
}

void PushHit(
    mask::ui::GpuCanvas& canvas,
    std::vector<UiHitRegion>& hits,
    const D2D1_RECT_F& r,
    UiAction action,
    bool pointerCursor = true,
    bool draggable = false,
    HitRole role = HitRole::Action
) noexcept;

void DrawGlassButton(
    mask::ui::GpuCanvas& canvas,
    const D2D1_RECT_F& r,
    const wchar_t* label,
    UiAction action,
    UiBtnStyle style,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    IDWriteTextFormat* fmt = nullptr,
    float alpha = 1.0f,
    HitRole role = HitRole::Action
) noexcept;

void DrawGlassToggle(
    mask::ui::GpuCanvas& canvas,
    float x,
    float y,
    bool on,
    UiAction action,
    uint64_t entityKey,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    bool live = false,
    float alpha = 1.0f
) noexcept;

void DrawMaskShieldLogo(mask::ui::GpuCanvas& canvas, float x, float y, float sz, UINT32 accentRgb, UINT32 accentHiRgb) noexcept;
void DrawUiGlyph(
    mask::ui::GpuCanvas& canvas,
    UiGlyph glyph,
    const D2D1_RECT_F& r,
    UINT32 rgb,
    float alpha = 1.0f,
    float strokeW = 1.4f
) noexcept;

[[nodiscard]] std::wstring FormatVkDisplayName(uint16_t vk, std::string_view codeStr = {}) noexcept;
[[nodiscard]] const wchar_t* FormatTriggerModeLabel(mask::rules::TriggerMode mode) noexcept;
[[nodiscard]] const wchar_t* FormatCategoryLabel(mask::rules::CategoryHint cat) noexcept;
[[nodiscard]] std::wstring FormatLayerLabel(const mask::rules::RuleProfile* profile, uint8_t layerId) noexcept;
[[nodiscard]] std::wstring ResolveDeviceLabel(const UiFrameState& state, std::string_view deviceId) noexcept;
void FormatCompactMs(double ms, wchar_t* buf, size_t cap) noexcept;
void FormatCompactCps(double cps, wchar_t* buf, size_t cap) noexcept;

[[nodiscard]] bool DoesRuleMatchFilter(const mask::rules::RuleChain& rule, const UiFrameState& state) noexcept;
[[nodiscard]] std::vector<int32_t> BuildDisplayRuleOrder(
    const mask::rules::RuleProfile& profile,
    const UiFrameState& state
) noexcept;

/// Implemented in `src/app_view_canvas.cpp`
struct RuleCanvasMetrics {
    float                           canvasMaxScroll{0.0f};
    std::vector<D2D1_RECT_F>        ruleCardRects{};
    std::vector<D2D1_RECT_F>        actionRailRects{};
    std::vector<float>              actionRailMaxScroll{};
    std::vector<D2D1_RECT_F>        actionRailScrollbarRects{};
    std::vector<float>              actionRailViewportW{};
    std::vector<float>              actionRailContentW{};
    std::vector<std::vector<D2D1_RECT_F>> actionNodeRects{};
};

void RenderRuleChainCanvas(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    const D2D1_RECT_F& contentRect,
    RuleCanvasMetrics& outMetrics
) noexcept;

// =====================================================================================
//  UiRenderer
// =====================================================================================

class UiRenderer {
public:
    UiRenderer() noexcept = default;
    ~UiRenderer() noexcept = default;

    UiRenderer(const UiRenderer&) = delete;
    UiRenderer& operator=(const UiRenderer&) = delete;

    bool Initialize(HWND hwnd) noexcept;
    void Shutdown() noexcept;
    void Resize(UINT pixelW, UINT pixelH) noexcept;
    void OnResize(UINT widthPx, UINT heightPx) noexcept;
    void SetDpi(float dpi) noexcept;
    void OnDpiChanged(UINT dpi) noexcept;
    void SetUiScale(float uiScale) noexcept;
    void SetShaderQuality(uint8_t quality) noexcept;
    void TrimGpu() noexcept;
    void Discard() noexcept;

    [[nodiscard]] float Scale() const noexcept { return gpu_.EffectiveScale(); }
    [[nodiscard]] float Dpi() const noexcept { return dpi_; }
    [[nodiscard]] D2D1_SIZE_F LogicalSize() const noexcept { return gpu_.LogicalSize(); }
    [[nodiscard]] mask::ui::GpuCanvas& Canvas() noexcept { return gpu_; }
    [[nodiscard]] const mask::ui::GpuCanvas& Canvas() const noexcept { return gpu_; }

    /// Renders the complete 4-band Cosmic Nebula Rule-Chain UI + Keymap Grid + Overlays.
    void Render(const UiFrameState& state, mask::ui::UiAnimator& anim) noexcept;

    /// Hit-testing in logical DIP coordinates (searches top-most region first).
    [[nodiscard]] UiAction HitTest(float dipX, float dipY) const noexcept;
    [[nodiscard]] UiAction HitTestPx(int xPx, int yPx) const noexcept;
    [[nodiscard]] const UiHitRegion* HitTestRegion(float dipX, float dipY) const noexcept;
    [[nodiscard]] const UiHitRegion* HitTestRegionPx(int xPx, int yPx) const noexcept;
    [[nodiscard]] const std::vector<UiHitRegion>& HitRegions() const noexcept { return hitRegions_; }

    // Scroll & Geometry Queries
    [[nodiscard]] bool PointInCanvas(float dipX, float dipY) const noexcept;
    [[nodiscard]] bool PointInInspector(float dipX, float dipY) const noexcept;
    [[nodiscard]] int32_t ActionRailRuleAt(float dipX, float dipY) const noexcept;
    [[nodiscard]] float CanvasMaxScroll() const noexcept { return canvasMetrics_.canvasMaxScroll; }
    [[nodiscard]] float CanvasViewHeight() const noexcept;
    [[nodiscard]] float ActionRailMaxScroll(int32_t ruleIdx) const noexcept;
    [[nodiscard]] float InspectorMaxScroll() const noexcept { return inspectorMaxScroll_; }

    [[nodiscard]] D2D1_RECT_F TopBarRect() const noexcept { return topBarRect_; }
    [[nodiscard]] D2D1_RECT_F FilterStripRect() const noexcept { return filterStripRect_; }
    [[nodiscard]] D2D1_RECT_F CanvasRect() const noexcept { return canvasRect_; }
    [[nodiscard]] D2D1_RECT_F InspectorRect() const noexcept { return inspectorRect_; }
    [[nodiscard]] D2D1_RECT_F FooterRect() const noexcept { return footerRect_; }
    [[nodiscard]] D2D1_RECT_F MinimizeButtonRect() const noexcept { return minBtnRect_; }
    [[nodiscard]] D2D1_RECT_F CloseButtonRect() const noexcept { return closeBtnRect_; }
    [[nodiscard]] bool IsCaptionDragZone(float dipX, float dipY) const noexcept;

    [[nodiscard]] bool GetRuleCardRect(int32_t ruleIdx, D2D1_RECT_F& outRect) const noexcept;
    [[nodiscard]] bool GetActionNodeRect(int32_t ruleIdx, int32_t actionIdx, D2D1_RECT_F& outRect) const noexcept;
    [[nodiscard]] bool GetActionRailScrollbarRect(int32_t ruleIdx, D2D1_RECT_F& outRect) const noexcept;
    [[nodiscard]] float ActionRailViewportWidth(int32_t ruleIdx) const noexcept;
    [[nodiscard]] float ActionRailContentWidth(int32_t ruleIdx) const noexcept;

private:
    void DrawTopCommandBar(const UiFrameState& state, mask::ui::UiAnimator& anim, const D2D1_RECT_F& r) noexcept;
    void DrawFilterStrip(const UiFrameState& state, mask::ui::UiAnimator& anim, const D2D1_RECT_F& r) noexcept;
    void DrawTelemetryFooter(const UiFrameState& state, mask::ui::UiAnimator& anim, const D2D1_RECT_F& r) noexcept;
    void DrawInspectorDrawer(const UiFrameState& state, mask::ui::UiAnimator& anim, const D2D1_RECT_F& r, float alpha) noexcept;
    void DrawStatusToast(const UiFrameState& state, mask::ui::UiAnimator& anim, float W, float footerTop) noexcept;

    HWND                        hwnd_{nullptr};
    float                       dpi_{96.0f};
    UINT                        pixelW_{1280U};
    UINT                        pixelH_{800U};
    mask::ui::GpuCanvas         gpu_{};

    std::vector<UiHitRegion>    hitRegions_{};
    RuleCanvasMetrics           canvasMetrics_{};

    D2D1_RECT_F                 topBarRect_{};
    D2D1_RECT_F                 filterStripRect_{};
    D2D1_RECT_F                 canvasRect_{};
    D2D1_RECT_F                 inspectorRect_{};
    D2D1_RECT_F                 footerRect_{};
    D2D1_RECT_F                 minBtnRect_{};
    D2D1_RECT_F                 closeBtnRect_{};
    float                       inspectorMaxScroll_{0.0f};
};

} // namespace mask::app
