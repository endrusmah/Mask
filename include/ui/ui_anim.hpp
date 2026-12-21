#pragma once

// Direct2D / D3D11 Animation, Cosmic Palette & Micro-Interaction Engine for Mask.
//
// Design goals:
// - 0% idle CPU/GPU: every SpringValue and SmoothValue snaps to its target within rest epsilon
//   (0.001f) and NeedsTick(windowFocused, windowActive) returns false once transient animations
//   settle whenever unfocused, minimized, in Reduced Motion, or in Reduced/Off AnimationQuality.
// - Frame-rate independent: dt is clamped to <= 0.033s and springs sub-step safely so frame hitches
//   never explode or overshoot erratically.
// - Dynamic-capacity entity spring store: keyed by 64-bit hashed entity keys (unlimited rule cards,
//   chain nodes, keymap buttons, layer chips) with dedicated channels for modals, the 200px Live
//   Event Inspector drawer, floating popovers, radial wheel slices, and Keymap Grid layers.
// - Quality & Reduced-Motion aware:
//   - Full (0): Smooth ~60fps ambient cosmic drift/starlight & cursor spotlight while focused +
//               springs, squeeze, firing pulses, and click ripples. Frozen immediately when unfocused.
//   - Reduced (1) / reducedMotion: 3x snappier functional springs/scrolls/tabs; sleeps immediately
//               at rest; no ambient loop, squeeze, cursor aura, or decorative click ripples.
//   - Off (2): Instant snap; NeedsTick() always false.

#include "persist/app_settings.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace mask::ui {

inline constexpr float kAnimRestEpsilon = 0.001f;
inline constexpr float kAnimMaxDtSec    = 0.033f;

// Canonical Cosmic Nebula Palette Tokens
inline constexpr UINT32 kCosmicVoidRgb    = 0x040712U;
inline constexpr UINT32 kCosmicGlassRgb   = 0x0E111AU;
inline constexpr UINT32 kCosmicCyanRgb    = 0x38BDF8U;
inline constexpr UINT32 kCosmicVioletRgb  = 0xA855F7U;
inline constexpr UINT32 kCosmicMagentaRgb = 0xC026D3U;

// =====================================================================================
//  Cosmic Blue / Black Accent Theme Palettes (0..4 aligned with app_settings.hpp)
//  0 = CosmicCyan [default], 1 = DeepSapphire, 2 = IceStarlight,
//  3 = NebulaViolet, 4 = AuroraTeal
// =====================================================================================

struct AccentPalette {
    UINT32 signal{0x38BDF8U};
    UINT32 signalHi{0x7DD3FCU};
    UINT32 onSignal{0x03111EU};
    UINT32 secondary{0x22D3EEU};
};

[[nodiscard]] constexpr AccentPalette GetAccentPalette(uint8_t preset) noexcept {
    switch (static_cast<mask::settings::AccentPreset>(preset)) {
        case mask::settings::AccentPreset::DeepSapphire:
            return AccentPalette{ 0x3B82F6U, 0x60A5FAU, 0x031024U, 0x38BDF8U };
        case mask::settings::AccentPreset::IceStarlight:
            return AccentPalette{ 0x67E8F9U, 0xE0F7FFU, 0x02131BU, 0x38BDF8U };
        case mask::settings::AccentPreset::NebulaViolet:
            return AccentPalette{ 0xA855F7U, 0xC084FCU, 0x090C24U, 0x38BDF8U };
        case mask::settings::AccentPreset::AuroraTeal:
            return AccentPalette{ 0x2DD4BFU, 0x5EEAD4U, 0x031A17U, 0x38BDF8U };
        case mask::settings::AccentPreset::CosmicCyan:
        default:
            return AccentPalette{ 0x38BDF8U, 0x7DD3FCU, 0x03111EU, 0x22D3EEU };
    }
}

[[nodiscard]] constexpr const wchar_t* GetAccentName(uint8_t preset) noexcept {
    switch (static_cast<mask::settings::AccentPreset>(preset)) {
        case mask::settings::AccentPreset::DeepSapphire: return L"Deep Sapphire";
        case mask::settings::AccentPreset::IceStarlight: return L"Ice Starlight";
        case mask::settings::AccentPreset::NebulaViolet: return L"Nebula Violet";
        case mask::settings::AccentPreset::AuroraTeal:   return L"Aurora Teal";
        case mask::settings::AccentPreset::CosmicCyan:
        default:                                         return L"Cosmic Cyan";
    }
}

[[nodiscard]] inline UINT32 LerpRgb(UINT32 a, UINT32 b, float t) noexcept {
    t = std::clamp(t, 0.0f, 1.0f);
    const float ar = static_cast<float>((a >> 16) & 0xFFU);
    const float ag = static_cast<float>((a >> 8) & 0xFFU);
    const float ab = static_cast<float>(a & 0xFFU);
    const float br = static_cast<float>((b >> 16) & 0xFFU);
    const float bg = static_cast<float>((b >> 8) & 0xFFU);
    const float bb = static_cast<float>(b & 0xFFU);
    const UINT32 r  = static_cast<UINT32>(std::clamp(ar + (br - ar) * t + 0.5f, 0.0f, 255.0f));
    const UINT32 g  = static_cast<UINT32>(std::clamp(ag + (bg - ag) * t + 0.5f, 0.0f, 255.0f));
    const UINT32 bl = static_cast<UINT32>(std::clamp(ab + (bb - ab) * t + 0.5f, 0.0f, 255.0f));
    return (r << 16) | (g << 8) | bl;
}

/// Packs 0xRRGGBB + alpha [0..1] into 0xRRGGBBAA.
[[nodiscard]] inline UINT32 Rgba(UINT32 rgb, float alpha) noexcept {
    const float clamped = std::clamp(alpha, 0.0f, 1.0f);
    const UINT32 a = static_cast<UINT32>(clamped * 255.0f + 0.5f) & 0xFFU;
    return ((rgb & 0xFFFFFFU) << 8) | a;
}

/// Packs 0xRRGGBB + alpha byte [0..255] into 0xRRGGBBAA.
[[nodiscard]] constexpr UINT32 RgbaByte(UINT32 rgb, uint8_t alphaByte) noexcept {
    return ((rgb & 0xFFFFFFU) << 8) | static_cast<UINT32>(alphaByte);
}

/// Unpacks 0xRRGGBBAA into a D2D1_COLOR_F.
[[nodiscard]] inline D2D1_COLOR_F ColorFromRgba(UINT32 rgba, float alphaMul = 1.0f) noexcept {
    const float r = static_cast<float>((rgba >> 24) & 0xFFU) / 255.0f;
    const float g = static_cast<float>((rgba >> 16) & 0xFFU) / 255.0f;
    const float b = static_cast<float>((rgba >> 8) & 0xFFU) / 255.0f;
    const float a = (static_cast<float>(rgba & 0xFFU) / 255.0f) * std::clamp(alphaMul, 0.0f, 1.0f);
    return D2D1::ColorF(r, g, b, a);
}

// =====================================================================================
//  Spring & Exponential Smoothing Primitives
// =====================================================================================

struct SpringValue {
    float value{0.0f};
    float target{0.0f};
    float velocity{0.0f};

    constexpr void Snap(float v) noexcept {
        value = v;
        target = v;
        velocity = 0.0f;
    }

    constexpr void SetTarget(float t) noexcept {
        target = t;
    }

    [[nodiscard]] bool IsAtRest(float eps = kAnimRestEpsilon) const noexcept {
        return std::fabs(value - target) <= eps && std::fabs(velocity) <= eps;
    }

    bool Step(float dt, float stiffness = 360.0f, float damping = 28.0f) noexcept;
};

struct SmoothValue {
    float value{0.0f};
    float target{0.0f};

    constexpr void Snap(float v) noexcept {
        value = v;
        target = v;
    }

    constexpr void SetTarget(float t) noexcept {
        target = t;
    }

    [[nodiscard]] bool IsAtRest(float eps = kAnimRestEpsilon) const noexcept {
        return std::fabs(value - target) <= eps;
    }

    bool Step(float dt, float speed = 14.0f) noexcept;
};

// =====================================================================================
//  Click Ripple & Dynamic Entity Springs
// =====================================================================================

struct ClickRipple {
    float  x{0.0f};
    float  y{0.0f};
    float  progress{0.0f};
    UINT32 rgb{0x38BDF8U};
    bool   active{false};
};

enum class AnimEntityCategory : uint32_t {
    RuleCard    = 1U,
    RuleNode    = 2U,
    KeymapKey   = 3U,
    Modifier    = 4U,
    FilterChip  = 5U,
    LayerChip   = 6U,
    Button      = 7U,
    PopoverItem = 8U,
    LegacySlot  = 9U,
    Custom      = 99U
};

[[nodiscard]] constexpr uint64_t MixEntityHash64(uint64_t x) noexcept {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27U)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31U);
}

[[nodiscard]] constexpr uint64_t HashEntityKey(uint32_t category, uint64_t id, uint32_t sub = 0U) noexcept {
    const uint64_t a = MixEntityHash64((static_cast<uint64_t>(category) << 32U) | static_cast<uint64_t>(sub));
    return MixEntityHash64(a ^ MixEntityHash64(id));
}

[[nodiscard]] constexpr uint64_t HashEntityKey(AnimEntityCategory category, uint64_t id, uint32_t sub = 0U) noexcept {
    return HashEntityKey(static_cast<uint32_t>(category), id, sub);
}

[[nodiscard]] constexpr uint64_t HashEntityStr(uint32_t category, const wchar_t* text, uint32_t sub = 0U) noexcept {
    uint64_t h = 0xCBF29CE484222325ULL;
    if (text != nullptr) {
        for (size_t i = 0; text[i] != L'\0'; ++i) {
            h ^= static_cast<uint64_t>(text[i]);
            h *= 0x100000001B3ULL;
        }
    }
    return HashEntityKey(category, h, sub);
}

[[nodiscard]] constexpr uint64_t HashEntityStr8(uint32_t category, const char* text, uint32_t sub = 0U) noexcept {
    uint64_t h = 0xCBF29CE484222325ULL;
    if (text != nullptr) {
        for (size_t i = 0; text[i] != '\0'; ++i) {
            h ^= static_cast<uint64_t>(static_cast<uint8_t>(text[i]));
            h *= 0x100000001B3ULL;
        }
    }
    return HashEntityKey(category, h, sub);
}

/// Per-entity spring bundle supporting arbitrary numbers of Rule Cards, nodes, keys, and widgets.
struct EntitySprings {
    uint64_t    key{0ULL};
    SpringValue hoverPress{0.0f, 0.0f, 0.0f};     // 0=idle, 0.5=hover, 1.0=pressed
    SpringValue toggle{0.0f, 0.0f, 0.0f};         // 0=off, 1=on
    SpringValue expand{0.0f, 0.0f, 0.0f};         // 0=collapsed, 1=expanded
    SpringValue reorderOffsetY{0.0f, 0.0f, 0.0f}; // vertical offset settling to 0 on card reorder
    SmoothValue glow{0.0f, 0.0f};                 // hover/active glow intensity
    SmoothValue firingPulse{0.0f, 0.0f};          // live execution pulse
    SmoothValue scale{1.0f, 1.0f};                // entrance / delete collapse scale
};

// =====================================================================================
//  UiAnimator
// =====================================================================================

class UiAnimator {
public:
    static constexpr size_t kSectionCount             = 8;
    static constexpr size_t kRippleCount              = 6;
    static constexpr size_t kMaxLayers                = 32;
    static constexpr size_t kMaxRadialSlices          = 12;
    static constexpr float  kInspectorDefaultHeightPx = 200.0f;

    uint8_t quality{static_cast<uint8_t>(mask::settings::AnimationQuality::Full)};

    // App open entrance (0 -> 1 drives fade-in + subtle slide-up)
    SmoothValue appOpen{0.0f, 1.0f};

    // Button / control squeeze feedback
    int         pressedAction{0};
    bool        pointerDown{false};
    SpringValue pressScale{1.0f, 1.0f, 0.0f};
    int         pendingDeleteId{-1};

    // Modal / drawer / popover / radial-wheel / tab / toast animations
    SpringValue                                 newPickerOpen{0.0f, 0.0f, 0.0f};
    SpringValue                                 settingsOpen{0.0f, 0.0f, 0.0f};
    SmoothValue                                 viewTransition{1.0f, 1.0f};
    SpringValue                                 settingsTabX{0.0f, 0.0f, 0.0f};
    SpringValue                                 settingsTabW{80.0f, 80.0f, 0.0f};
    SpringValue                                 inspectorDrawerH{0.0f, 0.0f, 0.0f};
    SmoothValue                                 inspectorDrawerAlpha{0.0f, 0.0f};
    SpringValue                                 popoverScale{0.92f, 0.92f, 0.0f};
    SmoothValue                                 popoverAlpha{0.0f, 0.0f};
    SpringValue                                 radialWheelOpen{0.0f, 0.0f, 0.0f};
    std::array<SmoothValue, kMaxRadialSlices>   radialSliceGlow{};
    std::array<SpringValue, kMaxLayers>         layerHighlights{};
    std::array<SmoothValue, kSectionCount>      sectionExpand{};
    SmoothValue                                 toastSlide{0.0f, 0.0f};

    // Cosmic Interactive Animations
    float                                       ambientPhase{0.0f};
    SpringValue                                 sidebarIndY{0.0f, 0.0f, 0.0f};
    SpringValue                                 sidebarIndH{0.0f, 0.0f, 0.0f};
    SmoothValue                                 listScrollSmooth{0.0f, 0.0f};
    SmoothValue                                 seqScrollSmooth{0.0f, 0.0f};
    SmoothValue                                 cursorX{0.0f, 0.0f};
    SmoothValue                                 cursorY{0.0f, 0.0f};
    SmoothValue                                 cursorInside{0.0f, 0.0f};
    std::array<ClickRipple, kRippleCount>       clickRipples{};

    UiAnimator() noexcept;

    [[nodiscard]] static double NowSeconds() noexcept;

    void SetQuality(uint8_t q) noexcept;
    void SetReducedMotion(bool reduced) noexcept;
    [[nodiscard]] bool ReducedMotion() const noexcept { return reducedMotion_; }
    void SetAmbientEnabled(bool enabled) noexcept;
    [[nodiscard]] bool AmbientEnabled() const noexcept { return ambientEnabled_; }

    void TriggerAppOpen() noexcept;
    [[nodiscard]] float AppOpenOffsetY(float maxSlidePx = 14.0f) const noexcept;
    [[nodiscard]] float AppOpenAlpha() const noexcept;
    [[nodiscard]] float PressAmount() const noexcept;

    void OnPointerDown(int action) noexcept;
    void OnPointerUp() noexcept;
    [[nodiscard]] D2D1_RECT_F ApplySqueeze(const D2D1_RECT_F& r, int action) const noexcept;

    // ---------------------------------------------------------------------------------
    //  Dynamic Entity Springs (unlimited Rule Cards, Nodes, Keymap Keys, Widgets)
    // ---------------------------------------------------------------------------------

    [[nodiscard]] const EntitySprings* FindEntity(uint64_t key) const noexcept;
    EntitySprings& EnsureEntity(uint64_t key, bool initialToggle = false, bool initialExpand = false) noexcept;
    void RemoveEntity(uint64_t key) noexcept;
    void ClearEntities() noexcept;
    [[nodiscard]] size_t EntityCount() const noexcept { return entities_.size(); }

    void SetEntityHoverPress(uint64_t key, float target, bool snap = false) noexcept;
    void SetToggle(uint64_t key, bool on, bool snap = false) noexcept;
    void SetToggleGlow(uint64_t key, float glow, bool snap = false) noexcept;
    void SetFiring(uint64_t key, bool firing, bool snap = false) noexcept;
    void SetEntityExpanded(uint64_t key, bool expanded, bool snap = false) noexcept;
    void SetEntityReorderOffset(uint64_t key, float offsetY, bool snap = false) noexcept;

    void TriggerRowAdd(uint64_t key) noexcept;
    void TriggerRowDelete(int deleteId, uint64_t key) noexcept;
    [[nodiscard]] bool ConsumeFinishedDelete(int& outId) noexcept;

    [[nodiscard]] float GetHoverPress(uint64_t key) const noexcept;
    [[nodiscard]] float GetToggleSlide(uint64_t key, bool fallbackOn = false) const noexcept;
    [[nodiscard]] float GetToggleGlow(uint64_t key, bool fallbackOn = false) const noexcept;
    [[nodiscard]] float GetFiringPulse(uint64_t key, bool fallbackFiring = false) const noexcept;
    [[nodiscard]] float GetExpand(uint64_t key, bool fallbackExpanded = false) const noexcept;
    [[nodiscard]] float GetRowScale(uint64_t key) const noexcept;
    [[nodiscard]] float GetReorderOffsetY(uint64_t key) const noexcept;

    // ---------------------------------------------------------------------------------
    //  Modal / Drawer / Popover / Radial Wheel / Keymap Grid Channels
    // ---------------------------------------------------------------------------------

    void SetNewPickerOpen(bool open, bool snap = false) noexcept;
    void SetSettingsOpen(bool open, bool snap = false) noexcept;
    void TriggerViewTransition() noexcept;
    void SetSettingsTab(float x, float w, bool snap = false) noexcept;
    void SetSidebarIndicator(float y, float h, bool snap = false) noexcept;

    void SetInspectorOpen(bool open, float heightPx = kInspectorDefaultHeightPx, bool snap = false) noexcept;
    [[nodiscard]] float InspectorHeight() const noexcept { return std::max(0.0f, inspectorDrawerH.value); }
    [[nodiscard]] float InspectorAlpha() const noexcept { return std::clamp(inspectorDrawerAlpha.value, 0.0f, 1.0f); }

    void SetPopoverOpen(bool open, uint64_t popoverKey = 0ULL, bool snap = false) noexcept;
    [[nodiscard]] float PopoverScale() const noexcept { return popoverScale.value; }
    [[nodiscard]] float PopoverAlpha() const noexcept { return std::clamp(popoverAlpha.value, 0.0f, 1.0f); }
    [[nodiscard]] uint64_t PopoverKey() const noexcept { return activePopoverKey_; }

    void SetRadialWheelOpen(bool open, bool snap = false) noexcept;
    void SetRadialSelectedSlice(int sliceIndex, int totalSlices = 8, bool snap = false) noexcept;
    [[nodiscard]] float RadialWheelOpen() const noexcept { return std::clamp(radialWheelOpen.value, 0.0f, 1.0f); }

    void SetActiveLayerMask(uint32_t layerMask, bool snap = false) noexcept;
    void SetLayerHighlighted(uint32_t layerIndex, bool active, bool snap = false) noexcept;
    [[nodiscard]] float GetLayerHighlight(uint32_t layerIndex) const noexcept;

    void SetListScrollTarget(float scrollY, bool snap = false) noexcept;
    void SetSeqScrollTarget(float scrollY, bool snap = false) noexcept;
    void ClampScrollTargets(float maxListScroll, float maxSeqScroll) noexcept;

    void SetCursorPosition(float dipX, float dipY, bool inside, bool snap = false) noexcept;
    void TriggerRipple(float dipX, float dipY, UINT32 rgb) noexcept;

    void SetSectionExpanded(size_t index, bool expanded, bool snap = false) noexcept;
    void SetToastVisible(bool visible, bool snap = false) noexcept;

    void SnapAll() noexcept;

    /// Advances active springs, smooth values, click ripples, and (when focused && active &&
    /// ambient enabled && !reducedMotion && Full) the cosmic ambient phase.
    /// Returns true while rendering should continue animating.
    bool Tick(double nowSec, bool windowFocused = true, bool windowActive = true) noexcept;

    /// Returns true ONLY while transient springs/ripples are moving OR when ambient cosmic drift
    /// is active while focused. Returns false once settled or unfocused/minimized (0% idle CPU).
    [[nodiscard]] bool NeedsTick(bool windowFocused = true, bool windowActive = true) const noexcept;
    [[nodiscard]] bool IsAnimating(bool windowFocused = true, bool windowActive = true) const noexcept;
    [[nodiscard]] bool HasTransientMotion() const noexcept;

private:
    [[nodiscard]] bool IsAmbientRunning(bool windowFocused, bool windowActive) const noexcept;
    [[nodiscard]] bool IsReducedOrLowPower() const noexcept;

    std::vector<EntitySprings>           entities_{};
    std::unordered_map<uint64_t, size_t> entityIndex_{};

    double   lastTickSec_{0.0};
    bool     animating_{false};
    bool     reducedMotion_{false};
    bool     ambientEnabled_{true};
    uint64_t activePopoverKey_{0ULL};
    uint64_t pendingDeleteKey_{0ULL};
    bool     hasPendingDeleteKey_{false};
};

} // namespace mask::ui
