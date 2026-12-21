#include "app/app.hpp"
#include "ui/app_view_popovers.hpp"
#include "ui/app_view_settings.hpp"
#include "persist/profile_json_v3.hpp"

#include <commdlg.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace mask::app {

namespace {

[[nodiscard]] bool ShowOpenJsonDialog(HWND hwnd, wchar_t* outPath, DWORD maxChars, const wchar_t* title) noexcept {
    if (outPath == nullptr || maxChars == 0U) return false;
    outPath[0] = L'\0';
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hwnd;
    ofn.lpstrFilter = L"Mask JSON (*.json)\0*.json\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile   = outPath;
    ofn.nMaxFile    = maxChars;
    ofn.lpstrTitle  = title;
    ofn.Flags       = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    return GetOpenFileNameW(&ofn) != FALSE;
}

[[nodiscard]] bool ShowSaveJsonDialog(HWND hwnd, wchar_t* outPath, DWORD maxChars, const wchar_t* defName, const wchar_t* title) noexcept {
    if (outPath == nullptr || maxChars == 0U) return false;
    wcsncpy_s(outPath, maxChars, defName ? defName : L"profile.json", _TRUNCATE);
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hwnd;
    ofn.lpstrFilter = L"Mask JSON (*.json)\0*.json\0All Files (*.*)\0*.*\0";
    ofn.lpstrDefExt = L"json";
    ofn.lpstrFile   = outPath;
    ofn.nMaxFile    = maxChars;
    ofn.lpstrTitle  = title;
    ofn.Flags       = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    return GetSaveFileNameW(&ofn) != FALSE;
}

[[nodiscard]] double StepMagnitude(double baseStep, bool shift, bool ctrl) noexcept {
    if (shift && ctrl) return baseStep * 10.0;
    if (shift)         return baseStep * 5.0;
    if (ctrl)          return (std::max)(0.01, baseStep * 0.1);
    return baseStep;
}

[[nodiscard]] std::string TrimLowerAscii(std::string_view text) {
    size_t start = 0U;
    while (start < text.size() && static_cast<unsigned char>(text[start]) <= 0x20U) {
        ++start;
    }
    size_t end = text.size();
    while (end > start && static_cast<unsigned char>(text[end - 1U]) <= 0x20U) {
        --end;
    }
    std::string out;
    out.reserve(end - start);
    for (size_t i = start; i < end; ++i) {
        char c = text[i];
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c + ('a' - 'A'));
        }
        out.push_back(c);
    }
    return out;
}

} // namespace

// =====================================================================================
//  O(1) Dispatch Table & Dispatch Entry
// =====================================================================================

const std::array<App::CommandFn, static_cast<size_t>(ActionKind::Count)>& App::DispatchTable() noexcept {
    static const auto kTable = []() noexcept {
        std::array<CommandFn, static_cast<size_t>(ActionKind::Count)> t{};
        t.fill(&App::CmdNoOp);

        auto bind = [&](ActionKind k, CommandFn fn) noexcept {
            const size_t idx = static_cast<size_t>(k);
            if (idx < t.size()) t[idx] = fn;
        };

        bind(ActionKind::None,                     &App::CmdNoOp);
        bind(ActionKind::PopoverBackdrop,          &App::CmdBackdrop);
        bind(ActionKind::ModalBackdrop,            &App::CmdBackdrop);
        bind(ActionKind::ModalSurface,             &App::CmdNoOp);

        bind(ActionKind::TogglePause,              &App::CmdTogglePause);
        bind(ActionKind::StopAll,                  &App::CmdStopAll);
        bind(ActionKind::ToggleSimulateOnly,       &App::CmdToggleSimulateOnly);
        bind(ActionKind::ToggleRecord,             &App::CmdToggleRecord);
        bind(ActionKind::RecorderStart,            &App::CmdRecorderAction);
        bind(ActionKind::RecorderStop,             &App::CmdRecorderAction);
        bind(ActionKind::RecorderDiscard,          &App::CmdRecorderAction);
        bind(ActionKind::RecorderToggleRecordDelays,&App::CmdRecorderAction);
        bind(ActionKind::RecorderToggleRecordMouse, &App::CmdRecorderAction);
        bind(ActionKind::RecorderSaveAsRule,       &App::CmdRecorderAction);
        bind(ActionKind::ToggleInspector,          &App::CmdToggleInspector);
        bind(ActionKind::OpenProfilePopover,       &App::CmdOpenProfilePopover);
        bind(ActionKind::OpenNewRulePicker,        &App::CmdOpenNewRulePicker);
        bind(ActionKind::ToggleSettings,           &App::CmdToggleSettings);
        bind(ActionKind::OpenHardwareTab,          &App::CmdOpenHardwareTab);
        bind(ActionKind::OutputAction,             &App::CmdOutputAction);
        bind(ActionKind::ToastAction,              &App::CmdToastAction);
        bind(ActionKind::ToastDismiss,             &App::CmdToastDismiss);
        bind(ActionKind::CycleTopLayer,            &App::CmdCycleTopLayer);
        bind(ActionKind::ToggleTopLock,            &App::CmdToggleTopLock);

        bind(ActionKind::SelectProfile,               &App::CmdSelectProfile);
        bind(ActionKind::CreateProfile,               &App::CmdCreateProfile);
        bind(ActionKind::DuplicateProfile,            &App::CmdDuplicateProfile);
        bind(ActionKind::RenameProfile,               &App::CmdRenameProfile);
        bind(ActionKind::DeleteProfile,               &App::CmdDeleteProfile);
        bind(ActionKind::ToggleProfileInheritsGlobal, &App::CmdToggleProfileInheritsGlobal);
        bind(ActionKind::ToggleProfileAutoSwitch,     &App::CmdToggleProfileAutoSwitch);
        bind(ActionKind::EditProfileMatchExe,         &App::CmdEditProfileMatchExe);
        bind(ActionKind::EditProfileMatchTitle,       &App::CmdEditProfileMatchTitle);
        bind(ActionKind::ExportProfileJson,           &App::CmdExportProfileJson);
        bind(ActionKind::ImportProfileJson,           &App::CmdImportProfileJson);
        bind(ActionKind::ExportWorkspaceJson,         &App::CmdExportWorkspaceJson);
        bind(ActionKind::ImportWorkspaceJson,         &App::CmdImportWorkspaceJson);

        bind(ActionKind::CloseNewRulePicker,       &App::CmdCloseNewRulePicker);
        bind(ActionKind::CreateRuleFromTemplate,   &App::CmdCreateRuleFromTemplate);
        bind(ActionKind::PasteRuleFromJson,        &App::CmdPasteRuleFromJson);
        bind(ActionKind::FilterCategory,           &App::CmdFilterCategory);
        bind(ActionKind::FilterLayer,              &App::CmdFilterLayer);
        bind(ActionKind::FilterEnabledOnly,        &App::CmdFilterEnabledOnly);
        bind(ActionKind::FilterDevice,             &App::CmdFilterDevice);
        bind(ActionKind::SearchFocus,              &App::CmdSearchFocus);
        bind(ActionKind::SearchClear,              &App::CmdSearchClear);

        bind(ActionKind::SelectLayer,              &App::CmdSelectLayer);
        bind(ActionKind::AddLayer,                 &App::CmdAddLayer);
        bind(ActionKind::DeleteLayer,              &App::CmdDeleteLayer);
        bind(ActionKind::RenameLayer,              &App::CmdRenameLayer);
        bind(ActionKind::KeymapToggleGrid,         &App::CmdKeymapToggleGrid);
        bind(ActionKind::KeymapSelectKey,          &App::CmdKeymapSelectKey);
        bind(ActionKind::KeymapJumpRule,           &App::CmdKeymapJumpRule);
        bind(ActionKind::KeymapLayerCurveEdit,     &App::CmdKeymapLayerCurveEdit);
        bind(ActionKind::KeymapGamepadProfileEdit, &App::CmdKeymapGamepadProfileEdit);

        bind(ActionKind::RuleSelect,               &App::CmdRuleSelect);
        bind(ActionKind::RuleToggleEnabled,        &App::CmdRuleToggleEnabled);
        bind(ActionKind::RuleToggleExpand,         &App::CmdRuleToggleExpand);
        bind(ActionKind::RuleTogglePin,            &App::CmdRuleTogglePin);
        bind(ActionKind::RuleToggleWrapRows,       &App::CmdRuleToggleWrapRows);
        bind(ActionKind::RuleTogglePopOut,         &App::CmdRuleTogglePopOut);
        bind(ActionKind::RuleOpenSettings,         &App::CmdRuleOpenSettings);
        bind(ActionKind::RuleDuplicate,            &App::CmdRuleDuplicate);
        bind(ActionKind::RuleDelete,               &App::CmdRuleDelete);
        bind(ActionKind::RuleCopyJson,             &App::CmdRuleCopyJson);
        bind(ActionKind::RuleMoveUp,               &App::CmdRuleMove);
        bind(ActionKind::RuleMoveDown,             &App::CmdRuleMove);
        bind(ActionKind::RuleDragBegin,            &App::CmdNoOp);
        bind(ActionKind::RuleDragDrop,             &App::CmdRuleDragDrop);
        bind(ActionKind::RuleRename,               &App::CmdRuleRename);
        bind(ActionKind::RuleEditSetting,          &App::CmdRuleEditSetting);
        bind(ActionKind::RuleCyclePriority,        &App::CmdRuleCyclePriority);
        bind(ActionKind::RuleCycleConcurrency,     &App::CmdRuleCycleConcurrency);
        bind(ActionKind::RuleCycleFeedback,        &App::CmdRuleCycleFeedback);
        bind(ActionKind::RuleCycleJitterMode,      &App::CmdRuleCycleJitterMode);
        bind(ActionKind::RuleToggleSuppress,       &App::CmdRuleToggleSuppress);
        bind(ActionKind::RuleToggleReleaseToAbort, &App::CmdRuleToggleReleaseToAbort);
        bind(ActionKind::RuleToggleLayerGateBit,   &App::CmdRuleToggleLayerGateBit);
        bind(ActionKind::RuleCycleDevice,          &App::CmdRuleCycleDevice);

        bind(ActionKind::TriggerSelect,            &App::CmdNoOp);
        bind(ActionKind::TriggerOpenPopover,       &App::CmdTriggerOpenPopover);
        bind(ActionKind::TriggerListen,            &App::CmdTriggerListen);
        bind(ActionKind::TriggerClear,             &App::CmdTriggerClear);
        bind(ActionKind::TriggerSetType,           &App::CmdTriggerSetType);
        bind(ActionKind::TriggerSetMode,           &App::CmdTriggerSetMode);
        bind(ActionKind::TriggerSetSocdMode,       &App::CmdTriggerSetSocdMode);
        bind(ActionKind::TriggerTogglePermissiveHold, &App::CmdTriggerToggleFlag);
        bind(ActionKind::TriggerToggleHoldOnOther,    &App::CmdTriggerToggleFlag);
        bind(ActionKind::TriggerAddSecondaryCode,     &App::CmdTriggerSecondaryCode);
        bind(ActionKind::TriggerRemoveSecondaryCode,  &App::CmdTriggerSecondaryCode);
        bind(ActionKind::TriggerFieldEdit,            &App::CmdTriggerFieldEdit);

        bind(ActionKind::ConditionCycleOp,         &App::CmdConditionCycleOp);
        bind(ActionKind::ConditionAdd,             &App::CmdConditionAdd);
        bind(ActionKind::ConditionSelect,          &App::CmdConditionOpenPopover);
        bind(ActionKind::ConditionOpenPopover,     &App::CmdConditionOpenPopover);
        bind(ActionKind::ConditionDelete,          &App::CmdConditionDelete);
        bind(ActionKind::ConditionToggleInvert,    &App::CmdConditionToggleInvert);
        bind(ActionKind::ConditionCycleFailPolicy, &App::CmdConditionCycleFailPolicy);
        bind(ActionKind::ConditionSetKind,         &App::CmdConditionSetKind);
        bind(ActionKind::ConditionPickPixel,       &App::CmdConditionPickPixel);
        bind(ActionKind::ConditionLockCenter,      &App::CmdConditionLockCenter);
        bind(ActionKind::ConditionCaptureTemplate, &App::CmdConditionCaptureTemplate);
        bind(ActionKind::ConditionFieldEdit,       &App::CmdConditionFieldEdit);
        bind(ActionKind::ConditionSliderTol,       &App::CmdConditionSliderTol);

        bind(ActionKind::ActionOpenPopover,        &App::CmdActionOpenPopover);
        bind(ActionKind::ActionSelect,             &App::CmdActionOpenPopover);
        bind(ActionKind::ActionOpenInsertMenu,     &App::CmdActionOpenInsertMenu);
        bind(ActionKind::ActionInsertKind,         &App::CmdActionInsertKind);
        bind(ActionKind::ActionDelete,             &App::CmdActionDelete);
        bind(ActionKind::ActionDuplicate,          &App::CmdActionDuplicate);
        bind(ActionKind::ActionMoveLeft,           &App::CmdActionMove);
        bind(ActionKind::ActionMoveRight,          &App::CmdActionMove);
        bind(ActionKind::ActionDragBegin,          &App::CmdNoOp);
        bind(ActionKind::ActionDragDrop,           &App::CmdActionDragDrop);
        bind(ActionKind::ActionListenKey,          &App::CmdActionListenKey);
        bind(ActionKind::ActionToggleTimingMode,   &App::CmdActionToggleTimingMode);
        bind(ActionKind::ActionDutySlider,         &App::CmdActionDutySlider);
        bind(ActionKind::ActionCurveAddPoint,      &App::CmdActionCurveEdit);
        bind(ActionKind::ActionCurveReset,         &App::CmdActionCurveEdit);
        bind(ActionKind::ActionCurveDrag,          &App::CmdActionCurveEdit);
        bind(ActionKind::ActionPickColor,          &App::CmdActionPickColor);
        bind(ActionKind::ActionFieldEdit,          &App::CmdActionFieldEdit);
        bind(ActionKind::ActionRadialEditSlice,    &App::CmdActionRadialEditSlice);

        bind(ActionKind::ModifierPillToggle,       &App::CmdModifierPillToggle);
        bind(ActionKind::ModifierPillCycle,        &App::CmdModifierPillCycle);

        bind(ActionKind::InspectorTogglePause,         &App::CmdInspectorAction);
        bind(ActionKind::InspectorClear,               &App::CmdInspectorAction);
        bind(ActionKind::InspectorToggleFilterMatched, &App::CmdInspectorAction);
        bind(ActionKind::InspectorSelectEvent,         &App::CmdInspectorAction);
        bind(ActionKind::InspectorJumpToRule,          &App::CmdInspectorAction);
        bind(ActionKind::InspectorCopyTrace,           &App::CmdInspectorAction);

        bind(ActionKind::RadialHoverSlice,             &App::CmdRadialAction);
        bind(ActionKind::RadialSelectSlice,            &App::CmdRadialAction);
        bind(ActionKind::RadialClose,                  &App::CmdRadialAction);

        bind(ActionKind::FieldFocus,                   &App::CmdFieldAction);
        bind(ActionKind::FieldDec,                     &App::CmdFieldAction);
        bind(ActionKind::FieldInc,                     &App::CmdFieldAction);

        bind(ActionKind::SettingsTab,              &App::CmdSettingsTab);
        bind(ActionKind::SetToggleStartWin,        &App::CmdSetToggleFlag);
        bind(ActionKind::SetToggleStartMin,        &App::CmdSetToggleFlag);
        bind(ActionKind::SetToggleMinTray,         &App::CmdSetToggleFlag);
        bind(ActionKind::SetToggleTopmost,         &App::CmdSetToggleFlag);
        bind(ActionKind::SetToggleBounds,          &App::CmdSetToggleFlag);
        bind(ActionKind::SetToggleConfirmDel,      &App::CmdSetToggleFlag);
        bind(ActionKind::SetToggleLowRes,          &App::CmdSetToggleFlag);
        bind(ActionKind::SetToggleTrimMem,         &App::CmdSetToggleFlag);
        bind(ActionKind::SetToggleCompact,         &App::CmdSetToggleFlag);
        bind(ActionKind::SetToggleSignal,          &App::CmdSetToggleFlag);
        bind(ActionKind::SetToggleLiveKeys,        &App::CmdSetToggleFlag);
        bind(ActionKind::SetTogglePanic,           &App::CmdSetToggleFlag);
        bind(ActionKind::SetToggleSessionLock,     &App::CmdSetToggleFlag);
        bind(ActionKind::SetToggleSuppressType,    &App::CmdSetToggleFlag);
        bind(ActionKind::SetToggleSound,           &App::CmdSetToggleFlag);
        bind(ActionKind::SetToggleReducedMotion,   &App::CmdSetToggleFlag);
        bind(ActionKind::SetToggleAutoElevate,     &App::CmdSetToggleFlag);
        bind(ActionKind::SetTogglePromptUntrusted, &App::CmdSetToggleFlag);
        bind(ActionKind::SetToggleSimulateDefault, &App::CmdSetToggleFlag);
        bind(ActionKind::SetAnimQuality,           &App::CmdSetAnimQuality);
        bind(ActionKind::SetShaderQuality,         &App::CmdSetShaderQuality);
        bind(ActionKind::SetUiScalePct,            &App::CmdSetUiScalePct);
        bind(ActionKind::SetAccent,                &App::CmdSetAccent);
        bind(ActionKind::SetPowerMode,             &App::CmdSetPowerMode);
        bind(ActionKind::SetPollHz,                &App::CmdSetPollHz);
        bind(ActionKind::SetSpinPolicy,            &App::CmdSetSpinPolicy);
        bind(ActionKind::SetWatchdogTimeoutMs,     &App::CmdSetWatchdogTimeoutMs);
        bind(ActionKind::SetBindPauseVk,           &App::CmdSetBindHotkey);
        bind(ActionKind::SetClearPauseVk,          &App::CmdSetBindHotkey);
        bind(ActionKind::SetResetPauseVk,          &App::CmdSetBindHotkey);
        bind(ActionKind::SetBindStopAllVk,         &App::CmdSetBindHotkey);
        bind(ActionKind::SetClearStopAllVk,        &App::CmdSetBindHotkey);
        bind(ActionKind::SetSelectMouseProfile,    &App::CmdSetSelectHwProfile);
        bind(ActionKind::SetSelectKbProfile,       &App::CmdSetSelectHwProfile);
        bind(ActionKind::SetSelectGamepadProfile,  &App::CmdSetSelectHwProfile);
        bind(ActionKind::SetCycleDeviceNickname,   &App::CmdSetCycleDeviceNickname);
        bind(ActionKind::SetRefreshHw,             &App::CmdSetRefreshHw);
        bind(ActionKind::SetOpenDataFolder,        &App::CmdSetOpenDataFolder);
        bind(ActionKind::SetResetAll,              &App::CmdSetResetAll);

        bind(ActionKind::ActionRailScrollStep,     &App::CmdActionRailScrollStep);
        bind(ActionKind::RuleSetPriority,          &App::CmdRuleSetPriority);
        bind(ActionKind::RuleSetConcurrency,       &App::CmdRuleSetConcurrency);
        bind(ActionKind::RuleSetFeedback,          &App::CmdRuleSetFeedback);
        bind(ActionKind::RuleEditAppOverride,      &App::CmdRuleEditAppOverride);
        bind(ActionKind::RuleSelectRunningApp,     &App::CmdRuleSelectRunningApp);
        bind(ActionKind::RuleToggleExclusiveMouse, &App::CmdRuleToggleExclusiveMouse);

        return t;
    }();
    return kTable;
}

void App::DispatchAction(
    HWND hwnd,
    UiAction act,
    bool shift,
    bool ctrl,
    const D2D1_RECT_F* anchorRect,
    bool rightClick
) noexcept {
    if (anchorRect != nullptr) {
        lastClickedRect_ = *anchorRect;
    }

    if (rightClick) {
        if (act.kind == ActionKind::ActionOpenPopover || act.kind == ActionKind::ActionSelect) {
            OpenAnchoredPopover(PopoverKind::ContextMenuNode, act.primary, act.secondary);
            if (hwnd != nullptr) InvalidateRect(hwnd, nullptr, FALSE);
            return;
        }
        if (act.kind == ActionKind::RuleSelect || act.kind == ActionKind::RuleToggleExpand ||
            act.kind == ActionKind::TriggerOpenPopover || act.kind == ActionKind::RuleOpenSettings) {
            OpenAnchoredPopover(PopoverKind::ContextMenuCard, act.primary, -1);
            if (hwnd != nullptr) InvalidateRect(hwnd, nullptr, FALSE);
            return;
        }
    }

    const size_t idx = static_cast<size_t>(act.kind);
    if (idx >= static_cast<size_t>(ActionKind::Count)) {
        return;
    }
    if (model_.inlineNumberFieldId != 0 &&
        act.kind != ActionKind::PopoverBackdrop &&
        act.kind != ActionKind::ModalBackdrop) {
        CommitInlineNumberEdit(hwnd);
    }
    const auto& table = DispatchTable();
    (this->*table[idx])(hwnd, act, shift, ctrl);
    if (hwnd != nullptr && IsWindow(hwnd)) {
        EnsureAnimTimer(hwnd);
        UpdateTriggerPreviewState(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

// =====================================================================================
//  Popover, Inline Text/Number Editing & Key Binding Helpers
// =====================================================================================

void App::ClosePopoversAndEdits(bool commitEdits) noexcept {
    if (commitEdits) {
        if (model_.inlineEditRuleIdx >= 0) {
            CommitInlineTextEdit(hwnd_);
        }
        if (model_.inlineNumberFieldId != 0) {
            CommitInlineNumberEdit(hwnd_);
        }
    } else {
        CancelInlineTextEdit();
        CancelInlineNumberEdit();
    }
    model_.activePopover          = PopoverKind::None;
    model_.popoverRuleIdx         = -1;
    model_.popoverNodeIdx         = -1;
    model_.searchFocused          = false;
    model_.inspectorFilterFocused = false;
    model_.pendingDeleteConfirm   = false;
    model_.pendingResetConfirm    = false;
    model_.roiPreviewRuleIdx      = -1;
    model_.roiPreviewCondIdx      = -1;
    UpdateTriggerSuppression();
}

void App::BeginInlineTextEdit(int32_t targetKind, int32_t ruleOrIdx, std::wstring initialText) noexcept {
    CancelInlineNumberEdit();
    model_.searchFocused          = false;
    model_.inspectorFilterFocused = false;
    model_.inlineEditRuleIdx      = (std::max)(0, ruleOrIdx);
    model_.inlineEditTargetKind   = targetKind;
    model_.inlineEditBuffer       = std::move(initialText);
    model_.inlineEditCaret        = model_.inlineEditBuffer.size();
    UpdateTriggerSuppression();
}

void App::CommitInlineTextEdit(HWND hwnd) noexcept {
    if (model_.inlineEditRuleIdx < 0) {
        return;
    }
    const int32_t targetKind = model_.inlineEditTargetKind;
    const int32_t ruleIdx    = model_.inlineEditRuleIdx;
    const int32_t subIdx     = model_.inlineEditTargetIdx;
    const std::string utf8   = mask::rules::WideToUtf8(model_.inlineEditBuffer);
    model_.inlineEditRuleIdx = -1;
    model_.inlineEditBuffer.clear();
    model_.inlineEditCaret   = 0U;

    bool changed = false;
    switch (targetKind) {
        case 0: // Rule Name
            changed = model_.RenameRule(ruleIdx, utf8);
            break;
        case 1: { // Profile Name
            auto& prof = model_.EditableTargetProfile();
            if (!utf8.empty()) {
                prof.name = utf8;
                model_.RefreshEffectiveProfile();
                changed = true;
            }
            break;
        }
        case 2: { // Profile Match Exe
            auto& prof = model_.EditableTargetProfile();
            prof.autoSwitch.matchExe = utf8;
            if (!utf8.empty()) prof.autoSwitch.enabled = true;
            model_.RefreshEffectiveProfile();
            changed = true;
            break;
        }
        case 3: { // Profile Match Title
            auto& prof = model_.EditableTargetProfile();
            prof.autoSwitch.matchWindowTitle = utf8;
            if (!utf8.empty()) prof.autoSwitch.enabled = true;
            model_.RefreshEffectiveProfile();
            changed = true;
            break;
        }
        case 4: { // Device Nickname
            if (subIdx >= 0 && subIdx < model_.physicalDeviceCount) {
                const auto& pd = model_.physicalDevices[static_cast<size_t>(subIdx)];
                mask::rules::DeviceNickname dn{};
                dn.deviceId = pd.deviceIdHex;
                dn.vid      = pd.vendorId;
                dn.pid      = pd.productId;
                dn.nickname = utf8;
                model_.workspace.SetDeviceNickname(dn);
                changed = true;
            }
            break;
        }
        case 5: { // Layer Name
            const uint8_t lid = static_cast<uint8_t>(std::clamp(subIdx, 0, 31));
            auto& prof = model_.EditableTargetProfile();
            if (auto* l = prof.FindLayer(lid)) {
                if (!utf8.empty()) l->name = utf8;
                model_.RefreshEffectiveProfile();
                changed = true;
            }
            break;
        }
        case 6: { // CommandText (LaunchProgram / RunCommand)
            if (auto* r = model_.MutableRule(ruleIdx)) {
                if (subIdx >= 0 && static_cast<size_t>(subIdx) < r->actions.size()) {
                    r->actions[static_cast<size_t>(subIdx)].command.commandText     = utf8;
                    r->actions[static_cast<size_t>(subIdx)].command.untrustedImport = false;
                    changed = true;
                }
            }
            break;
        }
        case 7: { // Variable / Cooldown name
            if (auto* r = model_.MutableRule(ruleIdx)) {
                if ((subIdx & 0x1000) != 0) {
                    const size_t cIdx = static_cast<size_t>(subIdx & 0xFF);
                    if (cIdx < r->conditions.nodes.size()) {
                        r->conditions.nodes[cIdx].stateCheck.varName = utf8;
                        changed = true;
                    }
                } else if (subIdx >= 0 && static_cast<size_t>(subIdx) < r->actions.size()) {
                    auto& act = r->actions[static_cast<size_t>(subIdx)];
                    if (act.kind == mask::rules::ActionNodeKind::SetVar) {
                        act.setVar.name = utf8;
                        changed = true;
                    } else if (act.kind == mask::rules::ActionNodeKind::StartCooldown) {
                        act.startCooldown.name = utf8;
                        changed = true;
                    }
                }
            }
            break;
        }
        case 8: { // Chain AppOverrideExe
            if (auto* r = model_.MutableRule(ruleIdx)) {
                r->settings.appOverrideExe = TrimLowerAscii(utf8);
                changed = true;
            }
            break;
        }
        default:
            break;
    }

    if (changed) {
        model_.MarkDirty();
        SyncAllEnginesFromModel();
        if (hwnd != nullptr) UpdateTrayTooltip(hwnd);
    }
    UpdateTriggerSuppression();
}

void App::CancelInlineTextEdit() noexcept {
    model_.inlineEditRuleIdx = -1;
    model_.inlineEditBuffer.clear();
    model_.inlineEditCaret = 0U;
    UpdateTriggerSuppression();
}

void App::BeginInlineNumberEdit(int32_t fieldId, int32_t ruleIdx, int32_t nodeIdx, double initialVal) noexcept {
    CancelInlineTextEdit();
    model_.searchFocused          = false;
    model_.inspectorFilterFocused = false;
    model_.inlineNumberFieldId    = fieldId;
    model_.inlineNumberRuleIdx    = ruleIdx;
    model_.inlineNumberNodeIdx    = nodeIdx;
    model_.inlineNumberSelectAll  = true;
    double cleanVal = std::isfinite(initialVal) ? initialVal : 0.0;
    if (std::fabs(cleanVal) < 0.0005) {
        cleanVal = 0.0;
    }
    wchar_t buf[48]{};
    swprintf_s(buf, L"%.3f", cleanVal);
    std::wstring s(buf);
    const size_t dotPos = s.find(L'.');
    if (dotPos != std::wstring::npos) {
        while (!s.empty() && s.back() == L'0') {
            s.pop_back();
        }
        if (!s.empty() && s.back() == L'.') {
            s.pop_back();
        }
    }
    if (s == L"-0" || s.empty()) {
        s = L"0";
    }
    model_.inlineNumberBuffer = std::move(s);
    model_.inlineNumberCaret  = model_.inlineNumberBuffer.size();
    UpdateTriggerSuppression();
}

void App::CommitInlineNumberEdit(HWND hwnd) noexcept {
    if (model_.inlineNumberFieldId == 0) {
        return;
    }
    const int32_t fid     = model_.inlineNumberFieldId;
    const int32_t ruleIdx = model_.inlineNumberRuleIdx;
    const int32_t nodeIdx = model_.inlineNumberNodeIdx;
    double val            = _wtof(model_.inlineNumberBuffer.c_str());
    if (!std::isfinite(val)) {
        val = 0.0;
    }
    model_.inlineNumberFieldId   = 0;
    model_.inlineNumberRuleIdx   = -1;
    model_.inlineNumberNodeIdx   = -1;
    model_.inlineNumberBuffer.clear();
    model_.inlineNumberCaret     = 0U;
    model_.inlineNumberSelectAll = false;

    auto* rule = model_.MutableRule(ruleIdx);
    if (rule == nullptr) {
        UpdateTriggerSuppression();
        return;
    }

    auto toU32 = [](double v, double minVal) noexcept -> uint32_t {
        const double maxU32 = static_cast<double>((std::numeric_limits<uint32_t>::max)());
        const double c = std::clamp(std::isfinite(v) ? v : minVal, minVal, maxU32);
        return static_cast<uint32_t>(std::llround(c));
    };
    auto toI32 = [](double v) noexcept -> int32_t {
        const double minI32 = static_cast<double>((std::numeric_limits<int32_t>::min)());
        const double maxI32 = static_cast<double>((std::numeric_limits<int32_t>::max)());
        const double c = std::clamp(std::isfinite(v) ? v : 0.0, minI32, maxI32);
        return static_cast<int32_t>(std::llround(c));
    };
    auto applyJitPct = [val](std::optional<mask::rules::JitterConfig>& ov) noexcept {
        const uint8_t pct = static_cast<uint8_t>(std::clamp(std::llround(val), 0LL, 50LL));
        if (pct == 0U) {
            if (ov.has_value()) {
                ov->percent = 0U;
            }
        } else {
            if (!ov.has_value()) {
                ov = mask::rules::JitterConfig{ mask::rules::JitterMode::Uniform, pct };
            } else {
                if (ov->mode == mask::rules::JitterMode::Exact) {
                    ov->mode = mask::rules::JitterMode::Uniform;
                }
                ov->percent = pct;
            }
        }
    };

    const bool hasAction = (nodeIdx >= 0 && static_cast<size_t>(nodeIdx) < rule->actions.size());
    const bool hasCond   = (nodeIdx >= 0 && static_cast<size_t>(nodeIdx) < rule->conditions.nodes.size());

    switch (fid) {
        case 1:  rule->trigger.tappingTermMs   = toU32(val, 0.0); break;
        case 2:  rule->trigger.chordWindowMs   = toU32(val, 0.0); break;
        case 3:  rule->trigger.debounceMs      = toU32(val, 0.0); break;
        case 4:  rule->trigger.holdThresholdMs = toU32(val, 0.0); break;

        case 10:
            if (hasAction) rule->actions[static_cast<size_t>(nodeIdx)].keyAction.downMs = (std::max)(0.0, val);
            break;
        case 11:
            if (hasAction) rule->actions[static_cast<size_t>(nodeIdx)].keyAction.upMs = (std::max)(0.0, val);
            break;
        case 12:
            if (hasAction) applyJitPct(rule->actions[static_cast<size_t>(nodeIdx)].keyAction.jitterOverride);
            break;

        case 20:
            if (hasAction) {
                auto& rep = rule->actions[static_cast<size_t>(nodeIdx)].repeatOutput;
                rep.cps = (std::max)(0.0, val);
                rep.SyncDownUpFromCpsDuty();
            }
            break;
        case 21:
            if (hasAction) {
                auto& rep = rule->actions[static_cast<size_t>(nodeIdx)].repeatOutput;
                rep.downMs = (std::max)(0.0, val);
                rep.SyncCpsDutyFromDownUp();
            }
            break;
        case 22:
            if (hasAction) {
                auto& rep = rule->actions[static_cast<size_t>(nodeIdx)].repeatOutput;
                rep.upMs = (std::max)(0.0, val);
                rep.SyncCpsDutyFromDownUp();
            }
            break;
        case 23:
            if (hasAction) rule->actions[static_cast<size_t>(nodeIdx)].repeatOutput.repeats = toU32(val, 0.0);
            break;
        case 24:
            if (hasAction) {
                auto& rep = rule->actions[static_cast<size_t>(nodeIdx)].repeatOutput;
                rep.dutyPct = std::clamp(val, 0.0, 100.0);
                rep.SyncDownUpFromCpsDuty();
            }
            break;
        case 25:
            if (hasAction) rule->actions[static_cast<size_t>(nodeIdx)].repeatOutput.mouseDeltaX = std::clamp(toI32(val), -5000, 5000);
            break;
        case 26:
            if (hasAction) rule->actions[static_cast<size_t>(nodeIdx)].repeatOutput.mouseDeltaY = std::clamp(toI32(val), -5000, 5000);
            break;
        case 27:
            if (hasAction) applyJitPct(rule->actions[static_cast<size_t>(nodeIdx)].repeatOutput.jitterOverride);
            break;

        case 30:
            if (hasAction) rule->actions[static_cast<size_t>(nodeIdx)].pointerDelta.durationMs = (std::max)(0.0, val);
            break;
        case 31:
            if (hasAction) rule->actions[static_cast<size_t>(nodeIdx)].pointerDelta.smoothing = static_cast<float>(std::clamp(val, 0.0, 1.0));
            break;
        case 32:
            if (hasAction) rule->actions[static_cast<size_t>(nodeIdx)].pointerDelta.variancePx[0] = static_cast<float>((std::max)(0.0, val));
            break;
        case 33:
            if (hasAction) rule->actions[static_cast<size_t>(nodeIdx)].pointerDelta.variancePx[1] = static_cast<float>((std::max)(0.0, val));
            break;

        case 40:
            if (hasAction) rule->actions[static_cast<size_t>(nodeIdx)].wait.waitMs = (std::max)(0.0, val);
            break;
        case 41:
            if (hasAction) rule->actions[static_cast<size_t>(nodeIdx)].wait.timeoutMs = toU32(val, 0.0);
            break;
        case 42:
            if (hasAction) applyJitPct(rule->actions[static_cast<size_t>(nodeIdx)].wait.jitterOverride);
            break;

        case 50:
            if (hasAction) rule->actions[static_cast<size_t>(nodeIdx)].loopStart.count = toU32(val, 0.0);
            break;

        case 60:
            if (hasAction) rule->actions[static_cast<size_t>(nodeIdx)].setVar.value = val;
            break;
        case 61:
            if (hasAction) rule->actions[static_cast<size_t>(nodeIdx)].startCooldown.durationMs = toU32(val, 0.0);
            break;
        case 62:
            if (hasAction) rule->actions[static_cast<size_t>(nodeIdx)].layerAction.targetLayer =
                static_cast<uint8_t>(std::clamp(std::llround(val), 0LL, 31LL));
            break;
        case 63:
            if (hasAction) rule->actions[static_cast<size_t>(nodeIdx)].gamepadOutput.value =
                static_cast<float>(std::clamp(val, -1.0, 1.0));
            break;

        case 70:
            if (hasCond) rule->conditions.nodes[static_cast<size_t>(nodeIdx)].stateCheck.compareVal = val;
            break;
        case 71:
            if (hasCond) {
                auto& roi = rule->conditions.nodes[static_cast<size_t>(nodeIdx)].screenRoi;
                switch (roi.colorSpace) {
                    case mask::rules::ColorSpaceMode::Hsv:
                        roi.tolerance[0] = static_cast<float>(std::clamp(val, 0.0, 180.0));
                        roi.tolerance[1] = static_cast<float>(std::clamp(val, 0.0, 100.0));
                        roi.tolerance[2] = static_cast<float>(std::clamp(val, 0.0, 100.0));
                        break;
                    case mask::rules::ColorSpaceMode::CieLab: {
                        const float tol = static_cast<float>(std::clamp(val, 0.0, 150.0));
                        roi.tolerance[0] = tol;
                        roi.tolerance[1] = tol;
                        roi.tolerance[2] = tol;
                        break;
                    }
                    case mask::rules::ColorSpaceMode::Rgb:
                    default: {
                        const float tol = static_cast<float>(std::clamp(val, 0.0, 255.0));
                        roi.tolerance[0] = tol;
                        roi.tolerance[1] = tol;
                        roi.tolerance[2] = tol;
                        break;
                    }
                }
            }
            break;
        case 72:
            if (hasCond) rule->conditions.nodes[static_cast<size_t>(nodeIdx)].screenRoi.persistenceFrames = toU32(val, 1.0);
            break;
        case 73:
            if (hasCond) rule->conditions.nodes[static_cast<size_t>(nodeIdx)].screenRoi.offsetX = toI32(val);
            break;
        case 74:
            if (hasCond) rule->conditions.nodes[static_cast<size_t>(nodeIdx)].screenRoi.offsetY = toI32(val);
            break;
        case 75:
            if (hasCond) rule->conditions.nodes[static_cast<size_t>(nodeIdx)].screenRoi.reactionDelayMs = (std::max)(0.0, val);
            break;
        case 76:
            if (hasCond) rule->conditions.nodes[static_cast<size_t>(nodeIdx)].screenRoi.reactionJitterMs = (std::max)(0.0, val);
            break;
        case 77:
        case 78:
        case 79:
            if (hasCond) {
                auto& roi = rule->conditions.nodes[static_cast<size_t>(nodeIdx)].screenRoi;
                const int ch = fid - 77;
                switch (roi.colorSpace) {
                    case mask::rules::ColorSpaceMode::Hsv:
                        roi.targetColor[ch] = static_cast<float>(std::clamp(val, 0.0, (ch == 0) ? 360.0 : 100.0));
                        break;
                    case mask::rules::ColorSpaceMode::CieLab:
                        roi.targetColor[ch] = static_cast<float>(
                            (ch == 0) ? std::clamp(val, 0.0, 100.0) : std::clamp(val, -128.0, 127.0));
                        break;
                    case mask::rules::ColorSpaceMode::Rgb:
                    default:
                        roi.targetColor[ch] = static_cast<float>(std::clamp(val, 0.0, 255.0));
                        break;
                }
            }
            break;
        case 80:
            if (hasCond) rule->conditions.nodes[static_cast<size_t>(nodeIdx)].audioPeak.thresholdDb =
                static_cast<float>(std::clamp(val, -120.0, 6.0));
            break;
        case 81:
            if (hasCond) rule->conditions.nodes[static_cast<size_t>(nodeIdx)].audioPeak.persistenceMs = toU32(val, 0.0);
            break;
        case 82:
            if (hasCond) rule->conditions.nodes[static_cast<size_t>(nodeIdx)].stateCheck.layerId =
                static_cast<uint8_t>(std::clamp(std::llround(val), 0LL, 31LL));
            break;
        case 83:
            if (hasCond) rule->conditions.nodes[static_cast<size_t>(nodeIdx)].stateCheck.compareVal =
                std::clamp(val, 0.0, 100.0);
            break;

        case 90: rule->settings.cooldownMs = toU32(val, 0.0); break;
        case 91: rule->settings.speedScale = static_cast<float>(std::clamp(val, 0.25, 4.0)); break;
        case 92: rule->settings.maxParallelInstances = static_cast<uint8_t>(std::clamp(std::llround(val), 1LL, 8LL)); break;

        default:
            break;
    }

    model_.MarkDirty();
    SyncAllEnginesFromModel();
    UpdateTriggerSuppression();
    (void)hwnd;
}

void App::CancelInlineNumberEdit() noexcept {
    model_.inlineNumberFieldId   = 0;
    model_.inlineNumberRuleIdx   = -1;
    model_.inlineNumberNodeIdx   = -1;
    model_.inlineNumberBuffer.clear();
    model_.inlineNumberCaret     = 0U;
    model_.inlineNumberSelectAll = false;
    UpdateTriggerSuppression();
}

void App::StartBindingListen(
    HWND hwnd,
    int32_t ruleIdx,
    int32_t nodeIdx,
    int32_t subId,
    const wchar_t* toastMsg
) noexcept {
    CancelInlineTextEdit();
    CancelInlineNumberEdit();
    model_.bindingListenRuleIdx = ruleIdx;
    model_.bindingListenNodeIdx = nodeIdx;
    model_.bindingListenSubId   = subId;
    model_.captureStartTick     = GetTickCount64();
    sharedState_.captureBindTarget.store(1U, std::memory_order_release);
    if (toastMsg != nullptr && hwnd != nullptr) {
        ShowToast(hwnd, toastMsg);
    }
}

void App::CancelBindingListen() noexcept {
    model_.bindingListenRuleIdx = -1;
    model_.bindingListenNodeIdx = -1;
    model_.bindingListenSubId   = 0;
    model_.captureStartTick     = 0;
    sharedState_.captureBindTarget.store(0U, std::memory_order_release);
}

void App::BeginBindGrace(HWND hwnd, uint16_t vk) noexcept {
    bindGraceVk_    = vk;
    bindGraceUntil_ = GetTickCount64() + 180ULL;
    if (hwnd != nullptr) {
        (void)SetTimer(hwnd, kBindGraceTimerId, 200U, nullptr);
    }
}

void App::OnBindGraceTimer(HWND hwnd) noexcept {
    if (hwnd != nullptr) {
        KillTimer(hwnd, kBindGraceTimerId);
    }
    bindGraceVk_    = 0U;
    bindGraceUntil_ = 0ULL;
}

void App::AssignCapturedKey(HWND hwnd, uint16_t vk) noexcept {
    const int32_t ruleIdx = model_.bindingListenRuleIdx;
    const int32_t nodeIdx = model_.bindingListenNodeIdx;
    const int32_t subId   = model_.bindingListenSubId;
    CancelBindingListen();
    BeginBindGrace(hwnd, vk);

    if (vk == 0U) {
        return;
    }

    const std::string codeStr = mask::rules::VkToCodeString(vk);
    if (nodeIdx == -2) {
        if (vk == VK_ESCAPE) {
            ShowToast(hwnd, L"Escape cannot be bound as Pause/Stop-All hotkey.");
            return;
        }
        if (subId == 0) {
            model_.settings.pauseHotkeyVk = vk;
        } else {
            model_.settings.stopAllHotkeyVk = vk;
        }
        model_.ApplySettings();
        (void)model_.SaveSettingsOnly();
        ShowToast(hwnd, L"Hotkey updated.");
        return;
    }

    auto* rule = model_.MutableRule(ruleIdx);
    if (rule == nullptr) {
        return;
    }

    if (nodeIdx == -1) {
        rule->trigger.vkCode  = vk;
        rule->trigger.codeStr = codeStr;
        if (vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON ||
            vk == VK_XBUTTON1 || vk == VK_XBUTTON2) {
            rule->trigger.type = mask::rules::TriggerType::MouseButton;
        } else if (vk == mask::core::kVkWheelUp || vk == mask::core::kVkWheelDown) {
            rule->trigger.type = mask::rules::TriggerType::MouseWheel;
        } else {
            rule->trigger.type = mask::rules::TriggerType::Key;
        }
        if (rule->trigger.mode == mask::rules::TriggerMode::AlwaysActive) {
            rule->trigger.mode = mask::rules::TriggerMode::Hold;
        }
    } else if (nodeIdx == -3) {
        rule->trigger.AddSecondaryCode(vk, codeStr);
    } else if (nodeIdx == -4) {
        if (subId >= 0 && static_cast<size_t>(subId) < rule->conditions.nodes.size()) {
            auto& sc = rule->conditions.nodes[static_cast<size_t>(subId)].stateCheck;
            sc.vkCode  = vk;
            sc.codeStr = codeStr;
        }
    } else if (nodeIdx >= 0 && static_cast<size_t>(nodeIdx) < rule->actions.size()) {
        auto& act = rule->actions[static_cast<size_t>(nodeIdx)];
        if (act.kind == mask::rules::ActionNodeKind::KeyAction) {
            act.keyAction.vkCode  = vk;
            act.keyAction.codeStr = codeStr;
        } else if (act.kind == mask::rules::ActionNodeKind::RepeatOutput) {
            act.repeatOutput.vkCode  = vk;
            act.repeatOutput.codeStr = codeStr;
        }
    }

    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::OnKeyCaptured(HWND hwnd, uint16_t vk, bool fromMouse) noexcept {
    (void)fromMouse;
    AssignCapturedKey(hwnd, vk);
}

void App::OpenAnchoredPopover(PopoverKind kind, int32_t ruleIdx, int32_t nodeIdx) noexcept {
    CancelInlineTextEdit();
    CancelInlineNumberEdit();
    model_.activePopover     = kind;
    model_.popoverRuleIdx    = ruleIdx;
    model_.popoverNodeIdx    = nodeIdx;
    model_.popoverAnchorRect = lastClickedRect_;
    const uint64_t popKey =
        static_cast<uint64_t>(kind) * 1009ULL +
        static_cast<uint64_t>(ruleIdx + 10) * 37ULL +
        static_cast<uint64_t>(nodeIdx + 10);
    const bool instant = model_.settings.reducedMotion || !windowFocused_;
    animator_.SetPopoverOpen(true, popKey, instant);
    EnsureAnimTimer(hwnd_);
}

void App::OpenSettingsAtTab(HWND hwnd, int tab) noexcept {
    ClosePopoversAndEdits(true);
    model_.showSettings = true;
    model_.settingsTab  = std::clamp(tab, 0, 4);
    settingsHwTabOpen_.store(model_.settingsTab == 0, std::memory_order_release);
    if (model_.settingsTab == 1) {
        model_.RefreshDevicesAndMonitors(&remapEngine_);
    }
    if (hwnd != nullptr) InvalidateRect(hwnd, nullptr, FALSE);
}

void App::JumpToAndExpandRule(HWND hwnd, int32_t ruleIdx) noexcept {
    if (auto* r = model_.MutableRule(ruleIdx)) {
        r->expanded = true;
        model_.selectedRuleIdx = ruleIdx;
        model_.ruleViewMode    = RuleViewMode::Chains;
        model_.filterCategory  = RuleCategoryFilter::All;
        model_.layerFilterIdx  = -1;
        model_.searchQuery.clear();
        model_.activePopover   = PopoverKind::None;
        model_.showSettings    = false;
        D2D1_RECT_F rc{};
        if (renderer_.GetRuleCardRect(ruleIdx, rc) && rc.bottom > rc.top) {
            model_.canvasScrollY = (std::max)(0.0f, rc.top - 120.0f);
        }
        model_.RefreshEffectiveProfile();
    }
    if (hwnd != nullptr) InvalidateRect(hwnd, nullptr, FALSE);
}

void App::OpenRadialForRuleAction(HWND hwnd, int32_t ruleIdx, int32_t actionIdx) noexcept {
    const auto* r = model_.GetRule(ruleIdx);
    if (r == nullptr || actionIdx < 0 || static_cast<size_t>(actionIdx) >= r->actions.size()) {
        return;
    }
    const auto& rm = r->actions[static_cast<size_t>(actionIdx)].radialMenu;
    if (rm.slices.empty()) {
        return;
    }

    std::vector<mask::ui::RadialSliceView> views;
    views.reserve(rm.slices.size());
    for (const auto& s : rm.slices) {
        views.push_back(mask::ui::MakeRadialSliceView(s));
    }

    POINT pt{};
    GetCursorPos(&pt);
    radialMenuRuleIdx_   = ruleIdx;
    radialMenuActionIdx_ = actionIdx;
    if (radialOverlay_.ShowAt(pt.x, pt.y, views)) {
        sharedState_.radialMenuVisible.store(true, std::memory_order_release);
        if (hwnd != nullptr && !radialTimerActive_) {
            radialTimerActive_ = (SetTimer(hwnd, kRadialTickTimerId, 16U, nullptr) != 0);
        }
    }
}

// =====================================================================================
//  Top-Bar, Filter, Profile, Layer & Keymap Command Handlers
// =====================================================================================

void App::CmdNoOp(HWND, UiAction, bool, bool) noexcept {}

void App::CmdBackdrop(HWND hwnd, UiAction act, bool, bool) noexcept {
    if (act.kind == ActionKind::PopoverBackdrop) {
        ClosePopoversAndEdits(true);
    } else if (act.kind == ActionKind::ModalBackdrop) {
        ClosePopoversAndEdits(true);
        model_.showSettings = false;
        settingsHwTabOpen_.store(false, std::memory_order_release);
    }
    if (hwnd != nullptr) InvalidateRect(hwnd, nullptr, FALSE);
}

void App::CmdTogglePause(HWND hwnd, UiAction, bool, bool) noexcept {
    const bool prev = sharedState_.automationPaused.load(std::memory_order_acquire);
    const bool next = !prev;
    sharedState_.automationPaused.store(next, std::memory_order_release);
    if (next) {
        StopEverythingRunning();
    } else {
        pixelEngine_.NotifySnapshotUpdated();
        audioEngine_.NotifySnapshotUpdated();
    }
    UpdateTrayTooltip(hwnd);
    ShowToast(hwnd, next ? L"Engine paused (all triggers disarmed)." : L"Engine armed & active.");
}

void App::CmdStopAll(HWND hwnd, UiAction, bool, bool) noexcept {
    StopEverythingRunning();
    ShowToast(hwnd, L"Emergency Stop All executed \u2014 all virtual states released.");
}

void App::CmdToggleSimulateOnly(HWND hwnd, UiAction, bool, bool) noexcept {
    const bool next = !sharedState_.simulateOnly.load(std::memory_order_acquire);
    sharedState_.simulateOnly.store(next, std::memory_order_release);
    mask::hid::NativeHidTransport::Instance().SetSimulateOnly(next);
    UpdateTrayTooltip(hwnd);
    ShowToast(hwnd, next ? L"Simulate-Only Mode ON (zero live driver output)."
                         : L"Simulate-Only Mode OFF (live UMDF2 HID output enabled).");
}

void App::CmdToggleRecord(HWND hwnd, UiAction act, bool, bool) noexcept {
    CmdRecorderAction(hwnd, act, false, false);
}

void App::CmdToggleInspector(HWND hwnd, UiAction, bool, bool) noexcept {
    const bool next = !model_.inspectorOpen;
    model_.inspectorOpen = next;
    sharedState_.inspectorEnabled.store(next, std::memory_order_release);
    animator_.SetInspectorOpen(next, false);
    if (next) {
        model_.DrainInspectorEvents();
    }
    (void)hwnd;
}

void App::CmdOpenProfilePopover(HWND, UiAction, bool, bool) noexcept {
    if (model_.activePopover == PopoverKind::ProfilePicker) {
        ClosePopoversAndEdits(true);
    } else {
        OpenAnchoredPopover(PopoverKind::ProfilePicker, -1, -1);
    }
}

void App::CmdOpenNewRulePicker(HWND, UiAction, bool, bool) noexcept {
    if (model_.activePopover == PopoverKind::TemplatePicker) {
        ClosePopoversAndEdits(true);
    } else {
        OpenAnchoredPopover(PopoverKind::TemplatePicker, -1, -1);
    }
}

void App::CmdToggleSettings(HWND hwnd, UiAction, bool, bool) noexcept {
    if (model_.showSettings) {
        ClosePopoversAndEdits(true);
        model_.showSettings = false;
        settingsHwTabOpen_.store(false, std::memory_order_release);
    } else {
        OpenSettingsAtTab(hwnd, model_.settingsTab);
    }
}

void App::CmdOpenHardwareTab(HWND hwnd, UiAction, bool, bool) noexcept {
    OpenSettingsAtTab(hwnd, 0);
}

void App::CmdOutputAction(HWND hwnd, UiAction act, bool, bool) noexcept {
    switch (act.primary) {
        case 0:
            if (!model_.processElevated &&
                (model_.outputState == OutputState::NeedsAdmin || model_.outputState == OutputState::Unavailable)) {
                RestartAsAdministrator(hwnd);
            } else {
                OpenSettingsAtTab(hwnd, 0);
            }
            break;
        case 1:
            StartOutputWorker();
            ShowToast(hwnd, L"Refreshing UMDF2 virtual controllers...");
            break;
        case 2:
            RestartAsAdministrator(hwnd);
            break;
        case 3:
            RunSelfTestInUi(hwnd);
            break;
        case 4:
            RunBenchmarkInUi(hwnd);
            break;
        default:
            OpenSettingsAtTab(hwnd, 0);
            break;
    }
}

void App::CmdToastAction(HWND hwnd, UiAction, bool, bool) noexcept {
    if (model_.toastAction.kind == ActionKind::RuleDelete && model_.hasUndo) {
        if (model_.RestoreLastDeletedRule()) {
            SyncAllEnginesFromModel();
            ShowToast(hwnd, L"Restored deleted rule.");
        }
        return;
    }
    const UiAction act = model_.toastAction;
    model_.ClearToast();
    if (act.kind != ActionKind::None) {
        DispatchAction(hwnd, act, false, false);
    }
}

void App::CmdToastDismiss(HWND, UiAction, bool, bool) noexcept {
    model_.ClearToast();
}

void App::CmdCycleTopLayer(HWND hwnd, UiAction, bool shift, bool) noexcept {
    const uint32_t curMask = sharedState_.activeLayerMask.load(std::memory_order_acquire);
    uint8_t curTop = 0U;
    for (uint8_t b = 31U; b > 0U; --b) {
        if ((curMask & (1U << b)) != 0U) {
            curTop = b;
            break;
        }
    }
    const int delta = shift ? -1 : 1;
    uint8_t nextTop = static_cast<uint8_t>((static_cast<int>(curTop) + delta + 32) % 32);
    if (!model_.effectiveProfile.layers.empty()) {
        size_t pos = 0U;
        for (size_t i = 0U; i < model_.effectiveProfile.layers.size(); ++i) {
            if (model_.effectiveProfile.layers[i].id == curTop) {
                pos = i;
                break;
            }
        }
        const size_t n = model_.effectiveProfile.layers.size();
        const size_t nextPos = (pos + static_cast<size_t>((delta > 0) ? 1 : (static_cast<int>(n) - 1))) % n;
        nextTop = model_.effectiveProfile.layers[nextPos].id;
    }
    const uint32_t newMask = (nextTop == 0U) ? 1U : ((1U << nextTop) | 1U);
    sharedState_.activeLayerMask.store(newMask, std::memory_order_release);
    sharedState_.activeRemapLayer.store(nextTop, std::memory_order_release);
    model_.keymapSelectedLayer = nextTop;
    SyncAllEnginesFromModel();
    (void)hwnd;
}

void App::CmdToggleTopLock(HWND hwnd, UiAction, bool, bool) noexcept {
    model_.settings.alwaysOnTop = !model_.settings.alwaysOnTop;
    ApplyAlwaysOnTop(hwnd);
    (void)model_.SaveSettingsOnly();
}

// =====================================================================================
//  Profile Popover & Import/Export Handlers
// =====================================================================================

void App::CmdSelectProfile(HWND hwnd, UiAction act, bool, bool) noexcept {
    if (act.primary == -1) {
        (void)model_.SetActiveProfile(SIZE_MAX);
        ClosePopoversAndEdits(false);
        SyncAllEnginesFromModel();
        ShowToast(hwnd, L"Editing Global Base shared rules.");
    } else if (act.primary >= 0 && static_cast<size_t>(act.primary) < model_.workspace.profiles.size()) {
        (void)model_.SetActiveProfile(static_cast<size_t>(act.primary));
        ClosePopoversAndEdits(false);
        SyncAllEnginesFromModel();
    }
}

void App::CmdCreateProfile(HWND hwnd, UiAction act, bool, bool) noexcept {
    if (act.primary == 0) {
        ClosePopoversAndEdits(true);
        return;
    }
    const size_t idx = model_.CreateNewProfile("New Profile");
    SyncAllEnginesFromModel();
    OpenAnchoredPopover(PopoverKind::NewProfile, -1, -1);
    BeginInlineTextEdit(1, static_cast<int32_t>(idx), mask::rules::Utf8ToWide(model_.EditableTargetProfile().name));
    (void)hwnd;
}

void App::CmdDuplicateProfile(HWND hwnd, UiAction act, bool, bool) noexcept {
    const size_t idx = (act.primary >= 0) ? static_cast<size_t>(act.primary) : model_.workspace.activeProfileIdx;
    (void)model_.DuplicateProfile(idx);
    SyncAllEnginesFromModel();
    ShowToast(hwnd, L"Profile duplicated.");
}

void App::CmdRenameProfile(HWND, UiAction, bool, bool) noexcept {
    BeginInlineTextEdit(1, static_cast<int32_t>(model_.workspace.activeProfileIdx),
                        mask::rules::Utf8ToWide(model_.EditableTargetProfile().name));
}

void App::CmdDeleteProfile(HWND hwnd, UiAction act, bool, bool) noexcept {
    const size_t idx = (act.primary >= 0) ? static_cast<size_t>(act.primary) : model_.workspace.activeProfileIdx;
    if (model_.DeleteProfile(idx)) {
        SyncAllEnginesFromModel();
        ShowToast(hwnd, L"Profile deleted.");
    } else {
        ShowToast(hwnd, L"Cannot delete the only profile.");
    }
}

void App::CmdToggleProfileInheritsGlobal(HWND, UiAction, bool, bool) noexcept {
    auto& prof = model_.EditableTargetProfile();
    if (!model_.editingGlobalBase) {
        prof.inheritsGlobal = !prof.inheritsGlobal;
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

void App::CmdToggleProfileAutoSwitch(HWND, UiAction act, bool, bool) noexcept {
    if (act.primary >= 0 && static_cast<size_t>(act.primary) < model_.workspace.profiles.size()) {
        auto& p = model_.workspace.profiles[static_cast<size_t>(act.primary)];
        p.autoSwitch.enabled = !p.autoSwitch.enabled;
    } else if (!model_.editingGlobalBase) {
        auto& p = model_.EditableTargetProfile();
        p.autoSwitch.enabled = !p.autoSwitch.enabled;
    }
    model_.RefreshEffectiveProfile();
    model_.MarkDirty();
}

void App::CmdEditProfileMatchExe(HWND hwnd, UiAction act, bool, bool) noexcept {
    if (act.secondary == 1) {
        model_.RefreshRunningApps(hwnd);
        OpenAnchoredPopover(PopoverKind::RunningWindowPicker, -1, -1);
        return;
    }
    if (act.secondary == 2 && act.primary >= 0 && static_cast<size_t>(act.primary) < model_.runningApps.size()) {
        const auto& app = model_.runningApps[static_cast<size_t>(act.primary)];
        if (!model_.editingGlobalBase) {
            auto& p = model_.EditableTargetProfile();
            p.autoSwitch.matchExe = mask::rules::WideToUtf8(app.exeName);
            p.autoSwitch.enabled  = true;
            model_.RefreshEffectiveProfile();
            model_.MarkDirty();
        }
        OpenAnchoredPopover(PopoverKind::NewProfile, -1, -1);
        return;
    }
    BeginInlineTextEdit(2, static_cast<int32_t>(model_.workspace.activeProfileIdx),
                        mask::rules::Utf8ToWide(model_.EditableTargetProfile().autoSwitch.matchExe));
}

void App::CmdEditProfileMatchTitle(HWND, UiAction, bool, bool) noexcept {
    BeginInlineTextEdit(3, static_cast<int32_t>(model_.workspace.activeProfileIdx),
                        mask::rules::Utf8ToWide(model_.EditableTargetProfile().autoSwitch.matchWindowTitle));
}

void App::CmdExportProfileJson(HWND hwnd, UiAction act, bool, bool) noexcept {
    wchar_t path[MAX_PATH]{};
    const size_t idx = (act.primary >= 0 && static_cast<size_t>(act.primary) < model_.workspace.profiles.size())
        ? static_cast<size_t>(act.primary)
        : model_.workspace.activeProfileIdx;
    const auto& prof = (idx < model_.workspace.profiles.size())
        ? model_.workspace.profiles[idx]
        : model_.EditableTargetProfile();

    std::wstring defName = mask::rules::Utf8ToWide(prof.name) + L".json";
    if (!ShowSaveJsonDialog(hwnd, path, static_cast<DWORD>(std::size(path)), defName.c_str(), L"Export Profile as JSON")) {
        return;
    }
    if (mask::profile_json_v3::ExportProfileToJsonFile(path, prof)) {
        ShowToast(hwnd, L"Exported profile to JSON.");
    } else {
        ShowToast(hwnd, L"Failed to export profile JSON.");
    }
}

void App::CmdImportProfileJson(HWND hwnd, UiAction, bool, bool) noexcept {
    wchar_t path[MAX_PATH]{};
    if (!ShowOpenJsonDialog(hwnd, path, static_cast<DWORD>(std::size(path)), L"Import Profile JSON (v1-v3)")) {
        return;
    }
    bool hasCmd = false;
    if (model_.ImportProfileFromJson(path, hasCmd)) {
        ClosePopoversAndEdits(false);
        SyncAllEnginesFromModel();
        ShowToast(hwnd, hasCmd ? L"Imported profile (untrusted commands require confirmation)."
                               : L"Profile imported cleanly.");
    } else {
        ShowToast(hwnd, L"Invalid or unsupported profile JSON.");
    }
}

void App::CmdExportWorkspaceJson(HWND hwnd, UiAction, bool, bool) noexcept {
    wchar_t path[MAX_PATH]{};
    if (!ShowSaveJsonDialog(hwnd, path, static_cast<DWORD>(std::size(path)), L"workspace.v3.json", L"Export Full Workspace JSON")) {
        return;
    }
    if (model_.ExportWorkspaceToJson(path)) {
        ShowToast(hwnd, L"Workspace exported to JSON.");
    } else {
        ShowToast(hwnd, L"Failed to export workspace JSON.");
    }
}

void App::CmdImportWorkspaceJson(HWND hwnd, UiAction act, bool, bool) noexcept {
    if (act.primary == 1) {
        if (model_.MigrateLegacyBinsNow()) {
            SyncAllEnginesFromModel();
            ShowToast(hwnd, L"Migrated legacy .bin banks into workspace.v3.json.");
        } else {
            ShowToast(hwnd, L"No legacy profiles*.bin / triggers*.bin / remaps*.bin found.");
        }
        return;
    }

    wchar_t path[MAX_PATH]{};
    if (!ShowOpenJsonDialog(hwnd, path, static_cast<DWORD>(std::size(path)), L"Import Workspace JSON")) {
        return;
    }
    bool hasCmd = false;
    if (model_.ImportWorkspaceFromJson(path, hasCmd)) {
        SyncAllEnginesFromModel();
        ShowToast(hwnd, hasCmd ? L"Workspace imported (untrusted commands flagged)."
                               : L"Workspace imported cleanly.");
    } else {
        ShowToast(hwnd, L"Failed to import workspace JSON.");
    }
}

// =====================================================================================
//  New Rule Picker & Filter Strip Handlers
// =====================================================================================

void App::CmdCloseNewRulePicker(HWND, UiAction, bool, bool) noexcept {
    ClosePopoversAndEdits(false);
}

void App::CmdCreateRuleFromTemplate(HWND hwnd, UiAction act, bool, bool) noexcept {
    const int k = std::clamp(act.primary, 0, 4);
    const auto tpl = static_cast<mask::rules::TemplateKind>(k);
    const int32_t newIdx = model_.AddRuleFromTemplate(tpl);
    ClosePopoversAndEdits(false);
    SyncAllEnginesFromModel();
    JumpToAndExpandRule(hwnd, newIdx);
}

void App::CmdPasteRuleFromJson(HWND hwnd, UiAction, bool, bool) noexcept {
    const std::string utf8 = mask::rules::WideToUtf8(ReadTextFromClipboard());
    mask::rules::RuleChain rule{};
    bool hasCmd = false;
    if (!mask::profile_json_v3::DeserializeRuleFromJson(utf8, rule, hasCmd)) {
        ShowToast(hwnd, L"Clipboard does not contain a valid Mask JSON rule.");
        return;
    }
    const int32_t idx = model_.AddRule(std::move(rule));
    ClosePopoversAndEdits(false);
    SyncAllEnginesFromModel();
    JumpToAndExpandRule(hwnd, idx);
    ShowToast(hwnd, hasCmd ? L"Pasted rule (imported commands require approval)." : L"Rule pasted from clipboard.");
}

void App::CmdFilterCategory(HWND, UiAction act, bool, bool) noexcept {
    if (act.primary == -1) {
        if (model_.activePopover == PopoverKind::SortFilter) {
            ClosePopoversAndEdits(true);
        } else {
            OpenAnchoredPopover(PopoverKind::SortFilter, -1, -1);
        }
        return;
    }
    if (act.primary == -2) {
        model_.sortOrder = static_cast<RuleSortOrder>(std::clamp(act.secondary, 0, 3));
        return;
    }
    if (act.primary == 0 && (act.secondary == 1 || model_.filterCategory == RuleCategoryFilter::All)) {
        model_.filterCategory    = RuleCategoryFilter::All;
        model_.filterEnabledOnly = false;
        model_.layerFilterIdx    = -1;
        model_.filterDeviceId.clear();
        model_.searchQuery.clear();
        return;
    }
    model_.filterCategory = static_cast<RuleCategoryFilter>(std::clamp(act.primary, 0, 5));
    model_.canvasScrollY  = 0.0f;
}

void App::CmdFilterLayer(HWND, UiAction act, bool, bool) noexcept {
    if (act.primary == -2) {
        if (model_.activePopover == PopoverKind::LayerFilter) {
            ClosePopoversAndEdits(true);
        } else {
            OpenAnchoredPopover(PopoverKind::LayerFilter, -1, -1);
        }
        return;
    }
    model_.layerFilterIdx = (act.primary < 0) ? -1 : std::clamp(act.primary, 0, 31);
    ClosePopoversAndEdits(false);
}

void App::CmdFilterEnabledOnly(HWND, UiAction, bool, bool) noexcept {
    model_.filterEnabledOnly = !model_.filterEnabledOnly;
}

void App::CmdFilterDevice(HWND, UiAction act, bool, bool) noexcept {
    if (act.primary < 0 || act.primary >= model_.physicalDeviceCount) {
        model_.filterDeviceId.clear();
    } else {
        model_.filterDeviceId = model_.physicalDevices[static_cast<size_t>(act.primary)].deviceIdHex;
    }
}

void App::CmdSearchFocus(HWND, UiAction, bool, bool) noexcept {
    CancelInlineTextEdit();
    CancelInlineNumberEdit();
    model_.inspectorFilterFocused = false;
    model_.searchFocused          = true;
    UpdateTriggerSuppression();
}

void App::CmdSearchClear(HWND, UiAction, bool, bool) noexcept {
    model_.searchQuery.clear();
    model_.searchFocused = false;
    UpdateTriggerSuppression();
}

// =====================================================================================
//  Keymap Grid & Layer Handlers
// =====================================================================================

void App::CmdSelectLayer(HWND, UiAction act, bool, bool) noexcept {
    const uint8_t lid = static_cast<uint8_t>(std::clamp(act.primary, 0, 31));
    model_.keymapSelectedLayer = lid;
    const auto* existing = model_.EditableTargetProfile().FindLayer(lid);
    if (existing == nullptr) {
        mask::rules::LayerDef ld{};
        ld.id   = lid;
        ld.name = "Layer " + std::to_string(lid);
        ld.colorRgb = 0x38BDF8U;
        model_.EditableTargetProfile().layers.push_back(ld);
        model_.RefreshEffectiveProfile();
        model_.MarkDirty();
    }
    const uint32_t newMask = (lid == 0U) ? 1U : ((1U << lid) | 1U);
    sharedState_.activeLayerMask.store(newMask, std::memory_order_release);
    sharedState_.activeRemapLayer.store(lid, std::memory_order_release);
    SyncAllEnginesFromModel();
}

void App::CmdAddLayer(HWND hwnd, UiAction, bool, bool) noexcept {
    auto& prof = model_.EditableTargetProfile();
    uint8_t nextId = 1U;
    while (nextId < 32U && prof.FindLayer(nextId) != nullptr) {
        ++nextId;
    }
    if (nextId >= 32U) {
        ShowToast(hwnd, L"Maximum 32 layers (0..31) reached.");
        return;
    }
    mask::rules::LayerDef ld{};
    ld.id       = nextId;
    ld.name     = "Layer " + std::to_string(nextId);
    ld.colorRgb = 0xA855F7U;
    prof.layers.push_back(ld);
    model_.keymapSelectedLayer = nextId;
    model_.RefreshEffectiveProfile();
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdDeleteLayer(HWND hwnd, UiAction act, bool, bool) noexcept {
    const uint8_t lid = static_cast<uint8_t>(std::clamp(act.primary >= 0 ? act.primary : static_cast<int32_t>(model_.keymapSelectedLayer), 0, 31));
    if (lid == 0U) {
        ShowToast(hwnd, L"Layer 0 (Base Layer) cannot be deleted.");
        return;
    }
    auto& layers = model_.EditableTargetProfile().layers;
    layers.erase(std::remove_if(layers.begin(), layers.end(), [lid](const auto& l) { return l.id == lid; }), layers.end());
    model_.keymapSelectedLayer = 0U;
    model_.RefreshEffectiveProfile();
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdRenameLayer(HWND, UiAction act, bool, bool) noexcept {
    const uint8_t lid = static_cast<uint8_t>(std::clamp(act.primary >= 0 ? act.primary : static_cast<int32_t>(model_.keymapSelectedLayer), 0, 31));
    model_.inlineEditTargetIdx = lid;
    std::wstring cur = L"Layer " + std::to_wstring(lid);
    if (const auto* l = model_.EditableTargetProfile().FindLayer(lid)) {
        cur = mask::rules::Utf8ToWide(l->name);
    }
    BeginInlineTextEdit(5, 0, cur);
}

void App::CmdKeymapToggleGrid(HWND, UiAction act, bool, bool) noexcept {
    if (act.primary == 0) {
        model_.ruleViewMode = RuleViewMode::Chains;
    } else if (act.primary == 1) {
        model_.ruleViewMode = RuleViewMode::KeymapGrid;
    } else {
        model_.ruleViewMode = (model_.ruleViewMode == RuleViewMode::Chains)
            ? RuleViewMode::KeymapGrid
            : RuleViewMode::Chains;
    }
    ClosePopoversAndEdits(true);
}

void App::CmdKeymapSelectKey(HWND, UiAction act, bool, bool) noexcept {
    model_.keymapSelectedVk = static_cast<uint16_t>(act.primary & 0xFFFF);
}

void App::CmdKeymapJumpRule(HWND hwnd, UiAction act, bool, bool) noexcept {
    if (act.primary >= 0 && model_.GetRule(act.primary) != nullptr) {
        JumpToAndExpandRule(hwnd, act.primary);
        return;
    }
    // Unbound key: create a clean Remap rule bound to `secondary` VK on selected layer!
    const uint16_t vk = static_cast<uint16_t>(act.secondary > 0 ? act.secondary : model_.keymapSelectedVk);
    auto rule = mask::rules::CreateRuleFromTemplate(mask::rules::TemplateKind::SimpleRemap);
    rule.enabled  = true;
    rule.expanded = true;
    if (vk != 0U) {
        rule.trigger.vkCode  = vk;
        rule.trigger.codeStr = mask::rules::VkToCodeString(vk);
        rule.name = std::string(mask::rules::VkToCodeString(vk)) + " Remap";
    }
    if (model_.keymapSelectedLayer > 0U && model_.keymapSelectedLayer < 32U) {
        rule.settings.layerGateMask = (1U << model_.keymapSelectedLayer);
    }
    const int32_t newIdx = model_.AddRule(std::move(rule));
    SyncAllEnginesFromModel();
    JumpToAndExpandRule(hwnd, newIdx);
}

void App::CmdKeymapLayerCurveEdit(HWND, UiAction act, bool, bool) noexcept {
    const uint8_t lid = static_cast<uint8_t>(std::clamp(act.primary, 0, 31));
    auto& prof = model_.EditableTargetProfile();
    auto* layer = prof.FindLayer(lid);
    if (layer == nullptr) {
        mask::rules::LayerDef ld{};
        ld.id   = lid;
        ld.name = "Layer " + std::to_string(lid);
        prof.layers.push_back(ld);
        layer = prof.FindLayer(lid);
    }
    if (layer == nullptr) return;

    static constexpr uint32_t kSwatches[8] = {
        0x38BDF8U, 0xA855F7U, 0x22C55EU, 0xF59E0BU,
        0xF43F5EU, 0x2DD4BFU, 0x6366F1U, 0xE2E8F0U
    };

    auto& mc = layer->mouseCurve;
    const int op = act.secondary;
    if (op == 0)      mc.enabled = !mc.enabled;
    else if (op == 1) mc.sensMultiplier = std::clamp(mc.sensMultiplier - 0.1f, 0.1f, 5.0f);
    else if (op == 2) mc.sensMultiplier = std::clamp(mc.sensMultiplier + 0.1f, 0.1f, 5.0f);
    else if (op == 3) mc.accelStrength  = std::clamp(mc.accelStrength - 0.05f, 0.0f, 3.0f);
    else if (op == 4) mc.accelStrength  = std::clamp(mc.accelStrength + 0.05f, 0.0f, 3.0f);
    else if (op == 5) mc.xScale         = std::clamp(mc.xScale - 0.1f, 0.1f, 4.0f);
    else if (op == 6) mc.xScale         = std::clamp(mc.xScale + 0.1f, 0.1f, 4.0f);
    else if (op == 7) mc.yScale         = std::clamp(mc.yScale - 0.1f, 0.1f, 4.0f);
    else if (op == 8) mc.yScale         = std::clamp(mc.yScale + 0.1f, 0.1f, 4.0f);
    else if (op >= 20 && op <= 27) layer->colorRgb = kSwatches[op - 20];

    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdKeymapGamepadProfileEdit(HWND, UiAction act, bool, bool) noexcept {
    const uint8_t lid = static_cast<uint8_t>(std::clamp(act.primary, 0, 31));
    auto& prof = model_.EditableTargetProfile();
    auto* layer = prof.FindLayer(lid);
    if (layer == nullptr) {
        mask::rules::LayerDef ld{};
        ld.id   = lid;
        ld.name = "Layer " + std::to_string(lid);
        prof.layers.push_back(ld);
        layer = prof.FindLayer(lid);
    }
    if (layer == nullptr) return;

    auto& gp = layer->gamepadProfile;
    switch (act.secondary) {
        case 0: gp.stickToWasd      = !gp.stickToWasd; gp.enabled = true; break;
        case 1: gp.stickToMouse     = !gp.stickToMouse; gp.enabled = true; break;
        case 2: gp.gyroToMouse      = !gp.gyroToMouse; gp.enabled = true; break;
        case 3: gp.dualStageTrigger = !gp.dualStageTrigger; gp.enabled = true; break;
        case 4: gp.kbmToGamepad     = !gp.kbmToGamepad; gp.enabled = true; break;
        case 5: gp.innerDeadzone    = std::clamp(gp.innerDeadzone - 0.02f, 0.0f, 0.45f); break;
        case 6: gp.innerDeadzone    = std::clamp(gp.innerDeadzone + 0.02f, 0.0f, 0.45f); break;
        case 7: gp.outerDeadzone    = std::clamp(gp.outerDeadzone - 0.02f, 0.50f, 1.0f); break;
        case 8: gp.outerDeadzone    = std::clamp(gp.outerDeadzone + 0.02f, 0.50f, 1.0f); break;
        case 9: gp.responseGamma    = std::clamp(gp.responseGamma - 0.1f, 0.5f, 3.0f); break;
        case 10:gp.responseGamma    = std::clamp(gp.responseGamma + 0.1f, 0.5f, 3.0f); break;
        default: break;
    }

    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

// =====================================================================================
//  Rule Card & Chain Settings Handlers
// =====================================================================================

void App::CmdRuleSelect(HWND, UiAction act, bool, bool) noexcept {
    if (model_.GetRule(act.primary) != nullptr) {
        model_.selectedRuleIdx = act.primary;
        model_.selectedNodeIdx = -1;
    }
}

void App::CmdRuleToggleEnabled(HWND, UiAction act, bool, bool) noexcept {
    if (model_.ToggleRuleEnabled(act.primary)) {
        SyncAllEnginesFromModel();
    }
}

void App::CmdRuleToggleExpand(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        r->expanded = !r->expanded;
        animator_.SetEntityExpanded(static_cast<uint64_t>(act.primary + 1000), r->expanded, false);
        model_.RefreshEffectiveProfile();
        model_.MarkDirty();
    }
}

void App::CmdRuleTogglePin(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        r->pinned = !r->pinned;
        model_.RefreshEffectiveProfile();
        model_.MarkDirty();
    }
}

void App::CmdRuleToggleWrapRows(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        r->wrapRows = !r->wrapRows;
        model_.RefreshEffectiveProfile();
        model_.MarkDirty();
    }
}

void App::CmdRuleTogglePopOut(HWND, UiAction act, bool, bool) noexcept {
    if (model_.activePopover == PopoverKind::PopOutSequence && model_.popoverRuleIdx == act.primary) {
        ClosePopoversAndEdits(true);
    } else if (model_.GetRule(act.primary) != nullptr) {
        model_.selectedRuleIdx = act.primary;
        OpenAnchoredPopover(PopoverKind::PopOutSequence, act.primary, 0);
    }
}

void App::CmdRuleOpenSettings(HWND hwnd, UiAction act, bool, bool) noexcept {
    if (model_.activePopover == PopoverKind::ChainSettings && model_.popoverRuleIdx == act.primary) {
        ClosePopoversAndEdits(true);
    } else if (model_.GetRule(act.primary) != nullptr) {
        model_.RefreshRunningApps(hwnd);
        OpenAnchoredPopover(PopoverKind::ChainSettings, act.primary, -1);
    }
}

void App::CmdRuleDuplicate(HWND hwnd, UiAction act, bool, bool) noexcept {
    const int32_t newIdx = model_.DuplicateRule(act.primary);
    ClosePopoversAndEdits(false);
    if (newIdx >= 0) {
        SyncAllEnginesFromModel();
        JumpToAndExpandRule(hwnd, newIdx);
        ShowToast(hwnd, L"Rule chain duplicated.");
    }
}

void App::CmdRuleDelete(HWND hwnd, UiAction act, bool, bool) noexcept {
    if (model_.settings.confirmDelete && !model_.pendingDeleteConfirm) {
        model_.pendingDeleteConfirm = true;
        ShowToast(hwnd, L"Click Delete again to confirm removal.");
        return;
    }
    model_.pendingDeleteConfirm = false;
    ClosePopoversAndEdits(false);
    animator_.TriggerRowDelete(static_cast<uint64_t>(act.primary + 1000), act.primary);
    if (model_.DeleteRule(act.primary)) {
        SyncAllEnginesFromModel();
        ShowToast(hwnd, L"Rule deleted.", UiAction{ActionKind::RuleDelete, -1, 0}, L"Undo");
    }
}

void App::CmdRuleCopyJson(HWND hwnd, UiAction act, bool, bool) noexcept {
    const auto* r = model_.GetRule(act.primary);
    if (r == nullptr) return;
    std::string utf8;
    if (mask::profile_json_v3::SerializeRuleToJson(*r, utf8)) {
        CopyTextToClipboard(hwnd, mask::rules::Utf8ToWide(utf8));
        ClosePopoversAndEdits(false);
        ShowToast(hwnd, L"Copied rule as Mask v3 JSON.");
    }
}

void App::CmdRuleMove(HWND, UiAction act, bool, bool) noexcept {
    const int32_t delta = (act.kind == ActionKind::RuleMoveUp) ? -1 : 1;
    const int32_t target = act.primary + delta;
    if (model_.ReorderRule(act.primary, target)) {
        SyncAllEnginesFromModel();
    }
}

void App::CmdRuleDragDrop(HWND, UiAction act, bool, bool) noexcept {
    if (model_.ReorderRule(act.primary, act.secondary)) {
        SyncAllEnginesFromModel();
    }
}

void App::CmdRuleRename(HWND, UiAction act, bool, bool) noexcept {
    if (const auto* r = model_.GetRule(act.primary)) {
        BeginInlineTextEdit(0, act.primary, mask::rules::Utf8ToWide(r->name));
    }
}

void App::CmdRuleEditSetting(HWND, UiAction act, bool shift, bool ctrl) noexcept {
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr) return;
    const int64_t cdStep = static_cast<int64_t>(std::llround(StepMagnitude(25.0, shift, ctrl)));
    switch (act.secondary) {
        case 0: r->settings.cooldownMs = static_cast<uint32_t>((std::max<int64_t>)(0, static_cast<int64_t>(r->settings.cooldownMs) - cdStep)); break;
        case 1: r->settings.cooldownMs = static_cast<uint32_t>((std::min<int64_t>)(static_cast<int64_t>((std::numeric_limits<uint32_t>::max)()), static_cast<int64_t>(r->settings.cooldownMs) + cdStep)); break;
        case 2: r->settings.speedScale = std::clamp(r->settings.speedScale - 0.1f, 0.25f, 4.0f); break;
        case 3: r->settings.speedScale = std::clamp(r->settings.speedScale + 0.1f, 0.25f, 4.0f); break;
        case 4: r->settings.maxParallelInstances = static_cast<uint8_t>((std::max)(1, static_cast<int>(r->settings.maxParallelInstances) - 1)); break;
        case 5: r->settings.maxParallelInstances = static_cast<uint8_t>((std::min)(8, static_cast<int>(r->settings.maxParallelInstances) + 1)); break;
        case 6: BeginInlineNumberEdit(90, act.primary, -1, static_cast<double>(r->settings.cooldownMs)); return;
        case 7: BeginInlineNumberEdit(91, act.primary, -1, static_cast<double>(r->settings.speedScale)); return;
        case 8: BeginInlineNumberEdit(92, act.primary, -1, static_cast<double>(r->settings.maxParallelInstances)); return;
        default: break;
    }
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdRuleCyclePriority(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        const int next = (static_cast<int>(r->settings.priority) + 1) % 4;
        r->settings.priority = static_cast<mask::rules::ChainPriority>(next);
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

void App::CmdRuleCycleConcurrency(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        const int next = (static_cast<int>(r->settings.concurrency) + 1) % 5;
        r->settings.concurrency = static_cast<mask::rules::ConcurrencyPolicy>(next);
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

void App::CmdRuleCycleFeedback(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        const int next = (static_cast<int>(r->settings.feedback) + 1) % 3;
        r->settings.feedback = static_cast<mask::rules::FeedbackMode>(next);
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

void App::CmdRuleCycleJitterMode(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        auto& j = r->settings.jitter;
        if (j.mode == mask::rules::JitterMode::Exact) {
            j.mode = mask::rules::JitterMode::Uniform;
            if (j.percent == 0U) j.percent = 8U;
        } else if (j.mode == mask::rules::JitterMode::Uniform) {
            j.mode = mask::rules::JitterMode::Gaussian;
            if (j.percent == 0U) j.percent = 10U;
        } else {
            j.mode = mask::rules::JitterMode::Exact;
            j.percent = 0U;
        }
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

void App::CmdRuleToggleSuppress(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        r->settings.suppressTrigger = !r->settings.suppressTrigger;
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

void App::CmdRuleToggleReleaseToAbort(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        r->settings.releaseToAbort = !r->settings.releaseToAbort;
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

void App::CmdRuleToggleLayerGateBit(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        if (act.secondary == -1) {
            r->settings.layerGateMask = 0xFFFFFFFFU;
        } else {
            const uint32_t bit = static_cast<uint32_t>(std::clamp(act.secondary, 0, 31));
            r->settings.layerGateMask ^= (1U << bit);
            if (r->settings.layerGateMask == 0U) {
                r->settings.layerGateMask = 0xFFFFFFFFU;
            }
        }
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

void App::CmdRuleCycleDevice(HWND, UiAction act, bool, bool) noexcept {
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr) return;
    if (model_.physicalDeviceCount <= 0) {
        r->settings.deviceId = "any";
    } else if (r->settings.deviceId == "any" || r->settings.deviceId.empty()) {
        r->settings.deviceId = model_.physicalDevices[0].deviceIdHex;
    } else {
        int found = -1;
        for (int i = 0; i < model_.physicalDeviceCount; ++i) {
            if (r->settings.deviceId == model_.physicalDevices[static_cast<size_t>(i)].deviceIdHex) {
                found = i;
                break;
            }
        }
        if (found >= 0 && found + 1 < model_.physicalDeviceCount) {
            r->settings.deviceId = model_.physicalDevices[static_cast<size_t>(found + 1)].deviceIdHex;
        } else {
            r->settings.deviceId = "any";
        }
    }
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdActionRailScrollStep(HWND, UiAction act, bool, bool) noexcept {
    const int32_t ruleIdx = act.primary;
    if (ruleIdx < 0 || static_cast<size_t>(ruleIdx) >= model_.actionRailScrollX.size()) {
        return;
    }
    const float delta = (act.secondary < 0) ? -220.0f : 220.0f;
    const float maxRail = renderer_.ActionRailMaxScroll(ruleIdx);
    model_.actionRailScrollX[static_cast<size_t>(ruleIdx)] = std::clamp(
        model_.actionRailScrollX[static_cast<size_t>(ruleIdx)] + delta,
        0.0f,
        maxRail
    );
}

void App::CmdRuleSetPriority(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        r->settings.priority = static_cast<mask::rules::ChainPriority>(std::clamp(act.secondary, 0, 3));
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

void App::CmdRuleSetConcurrency(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        r->settings.concurrency = static_cast<mask::rules::ConcurrencyPolicy>(std::clamp(act.secondary, 0, 4));
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

void App::CmdRuleSetFeedback(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        r->settings.feedback = static_cast<mask::rules::FeedbackMode>(std::clamp(act.secondary, 0, 2));
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

void App::CmdRuleEditAppOverride(HWND hwnd, UiAction act, bool, bool) noexcept {
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr) {
        return;
    }
    if (act.secondary == 0) {
        BeginInlineTextEdit(8, act.primary, mask::rules::Utf8ToWide(r->settings.appOverrideExe));
        return;
    }
    if (act.secondary == 1) {
        r->settings.appOverrideExe.clear();
        model_.MarkDirty();
        SyncAllEnginesFromModel();
        return;
    }
    if (act.secondary == 2) {
        model_.RefreshRunningApps(hwnd);
        if (model_.runningApps.empty()) {
            BeginInlineTextEdit(8, act.primary, mask::rules::Utf8ToWide(r->settings.appOverrideExe));
            return;
        }
        const std::string curLower = TrimLowerAscii(r->settings.appOverrideExe);
        int found = -1;
        for (int i = 0; i < static_cast<int>(model_.runningApps.size()); ++i) {
            const std::string exeLower = TrimLowerAscii(
                mask::rules::WideToUtf8(model_.runningApps[static_cast<size_t>(i)].exeName));
            if (!curLower.empty() && exeLower == curLower) {
                found = i;
                break;
            }
        }
        const int nextIdx = (found >= 0)
            ? ((found + 1) % static_cast<int>(model_.runningApps.size()))
            : 0;
        r->settings.appOverrideExe = TrimLowerAscii(
            mask::rules::WideToUtf8(model_.runningApps[static_cast<size_t>(nextIdx)].exeName));
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

void App::CmdRuleSelectRunningApp(HWND, UiAction act, bool, bool) noexcept {
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr) {
        return;
    }
    if (act.secondary < 0 || static_cast<size_t>(act.secondary) >= model_.runningApps.size()) {
        r->settings.appOverrideExe.clear();
    } else {
        const auto& app = model_.runningApps[static_cast<size_t>(act.secondary)];
        r->settings.appOverrideExe = TrimLowerAscii(mask::rules::WideToUtf8(app.exeName));
    }
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdRuleToggleExclusiveMouse(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        r->settings.exclusiveMouseLock = !r->settings.exclusiveMouseLock;
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

// =====================================================================================
//  Trigger Node & Popover Handlers
// =====================================================================================

void App::CmdTriggerOpenPopover(HWND, UiAction act, bool, bool) noexcept {
    if (model_.activePopover == PopoverKind::NodeTrigger && model_.popoverRuleIdx == act.primary) {
        ClosePopoversAndEdits(true);
    } else {
        OpenAnchoredPopover(PopoverKind::NodeTrigger, act.primary, -1);
    }
}

void App::CmdTriggerListen(HWND hwnd, UiAction act, bool, bool) noexcept {
    StartBindingListen(hwnd, act.primary, -1, 0, L"Press any key or mouse button to bind Trigger (Esc to cancel)...");
}

void App::CmdTriggerClear(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        r->trigger.vkCode = 0U;
        r->trigger.codeStr.clear();
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

void App::CmdTriggerSetType(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        const auto newType = static_cast<mask::rules::TriggerType>(std::clamp(act.secondary, 0, 6));
        r->trigger.type = newType;
        if (newType == mask::rules::TriggerType::AlwaysActive) {
            r->trigger.mode = mask::rules::TriggerMode::AlwaysActive;
        } else if (r->trigger.mode == mask::rules::TriggerMode::AlwaysActive) {
            r->trigger.mode = mask::rules::TriggerMode::Hold;
        }
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

void App::CmdTriggerSetMode(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        const auto newMode = static_cast<mask::rules::TriggerMode>(std::clamp(act.secondary, 0, 9));
        r->trigger.mode = newMode;
        if (newMode == mask::rules::TriggerMode::AlwaysActive) {
            r->trigger.type = mask::rules::TriggerType::AlwaysActive;
        } else if (r->trigger.type == mask::rules::TriggerType::AlwaysActive) {
            r->trigger.type = mask::input::InputDispatcher::IsMouseVirtualKey(r->trigger.vkCode)
                ? mask::rules::TriggerType::MouseButton
                : mask::rules::TriggerType::Key;
        }
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

void App::CmdTriggerSetSocdMode(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        r->trigger.socdMode = static_cast<mask::rules::SocdMode>(std::clamp(act.secondary, 0, 3));
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

void App::CmdTriggerToggleFlag(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        if (act.kind == ActionKind::TriggerTogglePermissiveHold) {
            r->trigger.permissiveHold = !r->trigger.permissiveHold;
        } else {
            r->trigger.holdOnOtherKey = !r->trigger.holdOnOtherKey;
        }
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

void App::CmdTriggerSecondaryCode(HWND hwnd, UiAction act, bool, bool) noexcept {
    if (act.kind == ActionKind::TriggerAddSecondaryCode) {
        StartBindingListen(hwnd, act.primary, -3, 0, L"Press secondary chord / opposing SOCD key (Esc to cancel)...");
        return;
    }
    if (auto* r = model_.MutableRule(act.primary)) {
        if (act.secondary >= 0 && static_cast<size_t>(act.secondary) < r->trigger.secondaryCodes.size()) {
            r->trigger.secondaryCodes.erase(r->trigger.secondaryCodes.begin() + act.secondary);
            model_.MarkDirty();
            SyncAllEnginesFromModel();
        }
    }
}

void App::CmdTriggerFieldEdit(HWND, UiAction act, bool shift, bool ctrl) noexcept {
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr) return;
    static constexpr uint16_t kQuickVk[7] = {
        VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2, mask::core::kVkWheelUp, mask::core::kVkWheelDown
    };
    const int op = act.secondary;
    if (op >= 100 && op <= 106) {
        const uint16_t vk = kQuickVk[op - 100];
        r->trigger.vkCode  = vk;
        r->trigger.codeStr = mask::rules::VkToCodeString(vk);
        r->trigger.type    = (op >= 105) ? mask::rules::TriggerType::MouseWheel : mask::rules::TriggerType::MouseButton;
        if (r->trigger.mode == mask::rules::TriggerMode::AlwaysActive) {
            r->trigger.mode = mask::rules::TriggerMode::Hold;
        }
        model_.MarkDirty();
        SyncAllEnginesFromModel();
        return;
    }

    const int64_t step20 = static_cast<int64_t>(std::llround(StepMagnitude(20.0, shift, ctrl)));
    const int64_t step10 = static_cast<int64_t>(std::llround(StepMagnitude(10.0, shift, ctrl)));
    const int64_t step5  = static_cast<int64_t>(std::llround(StepMagnitude(5.0, shift, ctrl)));
    const int64_t maxU32 = static_cast<int64_t>((std::numeric_limits<uint32_t>::max)());
    switch (op) {
        case 0:  r->trigger.tappingTermMs   = static_cast<uint32_t>((std::max<int64_t>)(0, static_cast<int64_t>(r->trigger.tappingTermMs) - step20)); break;
        case 1:  r->trigger.tappingTermMs   = static_cast<uint32_t>((std::min<int64_t>)(maxU32, static_cast<int64_t>(r->trigger.tappingTermMs) + step20)); break;
        case 2:  BeginInlineNumberEdit(1, act.primary, -1, static_cast<double>(r->trigger.tappingTermMs)); return;
        case 3:  r->trigger.chordWindowMs   = static_cast<uint32_t>((std::max<int64_t>)(0, static_cast<int64_t>(r->trigger.chordWindowMs) - step10)); break;
        case 4:  r->trigger.chordWindowMs   = static_cast<uint32_t>((std::min<int64_t>)(maxU32, static_cast<int64_t>(r->trigger.chordWindowMs) + step10)); break;
        case 5:  BeginInlineNumberEdit(2, act.primary, -1, static_cast<double>(r->trigger.chordWindowMs)); return;
        case 6:  r->trigger.debounceMs      = static_cast<uint32_t>((std::max<int64_t>)(0, static_cast<int64_t>(r->trigger.debounceMs) - step5)); break;
        case 7:  r->trigger.debounceMs      = static_cast<uint32_t>((std::min<int64_t>)(maxU32, static_cast<int64_t>(r->trigger.debounceMs) + step5)); break;
        case 8:  BeginInlineNumberEdit(3, act.primary, -1, static_cast<double>(r->trigger.debounceMs)); return;
        case 9:  r->trigger.holdThresholdMs = static_cast<uint32_t>((std::max<int64_t>)(0, static_cast<int64_t>(r->trigger.holdThresholdMs) - step20)); break;
        case 10: r->trigger.holdThresholdMs = static_cast<uint32_t>((std::min<int64_t>)(maxU32, static_cast<int64_t>(r->trigger.holdThresholdMs) + step20)); break;
        case 11: BeginInlineNumberEdit(4, act.primary, -1, static_cast<double>(r->trigger.holdThresholdMs)); return;
        default: return;
    }
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

// =====================================================================================
//  Condition Group & Node Handlers
// =====================================================================================

void App::CmdConditionCycleOp(HWND, UiAction act, bool, bool) noexcept {
    if (auto* r = model_.MutableRule(act.primary)) {
        r->conditions.op = (r->conditions.op == mask::rules::ConditionGroupOp::And)
            ? mask::rules::ConditionGroupOp::Or
            : mask::rules::ConditionGroupOp::And;
        model_.MarkDirty();
        SyncAllEnginesFromModel();
    }
}

void App::CmdConditionAdd(HWND, UiAction act, bool, bool) noexcept {
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr || r->conditions.nodes.size() >= 4U) return;
    mask::rules::ConditionNode cn{};
    cn.kind = mask::rules::ConditionKind::ScreenRoi;
    r->conditions.nodes.push_back(cn);
    const int32_t newCondIdx = static_cast<int32_t>(r->conditions.nodes.size() - 1U);
    model_.roiPreviewRuleIdx = act.primary;
    model_.roiPreviewCondIdx = newCondIdx;
    model_.MarkDirty();
    SyncAllEnginesFromModel();
    OpenAnchoredPopover(PopoverKind::NodeCondition, act.primary, newCondIdx);
}

void App::CmdConditionOpenPopover(HWND, UiAction act, bool, bool) noexcept {
    if (model_.activePopover == PopoverKind::NodeCondition &&
        model_.popoverRuleIdx == act.primary && model_.popoverNodeIdx == act.secondary) {
        ClosePopoversAndEdits(true);
    } else {
        model_.roiPreviewRuleIdx = act.primary;
        model_.roiPreviewCondIdx = act.secondary;
        OpenAnchoredPopover(PopoverKind::NodeCondition, act.primary, act.secondary);
    }
}

void App::CmdConditionDelete(HWND, UiAction act, bool, bool) noexcept {
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr || act.secondary < 0 || static_cast<size_t>(act.secondary) >= r->conditions.nodes.size()) return;
    r->conditions.nodes.erase(r->conditions.nodes.begin() + act.secondary);
    ClosePopoversAndEdits(false);
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdConditionToggleInvert(HWND, UiAction act, bool, bool) noexcept {
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr || act.secondary < 0 || static_cast<size_t>(act.secondary) >= r->conditions.nodes.size()) return;
    auto& c = r->conditions.nodes[static_cast<size_t>(act.secondary)];
    c.invert = !c.invert;
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdConditionCycleFailPolicy(HWND, UiAction act, bool, bool) noexcept {
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr || act.secondary < 0 || static_cast<size_t>(act.secondary) >= r->conditions.nodes.size()) return;
    auto& c = r->conditions.nodes[static_cast<size_t>(act.secondary)];
    const int next = (static_cast<int>(c.onFail) + 1) % 3;
    c.onFail = static_cast<mask::rules::ConditionFailPolicy>(next);
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdConditionSetKind(HWND, UiAction act, bool, bool) noexcept {
    const int32_t kindIdx = (act.secondary >> 8) & 0xFF;
    const int32_t condIdx = act.secondary & 0xFF;
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr || condIdx < 0 || static_cast<size_t>(condIdx) >= r->conditions.nodes.size()) return;
    r->conditions.nodes[static_cast<size_t>(condIdx)].kind = static_cast<mask::rules::ConditionKind>(std::clamp(kindIdx, 0, 2));
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdConditionPickPixel(HWND hwnd, UiAction act, bool, bool) noexcept {
    model_.eyedropperActive          = true;
    model_.eyedropperRuleIdx         = act.primary;
    model_.eyedropperCondIdx         = act.secondary;
    model_.eyedropperCaptureTemplate = false;
    if (eyedropperOverlay_.Start(hwnd)) {
        model_.eyedropperPreview = eyedropperOverlay_.GetLastPreviewSnapshot();
    }
    UpdateTriggerSuppression();
    UpdateTriggerPreviewState(hwnd);
    ShowToast(hwnd, L"Click anywhere or Space to pick \u00B7 Arrows nudge 1px \u00B7 Esc/RMB cancels");
}

void App::CmdConditionCaptureTemplate(HWND hwnd, UiAction act, bool, bool) noexcept {
    model_.eyedropperActive          = true;
    model_.eyedropperRuleIdx         = act.primary;
    model_.eyedropperCondIdx         = act.secondary;
    model_.eyedropperCaptureTemplate = true;
    if (eyedropperOverlay_.Start(hwnd)) {
        model_.eyedropperPreview = eyedropperOverlay_.GetLastPreviewSnapshot();
    }
    UpdateTriggerSuppression();
    UpdateTriggerPreviewState(hwnd);
    ShowToast(hwnd, L"Click anywhere or Space to pick \u00B7 Arrows nudge 1px \u00B7 Esc/RMB cancels");
}

void App::CmdConditionLockCenter(HWND hwnd, UiAction act, bool, bool) noexcept {
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr || act.secondary < 0 || static_cast<size_t>(act.secondary) >= r->conditions.nodes.size()) return;
    auto& c = r->conditions.nodes[static_cast<size_t>(act.secondary)];
    c.screenRoi.anchor  = mask::rules::RoiAnchor::ScreenCenter;
    c.screenRoi.offsetX = 0;
    c.screenRoi.offsetY = 0;
    model_.MarkDirty();
    SyncAllEnginesFromModel();
    ShowToast(hwnd, L"Locked Screen ROI to Screen Center.");
}

void App::CmdConditionFieldEdit(HWND hwnd, UiAction act, bool shift, bool ctrl) noexcept {
    const int32_t op      = (act.secondary >> 8) & 0xFF;
    const int32_t condIdx = act.secondary & 0xFF;
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr || condIdx < 0 || static_cast<size_t>(condIdx) >= r->conditions.nodes.size()) return;
    auto& c = r->conditions.nodes[static_cast<size_t>(condIdx)];
    static constexpr uint8_t kRads[5] = { 0U, 1U, 2U, 4U, 7U };

    if (op >= 0 && op <= 2) {
        const auto newSpace = static_cast<mask::rules::ColorSpaceMode>(op);
        if (c.screenRoi.colorSpace != newSpace) {
            mask::triggers::PixelTriggerEngine::ConvertTargetColorSpace(
                c.screenRoi.colorSpace,
                newSpace,
                c.screenRoi.targetColor,
                c.screenRoi.tolerance);
            c.screenRoi.colorSpace = newSpace;
        }
    }
    else if (op >= 3 && op <= 5)  c.screenRoi.matchMode  = static_cast<mask::rules::RoiMatchMode>(op - 3);
    else if (op == 6)             c.screenRoi.matchRule  = mask::core::ColorTriggerMatchRule::AnyPixel;
    else if (op == 7)             c.screenRoi.matchRule  = mask::core::ColorTriggerMatchRule::ZoneAverage;
    else if (op >= 8 && op <= 10) c.screenRoi.anchor     = static_cast<mask::rules::RoiAnchor>(op - 8);
    else if (op >= 11 && op <= 18)c.screenRoi.monitorIndex = static_cast<uint8_t>(op - 11);
    else if (op >= 19 && op <= 23)c.screenRoi.radiusPx   = kRads[op - 19];
    else if (op == 24) c.screenRoi.persistenceFrames = (c.screenRoi.persistenceFrames > 1U) ? (c.screenRoi.persistenceFrames - 1U) : 1U;
    else if (op == 25) c.screenRoi.persistenceFrames = (c.screenRoi.persistenceFrames < (std::numeric_limits<uint32_t>::max)()) ? (c.screenRoi.persistenceFrames + 1U) : c.screenRoi.persistenceFrames;
    else if (op == 26) c.screenRoi.reactionDelayMs = (std::max)(0.0, c.screenRoi.reactionDelayMs - StepMagnitude(0.25, shift, ctrl));
    else if (op == 27) c.screenRoi.reactionDelayMs = (std::max)(0.0, c.screenRoi.reactionDelayMs + StepMagnitude(0.25, shift, ctrl));
    else if (op == 28) c.screenRoi.offsetX -= static_cast<int32_t>(StepMagnitude(5.0, shift, ctrl));
    else if (op == 29) c.screenRoi.offsetX += static_cast<int32_t>(StepMagnitude(5.0, shift, ctrl));
    else if (op == 30) c.screenRoi.offsetY -= static_cast<int32_t>(StepMagnitude(5.0, shift, ctrl));
    else if (op == 31) c.screenRoi.offsetY += static_cast<int32_t>(StepMagnitude(5.0, shift, ctrl));
    else if (op >= 32 && op <= 35) c.audioPeak.band = static_cast<mask::rules::AudioBand>(op - 32);
    else if (op == 36) c.audioPeak.thresholdDb = std::clamp(c.audioPeak.thresholdDb - 2.0f, -120.0f, 6.0f);
    else if (op == 37) c.audioPeak.thresholdDb = std::clamp(c.audioPeak.thresholdDb + 2.0f, -120.0f, 6.0f);
    else if (op == 38) c.audioPeak.persistenceMs = (c.audioPeak.persistenceMs > 10U) ? (c.audioPeak.persistenceMs - 10U) : 0U;
    else if (op == 39) c.audioPeak.persistenceMs += 10U;
    else if (op >= 40 && op <= 44) c.stateCheck.kind = static_cast<mask::rules::StateCheckKind>(op - 40);
    else if (op == 45) { StartBindingListen(hwnd, act.primary, -4, condIdx, L"Press key to check if held..."); return; }
    else if (op == 46) c.stateCheck.layerId = static_cast<uint8_t>((std::max)(0, static_cast<int>(c.stateCheck.layerId) - 1));
    else if (op == 47) c.stateCheck.layerId = static_cast<uint8_t>((std::min)(31, static_cast<int>(c.stateCheck.layerId) + 1));
    else if (op == 48) c.stateCheck.compareOp = static_cast<mask::rules::CompareOp>((static_cast<int>(c.stateCheck.compareOp) + 1) % 6);
    else if (op == 49) {
        const double d = (c.stateCheck.kind == mask::rules::StateCheckKind::RandomChance) ? 5.0 : 1.0;
        c.stateCheck.compareVal -= d;
        if (c.stateCheck.kind == mask::rules::StateCheckKind::RandomChance) c.stateCheck.compareVal = std::clamp(c.stateCheck.compareVal, 0.0, 100.0);
    } else if (op == 50) {
        const double d = (c.stateCheck.kind == mask::rules::StateCheckKind::RandomChance) ? 5.0 : 1.0;
        c.stateCheck.compareVal += d;
        if (c.stateCheck.kind == mask::rules::StateCheckKind::RandomChance) c.stateCheck.compareVal = std::clamp(c.stateCheck.compareVal, 0.0, 100.0);
    } else if (op == 51) {
        model_.inlineEditTargetIdx = 0x1000 | condIdx;
        BeginInlineTextEdit(7, act.primary, mask::rules::Utf8ToWide(c.stateCheck.varName));
        return;
    } else if (op == 52) {
        BeginInlineNumberEdit(70, act.primary, condIdx, c.stateCheck.compareVal);
        return;
    } else if (op == 53) {
        c.screenRoi.reactionJitterMs = (std::max)(0.0, c.screenRoi.reactionJitterMs - StepMagnitude(0.25, shift, ctrl));
    } else if (op == 54) {
        c.screenRoi.reactionJitterMs = (std::max)(0.0, c.screenRoi.reactionJitterMs + StepMagnitude(0.25, shift, ctrl));
    } else if (op >= 60 && op <= 64) {
        static constexpr uint8_t kPresetRgb[5][3] = {
            { 255U,  40U,  40U }, // Red
            { 190U,  45U, 255U }, // Purple
            { 255U, 235U,  45U }, // Yellow
            {  40U, 230U, 255U }, // Cyan
            {  45U, 235U,  90U }, // Green
        };
        const int p = op - 60;
        mask::triggers::PixelTriggerEngine::RgbToTargetColor(
            c.screenRoi.colorSpace, kPresetRgb[p][0], kPresetRgb[p][1], kPresetRgb[p][2], c.screenRoi.targetColor);
    } else if (op == 71) { BeginInlineNumberEdit(71, act.primary, condIdx, static_cast<double>(c.screenRoi.tolerance[0])); return; }
    else if (op == 72) { BeginInlineNumberEdit(72, act.primary, condIdx, static_cast<double>(c.screenRoi.persistenceFrames)); return; }
    else if (op == 73) { BeginInlineNumberEdit(73, act.primary, condIdx, static_cast<double>(c.screenRoi.offsetX)); return; }
    else if (op == 74) { BeginInlineNumberEdit(74, act.primary, condIdx, static_cast<double>(c.screenRoi.offsetY)); return; }
    else if (op == 75) { BeginInlineNumberEdit(75, act.primary, condIdx, c.screenRoi.reactionDelayMs); return; }
    else if (op == 76) { BeginInlineNumberEdit(76, act.primary, condIdx, c.screenRoi.reactionJitterMs); return; }
    else if (op >= 77 && op <= 79) { BeginInlineNumberEdit(op, act.primary, condIdx, static_cast<double>(c.screenRoi.targetColor[op - 77])); return; }
    else if (op == 80) { BeginInlineNumberEdit(80, act.primary, condIdx, static_cast<double>(c.audioPeak.thresholdDb)); return; }
    else if (op == 81) { BeginInlineNumberEdit(81, act.primary, condIdx, static_cast<double>(c.audioPeak.persistenceMs)); return; }
    else if (op == 82) { BeginInlineNumberEdit(82, act.primary, condIdx, static_cast<double>(c.stateCheck.layerId)); return; }
    else if (op == 83) { BeginInlineNumberEdit(83, act.primary, condIdx, c.stateCheck.compareVal); return; }

    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdConditionSliderTol(HWND, UiAction act, bool, bool) noexcept {
    const int32_t newTol  = (act.secondary >> 8) & 0xFF;
    const int32_t condIdx = act.secondary & 0xFF;
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr || condIdx < 0 || static_cast<size_t>(condIdx) >= r->conditions.nodes.size()) return;
    auto& roi = r->conditions.nodes[static_cast<size_t>(condIdx)].screenRoi;
    const float val = static_cast<float>(newTol);
    switch (roi.colorSpace) {
        case mask::rules::ColorSpaceMode::Hsv:
            roi.tolerance[0] = std::clamp(val, 1.0f, 180.0f);
            roi.tolerance[1] = std::clamp(val, 1.0f, 100.0f);
            roi.tolerance[2] = std::clamp(val, 1.0f, 100.0f);
            break;
        case mask::rules::ColorSpaceMode::CieLab: {
            const float tol = std::clamp(val, 1.0f, 150.0f);
            roi.tolerance[0] = tol;
            roi.tolerance[1] = tol;
            roi.tolerance[2] = tol;
            break;
        }
        case mask::rules::ColorSpaceMode::Rgb:
        default: {
            const float tol = std::clamp(val, 1.0f, 255.0f);
            roi.tolerance[0] = tol;
            roi.tolerance[1] = tol;
            roi.tolerance[2] = tol;
            break;
        }
    }
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

// =====================================================================================
//  Action Node, Curve, Recorder & Inspector Handlers
// =====================================================================================

void App::CmdActionOpenPopover(HWND, UiAction act, bool, bool) noexcept {
    const auto* r = model_.GetRule(act.primary);
    if (r == nullptr || act.secondary < 0 || static_cast<size_t>(act.secondary) >= r->actions.size()) return;
    model_.selectedRuleIdx = act.primary;
    model_.selectedNodeIdx = act.secondary;

    if (model_.activePopover == PopoverKind::PopOutSequence) {
        return; // Pop-out sequence studio inspects inline
    }

    PopoverKind pop = PopoverKind::NodeWaitLoop;
    switch (r->actions[static_cast<size_t>(act.secondary)].kind) {
        case mask::rules::ActionNodeKind::KeyAction:    pop = PopoverKind::NodeKeyAction;    break;
        case mask::rules::ActionNodeKind::RepeatOutput: pop = PopoverKind::NodeRepeat;       break;
        case mask::rules::ActionNodeKind::PointerDelta: pop = PopoverKind::NodePointerDelta; break;
        default:                                        pop = PopoverKind::NodeWaitLoop;     break;
    }

    if (model_.activePopover == pop && model_.popoverRuleIdx == act.primary && model_.popoverNodeIdx == act.secondary) {
        ClosePopoversAndEdits(true);
    } else {
        OpenAnchoredPopover(pop, act.primary, act.secondary);
    }
}

void App::CmdActionOpenInsertMenu(HWND, UiAction act, bool, bool) noexcept {
    if (model_.activePopover == PopoverKind::PopOutSequence) {
        auto* r = model_.MutableRule(act.primary);
        if (r == nullptr) return;
        const int32_t anchorIdx = (act.secondary >= 0) ? act.secondary : model_.selectedNodeIdx;
        const size_t insPos = (anchorIdx >= 0)
            ? (std::min)(static_cast<size_t>(anchorIdx + 1), r->actions.size())
            : r->actions.size();
        mask::rules::ActionNode node{};
        node.kind              = mask::rules::ActionNodeKind::KeyAction;
        node.keyAction.vkCode  = 'E';
        node.keyAction.codeStr = "E";
        node.keyAction.downMs  = 15.0;
        node.keyAction.upMs    = 0.0;
        r->actions.insert(r->actions.begin() + static_cast<ptrdiff_t>(insPos), std::move(node));
        model_.selectedRuleIdx = act.primary;
        model_.selectedNodeIdx = static_cast<int32_t>(insPos);
        model_.MarkDirty();
        SyncAllEnginesFromModel();
        return;
    }
    OpenAnchoredPopover(PopoverKind::ContextMenuNode, act.primary, act.secondary);
}

void App::CmdActionInsertKind(HWND, UiAction act, bool, bool) noexcept {
    const int32_t kindVal = (act.secondary >> 10) & 0x3FF;
    const int32_t pos     = act.secondary & 0x3FF;
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr) return;

    mask::rules::ActionNode node{};
    node.kind = static_cast<mask::rules::ActionNodeKind>(std::clamp(kindVal, 0, 17));
    if (node.kind == mask::rules::ActionNodeKind::KeyAction) {
        node.keyAction.vkCode = 'E';
        node.keyAction.codeStr = "E";
        node.keyAction.downMs = 15.0;
    } else if (node.kind == mask::rules::ActionNodeKind::RepeatOutput) {
        node.repeatOutput.vkCode = VK_LBUTTON;
        node.repeatOutput.codeStr = "LMB";
        node.repeatOutput.cps = 20.0;
        node.repeatOutput.dutyPct = 50.0;
        node.repeatOutput.SyncDownUpFromCpsDuty();
    } else if (node.kind == mask::rules::ActionNodeKind::PointerDelta) {
        node.pointerDelta.curve = {{0.0f, 0.0f}, {8.0f, 12.0f}, {16.0f, 24.0f}};
        node.pointerDelta.durationMs = 16.0;
    } else if (node.kind == mask::rules::ActionNodeKind::Wait) {
        node.wait.waitMs = 25.0;
    } else if (node.kind == mask::rules::ActionNodeKind::LoopStart) {
        node.loopStart.count = 3U;
    } else if (node.kind == mask::rules::ActionNodeKind::LayerAction) {
        node.layerAction.targetLayer = 1U;
    } else if (node.kind == mask::rules::ActionNodeKind::SetVar) {
        node.setVar.name = "combo";
        node.setVar.value = 1.0;
    } else if (node.kind == mask::rules::ActionNodeKind::StartCooldown) {
        node.startCooldown.name = "cd";
        node.startCooldown.durationMs = 250U;
    }

    const size_t insPos = (std::min)(static_cast<size_t>((std::max)(0, pos)), r->actions.size());
    r->actions.insert(r->actions.begin() + static_cast<ptrdiff_t>(insPos), std::move(node));
    model_.selectedRuleIdx = act.primary;
    model_.selectedNodeIdx = static_cast<int32_t>(insPos);
    if (model_.activePopover != PopoverKind::PopOutSequence) {
        ClosePopoversAndEdits(false);
    }
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdActionDelete(HWND, UiAction act, bool, bool) noexcept {
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr || act.secondary < 0 || static_cast<size_t>(act.secondary) >= r->actions.size()) return;
    r->actions.erase(r->actions.begin() + act.secondary);
    model_.selectedNodeIdx = r->actions.empty() ? -1 : (std::min)(act.secondary, static_cast<int32_t>(r->actions.size() - 1U));
    if (model_.activePopover != PopoverKind::PopOutSequence) {
        ClosePopoversAndEdits(false);
    }
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdActionDuplicate(HWND, UiAction act, bool, bool) noexcept {
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr || act.secondary < 0 || static_cast<size_t>(act.secondary) >= r->actions.size()) return;
    auto copy = r->actions[static_cast<size_t>(act.secondary)];
    r->actions.insert(r->actions.begin() + act.secondary + 1, std::move(copy));
    model_.selectedNodeIdx = act.secondary + 1;
    if (model_.activePopover != PopoverKind::PopOutSequence) {
        ClosePopoversAndEdits(false);
    }
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdActionMove(HWND, UiAction act, bool, bool) noexcept {
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr || act.secondary < 0 || static_cast<size_t>(act.secondary) >= r->actions.size()) return;
    const int delta = (act.kind == ActionKind::ActionMoveLeft) ? -1 : 1;
    const int target = act.secondary + delta;
    if (target < 0 || static_cast<size_t>(target) >= r->actions.size()) return;
    std::swap(r->actions[static_cast<size_t>(act.secondary)], r->actions[static_cast<size_t>(target)]);
    model_.selectedNodeIdx = target;
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdActionDragDrop(HWND, UiAction act, bool, bool) noexcept {
    auto* r = model_.MutableRule(model_.selectedRuleIdx);
    if (r == nullptr || act.primary < 0 || act.secondary < 0 ||
        static_cast<size_t>(act.primary) >= r->actions.size() ||
        static_cast<size_t>(act.secondary) >= r->actions.size() ||
        act.primary == act.secondary) return;
    auto moved = std::move(r->actions[static_cast<size_t>(act.primary)]);
    r->actions.erase(r->actions.begin() + act.primary);
    r->actions.insert(r->actions.begin() + act.secondary, std::move(moved));
    model_.selectedNodeIdx = act.secondary;
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdActionListenKey(HWND hwnd, UiAction act, bool, bool) noexcept {
    StartBindingListen(hwnd, act.primary, act.secondary, 0, L"Press output key or mouse button (Esc to cancel)...");
}

void App::CmdActionToggleTimingMode(HWND, UiAction act, bool, bool) noexcept {
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr || act.secondary < 0 || static_cast<size_t>(act.secondary) >= r->actions.size()) return;
    auto& rep = r->actions[static_cast<size_t>(act.secondary)].repeatOutput;
    rep.timingMode = (rep.timingMode == mask::rules::RepeatTimingMode::CpsDuty)
        ? mask::rules::RepeatTimingMode::DownUpMs
        : mask::rules::RepeatTimingMode::CpsDuty;
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdActionDutySlider(HWND, UiAction act, bool, bool) noexcept {
    const int32_t newDuty = (act.secondary >> 10) & 0x3FF;
    const int32_t nodeIdx = act.secondary & 0x3FF;
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr || nodeIdx < 0 || static_cast<size_t>(nodeIdx) >= r->actions.size()) return;
    auto& rep = r->actions[static_cast<size_t>(nodeIdx)].repeatOutput;
    rep.dutyPct = std::clamp(static_cast<double>(newDuty), 1.0, 99.0);
    rep.SyncDownUpFromCpsDuty();
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdActionCurveEdit(HWND, UiAction act, bool, bool) noexcept {
    const int32_t nodeIdx = (act.kind == ActionKind::ActionCurveDrag) ? (act.secondary & 0x3FF) : act.secondary;
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr || nodeIdx < 0 || static_cast<size_t>(nodeIdx) >= r->actions.size()) return;
    auto& pd = r->actions[static_cast<size_t>(nodeIdx)].pointerDelta;
    if (act.kind == ActionKind::ActionCurveAddPoint) {
        const auto back = pd.curve.empty() ? mask::rules::Point2f{0.0f, 0.0f} : pd.curve.back();
        if (pd.curve.size() < 8U) {
            pd.curve.push_back({back.x + 6.0f, back.y + 8.0f});
        }
    } else if (act.kind == ActionKind::ActionCurveReset) {
        pd.curve = {{0.0f, 0.0f}, {0.0f, 12.0f}, {0.0f, 24.0f}};
    } else if (act.kind == ActionKind::ActionCurveDrag) {
        const size_t ptIdx = static_cast<size_t>((act.secondary >> 10) & 0x3FF);
        if (ptIdx < pd.curve.size()) {
            pd.curve[ptIdx].y += 2.0f;
            if (pd.curve[ptIdx].y > 40.0f) pd.curve[ptIdx].y = -20.0f;
        }
    }
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdActionPickColor(HWND hwnd, UiAction act, bool, bool) noexcept {
    CmdConditionPickPixel(hwnd, act, false, false);
}

void App::CmdActionFieldEdit(HWND hwnd, UiAction act, bool shift, bool ctrl) noexcept {
    const int32_t op      = (act.secondary >> 10) & 0x3FF;
    const int32_t nodeIdx = act.secondary & 0x3FF;
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr) return;

    // Recorder & timing post-tools operate on whole rule action array
    if (op >= 200 && op <= 203) {
        if (op == 200)      mask::recorder::MacroRecorder::QuantizeTimings(r->actions, 10U);
        else if (op == 201) mask::recorder::MacroRecorder::StripMicroPauses(r->actions, 15U);
        else if (op == 202) mask::recorder::MacroRecorder::ScalePlaybackSpeed(r->actions, 0.5f);
        else if (op == 203) mask::recorder::MacroRecorder::ScalePlaybackSpeed(r->actions, 2.0f);
        model_.MarkDirty();
        SyncAllEnginesFromModel();
        ShowToast(hwnd, L"Applied timing transform to chain actions.");
        return;
    }

    if (nodeIdx < 0 || static_cast<size_t>(nodeIdx) >= r->actions.size()) return;
    auto& a = r->actions[static_cast<size_t>(nodeIdx)];
    static constexpr uint16_t kQuickVk[7] = {
        VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2, mask::core::kVkWheelUp, mask::core::kVkWheelDown
    };

    if (op == 0) {
        if (a.kind == mask::rules::ActionNodeKind::KeyAction) {
            a.keyAction.jitterOverride.reset();
            a.keyAction.downMs = 15.0;
            a.keyAction.upMs   = 0.0;
        } else if (a.kind == mask::rules::ActionNodeKind::RepeatOutput) {
            a.repeatOutput.jitterOverride.reset();
            a.repeatOutput.timingMode = mask::rules::RepeatTimingMode::DownUpMs;
            a.repeatOutput.downMs = 25.0;
            a.repeatOutput.upMs   = 25.0;
            a.repeatOutput.SyncCpsDutyFromDownUp();
        } else if (a.kind == mask::rules::ActionNodeKind::Wait) {
            a.wait.jitterOverride.reset();
            a.wait.waitMs = 25.0;
        }
    } else if (op == 1 || op == 2 || op == 5 || op == 6) {
        auto applyJitMode = [&](std::optional<mask::rules::JitterConfig>& ov) {
            if (op == 2) {
                ov.reset();
            } else if (op == 5) {
                if (!ov.has_value()) ov = mask::rules::JitterConfig{mask::rules::JitterMode::Uniform, 8U};
                else {
                    ov->mode = mask::rules::JitterMode::Uniform;
                    if (ov->percent == 0U) ov->percent = 8U;
                }
            } else if (op == 6) {
                if (!ov.has_value()) ov = mask::rules::JitterConfig{mask::rules::JitterMode::Gaussian, 10U};
                else {
                    ov->mode = mask::rules::JitterMode::Gaussian;
                    if (ov->percent == 0U) ov->percent = 10U;
                }
            } else {
                if (ov.has_value() && ov->mode != mask::rules::JitterMode::Exact) {
                    ov.reset();
                } else {
                    ov = mask::rules::JitterConfig{mask::rules::JitterMode::Uniform, 8U};
                }
            }
        };
        if (a.kind == mask::rules::ActionNodeKind::KeyAction)    applyJitMode(a.keyAction.jitterOverride);
        if (a.kind == mask::rules::ActionNodeKind::RepeatOutput) applyJitMode(a.repeatOutput.jitterOverride);
        if (a.kind == mask::rules::ActionNodeKind::Wait)         applyJitMode(a.wait.jitterOverride);
    } else if (op == 3 || op == 4) {
        const int delta = (op == 3) ? -2 : 2;
        auto stepJit = [&](std::optional<mask::rules::JitterConfig>& ov) {
            if (!ov.has_value()) ov = mask::rules::JitterConfig{mask::rules::JitterMode::Uniform, 8U};
            if (ov->mode == mask::rules::JitterMode::Exact) ov->mode = mask::rules::JitterMode::Uniform;
            ov->percent = static_cast<uint8_t>(std::clamp(static_cast<int>(ov->percent) + delta, 0, 50));
        };
        if (a.kind == mask::rules::ActionNodeKind::KeyAction)    stepJit(a.keyAction.jitterOverride);
        if (a.kind == mask::rules::ActionNodeKind::RepeatOutput) stepJit(a.repeatOutput.jitterOverride);
        if (a.kind == mask::rules::ActionNodeKind::Wait)         stepJit(a.wait.jitterOverride);
    } else if (op == 7) {
        auto getPct = [](const std::optional<mask::rules::JitterConfig>& ov) noexcept -> double {
            return (ov.has_value() && ov->mode != mask::rules::JitterMode::Exact)
                ? static_cast<double>(ov->percent)
                : 0.0;
        };
        if (a.kind == mask::rules::ActionNodeKind::KeyAction) {
            BeginInlineNumberEdit(12, act.primary, nodeIdx, getPct(a.keyAction.jitterOverride));
            return;
        }
        if (a.kind == mask::rules::ActionNodeKind::RepeatOutput) {
            BeginInlineNumberEdit(27, act.primary, nodeIdx, getPct(a.repeatOutput.jitterOverride));
            return;
        }
        if (a.kind == mask::rules::ActionNodeKind::Wait) {
            BeginInlineNumberEdit(42, act.primary, nodeIdx, getPct(a.wait.jitterOverride));
            return;
        }
    } else if (op >= 10 && op <= 13) {
        a.keyAction.mode = static_cast<mask::rules::KeyActionMode>(op - 10);
    } else if (op == 14) a.keyAction.downMs = (std::max)(0.0, a.keyAction.downMs - StepMagnitude(5.0, shift, ctrl));
    else if (op == 15) a.keyAction.downMs = (std::max)(0.0, a.keyAction.downMs + StepMagnitude(5.0, shift, ctrl));
    else if (op == 16) { BeginInlineNumberEdit(10, act.primary, nodeIdx, a.keyAction.downMs); return; }
    else if (op == 17) a.keyAction.upMs   = (std::max)(0.0, a.keyAction.upMs - StepMagnitude(5.0, shift, ctrl));
    else if (op == 18) a.keyAction.upMs   = (std::max)(0.0, a.keyAction.upMs + StepMagnitude(5.0, shift, ctrl));
    else if (op == 19) { BeginInlineNumberEdit(11, act.primary, nodeIdx, a.keyAction.upMs); return; }
    else if (op >= 20 && op <= 26) {
        const uint16_t vk = kQuickVk[op - 20];
        a.keyAction.vkCode  = vk;
        a.keyAction.codeStr = mask::rules::VkToCodeString(vk);
    } else if (op == 30) { a.repeatOutput.cps = (std::max)(0.5, a.repeatOutput.cps - StepMagnitude(2.0, shift, ctrl)); a.repeatOutput.SyncDownUpFromCpsDuty(); }
    else if (op == 31) { a.repeatOutput.cps = (std::max)(0.5, a.repeatOutput.cps + StepMagnitude(2.0, shift, ctrl)); a.repeatOutput.SyncDownUpFromCpsDuty(); }
    else if (op == 32) { BeginInlineNumberEdit(20, act.primary, nodeIdx, a.repeatOutput.cps); return; }
    else if (op == 33) { a.repeatOutput.downMs = (std::max)(0.0, a.repeatOutput.downMs - StepMagnitude(1.0, shift, ctrl)); a.repeatOutput.SyncCpsDutyFromDownUp(); }
    else if (op == 34) { a.repeatOutput.downMs = (std::max)(0.0, a.repeatOutput.downMs + StepMagnitude(1.0, shift, ctrl)); a.repeatOutput.SyncCpsDutyFromDownUp(); }
    else if (op == 35) { BeginInlineNumberEdit(21, act.primary, nodeIdx, a.repeatOutput.downMs); return; }
    else if (op == 36) { a.repeatOutput.upMs = (std::max)(0.0, a.repeatOutput.upMs - StepMagnitude(1.0, shift, ctrl)); a.repeatOutput.SyncCpsDutyFromDownUp(); }
    else if (op == 37) { a.repeatOutput.upMs = (std::max)(0.0, a.repeatOutput.upMs + StepMagnitude(1.0, shift, ctrl)); a.repeatOutput.SyncCpsDutyFromDownUp(); }
    else if (op == 38) { BeginInlineNumberEdit(22, act.primary, nodeIdx, a.repeatOutput.upMs); return; }
    else if (op == 39) a.repeatOutput.repeats = (a.repeatOutput.repeats > 0U) ? (a.repeatOutput.repeats - 1U) : 0U;
    else if (op == 40) a.repeatOutput.repeats += 1U;
    else if (op == 41) { BeginInlineNumberEdit(23, act.primary, nodeIdx, static_cast<double>(a.repeatOutput.repeats)); return; }
    else if (op == 42) a.repeatOutput.mouseDeltaX = std::clamp<int32_t>(a.repeatOutput.mouseDeltaX - static_cast<int32_t>(StepMagnitude(1.0, shift, ctrl)), -5000, 5000);
    else if (op == 43) a.repeatOutput.mouseDeltaX = std::clamp<int32_t>(a.repeatOutput.mouseDeltaX + static_cast<int32_t>(StepMagnitude(1.0, shift, ctrl)), -5000, 5000);
    else if (op == 44) a.repeatOutput.mouseDeltaY = std::clamp<int32_t>(a.repeatOutput.mouseDeltaY - static_cast<int32_t>(StepMagnitude(1.0, shift, ctrl)), -5000, 5000);
    else if (op == 45) a.repeatOutput.mouseDeltaY = std::clamp<int32_t>(a.repeatOutput.mouseDeltaY + static_cast<int32_t>(StepMagnitude(1.0, shift, ctrl)), -5000, 5000);
    else if (op == 46) { BeginInlineNumberEdit(25, act.primary, nodeIdx, static_cast<double>(a.repeatOutput.mouseDeltaX)); return; }
    else if (op == 47) { BeginInlineNumberEdit(26, act.primary, nodeIdx, static_cast<double>(a.repeatOutput.mouseDeltaY)); return; }
    else if (op == 48) { BeginInlineNumberEdit(24, act.primary, nodeIdx, a.repeatOutput.dutyPct); return; }
    else if (op >= 50 && op <= 52) a.pointerDelta.mode = static_cast<mask::rules::PointerDeltaMode>(op - 50);
    else if (op == 53) a.pointerDelta.durationMs = (std::max)(0.0, a.pointerDelta.durationMs - StepMagnitude(2.0, shift, ctrl));
    else if (op == 54) a.pointerDelta.durationMs = (std::max)(0.0, a.pointerDelta.durationMs + StepMagnitude(2.0, shift, ctrl));
    else if (op == 55) { BeginInlineNumberEdit(30, act.primary, nodeIdx, a.pointerDelta.durationMs); return; }
    else if (op == 56) a.pointerDelta.smoothing = std::clamp(a.pointerDelta.smoothing - 0.05f, 0.0f, 1.0f);
    else if (op == 57) a.pointerDelta.smoothing = std::clamp(a.pointerDelta.smoothing + 0.05f, 0.0f, 1.0f);
    else if (op == 58) a.pointerDelta.variancePx[0] = (std::max)(0.0f, a.pointerDelta.variancePx[0] - 0.5f);
    else if (op == 59) a.pointerDelta.variancePx[0] = (std::max)(0.0f, a.pointerDelta.variancePx[0] + 0.5f);
    else if (op == 60) a.pointerDelta.variancePx[1] = (std::max)(0.0f, a.pointerDelta.variancePx[1] - 0.5f);
    else if (op == 61) a.pointerDelta.variancePx[1] = (std::max)(0.0f, a.pointerDelta.variancePx[1] + 0.5f);
    else if (op == 62) { BeginInlineNumberEdit(31, act.primary, nodeIdx, static_cast<double>(a.pointerDelta.smoothing)); return; }
    else if (op == 63) { BeginInlineNumberEdit(32, act.primary, nodeIdx, static_cast<double>(a.pointerDelta.variancePx[0])); return; }
    else if (op == 64) { BeginInlineNumberEdit(33, act.primary, nodeIdx, static_cast<double>(a.pointerDelta.variancePx[1])); return; }
    else if (op == 70) a.wait.waitMs = (std::max)(0.0, a.wait.waitMs - StepMagnitude(5.0, shift, ctrl));
    else if (op == 71) a.wait.waitMs = (std::max)(0.0, a.wait.waitMs + StepMagnitude(5.0, shift, ctrl));
    else if (op == 72) { BeginInlineNumberEdit(40, act.primary, nodeIdx, a.wait.waitMs); return; }
    else if (op == 73) a.wait.waitUntilCondition = !a.wait.waitUntilCondition;
    else if (op == 74) a.wait.timeoutMs = (a.wait.timeoutMs > 100U) ? (a.wait.timeoutMs - 100U) : 0U;
    else if (op == 75) a.wait.timeoutMs += 100U;
    else if (op >= 76 && op <= 78) a.wait.condition.kind = static_cast<mask::rules::ConditionKind>(op - 76);
    else if (op == 79) { BeginInlineNumberEdit(41, act.primary, nodeIdx, static_cast<double>(a.wait.timeoutMs)); return; }
    else if (op == 80) a.loopStart.count = (a.loopStart.count > 0U) ? (a.loopStart.count - 1U) : 0U;
    else if (op == 81) a.loopStart.count += 1U;
    else if (op == 82) { BeginInlineNumberEdit(50, act.primary, nodeIdx, static_cast<double>(a.loopStart.count)); return; }
    else if (op == 83) a.loopStart.whileHeld = !a.loopStart.whileHeld;
    else if (op == 84) a.loopStart.hasWhileCondition = !a.loopStart.hasWhileCondition;
    else if (op >= 85 && op <= 87) a.ifCheck.condition.kind = static_cast<mask::rules::ConditionKind>(op - 85);
    else if (op == 88) a.ifCheck.condition.invert = !a.ifCheck.condition.invert;
    else if (op == 89) { BeginInlineNumberEdit(62, act.primary, nodeIdx, static_cast<double>(a.layerAction.targetLayer)); return; }
    else if (op >= 90 && op <= 93) a.layerAction.mode = static_cast<mask::rules::LayerActionMode>(op - 90);
    else if (op == 94) a.layerAction.targetLayer = static_cast<uint8_t>((std::max)(0, static_cast<int>(a.layerAction.targetLayer) - 1));
    else if (op == 95) a.layerAction.targetLayer = static_cast<uint8_t>((std::min)(31, static_cast<int>(a.layerAction.targetLayer) + 1));
    else if (op >= 96 && op <= 99) a.setVar.op = static_cast<mask::rules::SetVarOp>(op - 96);
    else if (op == 100) { model_.inlineEditTargetIdx = nodeIdx; BeginInlineTextEdit(7, act.primary, mask::rules::Utf8ToWide(a.setVar.name)); return; }
    else if (op == 101) a.setVar.value -= StepMagnitude(1.0, shift, ctrl);
    else if (op == 102) a.setVar.value += StepMagnitude(1.0, shift, ctrl);
    else if (op == 103) { BeginInlineNumberEdit(60, act.primary, nodeIdx, a.setVar.value); return; }
    else if (op == 104) { model_.inlineEditTargetIdx = nodeIdx; BeginInlineTextEdit(7, act.primary, mask::rules::Utf8ToWide(a.startCooldown.name)); return; }
    else if (op == 105) a.startCooldown.durationMs = (a.startCooldown.durationMs > 50U) ? (a.startCooldown.durationMs - 50U) : 0U;
    else if (op == 106) a.startCooldown.durationMs += 50U;
    else if (op == 107) { BeginInlineNumberEdit(61, act.primary, nodeIdx, static_cast<double>(a.startCooldown.durationMs)); return; }
    else if (op == 108) { BeginInlineNumberEdit(63, act.primary, nodeIdx, static_cast<double>(a.gamepadOutput.value)); return; }
    else if (op >= 110 && op <= 116) a.gamepadOutput.target = static_cast<mask::rules::GamepadOutputTarget>(op - 110);
    else if (op == 117) a.gamepadOutput.isHold = !a.gamepadOutput.isHold;
    else if (op == 118) a.gamepadOutput.value = std::clamp(a.gamepadOutput.value - 0.1f, -1.0f, 1.0f);
    else if (op == 119) a.gamepadOutput.value = std::clamp(a.gamepadOutput.value + 0.1f, -1.0f, 1.0f);
    else if (op >= 120 && op <= 127) a.warpToMonitor.monitorIdx = op - 120;
    else if (op >= 130 && op <= 133) {
        const size_t pi = static_cast<size_t>(op - 130);
        if (pi < model_.workspace.profiles.size()) a.switchProfile.profileId = model_.workspace.profiles[pi].profileId;
    } else if (op == 140) {
        model_.inlineEditTargetIdx = nodeIdx;
        BeginInlineTextEdit(6, act.primary, mask::rules::Utf8ToWide(a.command.commandText));
        return;
    } else if (op == 141) {
        a.command.untrustedImport = false;
        ShowToast(hwnd, L"Command marked trusted for execution.");
    }

    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdActionRadialEditSlice(HWND, UiAction act, bool, bool) noexcept {
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr || act.secondary < 0 || static_cast<size_t>(act.secondary) >= r->actions.size()) return;
    auto& rm = r->actions[static_cast<size_t>(act.secondary)].radialMenu;
    if (rm.slices.size() < 8U) {
        mask::rules::RadialSlice s{};
        s.label    = "Slice " + std::to_string(rm.slices.size() + 1U);
        s.colorRgb = 0x38BDF8U;
        rm.slices.push_back(std::move(s));
    } else {
        rm.slices.resize(4U);
    }
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdModifierPillToggle(HWND, UiAction act, bool, bool) noexcept {
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr) return;
    const auto id = static_cast<ChainModifierId>(act.secondary);
    switch (id) {
        case ChainModifierId::Priority:
            r->settings.priority = mask::rules::ChainPriority::Normal;
            break;
        case ChainModifierId::Concurrency:
            r->settings.concurrency = mask::rules::ConcurrencyPolicy::Restart;
            break;
        case ChainModifierId::CooldownMs:
            r->settings.cooldownMs = 0U;
            break;
        case ChainModifierId::Suppress:
            r->settings.suppressTrigger = false;
            break;
        case ChainModifierId::SpeedScale:
            r->settings.speedScale = 1.0f;
            break;
        case ChainModifierId::ReleaseToAbort:
            r->settings.releaseToAbort = false;
            break;
        case ChainModifierId::Feedback:
            r->settings.feedback = mask::rules::FeedbackMode::None;
            break;
        case ChainModifierId::Device:
            r->settings.deviceId = "any";
            break;
        case ChainModifierId::LayerGate:
            r->settings.layerGateMask = 0xFFFFFFFFU;
            break;
        case ChainModifierId::AppOverride:
            r->settings.appOverrideExe.clear();
            break;
        case ChainModifierId::ExclusiveMouse:
            r->settings.exclusiveMouseLock = false;
            break;
        default:
            break;
    }
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdModifierPillCycle(HWND hwnd, UiAction act, bool, bool) noexcept {
    auto* r = model_.MutableRule(act.primary);
    if (r == nullptr) return;
    const auto id = static_cast<ChainModifierId>(act.secondary);
    switch (id) {
        case ChainModifierId::Priority:
            r->settings.priority = static_cast<mask::rules::ChainPriority>(
                (static_cast<int>(r->settings.priority) + 1) % 4);
            break;
        case ChainModifierId::Concurrency:
            r->settings.concurrency = static_cast<mask::rules::ConcurrencyPolicy>(
                (static_cast<int>(r->settings.concurrency) + 1) % 5);
            break;
        case ChainModifierId::CooldownMs:
            if (r->settings.cooldownMs == 0U) r->settings.cooldownMs = 50U;
            else if (r->settings.cooldownMs < 100U) r->settings.cooldownMs = 100U;
            else if (r->settings.cooldownMs < 250U) r->settings.cooldownMs = 250U;
            else if (r->settings.cooldownMs < 500U) r->settings.cooldownMs = 500U;
            else r->settings.cooldownMs = 0U;
            break;
        case ChainModifierId::Suppress:
            r->settings.suppressTrigger = !r->settings.suppressTrigger;
            break;
        case ChainModifierId::SpeedScale:
            if (std::fabs(r->settings.speedScale - 1.0f) < 0.05f) r->settings.speedScale = 1.5f;
            else if (std::fabs(r->settings.speedScale - 1.5f) < 0.05f) r->settings.speedScale = 2.0f;
            else if (std::fabs(r->settings.speedScale - 2.0f) < 0.05f) r->settings.speedScale = 0.5f;
            else r->settings.speedScale = 1.0f;
            break;
        case ChainModifierId::ReleaseToAbort:
            r->settings.releaseToAbort = !r->settings.releaseToAbort;
            break;
        case ChainModifierId::Feedback:
            r->settings.feedback = static_cast<mask::rules::FeedbackMode>(
                (static_cast<int>(r->settings.feedback) + 1) % 3);
            break;
        case ChainModifierId::Device:
            CmdRuleCycleDevice(hwnd, act, false, false);
            return;
        case ChainModifierId::LayerGate:
            r->settings.layerGateMask = (r->settings.layerGateMask == 0xFFFFFFFFU)
                ? (1U << model_.keymapSelectedLayer)
                : 0xFFFFFFFFU;
            break;
        case ChainModifierId::AppOverride:
            CmdRuleEditAppOverride(hwnd, UiAction{ActionKind::RuleEditAppOverride, act.primary, 2}, false, false);
            return;
        case ChainModifierId::ExclusiveMouse:
            r->settings.exclusiveMouseLock = !r->settings.exclusiveMouseLock;
            break;
        default:
            break;
    }
    model_.MarkDirty();
    SyncAllEnginesFromModel();
}

void App::CmdRecorderAction(HWND hwnd, UiAction act, bool, bool) noexcept {
    const bool startReq = (act.kind == ActionKind::RecorderStart) ||
                          (act.kind == ActionKind::ToggleRecord && !model_.recordingActive);
    const bool stopReq  = (act.kind == ActionKind::RecorderStop) ||
                          (act.kind == ActionKind::ToggleRecord && model_.recordingActive) ||
                          (act.kind == ActionKind::RecorderSaveAsRule);

    if (act.kind == ActionKind::RecorderDiscard) {
        recorder_.DiscardRecording();
        model_.recordingActive  = false;
        model_.recordingRuleIdx = -1;
        ShowToast(hwnd, L"Discarded recorded input.");
        return;
    }
    if (act.kind == ActionKind::RecorderToggleRecordDelays) {
        model_.recorderRecordDelays = !model_.recorderRecordDelays;
        return;
    }
    if (act.kind == ActionKind::RecorderToggleRecordMouse) {
        model_.recorderRecordMouse = !model_.recorderRecordMouse;
        return;
    }

    if (startReq && !model_.recordingActive) {
        int32_t targetRule = (act.primary >= 0) ? act.primary : model_.selectedRuleIdx;
        if (targetRule < 0) {
            targetRule = model_.AddRuleFromTemplate(mask::rules::TemplateKind::MultiStepSequence);
        }
        model_.recordingRuleIdx = targetRule;
        model_.recordingActive  = true;
        recorder_.StartRecording(model_.recorderRecordMouse, model_.recorderRecordDelays);
        ShowToast(hwnd, L"Recording live physical input... Click Stop when finished.");
        return;
    }

    if (stopReq && model_.recordingActive) {
        std::vector<mask::rules::ActionNode> recorded = recorder_.StopRecording();
        model_.recordingActive = false;
        const int32_t targetRule = model_.recordingRuleIdx;
        model_.recordingRuleIdx = -1;

        if (!recorded.empty()) {
            if (auto* r = model_.MutableRule(targetRule)) {
                r->actions = std::move(recorded);
                r->expanded = true;
                model_.MarkDirty();
                SyncAllEnginesFromModel();
                wchar_t msg[96]{};
                swprintf_s(msg, L"Recorded %zu action nodes into chain.", r->actions.size());
                ShowToast(hwnd, msg);
                JumpToAndExpandRule(hwnd, targetRule);
                return;
            }
        }
        ShowToast(hwnd, L"No input transitions recorded.");
    }
}

void App::CmdInspectorAction(HWND hwnd, UiAction act, bool, bool) noexcept {
    switch (act.kind) {
        case ActionKind::InspectorTogglePause:
            model_.inspectorPaused = !model_.inspectorPaused;
            break;
        case ActionKind::InspectorClear:
            model_.ClearInspectorHistory();
            break;
        case ActionKind::InspectorToggleFilterMatched:
            model_.inspectorMatchedOnly = !model_.inspectorMatchedOnly;
            break;
        case ActionKind::InspectorSelectEvent:
            model_.inspectorSelectedRow = act.primary;
            break;
        case ActionKind::InspectorJumpToRule:
            if (act.primary >= 0) JumpToAndExpandRule(hwnd, act.primary);
            break;
        case ActionKind::InspectorCopyTrace: {
            std::wstring trace;
            for (const auto& ev : model_.inspectorHistory) {
                wchar_t line[160]{};
                swprintf_s(line, L"%ls rule=%d layer=%u %ls\r\n",
                           ev.simulated ? L"[SIM]" : L"[OUT]",
                           ev.matchedRuleIdx,
                           static_cast<unsigned>(ev.activeLayer),
                           ev.summaryText);
                trace += line;
            }
            CopyTextToClipboard(hwnd, trace);
            ShowToast(hwnd, L"Copied Inspector trace to clipboard.");
            break;
        }
        default:
            break;
    }
}

void App::CmdRadialAction(HWND hwnd, UiAction act, bool, bool) noexcept {
    if (act.kind == ActionKind::RadialClose) {
        int dummy = -1;
        (void)radialOverlay_.HideAndCommit(dummy);
        sharedState_.radialMenuVisible.store(false, std::memory_order_release);
        return;
    }
    if (act.kind == ActionKind::RadialSelectSlice) {
        int sliceIdx = act.primary;
        if (radialOverlay_.IsVisible()) {
            (void)radialOverlay_.HideAndCommit(sliceIdx);
        }
        sharedState_.radialMenuVisible.store(false, std::memory_order_release);
        if (sliceIdx >= 0) {
            if (const auto* r = model_.GetRule(radialMenuRuleIdx_)) {
                if (radialMenuActionIdx_ >= 0 && static_cast<size_t>(radialMenuActionIdx_) < r->actions.size()) {
                    const auto& slices = r->actions[static_cast<size_t>(radialMenuActionIdx_)].radialMenu.slices;
                    if (static_cast<size_t>(sliceIdx) < slices.size()) {
                        const auto& s = slices[static_cast<size_t>(sliceIdx)];
                        if (s.actionKind == "Layer") {
                            const uint8_t lid = static_cast<uint8_t>(std::clamp(std::atoi(s.targetId.c_str()), 0, 31));
                            CmdSelectLayer(hwnd, UiAction{ActionKind::SelectLayer, lid, 0}, false, false);
                        } else if (s.actionKind == "Profile") {
                            for (size_t pi = 0U; pi < model_.workspace.profiles.size(); ++pi) {
                                if (model_.workspace.profiles[pi].profileId == s.targetId ||
                                    model_.workspace.profiles[pi].name == s.targetId) {
                                    CmdSelectProfile(hwnd, UiAction{ActionKind::SelectProfile, static_cast<int32_t>(pi), 0}, false, false);
                                    break;
                                }
                            }
                        } else if (s.actionKind == "Rule") {
                            for (size_t ri = 0U; ri < model_.effectiveProfile.rules.size(); ++ri) {
                                if (model_.effectiveProfile.rules[ri].id == s.targetId) {
                                    JumpToAndExpandRule(hwnd, static_cast<int32_t>(ri));
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

void App::CmdFieldAction(HWND, UiAction, bool, bool) noexcept {}

// =====================================================================================
//  Settings Modal Handlers
// =====================================================================================

void App::CmdSettingsTab(HWND, UiAction act, bool, bool) noexcept {
    model_.settingsTab = std::clamp(act.primary, 0, 4);
    settingsHwTabOpen_.store(model_.settingsTab == 0, std::memory_order_release);
    if (model_.settingsTab == 1) {
        if (act.secondary >= 0 && act.secondary < 32) {
            model_.keymapSelectedLayer = static_cast<uint8_t>(act.secondary);
        }
        model_.RefreshDevicesAndMonitors(&remapEngine_);
        if (!model_.showSettings) model_.showSettings = true;
    }
}

void App::CmdSetToggleFlag(HWND hwnd, UiAction act, bool, bool) noexcept {
    auto& s = model_.settings;
    switch (act.kind) {
        case ActionKind::SetToggleStartWin:
            s.startWithWindows = !s.startWithWindows;
            (void)mask::settings::SetStartWithWindows(s.startWithWindows, s.startMinimized);
            break;
        case ActionKind::SetToggleStartMin:
            s.startMinimized = !s.startMinimized;
            if (s.startWithWindows) (void)mask::settings::SetStartWithWindows(true, s.startMinimized);
            break;
        case ActionKind::SetToggleMinTray:
            s.minimizeToTray = !s.minimizeToTray;
            if (s.minimizeToTray) AddTrayIcon(hwnd); else RemoveTrayIcon(hwnd);
            break;
        case ActionKind::SetToggleTopmost:
            s.alwaysOnTop = !s.alwaysOnTop;
            ApplyAlwaysOnTop(hwnd);
            break;
        case ActionKind::SetToggleBounds:
            s.rememberWindowBounds = !s.rememberWindowBounds;
            break;
        case ActionKind::SetToggleConfirmDel:
            s.confirmDelete = !s.confirmDelete;
            break;
        case ActionKind::SetToggleLowRes:
            s.lowResourceWhenUnfocused = !s.lowResourceWhenUnfocused;
            UpdateUiTimerCadence(hwnd);
            break;
        case ActionKind::SetToggleTrimMem:
            s.trimMemoryWhenMinimized = !s.trimMemoryWhenMinimized;
            break;
        case ActionKind::SetToggleCompact:
            s.compactSidebar = !s.compactSidebar;
            break;
        case ActionKind::SetToggleSignal:
            s.showSignalView = !s.showSignalView;
            break;
        case ActionKind::SetToggleLiveKeys:
            s.showLiveKeyIndicators = !s.showLiveKeyIndicators;
            break;
        case ActionKind::SetTogglePanic:
            s.panicChordEnabled = !s.panicChordEnabled;
            break;
        case ActionKind::SetToggleSessionLock:
            s.stopOnSessionLock = !s.stopOnSessionLock;
            break;
        case ActionKind::SetToggleSuppressType:
            s.suppressWhileTypingInApp = !s.suppressWhileTypingInApp;
            break;
        case ActionKind::SetToggleSound:
            s.soundFeedback = !s.soundFeedback;
            break;
        case ActionKind::SetToggleReducedMotion:
            s.reducedMotion = !s.reducedMotion;
            animator_.SetReducedMotion(s.reducedMotion);
            radialOverlay_.SetReducedMotion(s.reducedMotion);
            break;
        case ActionKind::SetToggleAutoElevate: {
            const bool next = !s.autoElevateTask;
            if (mask::settings::ConfigureAutoElevateScheduledTask(next)) {
                s.autoElevateTask = next;
                ShowToast(hwnd, next ? L"Auto-Elevate scheduled task enabled." : L"Auto-Elevate scheduled task removed.");
            } else {
                ShowToast(hwnd, L"Administrator privilege required to register Auto-Elevate task.");
            }
            break;
        }
        case ActionKind::SetTogglePromptUntrusted:
            s.promptUntrustedCommands = !s.promptUntrustedCommands;
            break;
        case ActionKind::SetToggleSimulateDefault:
            s.simulateOnlyDefault = !s.simulateOnlyDefault;
            break;
        default:
            break;
    }
    model_.ApplySettings();
    (void)model_.SaveSettingsOnly();
}

void App::CmdSetAnimQuality(HWND, UiAction act, bool, bool) noexcept {
    model_.settings.animationQuality = static_cast<uint8_t>(std::clamp(act.primary, 0, 2));
    animator_.SetReducedMotion(model_.settings.reducedMotion ||
                               model_.settings.animationQuality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off));
    (void)model_.SaveSettingsOnly();
}

void App::CmdSetShaderQuality(HWND, UiAction act, bool, bool) noexcept {
    model_.settings.shaderQuality = static_cast<uint8_t>(std::clamp(act.primary, 0, 2));
    renderer_.SetShaderQuality(model_.settings.shaderQuality);
    (void)model_.SaveSettingsOnly();
}

void App::CmdSetUiScalePct(HWND, UiAction act, bool, bool) noexcept {
    model_.settings.uiScalePct = static_cast<uint8_t>(std::clamp(act.primary, 90, 125));
    renderer_.SetUiScale(static_cast<float>(model_.settings.uiScalePct) / 100.0f);
    (void)model_.SaveSettingsOnly();
}

void App::CmdSetAccent(HWND, UiAction act, bool, bool) noexcept {
    model_.settings.accentPreset = static_cast<uint8_t>(std::clamp(act.primary, 0, 4));
    (void)model_.SaveSettingsOnly();
}

void App::CmdSetPowerMode(HWND, UiAction act, bool, bool) noexcept {
    model_.settings.powerMode = static_cast<uint8_t>(std::clamp(act.primary, 0, 2));
    (void)model_.SaveSettingsOnly();
}

void App::CmdSetPollHz(HWND, UiAction act, bool, bool) noexcept {
    model_.settings.armedPollHz = static_cast<uint32_t>(std::clamp(act.primary, 250, 1000));
    model_.ApplySettings();
    (void)model_.SaveSettingsOnly();
}

void App::CmdSetSpinPolicy(HWND, UiAction act, bool, bool) noexcept {
    model_.settings.spinPolicy = static_cast<uint8_t>(std::clamp(act.primary, 0, 2));
    timingEngine_.SetSpinPolicy(model_.settings.spinPolicy);
    model_.ApplySettings();
    (void)model_.SaveSettingsOnly();
}

void App::CmdSetWatchdogTimeoutMs(HWND, UiAction act, bool, bool) noexcept {
    model_.settings.watchdogTimeoutMs = static_cast<uint32_t>(std::clamp(act.primary, 100, 5000));
    if (watchdog_) {
        watchdog_->SetTimeoutMs(model_.settings.watchdogTimeoutMs);
    }
    (void)model_.SaveSettingsOnly();
}

void App::CmdSetBindHotkey(HWND hwnd, UiAction act, bool, bool) noexcept {
    switch (act.kind) {
        case ActionKind::SetBindPauseVk:
            StartBindingListen(hwnd, -1, -2, 0, L"Press key for Pause/Arm Engine hotkey...");
            return;
        case ActionKind::SetResetPauseVk:
            model_.settings.pauseHotkeyVk = VK_F8;
            break;
        case ActionKind::SetClearPauseVk:
            model_.settings.pauseHotkeyVk = 0U;
            break;
        case ActionKind::SetBindStopAllVk:
            StartBindingListen(hwnd, -1, -2, 1, L"Press key for Stop-All hotkey...");
            return;
        case ActionKind::SetClearStopAllVk:
            model_.settings.stopAllHotkeyVk = 0U;
            break;
        default:
            break;
    }
    model_.ApplySettings();
    (void)model_.SaveSettingsOnly();
}

void App::CmdSetSelectHwProfile(HWND hwnd, UiAction act, bool, bool) noexcept {
    const size_t idx = static_cast<size_t>(std::clamp(act.primary, 0, 3));
    if (act.kind == ActionKind::SetSelectMouseProfile) {
        wcsncpy_s(model_.settings.mouseProfileId, kMouseProfilePresets[idx].id, _TRUNCATE);
    } else if (act.kind == ActionKind::SetSelectKbProfile) {
        wcsncpy_s(model_.settings.keyboardProfileId, kKbProfilePresets[idx].id, _TRUNCATE);
    } else if (act.kind == ActionKind::SetSelectGamepadProfile) {
        wcsncpy_s(model_.settings.gamepadProfileId, kGamepadProfilePresets[idx].id, _TRUNCATE);
    }
    model_.ApplySettings();
    (void)model_.SaveSettingsOnly();
    StartOutputWorker();
    ShowToast(hwnd, L"Updated virtual HID preset — re-provisioning...");
}

void App::CmdSetCycleDeviceNickname(HWND, UiAction act, bool, bool) noexcept {
    if (act.primary < 0 || act.primary >= model_.physicalDeviceCount) return;
    model_.inlineEditTargetIdx = act.primary;
    const auto& pd = model_.physicalDevices[static_cast<size_t>(act.primary)];
    const std::string curNick = model_.workspace.ResolveDeviceDisplayName(pd.deviceIdHex);
    BeginInlineTextEdit(4, 0, mask::rules::Utf8ToWide(curNick));
}

void App::CmdSetRefreshHw(HWND hwnd, UiAction, bool, bool) noexcept {
    remapEngine_.RefreshRawInputDevices();
    remapEngine_.RefreshMonitors();
    model_.RefreshDevicesAndMonitors(&remapEngine_);
    StartOutputWorker();
    ShowToast(hwnd, L"Refreshed physical & virtual HID device inventory.");
}

void App::CmdSetOpenDataFolder(HWND hwnd, UiAction, bool, bool) noexcept {
    wchar_t dir[MAX_PATH]{};
    wcsncpy_s(dir, model_.dataDir, _TRUNCATE);
    (void)ShellExecuteW(hwnd, L"open", dir, nullptr, nullptr, SW_SHOWNORMAL);
}

void App::CmdSetResetAll(HWND hwnd, UiAction, bool, bool) noexcept {
    if (!model_.pendingResetConfirm) {
        model_.pendingResetConfirm = true;
        ShowToast(hwnd, L"Click Reset All again to restore factory defaults.");
        return;
    }
    model_.pendingResetConfirm = false;
    model_.InitializeDefaults();
    model_.ApplySettings();
    SyncAllEnginesFromModel();
    (void)model_.SaveToDisk();
    ShowToast(hwnd, L"Restored clean default Schema v3 workspace & settings.");
}

} // namespace mask::app
