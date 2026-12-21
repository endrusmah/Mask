#pragma once

#include <cstdint>

namespace mask::app {

/**
 * @brief Strongly-typed UI interaction identifiers for the Mask v3 Rule-Chain UI.
 */
enum class ActionKind : uint16_t {
    None = 0,

    // Surfaces & Backdrops
    PopoverBackdrop,
    ModalBackdrop,
    ModalSurface,

    // Top Command Bar
    TogglePause,
    StopAll,
    ToggleSimulateOnly,
    ToggleRecord,
    ToggleInspector,
    OpenProfilePopover,
    OpenNewRulePicker,
    ToggleSettings,
    OpenHardwareTab,
    OutputAction,
    ToastAction,
    ToastDismiss,
    CycleTopLayer,
    ToggleTopLock,

    // Profile Popover & Auto-Switch
    SelectProfile,
    CreateProfile,
    DuplicateProfile,
    RenameProfile,
    DeleteProfile,
    ToggleProfileInheritsGlobal,
    ToggleProfileAutoSwitch,
    EditProfileMatchExe,
    EditProfileMatchTitle,
    ExportProfileJson,
    ImportProfileJson,
    ExportWorkspaceJson,
    ImportWorkspaceJson,

    // New Rule Template Picker
    CloseNewRulePicker,
    CreateRuleFromTemplate,
    PasteRuleFromJson,

    // Filter Strip & Search
    FilterCategory,
    FilterLayer,
    FilterEnabledOnly,
    FilterDevice,
    SearchFocus,
    SearchClear,

    // Keymap Grid & Layers (0..31)
    SelectLayer,
    AddLayer,
    DeleteLayer,
    RenameLayer,
    KeymapToggleGrid,
    KeymapSelectKey,
    KeymapJumpRule,
    KeymapLayerCurveEdit,
    KeymapGamepadProfileEdit,

    // Rule Card Header & Settings
    RuleSelect,
    RuleToggleEnabled,
    RuleToggleExpand,
    RuleTogglePin,
    RuleToggleWrapRows,
    RuleTogglePopOut,
    RuleOpenSettings,
    RuleDuplicate,
    RuleDelete,
    RuleCopyJson,
    RuleMoveUp,
    RuleMoveDown,
    RuleDragBegin,
    RuleDragDrop,
    RuleRename,
    RuleEditSetting,
    RuleCyclePriority,
    RuleCycleConcurrency,
    RuleCycleFeedback,
    RuleCycleJitterMode,
    RuleToggleSuppress,
    RuleToggleReleaseToAbort,
    RuleToggleLayerGateBit,
    RuleCycleDevice,

    // Trigger Node & Popover
    TriggerSelect,
    TriggerOpenPopover,
    TriggerListen,
    TriggerClear,
    TriggerSetType,
    TriggerSetMode,
    TriggerSetSocdMode,
    TriggerTogglePermissiveHold,
    TriggerToggleHoldOnOther,
    TriggerAddSecondaryCode,
    TriggerRemoveSecondaryCode,
    TriggerFieldEdit,

    // Condition Group & Nodes
    ConditionCycleOp,
    ConditionAdd,
    ConditionSelect,
    ConditionOpenPopover,
    ConditionDelete,
    ConditionToggleInvert,
    ConditionCycleFailPolicy,
    ConditionSetKind,
    ConditionPickPixel,
    ConditionLockCenter,
    ConditionCaptureTemplate,
    ConditionFieldEdit,
    ConditionSliderTol,

    // Action Nodes & Popovers
    ActionSelect,
    ActionOpenPopover,
    ActionOpenInsertMenu,
    ActionInsertKind,
    ActionDelete,
    ActionDuplicate,
    ActionMoveLeft,
    ActionMoveRight,
    ActionDragBegin,
    ActionDragDrop,
    ActionListenKey,
    ActionToggleTimingMode,
    ActionDutySlider,
    ActionCurveDrag,
    ActionCurveAddPoint,
    ActionCurveReset,
    ActionPickColor,
    ActionFieldEdit,
    ActionRadialEditSlice,

    // Modifier Strip Pills
    ModifierPillToggle,
    ModifierPillCycle,

    // Macro / Input Recorder Controls
    RecorderStart,
    RecorderStop,
    RecorderDiscard,
    RecorderToggleRecordDelays,
    RecorderToggleRecordMouse,
    RecorderSaveAsRule,

    // Live Event Inspector Drawer
    InspectorTogglePause,
    InspectorClear,
    InspectorToggleFilterMatched,
    InspectorSelectEvent,
    InspectorJumpToRule,
    InspectorCopyTrace,

    // Radial Menu Overlay
    RadialHoverSlice,
    RadialSelectSlice,
    RadialClose,

    // Inline Field Editing
    FieldFocus,
    FieldDec,
    FieldInc,

    // 5-Tab Settings Modal
    SettingsTab,
    SetToggleStartWin,
    SetToggleStartMin,
    SetToggleMinTray,
    SetToggleTopmost,
    SetToggleBounds,
    SetToggleConfirmDel,
    SetToggleCompact,
    SetToggleSignal,
    SetToggleLiveKeys,
    SetToggleReducedMotion,
    SetToggleLowRes,
    SetToggleTrimMem,
    SetTogglePanic,
    SetToggleSessionLock,
    SetToggleSuppressType,
    SetToggleSound,
    SetToggleAutoElevate,
    SetTogglePromptUntrusted,
    SetToggleSimulateDefault,
    SetAnimQuality,
    SetShaderQuality,
    SetUiScalePct,
    SetAccent,
    SetPowerMode,
    SetPollHz,
    SetSpinPolicy,
    SetWatchdogTimeoutMs,
    SetBindPauseVk,
    SetClearPauseVk,
    SetResetPauseVk,
    SetBindStopAllVk,
    SetClearStopAllVk,
    SetSelectMouseProfile,
    SetSelectKbProfile,
    SetSelectGamepadProfile,
    SetCycleDeviceNickname,
    SetRefreshHw,
    SetOpenDataFolder,
    SetResetAll,

    // Wave 1A / v3 UI Actions
    ActionRailScrollStep,
    RuleSetPriority,
    RuleSetConcurrency,
    RuleSetFeedback,
    RuleEditAppOverride,
    RuleSelectRunningApp,
    RuleToggleExclusiveMouse,

    Count
};

/**
 * @brief Strongly-typed UI interaction payload with 32-bit primary & secondary indices
 *        (e.g., primary = ruleIndex / tabIndex / layerId, secondary = nodeIndex / optionId).
 */
struct UiAction {
    ActionKind kind{ActionKind::None};
    int32_t    primary{-1};
    int32_t    secondary{-1};

    constexpr bool operator==(const UiAction&) const noexcept = default;
    [[nodiscard]] constexpr bool IsNone() const noexcept { return kind == ActionKind::None; }
    [[nodiscard]] constexpr bool HasPrimary() const noexcept { return primary >= 0; }
    [[nodiscard]] constexpr bool HasSecondary() const noexcept { return secondary >= 0; }
};

} // namespace mask::app
