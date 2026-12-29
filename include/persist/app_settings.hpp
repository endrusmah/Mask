#pragma once

// Persistent application settings (v1/v2 -> v3 binary migration), Windows Run-key startup
// registration, optional highest-privilege Task Scheduler wrapper, and synchronization
// of user preferences into mask::core::EngineSharedState.

#include "core/core_contracts.hpp"

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace mask::settings {

inline constexpr uint32_t kSettingsMagic      = 0x4D534554U; // 'MSET'
inline constexpr uint32_t kSettingsVersionV1  = 1U;
inline constexpr uint32_t kSettingsVersionV2  = 2U;
inline constexpr uint32_t kSettingsVersion    = 3U;
inline constexpr uint8_t  kProfileBankCount   = 3U;          // Legacy v1/v2 bank count

inline constexpr wchar_t  kRunRegistrySubKey[]  = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
inline constexpr wchar_t  kRunRegistryValue[]   = L"MaskEngine";
inline constexpr wchar_t  kAutoElevateTaskName[] = L"MaskEngineElevate";

enum class AnimationQuality : uint8_t {
    Full    = 0,
    Reduced = 1,
    Off     = 2
};

enum class ShaderQuality : uint8_t {
    Full    = 0,
    Reduced = 1,
    Static  = 2
};

enum class EnginePowerMode : uint8_t {
    Balanced       = 0,
    MaxPerformance = 1,
    Eco            = 2
};

enum class AccentPreset : uint8_t {
    CosmicCyan   = 0,
    DeepSapphire = 1,
    IceStarlight = 2,
    NebulaViolet = 3,
    AuroraTeal   = 4
};

struct AppSettings {
    uint32_t magic{kSettingsMagic};
    uint32_t version{kSettingsVersion};

    // General
    bool     startWithWindows{false};
    bool     startMinimized{false};
    bool     minimizeToTray{true};
    bool     alwaysOnTop{false};
    bool     rememberWindowBounds{true};
    bool     confirmDelete{false};
    uint32_t autosaveDelayMs{1200};
    int32_t  windowX{-1};
    int32_t  windowY{-1};
    int32_t  windowW{1160};
    int32_t  windowH{760};

    // Appearance & Animations
    uint8_t  animationQuality{static_cast<uint8_t>(AnimationQuality::Full)};
    uint8_t  accentPreset{static_cast<uint8_t>(AccentPreset::CosmicCyan)};
    bool     compactSidebar{false};
    bool     showSignalView{true};
    bool     showLiveKeyIndicators{true};

    // Performance & Background
    bool     lowResourceWhenUnfocused{true};
    bool     trimMemoryWhenMinimized{true};
    uint8_t  powerMode{static_cast<uint8_t>(EnginePowerMode::Balanced)};
    uint32_t armedPollHz{1000};       // 250 / 500 / 1000
    uint8_t  spinPolicy{0};           // 0=Auto, 1=MaxPrecision, 2=Eco

    // Hotkeys & Safety
    uint16_t pauseHotkeyVk{mask::core::kVkDefaultPause};
    uint16_t stopAllHotkeyVk{0};
    bool     panicChordEnabled{true};
    bool     stopOnSessionLock{true};
    bool     suppressWhileTypingInApp{true};
    bool     soundFeedback{false};

    // Hardware & Legacy Bank Pointer
    uint8_t  activeProfileBank{0};    // Legacy bank index (0..2)
    wchar_t  mouseProfileId[64]{L"logitech-g502-hero"};
    wchar_t  keyboardProfileId[64]{L"keychron-q6"};

    // Schema v3 Extensions
    uint8_t  uiScalePct{100};         // 90..125, default 100
    uint8_t  shaderQuality{static_cast<uint8_t>(ShaderQuality::Full)}; // 0=Full, 1=Reduced, 2=Static
    bool     reducedMotion{false};
    bool     autoElevateTask{false};
    bool     promptUntrustedCommands{true};
    bool     simulateOnlyDefault{false};
    uint32_t watchdogTimeoutMs{400};  // 100..5000, default 400
    wchar_t  gamepadProfileId[64]{L"xbox-360"};

    // Added after v3 shipped; a v3 file without them loads with these defaults. Append only.
    uint8_t  registrationMode{0};     // core::RegistrationMode: 0 = every click counts, 1 = frame-safe
    uint8_t  frameSafeHoldMs{20};     // 1..100
    uint8_t  frameSafeGapMs{20};      // 1..100
    uint8_t  windowsInput{0};         // 1 = experimental: send mouse and keyboard through Windows
};

// Size of a v3 file written before registrationMode existed.
inline constexpr size_t kSettingsV3BaseBytes = offsetof(AppSettings, registrationMode) % 4U == 0U
    ? offsetof(AppSettings, registrationMode)
    : offsetof(AppSettings, registrationMode) + 4U - offsetof(AppSettings, registrationMode) % 4U;
static_assert(kSettingsV3BaseBytes < sizeof(AppSettings), "The added fields must change the file size.");

static_assert(std::is_trivially_copyable_v<AppSettings>, "AppSettings must remain trivially copyable.");

/**
 * @brief Clamps and normalizes every field of AppSettings so corrupt or hand-edited files
 *        cannot place the UI or real-time engine into an invalid state.
 */
void SanitizeSettings(AppSettings& s) noexcept;

/**
 * @brief Crash-safe atomic settings save: writes sanitized AppSettings to "<path>.tmp",
 *        flushes to disk, then swaps into "<path>" preserving the previous version as "<path>.bak".
 */
[[nodiscard]] bool SaveSettings(const wchar_t* path, const AppSettings& settings) noexcept;

/**
 * @brief Loads AppSettings (v1, v2, or v3; migrating v1/v2 -> v3) from "<path>", falling back
 *        to "<path>.bak" if the primary file is missing or corrupt. Leaves `out` unmodified on failure.
 */
[[nodiscard]] bool LoadSettings(const wchar_t* path, AppSettings& out) noexcept;

/**
 * @brief Registers or removes MaskEngine in HKCU\Software\Microsoft\Windows\CurrentVersion\Run.
 *        When enabling with `startMinimized == true`, appends `--minimized` to the command line.
 */
[[nodiscard]] bool SetStartWithWindows(bool enable, bool startMinimized = false) noexcept;

/**
 * @brief Returns true if MaskEngine currently has a non-empty Run entry for the current user.
 */
[[nodiscard]] bool QueryStartWithWindows() noexcept;

/**
 * @brief Creates or deletes the highest-privilege Windows Scheduled Task (`MaskEngineElevate`)
 *        via `schtasks.exe` so Mask can optionally start elevated without UAC prompts.
 */
[[nodiscard]] bool ConfigureAutoElevateScheduledTask(bool enable) noexcept;

/**
 * @brief Returns true if the `MaskEngineElevate` Scheduled Task is currently registered.
 */
[[nodiscard]] bool QueryAutoElevateScheduledTask() noexcept;

/**
 * @brief Applies runtime-relevant preferences from AppSettings to EngineSharedState atomically.
 */
void ApplySettingsToSharedState(const AppSettings& s, mask::core::EngineSharedState& shared) noexcept;

/**
 * @brief Verifies v1 -> v3 and v2 -> v3 settings.bin binary migration and v3 clamping using %TEMP%.
 */
[[nodiscard]] bool RunSettingsMigrationSelfTest() noexcept;

} // namespace mask::settings
