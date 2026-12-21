#pragma once

// 5-Tab Cosmic Glass Settings Modal (760 x 540 px) for Mask v3.
// Tabs:
//   0: Engine & HID Hardware (Native C++23 UMDF2 Shared-Memory Transport, presets, self-test/bench)
//   1: Devices & Layers (Physical devices + nicknames, 16+ layers, Per-Layer Mouse Curve, Gamepad<->KBM)
//   2: Safety & Hotkeys (Pause/Stop-All hotkeys, Panic Chord, Watchdog timeout, Protected keys)
//   3: Appearance & Shader (5 Cosmic Palettes, Shader Quality, UI Scale, Reduced Motion, Signal View)
//   4: Profiles, Import & Security (JSON v1-v3 import/export, Backup folder, Untrusted prompt, Legacy .bin)

#include "ui/app_view.hpp"

#include <array>
#include <cstdint>
#include <vector>

namespace mask::app {

struct HardwarePresetDef {
    const wchar_t* id;
    const wchar_t* label;
};

inline constexpr std::array<HardwarePresetDef, 4> kMouseProfilePresets{{
    { L"logitech-g502-hero", L"Logitech G502 HERO" },
    { L"razer-viper-v2",     L"Razer Viper V2 Pro" },
    { L"zowie-ec2",          L"Zowie EC2-C"        },
    { L"generic-8k-mouse",   L"Generic 8K Mouse"   },
}};

inline constexpr std::array<HardwarePresetDef, 4> kKbProfilePresets{{
    { L"keychron-q6",     L"Keychron Q6 (NKRO)" },
    { L"wooting-60he",    L"Wooting 60HE"       },
    { L"corsair-k70",     L"Corsair K70"        },
    { L"generic-boot-kb", L"Generic Boot KB"    },
}};

inline constexpr std::array<HardwarePresetDef, 4> kGamepadProfilePresets{{
    { L"xbox-360",    L"Xbox 360"    },
    { L"xbox-series", L"Xbox Series" },
    { L"dualsense",   L"DualSense"   },
    { L"none",        L"Disabled"    },
}};

/// Renders the dimmed backdrop and centered 760 x 540 px 5-Tab Settings Modal.
void RenderSettingsModal(
    mask::ui::GpuCanvas& canvas,
    const UiFrameState& state,
    mask::ui::UiAnimator& anim,
    std::vector<UiHitRegion>& hits,
    float winW,
    float winH
) noexcept;

} // namespace mask::app
