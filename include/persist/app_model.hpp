#pragma once

// Schema v3 Application Model for Mask (`mask::app::AppModel`):
// - Backed by `mask::rules::RuleWorkspace`, effective `RuleProfile` (Global Base + Active Profile),
//   and `mask::runtime::CompiledSnapshotHolder` for zero-allocation hot-path swap.
// - Atomic `workspace.v3.json` persistence + automatic one-way migration from legacy v1/v2 `.bin` banks.
// - Pure UI/model state (search/filter/sort/layer/keymap/popover/inline-edit/drag/inspector/scroll).

#include "core/core_contracts.hpp"
#include "engine/rule_model.hpp"
#include "engine/rule_compiler.hpp"
#include "persist/app_settings.hpp"
#include "app/ui_actions.hpp"
#include "ui/app_view.hpp"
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

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mask::app {

// =====================================================================================
//  Hardware Profile Presets & Save State
// =====================================================================================

struct HardwareProfilePreset {
    const wchar_t* label;
    const wchar_t* id;
};

inline constexpr int kMouseProfileCount = 4;
inline constexpr HardwareProfilePreset kMouseProfiles[kMouseProfileCount] = {
    { L"Logitech G502 HERO",      L"logitech-g502-hero" },
    { L"Razer DeathAdder V3 Pro", L"razer-deathadder-v3-pro" },
    { L"Zowie EC2-CW",            L"zowie-ec2-cw" },
    { L"G Pro X Superlight",      L"logitech-g-pro-x-superlight" },
};

inline constexpr int kKbProfileCount = 4;
inline constexpr HardwareProfilePreset kKbProfiles[kKbProfileCount] = {
    { L"Keychron Q6",             L"keychron-q6" },
    { L"Wooting 60HE",            L"wooting-60he" },
    { L"Huntsman V3 Pro",         L"razer-huntsman-v3-pro" },
    { L"Corsair K70 Pro",         L"corsair-k70-rgb-pro" },
};

inline constexpr int kGamepadProfileCount = 4;
inline constexpr HardwareProfilePreset kGamepadProfiles[kGamepadProfileCount] = {
    { L"Xbox 360 Wired",          L"xbox-360-wired" },
    { L"Xbox Series X|S",         L"xbox-series-xs" },
    { L"DualSense",               L"dualsense" },
    { L"Disabled",                L"none" },
};

enum class OutputState : int {
    Starting = 0,
    Ready,
    NeedsAdmin,
    Unavailable,
    NotResponding
};

enum class SaveState : int {
    Saved = 0,
    Pending,
    Failed
};

// =====================================================================================
//  Legacy `.bin` Storage Self-Test Helpers (Preserved for `--self-test`)
// =====================================================================================

namespace storage {

inline constexpr uint32_t kMagic        = 0x4D41534BU; // 'MASK'
inline constexpr uint32_t kVersionV1    = 1U;
inline constexpr uint32_t kVersionV2    = 2U;
inline constexpr uint32_t kVersion      = 3U;
inline constexpr size_t   kHeaderBytes  = 8U;
inline constexpr size_t   kPayloadBytes = sizeof(mask::core::MacroConfig) * mask::core::kMaxMacroSlots;

[[nodiscard]] bool WriteFileAtomic(const wchar_t* path, const void* data, size_t size) noexcept;
[[nodiscard]] bool ReadProfileFile(
    const wchar_t* path,
    std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>& out,
    uint32_t* outFileVersion = nullptr
) noexcept;
void Sanitize(mask::core::MacroConfig& s, int index) noexcept;
void SanitizeTrigger(mask::core::ColorTriggerConfig& c, int index) noexcept;
[[nodiscard]] bool RunProfileMigrationSelfTest() noexcept;

} // namespace storage

// =====================================================================================
//  Key Naming Helper
// =====================================================================================

struct KeyName {
    wchar_t text[24]{};
};

[[nodiscard]] KeyName NameOf(uint16_t vk) noexcept;

// =====================================================================================
//  AppModel
// =====================================================================================

class AppModel {
public:
    explicit AppModel(
        mask::core::EngineSharedState& sharedState,
        mask::runtime::CompiledSnapshotHolder* snapshotHolder = nullptr
    ) noexcept;
    ~AppModel() noexcept = default;

    AppModel(const AppModel&) = delete;
    AppModel& operator=(const AppModel&) = delete;

    void SetSnapshotHolder(mask::runtime::CompiledSnapshotHolder* holder) noexcept {
        snapshotHolder_ = holder;
    }

    [[nodiscard]] mask::core::EngineSharedState& SharedState() noexcept { return sharedState_; }
    [[nodiscard]] const mask::core::EngineSharedState& SharedState() const noexcept { return sharedState_; }
    [[nodiscard]] mask::runtime::CompiledSnapshotHolder* SnapshotHolder() const noexcept { return snapshotHolder_; }

    // Persistent Settings & Schema v3 Workspace
    mask::settings::AppSettings settings{};
    mask::rules::RuleWorkspace  workspace{};
    mask::rules::RuleProfile    effectiveProfile{};
    bool                        editingGlobalBase{false};
    uint64_t                    nextSnapshotGen{1ULL};

    // Cached Physical Devices, Connected Monitors & Running Desktop Apps
    std::array<mask::input::PhysicalDeviceInfo, mask::input::kMaxPhysicalGameInputDevices> physicalDevices{};
    int                                             physicalDeviceCount{0};
    std::array<mask::remap::MonitorRectInfo, 8>     monitors{};
    int                                             monitorCount{0};
    std::vector<mask::switcher::RunningAppInfo>     runningApps{};

    // Live Event Inspector Local Buffer & UI State
    std::vector<mask::core::InspectorEvent> inspectorHistory{};
    uint64_t                                inspectorCursor{0ULL};
    bool                                    inspectorOpen{false};
    bool                                    inspectorPaused{false};
    bool                                    inspectorMatchedOnly{false};
    std::wstring                            inspectorFilterText{};
    bool                                    inspectorFilterFocused{false};
    int32_t                                 inspectorSelectedRow{-1};
    float                                   inspectorScrollY{0.0f};

    // Filter, Sort, Search, View Mode & Keymap Grid State
    RuleCategoryFilter filterCategory{RuleCategoryFilter::All};
    RuleSortOrder      sortOrder{RuleSortOrder::Priority};
    bool               filterEnabledOnly{false};
    std::string        filterDeviceId{};
    std::wstring       searchQuery{};
    bool               searchFocused{false};
    int32_t            layerFilterIdx{-1};
    RuleViewMode       ruleViewMode{RuleViewMode::Chains};
    uint8_t            keymapSelectedLayer{0U};
    uint16_t           keymapSelectedVk{0U};

    // Settings Modal, Popover & Node Selection State
    bool               showSettings{false};
    int                settingsTab{0};
    PopoverKind        activePopover{PopoverKind::None};
    int32_t            popoverRuleIdx{-1};
    int32_t            popoverNodeIdx{-1};
    D2D1_RECT_F        popoverAnchorRect{};
    int32_t            selectedRuleIdx{0};
    int32_t            selectedNodeIdx{-1};

    // Inline Rule Title / Profile Rename & Inline Number Editing State
    int32_t            inlineEditRuleIdx{-1};
    int32_t            inlineEditTargetKind{0}; // 0=RuleName, 1=ProfileName, 2=ProfileMatchExe, 3=ProfileMatchTitle, 4=DeviceNick, 5=LayerName, 6=CommandText, 7=VarName
    int32_t            inlineEditTargetIdx{0};
    std::wstring       inlineEditBuffer{};
    size_t             inlineEditCaret{0U};

    int32_t            inlineNumberFieldId{0};
    int32_t            inlineNumberRuleIdx{-1};
    int32_t            inlineNumberNodeIdx{-1};
    std::wstring       inlineNumberBuffer{};
    size_t             inlineNumberCaret{0U};
    bool               inlineNumberSelectAll{false};

    // Key/Button Binding Listen State
    int32_t            bindingListenRuleIdx{-1};
    int32_t            bindingListenNodeIdx{-1}; // -1=Trigger, >=0=Action, -2=SettingsHotkey, -3=SecondaryChord/Socd, -4=ConditionKeyHeld
    int32_t            bindingListenSubId{0};
    ULONGLONG          captureStartTick{0};

    // Drag Reordering State
    int32_t            dragRuleIdx{-1};
    int32_t            dragRuleTargetIdx{-1};
    int32_t            dragNodeIdx{-1};
    int32_t            dragNodeTargetIdx{-1};

    // Eyedropper & ROI Preview State
    bool                                        eyedropperActive{false};
    int32_t                                     eyedropperRuleIdx{-1};
    int32_t                                     eyedropperCondIdx{-1};
    bool                                        eyedropperCaptureTemplate{false};
    mask::triggers::ColorTriggerPreviewSnapshot eyedropperPreview{};
    int32_t                                     roiPreviewRuleIdx{-1};
    int32_t                                     roiPreviewCondIdx{-1};

    // Macro Recorder State
    bool               recordingActive{false};
    int32_t            recordingRuleIdx{-1};
    bool               recorderRecordDelays{true};
    bool               recorderRecordMouse{true};

    // Confirmations, Hover, Radial & Scroll State
    bool               pendingDeleteConfirm{false};
    bool               pendingResetConfirm{false};
    int32_t            radialHoverSlice{-1};
    UiAction           hoveredAction{};
    HitRole            hoveredRole{HitRole::Action};
    float              canvasScrollY{0.0f};
    std::vector<float> actionRailScrollX{};

    // Inline Diagnostics Output (Settings Tab 0)
    std::wstring       lastSelfTestOutput{};
    std::wstring       lastBenchOutput{};

    // Undo for Rule Delete
    bool                   hasUndo{false};
    mask::rules::RuleChain undoRule{};
    size_t                 undoRuleIndex{0U};
    bool                   undoWasGlobalBase{false};

    // Toast
    wchar_t            toast[200]{};
    ULONGLONG          toastTick{0};
    UiAction           toastAction{};
    wchar_t            toastActionLabel[24]{};

    // Persistence & Paths
    SaveState          saveState{SaveState::Saved};
    ULONGLONG          lastChangeTick{0};
    wchar_t            dataDir[MAX_PATH]{};
    wchar_t            fallbackDir[MAX_PATH]{};
    wchar_t            workspaceJsonPath[MAX_PATH]{};
    wchar_t            fallbackWorkspaceJsonPath[MAX_PATH]{};

    // Virtual Device Status & Active Hardware Profiles
    OutputState        outputState{OutputState::Starting};
    wchar_t            outputMessage[256]{};
    wchar_t            mouseProfileId[64]{L"logitech-g502-hero"};
    wchar_t            keyboardProfileId[64]{L"keychron-q6"};
    wchar_t            gamepadProfileId[64]{L"xbox-360-wired"};
    int32_t            mouseTransportIdx{-1};
    int32_t            kbTransportIdx{-1};
    int32_t            gamepadTransportIdx{-1};
    bool               driverInstalled{false};
    bool               processElevated{false};
    bool               deliversEveryReport{false};
    bool               releasesOnExit{false};

    // ---- Inventory & Inspector ----------------------------------------------------
    void RefreshDevicesAndMonitors(const mask::remap::RemapEngine* remap = nullptr) noexcept;
    void RefreshRunningApps(HWND ownHwnd = nullptr) noexcept;
    void DrainInspectorEvents() noexcept;
    void ClearInspectorHistory() noexcept;

    // ---- Effective Profile & Editable Rule Access ---------------------------------
    [[nodiscard]] mask::rules::RuleProfile& EditableTargetProfile() noexcept;
    [[nodiscard]] const mask::rules::RuleProfile& EditableTargetProfile() const noexcept;
    [[nodiscard]] mask::rules::RuleChain* MutableRule(int32_t effectiveRuleIdx) noexcept;
    [[nodiscard]] const mask::rules::RuleChain* GetRule(int32_t effectiveRuleIdx) const noexcept;
    void RefreshEffectiveProfile() noexcept;

    // ---- Workspace & Rule Mutations -----------------------------------------------
    void InitializeDefaults() noexcept;
    void EnsureValidSelection() noexcept;
    [[nodiscard]] int32_t ApplyTemplate(mask::rules::TemplateKind kind) noexcept;
    [[nodiscard]] int32_t AddRuleFromTemplate(mask::rules::TemplateKind kind) noexcept;
    [[nodiscard]] int32_t AddRule(mask::rules::RuleChain rule) noexcept;
    bool ReorderRule(int32_t fromEffectiveIdx, int32_t toEffectiveIdx) noexcept;
    [[nodiscard]] int32_t DuplicateRule(int32_t effectiveRuleIdx) noexcept;
    bool DeleteRule(int32_t effectiveRuleIdx) noexcept;
    bool RestoreLastDeletedRule() noexcept;
    bool ToggleRuleEnabled(int32_t effectiveRuleIdx) noexcept;
    bool RenameRule(int32_t effectiveRuleIdx, std::string_view utf8Name) noexcept;
    bool MoveRuleToProfile(int32_t effectiveRuleIdx, size_t targetProfileIdx) noexcept;

    bool SetActiveProfile(size_t profileIdx) noexcept;
    size_t CreateNewProfile(
        std::string_view name,
        std::string_view matchExe = {},
        bool autoSwitch = false
    ) noexcept;
    size_t DuplicateProfile(size_t profileIdx) noexcept;
    bool DeleteProfile(size_t profileIdx) noexcept;

    // ---- Compile & Engine Sync ----------------------------------------------------
    void PublishWatchedKeys() noexcept;
    void MarkDirty() noexcept;
    void SyncAndCompileToEngine() noexcept;
    void ApplySettings() noexcept;

    // ---- Toast --------------------------------------------------------------------
    void SetToast(const wchar_t* message, UiAction action = UiAction{}, const wchar_t* actionLabel = L"") noexcept;
    void ClearToast() noexcept;

    // ---- Persistence, Migration & JSON Import/Export ------------------------------
    void ResolveProfilePaths() noexcept;
    void UpdateWorkspacePaths() noexcept;
    [[nodiscard]] bool SaveSettingsOnly() noexcept;
    bool LoadSettingsFromDisk() noexcept;
    bool SaveToDisk() noexcept;
    /// Returns: 0 = fresh defaults, 1 = loaded workspace.v3.json, 2 = loaded backup, 3 = migrated legacy .bin
    int LoadFromDisk() noexcept;
    [[nodiscard]] bool MigrateLegacyBinsNow() noexcept;

    [[nodiscard]] bool ExportActiveProfileToJson(const wchar_t* path) const noexcept;
    [[nodiscard]] bool ImportProfileFromJson(const wchar_t* path, bool& outHasImportedCommands) noexcept;
    [[nodiscard]] bool ExportWorkspaceToJson(const wchar_t* path) const noexcept;
    [[nodiscard]] bool ImportWorkspaceFromJson(const wchar_t* path, bool& outHasImportedCommands) noexcept;

private:
    mask::core::EngineSharedState&         sharedState_;
    mask::runtime::CompiledSnapshotHolder* snapshotHolder_{nullptr};
};

} // namespace mask::app
