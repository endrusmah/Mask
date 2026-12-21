#pragma once

// Private to src/persist/profile_json_v3*.cpp (not part of the public include/ API).
// Shared JSON writer primitives, the RFC 8259 JsonReader, enum<->string tables and the
// RuleChain/RuleProfile (de)serializer entry points used by the public v3 JSON API.

#include "persist/profile_json_v3.hpp"
#include "persist/profile_json.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace mask::profile_json_v3::json_internal {

void AppendIndent(std::string& out, int depth);
void AppendJsonString(std::string& out, std::string_view utf8);
void AppendUint(std::string& out, uint64_t v);

class JsonReader {
public:
    explicit JsonReader(std::string_view src) noexcept : src_(src) {
        if (src_.size() >= 3U &&
            static_cast<unsigned char>(src_[0]) == 0xEFU &&
            static_cast<unsigned char>(src_[1]) == 0xBBU &&
            static_cast<unsigned char>(src_[2]) == 0xBFU) {
            pos_ = 3U;
        }
    }

    void SkipWs() noexcept {
        while (pos_ < src_.size()) {
            const char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    [[nodiscard]] bool AtEnd() const noexcept { return pos_ >= src_.size(); }

    [[nodiscard]] char Peek() noexcept {
        SkipWs();
        return (pos_ < src_.size()) ? src_[pos_] : '\0';
    }

    [[nodiscard]] bool Consume(char expected) noexcept {
        SkipWs();
        if (pos_ < src_.size() && src_[pos_] == expected) {
            ++pos_;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool ConsumeNull() noexcept;

    [[nodiscard]] bool ParseBool(bool& out) noexcept;

    [[nodiscard]] bool ParseString(std::string& out);

    [[nodiscard]] bool ParseUint64(uint64_t& out) noexcept;

    [[nodiscard]] bool ParseInt64(int64_t& out) noexcept;

    [[nodiscard]] bool ParseDouble(double& out) noexcept;

    [[nodiscard]] bool ParseFloat(float& out) noexcept;

    [[nodiscard]] bool SkipValue(size_t depth = 0U);

    template <typename Fn>
    [[nodiscard]] bool ParseObject(Fn&& onField) {
        if (!Consume('{')) return false;
        if (Consume('}')) return true;
        std::string key;
        for (;;) {
            if (!ParseString(key) || !Consume(':')) return false;
            if (!onField(std::string_view(key))) return false;
            if (Consume('}')) return true;
            if (!Consume(',')) return false;
        }
    }

    template <typename Fn>
    [[nodiscard]] bool ParseArray(Fn&& onElement) {
        if (!Consume('[')) return false;
        if (Consume(']')) return true;
        size_t idx = 0U;
        for (;;) {
            if (!onElement(idx++)) return false;
            if (Consume(']')) return true;
            if (!Consume(',')) return false;
        }
    }

private:
    [[nodiscard]] bool ParseHex4(uint32_t& out) noexcept;

    [[nodiscard]] bool ParseDigitsExact(uint64_t& out) noexcept;

    [[nodiscard]] bool ValidateAndAdvanceNumber() noexcept;

    std::string_view src_;
    size_t           pos_{0U};
};

using namespace mask::rules;

inline constexpr std::pair<CategoryHint, const char*> kCategoryMap[] = {
    {CategoryHint::Auto, "Auto"}, {CategoryHint::Remap, "Remap"},
    {CategoryHint::Macro, "Macro"}, {CategoryHint::Trigger, "Trigger"},
    {CategoryHint::Sequence, "Sequence"}
};
inline constexpr std::pair<ChainPriority, const char*> kPriorityMap[] = {
    {ChainPriority::Low, "Low"}, {ChainPriority::Normal, "Normal"},
    {ChainPriority::High, "High"}, {ChainPriority::Realtime, "Realtime"}
};
inline constexpr std::pair<ConcurrencyPolicy, const char*> kConcurrencyMap[] = {
    {ConcurrencyPolicy::Ignore, "Ignore"}, {ConcurrencyPolicy::Restart, "Restart"},
    {ConcurrencyPolicy::Queue, "Queue"}, {ConcurrencyPolicy::Cancel, "Cancel"},
    {ConcurrencyPolicy::Parallel, "Parallel"}
};
inline constexpr std::pair<JitterMode, const char*> kJitterModeMap[] = {
    {JitterMode::Exact, "Exact"}, {JitterMode::Uniform, "Uniform"}, {JitterMode::Gaussian, "Gaussian"}
};
inline constexpr std::pair<FeedbackMode, const char*> kFeedbackMap[] = {
    {FeedbackMode::None, "None"}, {FeedbackMode::AudioTick, "AudioTick"}, {FeedbackMode::Toast, "Toast"}
};
inline constexpr std::pair<TriggerType, const char*> kTriggerTypeMap[] = {
    {TriggerType::Key, "Key"}, {TriggerType::MouseButton, "MouseButton"},
    {TriggerType::MouseWheel, "MouseWheel"}, {TriggerType::GamepadButton, "GamepadButton"},
    {TriggerType::GamepadAxis, "GamepadAxis"}, {TriggerType::MonitorWarp, "MonitorWarp"},
    {TriggerType::AlwaysActive, "AlwaysActive"}
};
inline constexpr std::pair<TriggerMode, const char*> kTriggerModeMap[] = {
    {TriggerMode::Hold, "Hold"}, {TriggerMode::Toggle, "Toggle"}, {TriggerMode::Tap, "Tap"},
    {TriggerMode::DoubleTap, "DoubleTap"}, {TriggerMode::TripleTap, "TripleTap"},
    {TriggerMode::TapHold, "TapHold"}, {TriggerMode::TapThenHold, "TapThenHold"},
    {TriggerMode::Chord, "Chord"}, {TriggerMode::Socd, "Socd"}, {TriggerMode::AlwaysActive, "AlwaysActive"}
};
inline constexpr std::pair<SocdMode, const char*> kSocdModeMap[] = {
    {SocdMode::LastInput, "LastInput"}, {SocdMode::FirstInput, "FirstInput"},
    {SocdMode::Neutral, "Neutral"}, {SocdMode::AbsolutePrimary, "AbsolutePrimary"}
};
inline constexpr std::pair<ConditionGroupOp, const char*> kCondGroupOpMap[] = {
    {ConditionGroupOp::And, "And"}, {ConditionGroupOp::Or, "Or"}
};
inline constexpr std::pair<ConditionKind, const char*> kCondKindMap[] = {
    {ConditionKind::ScreenRoi, "ScreenRoi"}, {ConditionKind::AudioPeak, "AudioPeak"},
    {ConditionKind::StateCheck, "StateCheck"}
};
inline constexpr std::pair<ConditionFailPolicy, const char*> kCondFailMap[] = {
    {ConditionFailPolicy::BlockChain, "BlockChain"}, {ConditionFailPolicy::SkipNextNode, "SkipNextNode"}
};
inline constexpr std::pair<ColorSpaceMode, const char*> kColorSpaceMap[] = {
    {ColorSpaceMode::Hsv, "Hsv"}, {ColorSpaceMode::CieLab, "CieLab"}, {ColorSpaceMode::Rgb, "Rgb"}
};
inline constexpr std::pair<RoiMatchMode, const char*> kRoiMatchModeMap[] = {
    {RoiMatchMode::ColorMatch, "ColorMatch"}, {RoiMatchMode::ColorChange, "ColorChange"},
    {RoiMatchMode::TemplateSad, "TemplateSad"}
};
inline constexpr std::pair<mask::core::ColorTriggerMatchRule, const char*> kRoiMatchRuleMap[] = {
    {mask::core::ColorTriggerMatchRule::AnyPixel, "AnyPixel"},
    {mask::core::ColorTriggerMatchRule::ZoneAverage, "ZoneAverage"}
};
inline constexpr std::pair<RoiAnchor, const char*> kRoiAnchorMap[] = {
    {RoiAnchor::Fixed, "Fixed"}, {RoiAnchor::ScreenCenter, "ScreenCenter"},
    {RoiAnchor::CursorRelative, "CursorRelative"}
};
inline constexpr std::pair<AudioBand, const char*> kAudioBandMap[] = {
    {AudioBand::Full, "Full"}, {AudioBand::Low, "Low"}, {AudioBand::Mid, "Mid"}, {AudioBand::High, "High"}
};
inline constexpr std::pair<StateCheckKind, const char*> kStateCheckMap[] = {
    {StateCheckKind::KeyHeld, "KeyHeld"}, {StateCheckKind::LayerIs, "LayerIs"},
    {StateCheckKind::VarCompare, "VarCompare"}, {StateCheckKind::CooldownReady, "CooldownReady"},
    {StateCheckKind::RandomChance, "RandomChance"}
};
inline constexpr std::pair<CompareOp, const char*> kCompareOpMap[] = {
    {CompareOp::Eq, "Eq"}, {CompareOp::Ne, "Ne"}, {CompareOp::Gt, "Gt"},
    {CompareOp::Ge, "Ge"}, {CompareOp::Lt, "Lt"}, {CompareOp::Le, "Le"}
};
inline constexpr std::pair<ActionNodeKind, const char*> kActionKindMap[] = {
    {ActionNodeKind::KeyAction, "KeyAction"}, {ActionNodeKind::RepeatOutput, "RepeatOutput"},
    {ActionNodeKind::PointerDelta, "PointerDelta"}, {ActionNodeKind::Wait, "Wait"},
    {ActionNodeKind::LoopStart, "LoopStart"}, {ActionNodeKind::LoopEnd, "LoopEnd"},
    {ActionNodeKind::IfCheck, "IfCheck"}, {ActionNodeKind::ElseBranch, "ElseBranch"},
    {ActionNodeKind::EndIf, "EndIf"}, {ActionNodeKind::LayerAction, "LayerAction"},
    {ActionNodeKind::SetVar, "SetVar"}, {ActionNodeKind::StartCooldown, "StartCooldown"},
    {ActionNodeKind::GamepadOutput, "GamepadOutput"}, {ActionNodeKind::RadialMenu, "RadialMenu"},
    {ActionNodeKind::WarpToMonitor, "WarpToMonitor"}, {ActionNodeKind::SwitchProfile, "SwitchProfile"},
    {ActionNodeKind::LaunchProgram, "LaunchProgram"}, {ActionNodeKind::RunCommand, "RunCommand"}
};
inline constexpr std::pair<KeyActionMode, const char*> kKeyActionModeMap[] = {
    {KeyActionMode::Tap, "Tap"}, {KeyActionMode::HoldWhileHeld, "HoldWhileHeld"},
    {KeyActionMode::DownOnly, "DownOnly"}, {KeyActionMode::UpOnly, "UpOnly"}
};
inline constexpr std::pair<RepeatTimingMode, const char*> kRepeatTimingMap[] = {
    {RepeatTimingMode::CpsDuty, "CpsDuty"}, {RepeatTimingMode::DownUpMs, "DownUpMs"}
};
inline constexpr std::pair<PointerDeltaMode, const char*> kPointerModeMap[] = {
    {PointerDeltaMode::RelativeBezier, "RelativeBezier"},
    {PointerDeltaMode::AbsoluteMove, "AbsoluteMove"},
    {PointerDeltaMode::Scroll, "Scroll"}
};
inline constexpr std::pair<LayerActionMode, const char*> kLayerModeMap[] = {
    {LayerActionMode::Momentary, "MO"}, {LayerActionMode::Toggle, "TG"},
    {LayerActionMode::OneShot, "OSL"}, {LayerActionMode::Set, "Set"}
};
inline constexpr std::pair<SetVarOp, const char*> kSetVarOpMap[] = {
    {SetVarOp::Set, "Set"}, {SetVarOp::Inc, "Inc"},
    {SetVarOp::Dec, "Dec"}, {SetVarOp::Toggle, "Toggle"}
};
inline constexpr std::pair<GamepadOutputTarget, const char*> kGpTargetMap[] = {
    {GamepadOutputTarget::Button, "Button"}, {GamepadOutputTarget::LeftStickX, "LeftStickX"},
    {GamepadOutputTarget::LeftStickY, "LeftStickY"}, {GamepadOutputTarget::RightStickX, "RightStickX"},
    {GamepadOutputTarget::RightStickY, "RightStickY"}, {GamepadOutputTarget::LeftTrigger, "LeftTrigger"},
    {GamepadOutputTarget::RightTrigger, "RightTrigger"}
};

void SerializeRuleChain(std::string& out, const RuleChain& r, int depth);
void SerializeProfileBody(std::string& out, const RuleProfile& p, int depth);

[[nodiscard]] bool ParseRuleChainObject(
    JsonReader& reader,
    RuleChain& out,
    bool forceUntrustedCommands,
    bool& outHasCommands
);

[[nodiscard]] bool ParseProfileObject(
    JsonReader& reader,
    RuleProfile& out,
    bool forceUntrustedCommands,
    bool checkAppAndVersion,
    bool& outHasCommands
);

[[nodiscard]] bool WriteFileAtomicUtf8(const wchar_t* path, const std::string& bytes) noexcept;

} // namespace mask::profile_json_v3::json_internal
