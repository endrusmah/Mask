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

namespace mask::profile_json_v3 {

namespace {

inline constexpr size_t   kMaxJsonNestingDepth = 48U;
inline constexpr uint64_t kMaxJsonFileBytes    = 32ULL * 1024ULL * 1024ULL;

// =====================================================================================
//  Low-level JSON Writer Helpers (zero locale dependency)
// =====================================================================================

void AppendIndent(std::string& out, int depth) {
    out.append(static_cast<size_t>(depth * 2), ' ');
}

void AppendJsonString(std::string& out, std::string_view utf8) {
    static constexpr char kHex[] = "0123456789abcdef";
    out.push_back('"');
    for (const unsigned char ch : utf8) {
        switch (ch) {
            case '"':  out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b");  break;
            case '\f': out.append("\\f");  break;
            case '\n': out.append("\\n");  break;
            case '\r': out.append("\\r");  break;
            case '\t': out.append("\\t");  break;
            default:
                if (ch < 0x20U) {
                    out.append("\\u00");
                    out.push_back(kHex[(ch >> 4U) & 0x0FU]);
                    out.push_back(kHex[ch & 0x0FU]);
                } else {
                    out.push_back(static_cast<char>(ch));
                }
                break;
        }
    }
    out.push_back('"');
}

void AppendBool(std::string& out, bool v) {
    out.append(v ? "true" : "false");
}

void AppendUint(std::string& out, uint64_t v) {
    char buf[32]{};
    const auto res = std::to_chars(buf, buf + sizeof(buf), v);
    if (res.ec == std::errc{}) {
        out.append(buf, static_cast<size_t>(res.ptr - buf));
    } else {
        out.push_back('0');
    }
}

void AppendInt(std::string& out, int64_t v) {
    char buf[32]{};
    const auto res = std::to_chars(buf, buf + sizeof(buf), v);
    if (res.ec == std::errc{}) {
        out.append(buf, static_cast<size_t>(res.ptr - buf));
    } else {
        out.push_back('0');
    }
}

void AppendDouble(std::string& out, double v) {
    if (!std::isfinite(v)) {
        out.push_back('0');
        return;
    }
    if (v == 0.0) {
        out.push_back('0');
        return;
    }
    char buf[64]{};
    const auto res = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::general);
    if (res.ec == std::errc{}) {
        out.append(buf, static_cast<size_t>(res.ptr - buf));
    } else {
        out.push_back('0');
    }
}

void AppendHexColor(std::string& out, uint32_t rgb) {
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "\"#%06X\"", static_cast<unsigned>(rgb & 0xFFFFFFU));
    out.append(buf);
}

void AppendHexBytes(std::string& out, const std::vector<uint8_t>& bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    out.push_back('"');
    for (const uint8_t b : bytes) {
        out.push_back(kHex[(b >> 4U) & 0x0FU]);
        out.push_back(kHex[b & 0x0FU]);
    }
    out.push_back('"');
}

// =====================================================================================
//  Zero-Dependency RFC 8259 JSON Reader
// =====================================================================================

[[nodiscard]] int HexVal(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void AppendCodePointUtf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7FU) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFU) {
        out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0xFFFFU) {
        out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else {
        out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
}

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

    [[nodiscard]] bool ConsumeNull() noexcept {
        SkipWs();
        if (src_.substr(pos_, 4U) == "null") {
            pos_ += 4U;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool ParseBool(bool& out) noexcept {
        SkipWs();
        if (src_.substr(pos_, 4U) == "true") {
            pos_ += 4U;
            out = true;
            return true;
        }
        if (src_.substr(pos_, 5U) == "false") {
            pos_ += 5U;
            out = false;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool ParseString(std::string& out) {
        out.clear();
        SkipWs();
        if (pos_ >= src_.size() || src_[pos_] != '"') {
            return false;
        }
        ++pos_;

        while (pos_ < src_.size()) {
            const unsigned char c = static_cast<unsigned char>(src_[pos_++]);
            if (c == '"') {
                return true;
            }
            if (c < 0x20U) {
                return false;
            }
            if (c != '\\') {
                out.push_back(static_cast<char>(c));
                continue;
            }
            if (pos_ >= src_.size()) {
                return false;
            }
            const char esc = src_[pos_++];
            switch (esc) {
                case '"':  out.push_back('"');  break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/');  break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u': {
                    uint32_t u1 = 0U;
                    if (!ParseHex4(u1)) return false;
                    if (u1 >= 0xD800U && u1 <= 0xDBFFU) {
                        if (pos_ + 6U > src_.size() || src_[pos_] != '\\' || src_[pos_ + 1U] != 'u') {
                            return false;
                        }
                        pos_ += 2U;
                        uint32_t u2 = 0U;
                        if (!ParseHex4(u2) || u2 < 0xDC00U || u2 > 0xDFFFU) {
                            return false;
                        }
                        const uint32_t cp = 0x10000U + (((u1 - 0xD800U) << 10U) | (u2 - 0xDC00U));
                        AppendCodePointUtf8(out, cp);
                    } else if (u1 >= 0xDC00U && u1 <= 0xDFFFU) {
                        return false;
                    } else {
                        AppendCodePointUtf8(out, u1);
                    }
                    break;
                }
                default:
                    return false;
            }
        }
        return false;
    }

    [[nodiscard]] bool ParseUint64(uint64_t& out) noexcept {
        SkipWs();
        if (pos_ >= src_.size() || src_[pos_] == '-') return false;
        uint64_t mag = 0ULL;
        if (!ParseDigitsExact(mag)) return false;
        if (pos_ < src_.size() && (src_[pos_] == '.' || src_[pos_] == 'e' || src_[pos_] == 'E')) {
            return false;
        }
        out = mag;
        return true;
    }

    [[nodiscard]] bool ParseInt64(int64_t& out) noexcept {
        SkipWs();
        if (pos_ >= src_.size()) return false;
        bool neg = false;
        if (src_[pos_] == '-') {
            neg = true;
            ++pos_;
        }
        uint64_t mag = 0ULL;
        if (!ParseDigitsExact(mag)) return false;
        if (pos_ < src_.size() && (src_[pos_] == '.' || src_[pos_] == 'e' || src_[pos_] == 'E')) {
            return false;
        }
        if (neg) {
            constexpr uint64_t kMaxAbsMin = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)()) + 1ULL;
            out = (mag >= kMaxAbsMin) ? (std::numeric_limits<int64_t>::min)() : -static_cast<int64_t>(mag);
        } else {
            constexpr uint64_t kMaxPos = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
            out = (mag >= kMaxPos) ? (std::numeric_limits<int64_t>::max)() : static_cast<int64_t>(mag);
        }
        return true;
    }

    [[nodiscard]] bool ParseDouble(double& out) noexcept {
        SkipWs();
        const size_t start = pos_;
        if (!ValidateAndAdvanceNumber()) {
            pos_ = start;
            return false;
        }
        const size_t end = pos_;
        double parsed = 0.0;
        const auto res = std::from_chars(src_.data() + start, src_.data() + end, parsed);
        if (res.ec != std::errc{} || res.ptr != src_.data() + end || !std::isfinite(parsed)) {
            pos_ = start;
            return false;
        }
        out = parsed;
        return true;
    }

    [[nodiscard]] bool ParseFloat(float& out) noexcept {
        double d = 0.0;
        if (!ParseDouble(d)) return false;
        out = static_cast<float>(d);
        return std::isfinite(out);
    }

    [[nodiscard]] bool SkipValue(size_t depth = 0U) {
        if (depth >= kMaxJsonNestingDepth) return false;
        const char ch = Peek();
        if (ch == '\0') return false;
        if (ch == '"') {
            std::string scratch;
            return ParseString(scratch);
        }
        if (ch == 't' || ch == 'f') {
            bool b = false;
            return ParseBool(b);
        }
        if (ch == 'n') {
            return ConsumeNull();
        }
        if (ch == '{') {
            ++pos_;
            if (Consume('}')) return true;
            std::string key;
            for (;;) {
                if (!ParseString(key) || !Consume(':') || !SkipValue(depth + 1U)) return false;
                if (Consume('}')) return true;
                if (!Consume(',')) return false;
            }
        }
        if (ch == '[') {
            ++pos_;
            if (Consume(']')) return true;
            for (;;) {
                if (!SkipValue(depth + 1U)) return false;
                if (Consume(']')) return true;
                if (!Consume(',')) return false;
            }
        }
        return ValidateAndAdvanceNumber();
    }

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
    [[nodiscard]] bool ParseHex4(uint32_t& out) noexcept {
        if (pos_ + 4U > src_.size()) return false;
        uint32_t val = 0U;
        for (size_t i = 0U; i < 4U; ++i) {
            const int d = HexVal(src_[pos_++]);
            if (d < 0) return false;
            val = (val << 4U) | static_cast<uint32_t>(d);
        }
        out = val;
        return true;
    }

    [[nodiscard]] bool ParseDigitsExact(uint64_t& out) noexcept {
        if (pos_ >= src_.size()) return false;
        if (src_[pos_] == '0') {
            ++pos_;
            if (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') return false;
            out = 0ULL;
            return true;
        }
        if (src_[pos_] < '1' || src_[pos_] > '9') return false;
        uint64_t acc = 0ULL;
        while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
            const uint64_t d = static_cast<uint64_t>(src_[pos_] - '0');
            if (acc > ((std::numeric_limits<uint64_t>::max)() - d) / 10ULL) {
                acc = (std::numeric_limits<uint64_t>::max)();
            } else {
                acc = acc * 10ULL + d;
            }
            ++pos_;
        }
        out = acc;
        return true;
    }

    [[nodiscard]] bool ValidateAndAdvanceNumber() noexcept {
        if (pos_ < src_.size() && src_[pos_] == '-') ++pos_;
        if (pos_ >= src_.size()) return false;
        if (src_[pos_] == '0') {
            ++pos_;
            if (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') return false;
        } else if (src_[pos_] >= '1' && src_[pos_] <= '9') {
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        } else {
            return false;
        }
        if (pos_ < src_.size() && src_[pos_] == '.') {
            ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') return false;
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') return false;
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        }
        return true;
    }

    std::string_view src_;
    size_t           pos_{0U};
};

// =====================================================================================
//  Enum <-> String Mapping Tables
// =====================================================================================

template <typename EnumT, size_t N>
struct EnumMapEntry {
    EnumT       val;
    const char* name;
};

[[nodiscard]] bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0U; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

template <typename EnumT, size_t N>
[[nodiscard]] const char* EnumToStr(EnumT val, const std::pair<EnumT, const char*> (&tbl)[N]) noexcept {
    for (const auto& e : tbl) {
        if (e.first == val) return e.second;
    }
    return tbl[0].second;
}

template <typename EnumT, size_t N>
[[nodiscard]] bool ParseEnumField(
    JsonReader& reader,
    EnumT& out,
    const std::pair<EnumT, const char*> (&tbl)[N]
) {
    const char ch = reader.Peek();
    if (ch == '"') {
        std::string s;
        if (!reader.ParseString(s)) return false;
        for (const auto& e : tbl) {
            if (EqualsIgnoreCase(s, e.second)) {
                out = e.first;
                return true;
            }
        }
        out = tbl[0].first;
        return true;
    }
    int64_t idx = 0;
    if (!reader.ParseInt64(idx)) return false;
    for (const auto& e : tbl) {
        if (static_cast<int64_t>(e.first) == idx) {
            out = e.first;
            return true;
        }
    }
    out = tbl[0].first;
    return true;
}

using namespace mask::rules;

constexpr std::pair<CategoryHint, const char*> kCategoryMap[] = {
    {CategoryHint::Auto, "Auto"}, {CategoryHint::Remap, "Remap"},
    {CategoryHint::Macro, "Macro"}, {CategoryHint::Trigger, "Trigger"},
    {CategoryHint::Sequence, "Sequence"}
};
constexpr std::pair<ChainPriority, const char*> kPriorityMap[] = {
    {ChainPriority::Low, "Low"}, {ChainPriority::Normal, "Normal"},
    {ChainPriority::High, "High"}, {ChainPriority::Realtime, "Realtime"}
};
constexpr std::pair<ConcurrencyPolicy, const char*> kConcurrencyMap[] = {
    {ConcurrencyPolicy::Ignore, "Ignore"}, {ConcurrencyPolicy::Restart, "Restart"},
    {ConcurrencyPolicy::Queue, "Queue"}, {ConcurrencyPolicy::Cancel, "Cancel"},
    {ConcurrencyPolicy::Parallel, "Parallel"}
};
constexpr std::pair<JitterMode, const char*> kJitterModeMap[] = {
    {JitterMode::Exact, "Exact"}, {JitterMode::Uniform, "Uniform"}, {JitterMode::Gaussian, "Gaussian"}
};
constexpr std::pair<FeedbackMode, const char*> kFeedbackMap[] = {
    {FeedbackMode::None, "None"}, {FeedbackMode::AudioTick, "AudioTick"}, {FeedbackMode::Toast, "Toast"}
};
constexpr std::pair<TriggerType, const char*> kTriggerTypeMap[] = {
    {TriggerType::Key, "Key"}, {TriggerType::MouseButton, "MouseButton"},
    {TriggerType::MouseWheel, "MouseWheel"}, {TriggerType::GamepadButton, "GamepadButton"},
    {TriggerType::GamepadAxis, "GamepadAxis"}, {TriggerType::MonitorWarp, "MonitorWarp"},
    {TriggerType::AlwaysActive, "AlwaysActive"}
};
constexpr std::pair<TriggerMode, const char*> kTriggerModeMap[] = {
    {TriggerMode::Hold, "Hold"}, {TriggerMode::Toggle, "Toggle"}, {TriggerMode::Tap, "Tap"},
    {TriggerMode::DoubleTap, "DoubleTap"}, {TriggerMode::TripleTap, "TripleTap"},
    {TriggerMode::TapHold, "TapHold"}, {TriggerMode::TapThenHold, "TapThenHold"},
    {TriggerMode::Chord, "Chord"}, {TriggerMode::Socd, "Socd"}, {TriggerMode::AlwaysActive, "AlwaysActive"}
};
constexpr std::pair<SocdMode, const char*> kSocdModeMap[] = {
    {SocdMode::LastInput, "LastInput"}, {SocdMode::FirstInput, "FirstInput"},
    {SocdMode::Neutral, "Neutral"}, {SocdMode::AbsolutePrimary, "AbsolutePrimary"}
};
constexpr std::pair<ConditionGroupOp, const char*> kCondGroupOpMap[] = {
    {ConditionGroupOp::And, "And"}, {ConditionGroupOp::Or, "Or"}
};
constexpr std::pair<ConditionKind, const char*> kCondKindMap[] = {
    {ConditionKind::ScreenRoi, "ScreenRoi"}, {ConditionKind::AudioPeak, "AudioPeak"},
    {ConditionKind::StateCheck, "StateCheck"}
};
constexpr std::pair<ConditionFailPolicy, const char*> kCondFailMap[] = {
    {ConditionFailPolicy::BlockChain, "BlockChain"}, {ConditionFailPolicy::SkipNextNode, "SkipNextNode"}
};
constexpr std::pair<ColorSpaceMode, const char*> kColorSpaceMap[] = {
    {ColorSpaceMode::Hsv, "Hsv"}, {ColorSpaceMode::CieLab, "CieLab"}, {ColorSpaceMode::Rgb, "Rgb"}
};
constexpr std::pair<RoiMatchMode, const char*> kRoiMatchModeMap[] = {
    {RoiMatchMode::ColorMatch, "ColorMatch"}, {RoiMatchMode::ColorChange, "ColorChange"},
    {RoiMatchMode::TemplateSad, "TemplateSad"}
};
constexpr std::pair<mask::core::ColorTriggerMatchRule, const char*> kRoiMatchRuleMap[] = {
    {mask::core::ColorTriggerMatchRule::AnyPixel, "AnyPixel"},
    {mask::core::ColorTriggerMatchRule::ZoneAverage, "ZoneAverage"}
};
constexpr std::pair<RoiAnchor, const char*> kRoiAnchorMap[] = {
    {RoiAnchor::Fixed, "Fixed"}, {RoiAnchor::ScreenCenter, "ScreenCenter"},
    {RoiAnchor::CursorRelative, "CursorRelative"}
};
constexpr std::pair<AudioBand, const char*> kAudioBandMap[] = {
    {AudioBand::Full, "Full"}, {AudioBand::Low, "Low"}, {AudioBand::Mid, "Mid"}, {AudioBand::High, "High"}
};
constexpr std::pair<StateCheckKind, const char*> kStateCheckMap[] = {
    {StateCheckKind::KeyHeld, "KeyHeld"}, {StateCheckKind::LayerIs, "LayerIs"},
    {StateCheckKind::VarCompare, "VarCompare"}, {StateCheckKind::CooldownReady, "CooldownReady"},
    {StateCheckKind::RandomChance, "RandomChance"}
};
constexpr std::pair<CompareOp, const char*> kCompareOpMap[] = {
    {CompareOp::Eq, "Eq"}, {CompareOp::Ne, "Ne"}, {CompareOp::Gt, "Gt"},
    {CompareOp::Ge, "Ge"}, {CompareOp::Lt, "Lt"}, {CompareOp::Le, "Le"}
};
constexpr std::pair<ActionNodeKind, const char*> kActionKindMap[] = {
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
constexpr std::pair<KeyActionMode, const char*> kKeyActionModeMap[] = {
    {KeyActionMode::Tap, "Tap"}, {KeyActionMode::HoldWhileHeld, "HoldWhileHeld"},
    {KeyActionMode::DownOnly, "DownOnly"}, {KeyActionMode::UpOnly, "UpOnly"}
};
constexpr std::pair<RepeatTimingMode, const char*> kRepeatTimingMap[] = {
    {RepeatTimingMode::CpsDuty, "CpsDuty"}, {RepeatTimingMode::DownUpMs, "DownUpMs"}
};
constexpr std::pair<PointerDeltaMode, const char*> kPointerModeMap[] = {
    {PointerDeltaMode::RelativeBezier, "RelativeBezier"},
    {PointerDeltaMode::AbsoluteMove, "AbsoluteMove"},
    {PointerDeltaMode::Scroll, "Scroll"}
};
constexpr std::pair<LayerActionMode, const char*> kLayerModeMap[] = {
    {LayerActionMode::Momentary, "MO"}, {LayerActionMode::Toggle, "TG"},
    {LayerActionMode::OneShot, "OSL"}, {LayerActionMode::Set, "Set"}
};
constexpr std::pair<SetVarOp, const char*> kSetVarOpMap[] = {
    {SetVarOp::Set, "Set"}, {SetVarOp::Inc, "Inc"},
    {SetVarOp::Dec, "Dec"}, {SetVarOp::Toggle, "Toggle"}
};
constexpr std::pair<GamepadOutputTarget, const char*> kGpTargetMap[] = {
    {GamepadOutputTarget::Button, "Button"}, {GamepadOutputTarget::LeftStickX, "LeftStickX"},
    {GamepadOutputTarget::LeftStickY, "LeftStickY"}, {GamepadOutputTarget::RightStickX, "RightStickX"},
    {GamepadOutputTarget::RightStickY, "RightStickY"}, {GamepadOutputTarget::LeftTrigger, "LeftTrigger"},
    {GamepadOutputTarget::RightTrigger, "RightTrigger"}
};

[[nodiscard]] bool ParseColorRgb(JsonReader& reader, uint32_t& outRgb) {
    if (reader.Peek() == '"') {
        std::string s;
        if (!reader.ParseString(s)) return false;
        std::string_view sv(s);
        if (!sv.empty() && sv[0] == '#') sv.remove_prefix(1U);
        else if (sv.size() >= 2U && sv[0] == '0' && (sv[1] == 'x' || sv[1] == 'X')) sv.remove_prefix(2U);
        uint32_t acc = 0U;
        if (sv.empty()) return false;
        for (const char c : sv) {
            const int d = HexVal(c);
            if (d < 0) return false;
            acc = (acc << 4U) | static_cast<uint32_t>(d);
        }
        outRgb = acc & 0xFFFFFFU;
        return true;
    }
    uint64_t u = 0ULL;
    if (!reader.ParseUint64(u)) return false;
    outRgb = static_cast<uint32_t>(u & 0xFFFFFFULL);
    return true;
}

[[nodiscard]] bool ParseHexBytes(std::string_view hex, std::vector<uint8_t>& out) {
    out.clear();
    if (hex.empty()) return true;
    int hi = -1;
    for (const char ch : hex) {
        if (ch == ' ' || ch == '\t' || ch == '-') continue;
        const int v = HexVal(ch);
        if (v < 0) return false;
        if (hi < 0) hi = v;
        else {
            out.push_back(static_cast<uint8_t>((hi << 4) | v));
            hi = -1;
        }
    }
    return hi < 0;
}

// =====================================================================================
//  Serialization Helpers
// =====================================================================================

void SerializeJitter(std::string& out, const JitterConfig& j) {
    out.append("{ \"mode\": ");
    AppendJsonString(out, EnumToStr(j.mode, kJitterModeMap));
    out.append(", \"percent\": ");
    AppendUint(out, j.percent);
    out.append(" }");
}

void SerializeConditionNode(std::string& out, const ConditionNode& c, int depth) {
    AppendIndent(out, depth);
    out.append("{\n");
    AppendIndent(out, depth + 1); out.append("\"kind\": ");   AppendJsonString(out, EnumToStr(c.kind, kCondKindMap)); out.append(",\n");
    AppendIndent(out, depth + 1); out.append("\"invert\": "); AppendBool(out, c.invert); out.append(",\n");
    AppendIndent(out, depth + 1); out.append("\"onFail\": "); AppendJsonString(out, EnumToStr(c.onFail, kCondFailMap)); out.append(",\n");

    if (c.kind == ConditionKind::ScreenRoi) {
        const auto& r = c.screenRoi;
        AppendIndent(out, depth + 1); out.append("\"screenRoi\": {\n");
        AppendIndent(out, depth + 2); out.append("\"colorSpace\": ");        AppendJsonString(out, EnumToStr(r.colorSpace, kColorSpaceMap)); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"matchMode\": ");         AppendJsonString(out, EnumToStr(r.matchMode, kRoiMatchModeMap)); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"matchRule\": ");         AppendJsonString(out, EnumToStr(r.matchRule, kRoiMatchRuleMap)); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"anchor\": ");            AppendJsonString(out, EnumToStr(r.anchor, kRoiAnchorMap)); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"offsetX\": ");           AppendInt(out, r.offsetX); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"offsetY\": ");           AppendInt(out, r.offsetY); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"radiusPx\": ");          AppendUint(out, r.radiusPx); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"monitorIndex\": ");      AppendUint(out, r.monitorIndex); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"targetColor\": [");      AppendDouble(out, r.targetColor[0]); out.append(", "); AppendDouble(out, r.targetColor[1]); out.append(", "); AppendDouble(out, r.targetColor[2]); out.append("],\n");
        AppendIndent(out, depth + 2); out.append("\"tolerance\": [");        AppendDouble(out, r.tolerance[0]); out.append(", "); AppendDouble(out, r.tolerance[1]); out.append(", "); AppendDouble(out, r.tolerance[2]); out.append("],\n");
        AppendIndent(out, depth + 2); out.append("\"persistenceFrames\": "); AppendUint(out, r.persistenceFrames); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"reactionDelayMs\": ");   AppendDouble(out, r.reactionDelayMs); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"reactionJitterMs\": ");  AppendDouble(out, r.reactionJitterMs); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"templateSize\": ");      AppendUint(out, r.templateSize); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"templatePixelsHex\": "); AppendHexBytes(out, r.templatePixels); out.push_back('\n');
        AppendIndent(out, depth + 1); out.append("}\n");
    } else if (c.kind == ConditionKind::AudioPeak) {
        const auto& a = c.audioPeak;
        AppendIndent(out, depth + 1); out.append("\"audioPeak\": {\n");
        AppendIndent(out, depth + 2); out.append("\"band\": ");          AppendJsonString(out, EnumToStr(a.band, kAudioBandMap)); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"thresholdDb\": ");   AppendDouble(out, a.thresholdDb); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"persistenceMs\": "); AppendUint(out, a.persistenceMs); out.push_back('\n');
        AppendIndent(out, depth + 1); out.append("}\n");
    } else {
        const auto& s = c.stateCheck;
        AppendIndent(out, depth + 1); out.append("\"stateCheck\": {\n");
        AppendIndent(out, depth + 2); out.append("\"kind\": ");       AppendJsonString(out, EnumToStr(s.kind, kStateCheckMap)); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"vkCode\": ");     AppendUint(out, s.vkCode); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"codeStr\": ");    AppendJsonString(out, s.codeStr); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"layerId\": ");    AppendUint(out, s.layerId); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"varName\": ");    AppendJsonString(out, s.varName); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"compareOp\": ");  AppendJsonString(out, EnumToStr(s.compareOp, kCompareOpMap)); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"compareVal\": "); AppendDouble(out, s.compareVal); out.push_back('\n');
        AppendIndent(out, depth + 1); out.append("}\n");
    }

    AppendIndent(out, depth);
    out.push_back('}');
}

void SerializeActionNode(std::string& out, const ActionNode& a, int depth) {
    AppendIndent(out, depth);
    out.append("{\n");
    AppendIndent(out, depth + 1);
    out.append("\"kind\": ");
    AppendJsonString(out, EnumToStr(a.kind, kActionKindMap));

    auto writeJitterOpt = [&](const std::optional<JitterConfig>& j) {
        out.append(",\n");
        AppendIndent(out, depth + 1);
        out.append("\"jitterOverride\": ");
        if (j.has_value()) {
            SerializeJitter(out, *j);
        } else {
            out.append("null");
        }
    };

    switch (a.kind) {
        case ActionNodeKind::KeyAction:
            out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"mode\": ");    AppendJsonString(out, EnumToStr(a.keyAction.mode, kKeyActionModeMap)); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"vkCode\": ");  AppendUint(out, a.keyAction.vkCode); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"codeStr\": "); AppendJsonString(out, a.keyAction.codeStr); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"downMs\": ");  AppendDouble(out, a.keyAction.downMs); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"upMs\": ");    AppendDouble(out, a.keyAction.upMs);
            writeJitterOpt(a.keyAction.jitterOverride);
            break;

        case ActionNodeKind::RepeatOutput:
            out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"vkCode\": ");      AppendUint(out, a.repeatOutput.vkCode); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"codeStr\": ");     AppendJsonString(out, a.repeatOutput.codeStr); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"timingMode\": ");  AppendJsonString(out, EnumToStr(a.repeatOutput.timingMode, kRepeatTimingMap)); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"cps\": ");         AppendDouble(out, a.repeatOutput.cps); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"dutyPct\": ");     AppendDouble(out, a.repeatOutput.dutyPct); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"downMs\": ");      AppendDouble(out, a.repeatOutput.downMs); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"upMs\": ");        AppendDouble(out, a.repeatOutput.upMs); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"repeats\": ");     AppendUint(out, a.repeatOutput.repeats); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"mouseDeltaX\": "); AppendInt(out, a.repeatOutput.mouseDeltaX); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"mouseDeltaY\": "); AppendInt(out, a.repeatOutput.mouseDeltaY);
            writeJitterOpt(a.repeatOutput.jitterOverride);
            break;

        case ActionNodeKind::PointerDelta:
            out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"mode\": ");        AppendJsonString(out, EnumToStr(a.pointerDelta.mode, kPointerModeMap)); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"curve\": [");
            for (size_t i = 0U; i < a.pointerDelta.curve.size(); ++i) {
                if (i > 0U) out.append(", ");
                out.push_back('[');
                AppendDouble(out, a.pointerDelta.curve[i].x);
                out.append(", ");
                AppendDouble(out, a.pointerDelta.curve[i].y);
                out.push_back(']');
            }
            out.append("],\n");
            AppendIndent(out, depth + 1); out.append("\"durationMs\": ");  AppendDouble(out, a.pointerDelta.durationMs); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"smoothing\": ");   AppendDouble(out, a.pointerDelta.smoothing); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"variancePx\": ["); AppendDouble(out, a.pointerDelta.variancePx[0]); out.append(", "); AppendDouble(out, a.pointerDelta.variancePx[1]); out.append("],\n");
            AppendIndent(out, depth + 1); out.append("\"absX\": ");        AppendInt(out, a.pointerDelta.absX); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"absY\": ");        AppendInt(out, a.pointerDelta.absY); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"scrollWheel\": "); AppendInt(out, a.pointerDelta.scrollWheel); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"scrollPan\": ");   AppendInt(out, a.pointerDelta.scrollPan);
            break;

        case ActionNodeKind::Wait:
            out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"waitMs\": ");             AppendDouble(out, a.wait.waitMs); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"waitUntilCondition\": "); AppendBool(out, a.wait.waitUntilCondition); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"timeoutMs\": ");          AppendUint(out, a.wait.timeoutMs);
            if (a.wait.waitUntilCondition) {
                out.append(",\n");
                AppendIndent(out, depth + 1); out.append("\"condition\":\n");
                SerializeConditionNode(out, a.wait.condition, depth + 2);
            }
            writeJitterOpt(a.wait.jitterOverride);
            break;

        case ActionNodeKind::LoopStart:
            out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"count\": ");             AppendUint(out, a.loopStart.count); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"whileHeld\": ");         AppendBool(out, a.loopStart.whileHeld); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"hasWhileCondition\": "); AppendBool(out, a.loopStart.hasWhileCondition);
            if (a.loopStart.hasWhileCondition) {
                out.append(",\n");
                AppendIndent(out, depth + 1); out.append("\"whileCondition\":\n");
                SerializeConditionNode(out, a.loopStart.whileCondition, depth + 2);
            }
            break;

        case ActionNodeKind::IfCheck:
            out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"condition\":\n");
            SerializeConditionNode(out, a.ifCheck.condition, depth + 2);
            break;

        case ActionNodeKind::LayerAction:
            out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"mode\": ");        AppendJsonString(out, EnumToStr(a.layerAction.mode, kLayerModeMap)); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"targetLayer\": "); AppendUint(out, a.layerAction.targetLayer);
            break;

        case ActionNodeKind::SetVar:
            out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"name\": ");  AppendJsonString(out, a.setVar.name); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"op\": ");    AppendJsonString(out, EnumToStr(a.setVar.op, kSetVarOpMap)); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"value\": "); AppendDouble(out, a.setVar.value);
            break;

        case ActionNodeKind::StartCooldown:
            out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"name\": ");       AppendJsonString(out, a.startCooldown.name); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"durationMs\": "); AppendUint(out, a.startCooldown.durationMs);
            break;

        case ActionNodeKind::GamepadOutput:
            out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"target\": ");     AppendJsonString(out, EnumToStr(a.gamepadOutput.target, kGpTargetMap)); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"buttonMask\": "); AppendUint(out, a.gamepadOutput.buttonMask); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"controlStr\": "); AppendJsonString(out, a.gamepadOutput.controlStr); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"value\": ");      AppendDouble(out, a.gamepadOutput.value); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"isHold\": ");     AppendBool(out, a.gamepadOutput.isHold); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"durationMs\": "); AppendDouble(out, a.gamepadOutput.durationMs);
            break;

        case ActionNodeKind::RadialMenu:
            out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"slices\": [");
            for (size_t i = 0U; i < a.radialMenu.slices.size(); ++i) {
                const auto& sl = a.radialMenu.slices[i];
                out.append(i == 0U ? "\n" : ",\n");
                AppendIndent(out, depth + 2);
                out.append("{ \"label\": ");      AppendJsonString(out, sl.label);
                out.append(", \"iconHint\": ");   AppendJsonString(out, sl.iconHint);
                out.append(", \"colorRgb\": ");   AppendHexColor(out, sl.colorRgb);
                out.append(", \"actionKind\": "); AppendJsonString(out, sl.actionKind);
                out.append(", \"targetId\": ");   AppendJsonString(out, sl.targetId);
                out.append(" }");
            }
            if (!a.radialMenu.slices.empty()) {
                out.push_back('\n');
                AppendIndent(out, depth + 1);
            }
            out.push_back(']');
            break;

        case ActionNodeKind::WarpToMonitor:
            out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"monitorIdx\": "); AppendInt(out, a.warpToMonitor.monitorIdx);
            break;

        case ActionNodeKind::SwitchProfile:
            out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"profileId\": "); AppendJsonString(out, a.switchProfile.profileId);
            break;

        case ActionNodeKind::LaunchProgram:
        case ActionNodeKind::RunCommand:
            out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"commandText\": ");     AppendJsonString(out, a.command.commandText); out.append(",\n");
            AppendIndent(out, depth + 1); out.append("\"untrustedImport\": "); AppendBool(out, a.command.untrustedImport);
            break;

        case ActionNodeKind::LoopEnd:
        case ActionNodeKind::ElseBranch:
        case ActionNodeKind::EndIf:
        default:
            break;
    }

    out.push_back('\n');
    AppendIndent(out, depth);
    out.push_back('}');
}

void SerializeRuleChain(std::string& out, const RuleChain& r, int depth) {
    AppendIndent(out, depth);
    out.append("{\n");
    AppendIndent(out, depth + 1); out.append("\"id\": ");           AppendJsonString(out, r.id); out.append(",\n");
    AppendIndent(out, depth + 1); out.append("\"name\": ");         AppendJsonString(out, r.name); out.append(",\n");
    AppendIndent(out, depth + 1); out.append("\"enabled\": ");      AppendBool(out, r.enabled); out.append(",\n");
    AppendIndent(out, depth + 1); out.append("\"pinned\": ");       AppendBool(out, r.pinned); out.append(",\n");
    AppendIndent(out, depth + 1); out.append("\"expanded\": ");     AppendBool(out, r.expanded); out.append(",\n");
    AppendIndent(out, depth + 1); out.append("\"wrapRows\": ");     AppendBool(out, r.wrapRows); out.append(",\n");
    AppendIndent(out, depth + 1); out.append("\"popOutEditor\": "); AppendBool(out, r.popOutEditor); out.append(",\n");
    AppendIndent(out, depth + 1); out.append("\"category\": ");     AppendJsonString(out, EnumToStr(r.category, kCategoryMap)); out.append(",\n");

    // Settings
    AppendIndent(out, depth + 1); out.append("\"settings\": {\n");
    AppendIndent(out, depth + 2); out.append("\"priority\": ");             AppendJsonString(out, EnumToStr(r.settings.priority, kPriorityMap)); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"concurrency\": ");          AppendJsonString(out, EnumToStr(r.settings.concurrency, kConcurrencyMap)); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"maxParallelInstances\": "); AppendUint(out, std::clamp<uint8_t>(r.settings.maxParallelInstances, 1U, 8U)); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"cooldownMs\": ");           AppendUint(out, r.settings.cooldownMs); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"suppressTrigger\": ");      AppendBool(out, r.settings.suppressTrigger); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"exclusiveMouseLock\": ");   AppendBool(out, r.settings.exclusiveMouseLock); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"layerGateMask\": ");        AppendUint(out, r.settings.layerGateMask); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"deviceId\": ");             AppendJsonString(out, r.settings.deviceId); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"appOverrideExe\": ");       AppendJsonString(out, r.settings.appOverrideExe); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"speedScale\": ");           AppendDouble(out, r.settings.speedScale); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"releaseToAbort\": ");       AppendBool(out, r.settings.releaseToAbort); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"feedback\": ");             AppendJsonString(out, EnumToStr(r.settings.feedback, kFeedbackMap)); out.push_back('\n');
    AppendIndent(out, depth + 1); out.append("},\n");

    // Trigger
    AppendIndent(out, depth + 1); out.append("\"trigger\": {\n");
    AppendIndent(out, depth + 2); out.append("\"type\": ");            AppendJsonString(out, EnumToStr(r.trigger.type, kTriggerTypeMap)); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"vkCode\": ");          AppendUint(out, r.trigger.vkCode); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"codeStr\": ");         AppendJsonString(out, r.trigger.codeStr); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"secondaryCodes\": [");
    for (size_t i = 0U; i < r.trigger.secondaryCodes.size(); ++i) {
        const auto& sc = r.trigger.secondaryCodes[i];
        if (i > 0U) out.append(", ");
        out.append("{ \"vkCode\": "); AppendUint(out, sc.vkCode);
        out.append(", \"codeStr\": "); AppendJsonString(out, sc.codeStr);
        out.append(" }");
    }
    out.append("],\n");
    AppendIndent(out, depth + 2); out.append("\"mode\": ");            AppendJsonString(out, EnumToStr(r.trigger.mode, kTriggerModeMap)); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"holdThresholdMs\": "); AppendUint(out, r.trigger.holdThresholdMs); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"tappingTermMs\": ");   AppendUint(out, r.trigger.tappingTermMs); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"chordWindowMs\": ");   AppendUint(out, r.trigger.chordWindowMs); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"debounceMs\": ");      AppendUint(out, r.trigger.debounceMs); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"permissiveHold\": ");  AppendBool(out, r.trigger.permissiveHold); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"holdOnOtherKey\": ");  AppendBool(out, r.trigger.holdOnOtherKey); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"socdMode\": ");        AppendJsonString(out, EnumToStr(r.trigger.socdMode, kSocdModeMap)); out.push_back('\n');
    AppendIndent(out, depth + 1); out.append("},\n");

    // Conditions
    AppendIndent(out, depth + 1); out.append("\"conditions\": {\n");
    AppendIndent(out, depth + 2); out.append("\"op\": "); AppendJsonString(out, EnumToStr(r.conditions.op, kCondGroupOpMap)); out.append(",\n");
    AppendIndent(out, depth + 2); out.append("\"nodes\": [");
    const size_t condCnt = std::min(r.conditions.nodes.size(), kMaxConditionNodesPerGroup);
    for (size_t i = 0U; i < condCnt; ++i) {
        out.append(i == 0U ? "\n" : ",\n");
        SerializeConditionNode(out, r.conditions.nodes[i], depth + 3);
    }
    if (condCnt > 0U) {
        out.push_back('\n');
        AppendIndent(out, depth + 2);
    }
    out.append("]\n");
    AppendIndent(out, depth + 1); out.append("},\n");

    // Actions
    AppendIndent(out, depth + 1); out.append("\"actions\": [");
    for (size_t i = 0U; i < r.actions.size(); ++i) {
        out.append(i == 0U ? "\n" : ",\n");
        SerializeActionNode(out, r.actions[i], depth + 2);
    }
    if (!r.actions.empty()) {
        out.push_back('\n');
        AppendIndent(out, depth + 1);
    }
    out.append("]\n");

    AppendIndent(out, depth);
    out.push_back('}');
}

void SerializeProfileBody(std::string& out, const RuleProfile& p, int depth) {
    AppendIndent(out, depth); out.append("\"schemaVersion\": ");   AppendUint(out, kRuleSchemaVersion); out.append(",\n");
    AppendIndent(out, depth); out.append("\"profileId\": ");       AppendJsonString(out, p.profileId); out.append(",\n");
    AppendIndent(out, depth); out.append("\"name\": ");            AppendJsonString(out, p.name); out.append(",\n");
    AppendIndent(out, depth); out.append("\"inherits_global\": "); AppendBool(out, p.inheritsGlobal); out.append(",\n");

    AppendIndent(out, depth); out.append("\"autoSwitch\": {\n");
    AppendIndent(out, depth + 1); out.append("\"enabled\": ");          AppendBool(out, p.autoSwitch.enabled); out.append(",\n");
    AppendIndent(out, depth + 1); out.append("\"matchExe\": ");         AppendJsonString(out, p.autoSwitch.matchExe); out.append(",\n");
    AppendIndent(out, depth + 1); out.append("\"matchWindowTitle\": "); AppendJsonString(out, p.autoSwitch.matchWindowTitle); out.push_back('\n');
    AppendIndent(out, depth); out.append("},\n");

    AppendIndent(out, depth); out.append("\"layers\": [");
    for (size_t i = 0U; i < p.layers.size(); ++i) {
        const auto& l = p.layers[i];
        out.append(i == 0U ? "\n" : ",\n");
        AppendIndent(out, depth + 1); out.append("{\n");
        AppendIndent(out, depth + 2); out.append("\"id\": ");       AppendUint(out, l.id); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"name\": ");     AppendJsonString(out, l.name); out.append(",\n");
        AppendIndent(out, depth + 2); out.append("\"colorRgb\": "); AppendHexColor(out, l.colorRgb); out.append(",\n");

        AppendIndent(out, depth + 2); out.append("\"mouseCurve\": { \"enabled\": "); AppendBool(out, l.mouseCurve.enabled);
        out.append(", \"sensMultiplier\": "); AppendDouble(out, l.mouseCurve.sensMultiplier);
        out.append(", \"accelStrength\": ");  AppendDouble(out, l.mouseCurve.accelStrength);
        out.append(", \"xScale\": ");         AppendDouble(out, l.mouseCurve.xScale);
        out.append(", \"yScale\": ");         AppendDouble(out, l.mouseCurve.yScale);
        out.append(" },\n");

        AppendIndent(out, depth + 2); out.append("\"gamepadProfile\": { \"enabled\": "); AppendBool(out, l.gamepadProfile.enabled);
        out.append(", \"stickToWasd\": ");          AppendBool(out, l.gamepadProfile.stickToWasd);
        out.append(", \"outerSprintThreshold\": "); AppendDouble(out, l.gamepadProfile.outerSprintThreshold);
        out.append(", \"stickToMouse\": ");         AppendBool(out, l.gamepadProfile.stickToMouse);
        out.append(", \"gyroToMouse\": ");          AppendBool(out, l.gamepadProfile.gyroToMouse);
        out.append(", \"innerDeadzone\": ");        AppendDouble(out, l.gamepadProfile.innerDeadzone);
        out.append(", \"outerDeadzone\": ");        AppendDouble(out, l.gamepadProfile.outerDeadzone);
        out.append(", \"responseGamma\": ");        AppendDouble(out, l.gamepadProfile.responseGamma);
        out.append(", \"dualStageTrigger\": ");     AppendBool(out, l.gamepadProfile.dualStageTrigger);
        out.append(", \"kbmToGamepad\": ");         AppendBool(out, l.gamepadProfile.kbmToGamepad);
        out.append(" }\n");

        AppendIndent(out, depth + 1); out.push_back('}');
    }
    if (!p.layers.empty()) {
        out.push_back('\n');
        AppendIndent(out, depth);
    }
    out.append("],\n");

    AppendIndent(out, depth); out.append("\"rules\": [");
    for (size_t i = 0U; i < p.rules.size(); ++i) {
        out.append(i == 0U ? "\n" : ",\n");
        SerializeRuleChain(out, p.rules[i], depth + 1);
    }
    if (!p.rules.empty()) {
        out.push_back('\n');
        AppendIndent(out, depth);
    }
    out.append("]\n");
}

// =====================================================================================
//  Deserialization Helpers
// =====================================================================================

[[nodiscard]] bool ParseJitterObject(JsonReader& reader, JitterConfig& out) {
    out = JitterConfig{};
    return reader.ParseObject([&](std::string_view key) -> bool {
        if (key == "mode") {
            return ParseEnumField(reader, out.mode, kJitterModeMap);
        }
        if (key == "percent") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.percent = static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 50));
            return true;
        }
        return reader.SkipValue(3U);
    });
}

[[nodiscard]] bool ParseOptionalJitter(JsonReader& reader, std::optional<JitterConfig>& out) {
    if (reader.Peek() == 'n') {
        if (!reader.ConsumeNull()) return false;
        out.reset();
        return true;
    }
    JitterConfig j{};
    if (!ParseJitterObject(reader, j)) return false;
    out = j;
    return true;
}

[[nodiscard]] bool ParseConditionNodeObject(JsonReader& reader, ConditionNode& out, size_t depth = 0U) {
    if (depth >= kMaxJsonNestingDepth) return false;
    out = ConditionNode{};
    std::string strBuf;

    const bool ok = reader.ParseObject([&](std::string_view key) -> bool {
        if (key == "kind") return ParseEnumField(reader, out.kind, kCondKindMap);
        if (key == "invert") return reader.ParseBool(out.invert);
        if (key == "onFail") return ParseEnumField(reader, out.onFail, kCondFailMap);
        if (key == "screenRoi") {
            return reader.ParseObject([&](std::string_view sk) -> bool {
                auto& r = out.screenRoi;
                if (sk == "colorSpace") return ParseEnumField(reader, r.colorSpace, kColorSpaceMap);
                if (sk == "matchMode")  return ParseEnumField(reader, r.matchMode, kRoiMatchModeMap);
                if (sk == "matchRule")  return ParseEnumField(reader, r.matchRule, kRoiMatchRuleMap);
                if (sk == "anchor")     return ParseEnumField(reader, r.anchor, kRoiAnchorMap);
                if (sk == "offsetX") {
                    int64_t v = 0;
                    if (!reader.ParseInt64(v)) return false;
                    r.offsetX = static_cast<int32_t>(std::clamp<int64_t>(
                        v, (std::numeric_limits<int32_t>::min)(), (std::numeric_limits<int32_t>::max)()));
                    return true;
                }
                if (sk == "offsetY") {
                    int64_t v = 0;
                    if (!reader.ParseInt64(v)) return false;
                    r.offsetY = static_cast<int32_t>(std::clamp<int64_t>(
                        v, (std::numeric_limits<int32_t>::min)(), (std::numeric_limits<int32_t>::max)()));
                    return true;
                }
                if (sk == "radiusPx") {
                    uint64_t v = 0ULL;
                    if (!reader.ParseUint64(v)) return false;
                    r.radiusPx = static_cast<uint8_t>(std::min<uint64_t>(v, 16ULL));
                    return true;
                }
                if (sk == "monitorIndex") {
                    uint64_t v = 0ULL;
                    if (!reader.ParseUint64(v)) return false;
                    r.monitorIndex = static_cast<uint8_t>(std::min<uint64_t>(v, 7ULL));
                    return true;
                }
                if (sk == "targetColor") {
                    return reader.ParseArray([&](size_t idx) -> bool {
                        if (idx >= 3U) return reader.SkipValue(depth + 2U);
                        return reader.ParseFloat(r.targetColor[idx]);
                    });
                }
                if (sk == "tolerance") {
                    return reader.ParseArray([&](size_t idx) -> bool {
                        if (idx >= 3U) return reader.SkipValue(depth + 2U);
                        return reader.ParseFloat(r.tolerance[idx]);
                    });
                }
                if (sk == "persistenceFrames") {
                    uint64_t v = 0ULL;
                    if (!reader.ParseUint64(v)) return false;
                    r.persistenceFrames = static_cast<uint32_t>(std::min<uint64_t>(
                        v, (std::numeric_limits<uint32_t>::max)()));
                    return true;
                }
                if (sk == "reactionDelayMs") {
                    return reader.ParseDouble(r.reactionDelayMs);
                }
                if (sk == "reactionJitterMs") {
                    return reader.ParseDouble(r.reactionJitterMs);
                }
                if (sk == "templateSize") {
                    uint64_t v = 0ULL;
                    if (!reader.ParseUint64(v)) return false;
                    r.templateSize = (v == 32ULL) ? 32U : 16U;
                    return true;
                }
                if (sk == "templatePixelsHex") {
                    return reader.ParseString(strBuf) && ParseHexBytes(strBuf, r.templatePixels);
                }
                if (sk == "templatePixels") {
                    r.templatePixels.clear();
                    return reader.ParseArray([&](size_t) -> bool {
                        uint64_t b = 0ULL;
                        if (!reader.ParseUint64(b)) return false;
                        r.templatePixels.push_back(static_cast<uint8_t>(std::min<uint64_t>(b, 255ULL)));
                        return true;
                    });
                }
                return reader.SkipValue(depth + 2U);
            });
        }
        if (key == "audioPeak") {
            return reader.ParseObject([&](std::string_view ak) -> bool {
                auto& a = out.audioPeak;
                if (ak == "band")          return ParseEnumField(reader, a.band, kAudioBandMap);
                if (ak == "thresholdDb")   return reader.ParseFloat(a.thresholdDb);
                if (ak == "persistenceMs") {
                    uint64_t v = 0ULL;
                    if (!reader.ParseUint64(v)) return false;
                    a.persistenceMs = static_cast<uint32_t>(std::min<uint64_t>(
                        v, (std::numeric_limits<uint32_t>::max)()));
                    return true;
                }
                return reader.SkipValue(depth + 2U);
            });
        }
        if (key == "stateCheck") {
            return reader.ParseObject([&](std::string_view ck) -> bool {
                auto& s = out.stateCheck;
                if (ck == "kind")       return ParseEnumField(reader, s.kind, kStateCheckMap);
                if (ck == "vkCode") {
                    uint64_t v = 0ULL;
                    if (!reader.ParseUint64(v)) return false;
                    s.vkCode = static_cast<uint16_t>(std::min<uint64_t>(v, 0xFFFFULL));
                    return true;
                }
                if (ck == "codeStr")    return reader.ParseString(s.codeStr);
                if (ck == "layerId") {
                    uint64_t v = 0ULL;
                    if (!reader.ParseUint64(v)) return false;
                    s.layerId = static_cast<uint8_t>(std::min<uint64_t>(v, kMaxLayerId));
                    return true;
                }
                if (ck == "varName")    return reader.ParseString(s.varName);
                if (ck == "compareOp")  return ParseEnumField(reader, s.compareOp, kCompareOpMap);
                if (ck == "compareVal") return reader.ParseDouble(s.compareVal);
                return reader.SkipValue(depth + 2U);
            });
        }
        return reader.SkipValue(depth + 1U);
    });
    if (!ok) return false;
    SanitizeConditionNode(out);
    return true;
}

[[nodiscard]] bool ParseActionNodeObject(
    JsonReader& reader,
    ActionNode& out,
    bool forceUntrustedCommands,
    bool& outHasCommand
) {
    out = ActionNode{};
    outHasCommand = false;
    bool hasKind = false;

    const bool ok = reader.ParseObject([&](std::string_view key) -> bool {
        if (key == "kind") {
            hasKind = true;
            return ParseEnumField(reader, out.kind, kActionKindMap);
        }
        if (key == "mode") {
            if (out.kind == ActionNodeKind::KeyAction) {
                return ParseEnumField(reader, out.keyAction.mode, kKeyActionModeMap);
            }
            if (out.kind == ActionNodeKind::PointerDelta) {
                return ParseEnumField(reader, out.pointerDelta.mode, kPointerModeMap);
            }
            if (out.kind == ActionNodeKind::LayerAction) {
                return ParseEnumField(reader, out.layerAction.mode, kLayerModeMap);
            }
            return reader.SkipValue(3U);
        }
        if (key == "vkCode") {
            uint64_t v = 0ULL;
            if (!reader.ParseUint64(v)) return false;
            const uint16_t vk = static_cast<uint16_t>(std::min<uint64_t>(v, 0xFFFFULL));
            out.keyAction.vkCode = vk;
            out.repeatOutput.vkCode = vk;
            return true;
        }
        if (key == "codeStr") {
            std::string s;
            if (!reader.ParseString(s)) return false;
            out.keyAction.codeStr = s;
            out.repeatOutput.codeStr = std::move(s);
            return true;
        }
        if (key == "downMs") {
            double d = 0.0;
            if (!reader.ParseDouble(d)) return false;
            out.keyAction.downMs = d;
            out.repeatOutput.downMs = d;
            return true;
        }
        if (key == "upMs") {
            double d = 0.0;
            if (!reader.ParseDouble(d)) return false;
            out.keyAction.upMs = d;
            out.repeatOutput.upMs = d;
            return true;
        }
        if (key == "jitterOverride") {
            std::optional<JitterConfig> opt;
            if (!ParseOptionalJitter(reader, opt)) return false;
            out.keyAction.jitterOverride = opt;
            out.repeatOutput.jitterOverride = opt;
            out.wait.jitterOverride = opt;
            return true;
        }
        if (key == "timingMode") {
            return ParseEnumField(reader, out.repeatOutput.timingMode, kRepeatTimingMap);
        }
        if (key == "cps") {
            return reader.ParseDouble(out.repeatOutput.cps);
        }
        if (key == "dutyPct") {
            return reader.ParseDouble(out.repeatOutput.dutyPct);
        }
        if (key == "repeats") {
            uint64_t v = 0ULL;
            if (!reader.ParseUint64(v)) return false;
            out.repeatOutput.repeats = static_cast<uint32_t>(std::min<uint64_t>(
                v, (std::numeric_limits<uint32_t>::max)()));
            return true;
        }
        if (key == "mouseDeltaX") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.repeatOutput.mouseDeltaX = static_cast<int32_t>(std::clamp<int64_t>(v, -5000, 5000));
            return true;
        }
        if (key == "mouseDeltaY") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.repeatOutput.mouseDeltaY = static_cast<int32_t>(std::clamp<int64_t>(v, -5000, 5000));
            return true;
        }
        if (key == "curve") {
            out.pointerDelta.curve.clear();
            return reader.ParseArray([&](size_t) -> bool {
                Point2f pt{};
                const bool ptOk = reader.ParseArray([&](size_t coord) -> bool {
                    if (coord == 0U) return reader.ParseFloat(pt.x);
                    if (coord == 1U) return reader.ParseFloat(pt.y);
                    return reader.SkipValue(4U);
                });
                if (!ptOk) return false;
                out.pointerDelta.curve.push_back(pt);
                return true;
            });
        }
        if (key == "durationMs") {
            double d = 0.0;
            if (!reader.ParseDouble(d)) return false;
            out.pointerDelta.durationMs = d;
            out.gamepadOutput.durationMs = d;
            out.startCooldown.durationMs = static_cast<uint32_t>(std::clamp<double>(
                d, 0.0, static_cast<double>((std::numeric_limits<uint32_t>::max)())));
            return true;
        }
        if (key == "smoothing") return reader.ParseFloat(out.pointerDelta.smoothing);
        if (key == "variancePx") {
            return reader.ParseArray([&](size_t idx) -> bool {
                if (idx >= 2U) return reader.SkipValue(4U);
                return reader.ParseFloat(out.pointerDelta.variancePx[idx]);
            });
        }
        if (key == "absX") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.pointerDelta.absX = static_cast<int32_t>(std::clamp<int64_t>(
                v, (std::numeric_limits<int32_t>::min)(), (std::numeric_limits<int32_t>::max)()));
            return true;
        }
        if (key == "absY") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.pointerDelta.absY = static_cast<int32_t>(std::clamp<int64_t>(
                v, (std::numeric_limits<int32_t>::min)(), (std::numeric_limits<int32_t>::max)()));
            return true;
        }
        if (key == "scrollWheel") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.pointerDelta.scrollWheel = static_cast<int32_t>(std::clamp<int64_t>(
                v, (std::numeric_limits<int32_t>::min)(), (std::numeric_limits<int32_t>::max)()));
            return true;
        }
        if (key == "scrollPan") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.pointerDelta.scrollPan = static_cast<int32_t>(std::clamp<int64_t>(
                v, (std::numeric_limits<int32_t>::min)(), (std::numeric_limits<int32_t>::max)()));
            return true;
        }
        if (key == "waitMs") return reader.ParseDouble(out.wait.waitMs);
        if (key == "waitUntilCondition") return reader.ParseBool(out.wait.waitUntilCondition);
        if (key == "timeoutMs") {
            uint64_t v = 0ULL;
            if (!reader.ParseUint64(v)) return false;
            out.wait.timeoutMs = static_cast<uint32_t>(std::min<uint64_t>(
                v, (std::numeric_limits<uint32_t>::max)()));
            return true;
        }
        if (key == "condition") {
            ConditionNode cn{};
            if (!ParseConditionNodeObject(reader, cn, 2U)) return false;
            out.wait.condition = cn;
            out.ifCheck.condition = std::move(cn);
            return true;
        }
        if (key == "count") {
            uint64_t v = 0ULL;
            if (!reader.ParseUint64(v)) return false;
            out.loopStart.count = static_cast<uint32_t>(std::min<uint64_t>(
                v, (std::numeric_limits<uint32_t>::max)()));
            return true;
        }
        if (key == "whileHeld") return reader.ParseBool(out.loopStart.whileHeld);
        if (key == "hasWhileCondition") return reader.ParseBool(out.loopStart.hasWhileCondition);
        if (key == "whileCondition") {
            return ParseConditionNodeObject(reader, out.loopStart.whileCondition, 2U);
        }
        if (key == "targetLayer") {
            uint64_t v = 0ULL;
            if (!reader.ParseUint64(v)) return false;
            out.layerAction.targetLayer = static_cast<uint8_t>(std::min<uint64_t>(v, kMaxLayerId));
            return true;
        }
        if (key == "name") {
            std::string s;
            if (!reader.ParseString(s)) return false;
            out.setVar.name = s;
            out.startCooldown.name = std::move(s);
            return true;
        }
        if (key == "op") return ParseEnumField(reader, out.setVar.op, kSetVarOpMap);
        if (key == "value") {
            double d = 0.0;
            if (!reader.ParseDouble(d)) return false;
            out.setVar.value = d;
            out.gamepadOutput.value = static_cast<float>(d);
            return true;
        }
        if (key == "target") return ParseEnumField(reader, out.gamepadOutput.target, kGpTargetMap);
        if (key == "buttonMask") {
            uint64_t v = 0ULL;
            if (!reader.ParseUint64(v)) return false;
            out.gamepadOutput.buttonMask = static_cast<uint16_t>(v & 0xFFFFULL);
            return true;
        }
        if (key == "controlStr") return reader.ParseString(out.gamepadOutput.controlStr);
        if (key == "isHold") return reader.ParseBool(out.gamepadOutput.isHold);
        if (key == "slices") {
            out.radialMenu.slices.clear();
            return reader.ParseArray([&](size_t) -> bool {
                RadialSlice sl{};
                const bool sOk = reader.ParseObject([&](std::string_view sk) -> bool {
                    if (sk == "label")      return reader.ParseString(sl.label);
                    if (sk == "iconHint")   return reader.ParseString(sl.iconHint);
                    if (sk == "colorRgb")   return ParseColorRgb(reader, sl.colorRgb);
                    if (sk == "actionKind") return reader.ParseString(sl.actionKind);
                    if (sk == "targetId")   return reader.ParseString(sl.targetId);
                    return reader.SkipValue(4U);
                });
                if (!sOk) return false;
                out.radialMenu.slices.push_back(std::move(sl));
                return true;
            });
        }
        if (key == "monitorIdx") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.warpToMonitor.monitorIdx = static_cast<int32_t>(std::clamp<int64_t>(v, 0, 7));
            return true;
        }
        if (key == "profileId") return reader.ParseString(out.switchProfile.profileId);
        if (key == "commandText") return reader.ParseString(out.command.commandText);
        if (key == "untrustedImport") return reader.ParseBool(out.command.untrustedImport);
        return reader.SkipValue(3U);
    });
    if (!ok || !hasKind) return false;

    if (out.kind == ActionNodeKind::LaunchProgram || out.kind == ActionNodeKind::RunCommand) {
        outHasCommand = true;
        if (forceUntrustedCommands) {
            out.command.untrustedImport = true;
        }
    }
    SanitizeActionNode(out);
    return true;
}

[[nodiscard]] bool ParseRuleChainObject(
    JsonReader& reader,
    RuleChain& out,
    bool forceUntrustedCommands,
    bool& outHasCommands
) {
    out = RuleChain{};
    outHasCommands = false;
    bool sawRuleField = false;

    const bool ok = reader.ParseObject([&](std::string_view key) -> bool {
        if (key == "id")           { sawRuleField = true; return reader.ParseString(out.id); }
        if (key == "name")         { sawRuleField = true; return reader.ParseString(out.name); }
        if (key == "enabled")      { sawRuleField = true; return reader.ParseBool(out.enabled); }
        if (key == "pinned")       { sawRuleField = true; return reader.ParseBool(out.pinned); }
        if (key == "expanded")     { sawRuleField = true; return reader.ParseBool(out.expanded); }
        if (key == "wrapRows")     { sawRuleField = true; return reader.ParseBool(out.wrapRows); }
        if (key == "popOutEditor") { sawRuleField = true; return reader.ParseBool(out.popOutEditor); }
        if (key == "category" || key == "categoryHint") {
            sawRuleField = true;
            return ParseEnumField(reader, out.category, kCategoryMap);
        }
        if (key == "settings") {
            sawRuleField = true;
            return reader.ParseObject([&](std::string_view sk) -> bool {
                auto& s = out.settings;
                if (sk == "priority")             return ParseEnumField(reader, s.priority, kPriorityMap);
                if (sk == "concurrency")          return ParseEnumField(reader, s.concurrency, kConcurrencyMap);
                if (sk == "maxParallelInstances") {
                    uint64_t v = 0ULL;
                    if (!reader.ParseUint64(v)) return false;
                    s.maxParallelInstances = static_cast<uint8_t>(std::clamp<uint64_t>(v, 1ULL, 8ULL));
                    return true;
                }
                if (sk == "cooldownMs") {
                    uint64_t v = 0ULL;
                    if (!reader.ParseUint64(v)) return false;
                    s.cooldownMs = static_cast<uint32_t>(std::min<uint64_t>(v, (std::numeric_limits<uint32_t>::max)()));
                    return true;
                }
                if (sk == "suppressTrigger")    return reader.ParseBool(s.suppressTrigger);
                if (sk == "exclusiveMouseLock") return reader.ParseBool(s.exclusiveMouseLock);
                if (sk == "layerGateMask") {
                    uint64_t v = 0ULL;
                    if (!reader.ParseUint64(v)) return false;
                    s.layerGateMask = static_cast<uint32_t>(v & 0xFFFFFFFFULL);
                    return true;
                }
                if (sk == "deviceId")       return reader.ParseString(s.deviceId);
                if (sk == "appOverrideExe") return reader.ParseString(s.appOverrideExe);
                if (sk == "speedScale")     return reader.ParseFloat(s.speedScale);
                if (sk == "jitter") {
                    if (reader.Peek() == 'n') {
                        if (!reader.ConsumeNull()) return false;
                    } else {
                        JitterConfig ignored{};
                        if (!ParseJitterObject(reader, ignored)) return false;
                    }
                    s.jitter = JitterConfig{JitterMode::Exact, 0U};
                    return true;
                }
                if (sk == "releaseToAbort") return reader.ParseBool(s.releaseToAbort);
                if (sk == "feedback")       return ParseEnumField(reader, s.feedback, kFeedbackMap);
                return reader.SkipValue(3U);
            });
        }
        if (key == "trigger") {
            sawRuleField = true;
            return reader.ParseObject([&](std::string_view tk) -> bool {
                auto& tr = out.trigger;
                if (tk == "type") return ParseEnumField(reader, tr.type, kTriggerTypeMap);
                if (tk == "vkCode") {
                    uint64_t v = 0ULL;
                    if (!reader.ParseUint64(v)) return false;
                    tr.vkCode = static_cast<uint16_t>(std::min<uint64_t>(v, 0xFFFFULL));
                    return true;
                }
                if (tk == "codeStr") return reader.ParseString(tr.codeStr);
                if (tk == "secondaryCodes") {
                    tr.secondaryCodes.clear();
                    return reader.ParseArray([&](size_t) -> bool {
                        SecondaryCode sc{};
                        const bool scOk = reader.ParseObject([&](std::string_view ck) -> bool {
                            if (ck == "vkCode") {
                                uint64_t v = 0ULL;
                                if (!reader.ParseUint64(v)) return false;
                                sc.vkCode = static_cast<uint16_t>(std::min<uint64_t>(v, 0xFFFFULL));
                                return true;
                            }
                            if (ck == "codeStr") return reader.ParseString(sc.codeStr);
                            return reader.SkipValue(4U);
                        });
                        if (!scOk) return false;
                        tr.secondaryCodes.push_back(std::move(sc));
                        return true;
                    });
                }
                if (tk == "mode") return ParseEnumField(reader, tr.mode, kTriggerModeMap);
                if (tk == "holdThresholdMs") {
                    uint64_t v = 0ULL;
                    if (!reader.ParseUint64(v)) return false;
                    tr.holdThresholdMs = static_cast<uint32_t>(std::min<uint64_t>(v, (std::numeric_limits<uint32_t>::max)()));
                    return true;
                }
                if (tk == "tappingTermMs") {
                    uint64_t v = 0ULL;
                    if (!reader.ParseUint64(v)) return false;
                    tr.tappingTermMs = static_cast<uint32_t>(std::min<uint64_t>(v, (std::numeric_limits<uint32_t>::max)()));
                    return true;
                }
                if (tk == "chordWindowMs") {
                    uint64_t v = 0ULL;
                    if (!reader.ParseUint64(v)) return false;
                    tr.chordWindowMs = static_cast<uint32_t>(std::min<uint64_t>(v, (std::numeric_limits<uint32_t>::max)()));
                    return true;
                }
                if (tk == "debounceMs") {
                    uint64_t v = 0ULL;
                    if (!reader.ParseUint64(v)) return false;
                    tr.debounceMs = static_cast<uint32_t>(std::min<uint64_t>(v, (std::numeric_limits<uint32_t>::max)()));
                    return true;
                }
                if (tk == "permissiveHold") return reader.ParseBool(tr.permissiveHold);
                if (tk == "holdOnOtherKey") return reader.ParseBool(tr.holdOnOtherKey);
                if (tk == "socdMode")       return ParseEnumField(reader, tr.socdMode, kSocdModeMap);
                return reader.SkipValue(3U);
            });
        }
        if (key == "conditions") {
            sawRuleField = true;
            return reader.ParseObject([&](std::string_view ck) -> bool {
                if (ck == "op") return ParseEnumField(reader, out.conditions.op, kCondGroupOpMap);
                if (ck == "nodes") {
                    out.conditions.nodes.clear();
                    return reader.ParseArray([&](size_t idx) -> bool {
                        if (idx >= kMaxConditionNodesPerGroup) return reader.SkipValue(3U);
                        ConditionNode cn{};
                        if (!ParseConditionNodeObject(reader, cn, 2U)) return false;
                        out.conditions.nodes.push_back(std::move(cn));
                        return true;
                    });
                }
                return reader.SkipValue(3U);
            });
        }
        if (key == "actions") {
            sawRuleField = true;
            out.actions.clear();
            return reader.ParseArray([&](size_t) -> bool {
                ActionNode an{};
                bool hasCmd = false;
                if (!ParseActionNodeObject(reader, an, forceUntrustedCommands, hasCmd)) return false;
                if (hasCmd) outHasCommands = true;
                out.actions.push_back(std::move(an));
                return true;
            });
        }
        return reader.SkipValue(2U);
    });
    if (!ok || !sawRuleField) return false;
    SanitizeRuleChain(out);
    return true;
}

[[nodiscard]] bool ParseLayerObject(JsonReader& reader, LayerDef& out) {
    out = LayerDef{};
    return reader.ParseObject([&](std::string_view key) -> bool {
        if (key == "id") {
            uint64_t v = 0ULL;
            if (!reader.ParseUint64(v)) return false;
            out.id = static_cast<uint8_t>(std::min<uint64_t>(v, kMaxLayerId));
            return true;
        }
        if (key == "name") return reader.ParseString(out.name);
        if (key == "colorRgb") return ParseColorRgb(reader, out.colorRgb);
        if (key == "mouseCurve") {
            return reader.ParseObject([&](std::string_view mk) -> bool {
                auto& mc = out.mouseCurve;
                if (mk == "enabled")        return reader.ParseBool(mc.enabled);
                if (mk == "sensMultiplier") return reader.ParseFloat(mc.sensMultiplier);
                if (mk == "accelStrength")  return reader.ParseFloat(mc.accelStrength);
                if (mk == "xScale")         return reader.ParseFloat(mc.xScale);
                if (mk == "yScale")         return reader.ParseFloat(mc.yScale);
                return reader.SkipValue(3U);
            });
        }
        if (key == "gamepadProfile") {
            return reader.ParseObject([&](std::string_view gk) -> bool {
                auto& gp = out.gamepadProfile;
                if (gk == "enabled")              return reader.ParseBool(gp.enabled);
                if (gk == "stickToWasd")          return reader.ParseBool(gp.stickToWasd);
                if (gk == "outerSprintThreshold") return reader.ParseFloat(gp.outerSprintThreshold);
                if (gk == "stickToMouse")         return reader.ParseBool(gp.stickToMouse);
                if (gk == "gyroToMouse")          return reader.ParseBool(gp.gyroToMouse);
                if (gk == "innerDeadzone")        return reader.ParseFloat(gp.innerDeadzone);
                if (gk == "outerDeadzone")        return reader.ParseFloat(gp.outerDeadzone);
                if (gk == "responseGamma")        return reader.ParseFloat(gp.responseGamma);
                if (gk == "dualStageTrigger")     return reader.ParseBool(gp.dualStageTrigger);
                if (gk == "kbmToGamepad")         return reader.ParseBool(gp.kbmToGamepad);
                return reader.SkipValue(3U);
            });
        }
        return reader.SkipValue(2U);
    });
}

[[nodiscard]] bool ParseProfileObject(
    JsonReader& reader,
    RuleProfile& out,
    bool forceUntrustedCommands,
    bool checkAppAndVersion,
    bool& outHasCommands
) {
    out = RuleProfile{};
    out.layers.clear();
    out.rules.clear();
    outHasCommands = false;
    bool sawKnownKey = false;
    bool appValid = true;
    bool verValid = true;
    std::string strBuf;

    const bool ok = reader.ParseObject([&](std::string_view key) -> bool {
        if (key == "schemaVersion") {
            sawKnownKey = true;
            uint64_t v = 0ULL;
            if (!reader.ParseUint64(v)) return false;
            verValid = (v == kRuleSchemaVersion);
            return verValid;
        }
        if (key == "app") {
            sawKnownKey = true;
            if (!reader.ParseString(strBuf)) return false;
            appValid = (strBuf == "Mask");
            return appValid;
        }
        if (key == "kind") {
            if (!reader.ParseString(strBuf)) return false;
            return (strBuf == "profile");
        }
        if (key == "profileId" || key == "profile_id") {
            sawKnownKey = true;
            return reader.ParseString(out.profileId);
        }
        if (key == "name") {
            sawKnownKey = true;
            return reader.ParseString(out.name);
        }
        if (key == "inherits_global" || key == "inheritsGlobal") {
            sawKnownKey = true;
            return reader.ParseBool(out.inheritsGlobal);
        }
        if (key == "autoSwitch") {
            sawKnownKey = true;
            return reader.ParseObject([&](std::string_view ak) -> bool {
                if (ak == "enabled")          return reader.ParseBool(out.autoSwitch.enabled);
                if (ak == "matchExe")         return reader.ParseString(out.autoSwitch.matchExe);
                if (ak == "matchWindowTitle") return reader.ParseString(out.autoSwitch.matchWindowTitle);
                return reader.SkipValue(3U);
            });
        }
        if (key == "layers") {
            sawKnownKey = true;
            out.layers.clear();
            return reader.ParseArray([&](size_t) -> bool {
                LayerDef ld{};
                if (!ParseLayerObject(reader, ld)) return false;
                out.layers.push_back(std::move(ld));
                return true;
            });
        }
        if (key == "rules") {
            sawKnownKey = true;
            out.rules.clear();
            return reader.ParseArray([&](size_t) -> bool {
                RuleChain rc{};
                bool ruleCmd = false;
                if (!ParseRuleChainObject(reader, rc, forceUntrustedCommands, ruleCmd)) return false;
                if (ruleCmd) outHasCommands = true;
                out.rules.push_back(std::move(rc));
                return true;
            });
        }
        return reader.SkipValue(2U);
    });
    if (!ok || !sawKnownKey) return false;
    if (checkAppAndVersion && (!appValid || !verValid)) return false;
    SanitizeRuleProfile(out);
    return true;
}

// =====================================================================================
//  Atomic File I/O (.tmp -> ReplaceFileW -> .bak preserved!)
// =====================================================================================

[[nodiscard]] bool WriteFileAtomicUtf8(const wchar_t* path, const std::string& bytes) noexcept {
    if (path == nullptr || path[0] == L'\0') return false;
    try {
        const std::wstring targetPath(path);
        const std::wstring tmpPath = targetPath + L".tmp";
        const std::wstring bakPath = targetPath + L".bak";

        const size_t slashPos = targetPath.find_last_of(L"\\/");
        if (slashPos != std::wstring::npos && slashPos > 0U) {
            CreateDirectoryW(targetPath.substr(0U, slashPos).c_str(), nullptr);
        }

        const HANDLE h = CreateFileW(
            tmpPath.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;

        size_t totalWritten = 0U;
        bool writeOk = true;
        while (totalWritten < bytes.size()) {
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - totalWritten, 1U << 20U));
            DWORD written = 0U;
            if (WriteFile(h, bytes.data() + totalWritten, chunk, &written, nullptr) == FALSE || written == 0U) {
                writeOk = false;
                break;
            }
            totalWritten += written;
        }
        if (writeOk) {
            writeOk = (FlushFileBuffers(h) != FALSE);
        }
        CloseHandle(h);
        if (!writeOk) {
            DeleteFileW(tmpPath.c_str());
            return false;
        }

        if (GetFileAttributesW(targetPath.c_str()) != INVALID_FILE_ATTRIBUTES &&
            ReplaceFileW(targetPath.c_str(), tmpPath.c_str(), bakPath.c_str(),
                         REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr) != FALSE) {
            return true; // Preserves .bak intentionally!
        }
        if (MoveFileExW(tmpPath.c_str(), targetPath.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE) {
            return true;
        }

        DeleteFileW(tmpPath.c_str());
        return false;
    } catch (...) {
        return false;
    }
}

[[nodiscard]] bool ReadFileUtf8(const wchar_t* path, std::string& outBytes) noexcept {
    if (path == nullptr || path[0] == L'\0') return false;
    try {
        outBytes.clear();
        const HANDLE h = CreateFileW(
            path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;

        LARGE_INTEGER sizeLi{};
        if (GetFileSizeEx(h, &sizeLi) == FALSE ||
            sizeLi.QuadPart <= 0 ||
            static_cast<uint64_t>(sizeLi.QuadPart) > kMaxJsonFileBytes) {
            CloseHandle(h);
            return false;
        }

        const size_t totalSize = static_cast<size_t>(sizeLi.QuadPart);
        outBytes.resize(totalSize);
        size_t totalRead = 0U;
        bool ok = true;
        while (totalRead < totalSize) {
            const DWORD want = static_cast<DWORD>(std::min<size_t>(totalSize - totalRead, 1U << 20U));
            DWORD got = 0U;
            if (ReadFile(h, outBytes.data() + totalRead, want, &got, nullptr) == FALSE || got == 0U) {
                ok = false;
                break;
            }
            totalRead += got;
        }
        CloseHandle(h);
        if (!ok) {
            outBytes.clear();
            return false;
        }
        return true;
    } catch (...) {
        outBytes.clear();
        return false;
    }
}

// =====================================================================================
//  Upgrade helper for imported legacy v1/v2 JSON profiles -> RuleProfile v3
// =====================================================================================

[[nodiscard]] bool UpgradeLegacyJsonProfileToV3(
    const std::string& utf8Json,
    RuleProfile& outProfile,
    bool& outHasImportedCommands
) {
    auto macros  = std::make_unique<std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>>();
    auto seqs    = std::make_unique<std::array<mask::core::ComplexSequenceConfig, mask::core::kMaxComplexSequences>>();
    auto trigs   = std::make_unique<std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers>>();
    auto remaps  = std::make_unique<std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules>>();
    if (!macros || !seqs || !trigs || !remaps) return false;

    bool hasCmd = false;
    if (!mask::profile_json::DeserializeProfileBankFromJson(
            utf8Json, *macros, *seqs, *trigs, *remaps, hasCmd)) {
        return false;
    }

    // Write legacy arrays to a temporary directory via binary migration or convert directly
    // Converting via temp dir? No — zero disk I/O needed if we write a clean local folder? Wait:
    // Actually we can convert via a tiny in-memory helper or temp dir, OR write the 4 structs?
    // Even simpler: reuse MigrateLegacyBinsToWorkspace on a temp dir only? No, diskless is faster!
    // Wait: let's convert the 4 legacy arrays cleanly right here without touching disk!
    RuleProfile p{};
    p.schemaVersion = kRuleSchemaVersion;
    p.profileId = GenerateUniqueId("prof_v2");
    p.name = "Imported Legacy Profile";
    p.inheritsGlobal = true;
    p.EnsureBaseLayer();

    for (size_t i = 0U; i < macros->size(); ++i) {
        const auto& m = (*macros)[i];
        if (m.reserved[0] == 0U && m.triggerVk == 0U && !m.enabled) continue;
        RuleChain r{};
        r.id = GenerateUniqueId("macro");
        r.name = WideToUtf8(m.name);
        r.enabled = m.enabled && (m.triggerVk != 0U);
        r.category = CategoryHint::Macro;
        r.trigger.vkCode = m.triggerVk;
        r.trigger.codeStr = VkToCodeString(m.triggerVk);
        r.trigger.type = (m.triggerVk <= 0x06U) ? TriggerType::MouseButton : TriggerType::Key;
        r.trigger.mode = (m.mode == static_cast<uint8_t>(mask::core::MacroMode::InfiniteToggleLoop))
            ? TriggerMode::Toggle
            : ((m.mode == static_cast<uint8_t>(mask::core::MacroMode::RepeatNTimes))
                ? TriggerMode::Tap : TriggerMode::Hold);
        ActionNode rep{};
        rep.kind = ActionNodeKind::RepeatOutput;
        rep.repeatOutput.vkCode = m.outputVk;
        rep.repeatOutput.codeStr = VkToCodeString(m.outputVk);
        rep.repeatOutput.timingMode = RepeatTimingMode::DownUpMs;
        rep.repeatOutput.downMs = static_cast<double>(m.dwellDurationNs) / 1e6;
        rep.repeatOutput.upMs   = static_cast<double>(m.recoveryDurationNs) / 1e6;
        rep.repeatOutput.SyncCpsDutyFromDownUp();
        rep.repeatOutput.repeats = (m.mode == static_cast<uint8_t>(mask::core::MacroMode::RepeatNTimes))
            ? std::max<uint32_t>(1U, m.repeatCount) : 0U;
        r.actions.push_back(std::move(rep));
        p.rules.push_back(std::move(r));
    }

    for (size_t i = 0U; i < seqs->size(); ++i) {
        const auto& q = (*seqs)[i];
        if (!q.inUse) continue;
        RuleChain r{};
        r.id = GenerateUniqueId("seq");
        r.name = WideToUtf8(q.name);
        r.enabled = q.enabled;
        r.category = CategoryHint::Sequence;
        r.trigger.vkCode = q.triggerVk;
        r.trigger.codeStr = VkToCodeString(q.triggerVk);
        r.trigger.mode = (q.triggerMode == 1U) ? TriggerMode::Toggle :
                         ((q.triggerMode == 2U) ? TriggerMode::Hold : TriggerMode::Tap);
        const size_t sc = std::min<size_t>(q.stepCount, mask::core::kMaxComplexSteps);
        for (size_t si = 0U; si < sc; ++si) {
            const auto& st = q.steps[si];
            ActionNode a{};
            if (st.kind == static_cast<uint8_t>(mask::core::ComplexStepKind::LaunchProgram)) {
                a.kind = ActionNodeKind::LaunchProgram;
                a.command.commandText = WideToUtf8(st.text);
                a.command.untrustedImport = true;
                hasCmd = true;
            } else if (st.kind == static_cast<uint8_t>(mask::core::ComplexStepKind::RunCommand)) {
                a.kind = ActionNodeKind::RunCommand;
                a.command.commandText = WideToUtf8(st.text);
                a.command.untrustedImport = true;
                hasCmd = true;
            } else if (st.kind == static_cast<uint8_t>(mask::core::ComplexStepKind::WaitMs)) {
                a.kind = ActionNodeKind::Wait;
                a.wait.waitMs = static_cast<double>(st.durationMs);
            } else {
                a.kind = ActionNodeKind::KeyAction;
                a.keyAction.mode = KeyActionMode::Tap;
                a.keyAction.vkCode = st.vk;
                a.keyAction.codeStr = VkToCodeString(st.vk);
                a.keyAction.downMs = static_cast<double>(st.durationMs);
                a.keyAction.upMs = 0.0;
            }
            r.actions.push_back(std::move(a));
        }
        p.rules.push_back(std::move(r));
    }

    for (size_t i = 0U; i < trigs->size(); ++i) {
        const auto& t = (*trigs)[i];
        if (!t.inUse) continue;
        RuleChain r = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
        r.name = WideToUtf8(t.name);
        r.enabled = t.enabled;
        r.settings.cooldownMs = t.cooldownMs;
        if (!r.conditions.nodes.empty()) {
            auto& roi = r.conditions.nodes[0].screenRoi;
            roi.targetColor[0] = static_cast<float>(t.r);
            roi.targetColor[1] = static_cast<float>(t.g);
            roi.targetColor[2] = static_cast<float>(t.b);
            roi.tolerance[0] = roi.tolerance[1] = roi.tolerance[2] = static_cast<float>(t.tolerance);
            roi.monitorIndex = t.monitorIndex;
            roi.radiusPx = t.sampleRadius;
        }
        p.rules.push_back(std::move(r));
    }

    for (size_t i = 0U; i < remaps->size(); ++i) {
        const auto& rm = (*remaps)[i];
        if (!rm.inUse) continue;
        RuleChain r = CreateRuleFromTemplate(TemplateKind::SimpleRemap);
        r.name = WideToUtf8(rm.name);
        r.enabled = rm.enabled;
        r.settings.suppressTrigger = rm.suppressOriginal || (rm.actionKind == static_cast<uint8_t>(mask::core::RemapLayerAction::BlockKey));
        r.trigger.vkCode = rm.sourceVk;
        r.trigger.codeStr = VkToCodeString(rm.sourceVk);
        if (!r.actions.empty()) {
            r.actions[0].keyAction.vkCode = rm.targetVk;
            r.actions[0].keyAction.codeStr = VkToCodeString(rm.targetVk);
        }
        p.rules.push_back(std::move(r));
    }

    SanitizeRuleProfile(p);
    outProfile = std::move(p);
    outHasImportedCommands = hasCmd;
    return true;
}

} // namespace

// =====================================================================================
//  Workspace JSON
// =====================================================================================

bool SerializeWorkspaceToJson(
    const mask::rules::RuleWorkspace& workspace,
    std::string& outUtf8Json
) noexcept {
    try {
        std::string out;
        out.reserve(8192U);

        out.append("{\n");
        out.append("  \"schemaVersion\": "); AppendUint(out, kRuleSchemaVersion); out.append(",\n");
        out.append("  \"app\": \"Mask\",\n");
        out.append("  \"kind\": \"workspace\",\n");
        out.append("  \"activeProfileIdx\": "); AppendUint(out, workspace.activeProfileIdx); out.append(",\n");

        out.append("  \"deviceNicknames\": [");
        for (size_t i = 0U; i < workspace.deviceNicknames.size(); ++i) {
            const auto& dn = workspace.deviceNicknames[i];
            out.append(i == 0U ? "\n" : ",\n");
            AppendIndent(out, 2);
            out.append("{ \"deviceId\": "); AppendJsonString(out, dn.deviceId);
            out.append(", \"vid\": ");      AppendUint(out, dn.vid);
            out.append(", \"pid\": ");      AppendUint(out, dn.pid);
            out.append(", \"nickname\": "); AppendJsonString(out, dn.nickname);
            out.append(" }");
        }
        if (!workspace.deviceNicknames.empty()) {
            out.push_back('\n');
            AppendIndent(out, 1);
        }
        out.append("],\n");

        out.append("  \"globalBase\": {\n");
        SerializeProfileBody(out, workspace.globalBase, 2);
        out.append("  },\n");

        out.append("  \"profiles\": [");
        for (size_t i = 0U; i < workspace.profiles.size(); ++i) {
            out.append(i == 0U ? "\n" : ",\n");
            AppendIndent(out, 2);
            out.append("{\n");
            SerializeProfileBody(out, workspace.profiles[i], 3);
            AppendIndent(out, 2);
            out.push_back('}');
        }
        if (!workspace.profiles.empty()) {
            out.push_back('\n');
            AppendIndent(out, 1);
        }
        out.append("]\n");
        out.append("}\n");

        outUtf8Json = std::move(out);
        return true;
    } catch (...) {
        return false;
    }
}

bool DeserializeWorkspaceFromJson(
    const std::string& utf8Json,
    mask::rules::RuleWorkspace& outWorkspace
) noexcept {
    try {
        if (utf8Json.empty()) return false;

        RuleWorkspace staging{};
        staging.profiles.clear();
        staging.deviceNicknames.clear();

        JsonReader reader(utf8Json);
        bool sawKnownRoot = false;
        bool hasGlobalBase = false;
        std::string strBuf;

        const bool parsedRoot = reader.ParseObject([&](std::string_view key) -> bool {
            if (key == "schemaVersion") {
                sawKnownRoot = true;
                uint64_t v = 0ULL;
                if (!reader.ParseUint64(v)) return false;
                return v == kRuleSchemaVersion;
            }
            if (key == "app") {
                sawKnownRoot = true;
                if (!reader.ParseString(strBuf)) return false;
                return strBuf == "Mask";
            }
            if (key == "kind") {
                if (!reader.ParseString(strBuf)) return false;
                return strBuf == "workspace";
            }
            if (key == "activeProfileIdx") {
                sawKnownRoot = true;
                uint64_t idx = 0ULL;
                if (!reader.ParseUint64(idx)) return false;
                staging.activeProfileIdx = static_cast<size_t>(idx);
                return true;
            }
            if (key == "deviceNicknames") {
                sawKnownRoot = true;
                return reader.ParseArray([&](size_t) -> bool {
                    DeviceNickname dn{};
                    const bool dnOk = reader.ParseObject([&](std::string_view dk) -> bool {
                        if (dk == "deviceId") return reader.ParseString(dn.deviceId);
                        if (dk == "vid") {
                            uint64_t v = 0ULL;
                            if (!reader.ParseUint64(v)) return false;
                            dn.vid = static_cast<uint16_t>(v & 0xFFFFULL);
                            return true;
                        }
                        if (dk == "pid") {
                            uint64_t v = 0ULL;
                            if (!reader.ParseUint64(v)) return false;
                            dn.pid = static_cast<uint16_t>(v & 0xFFFFULL);
                            return true;
                        }
                        if (dk == "nickname") return reader.ParseString(dn.nickname);
                        return reader.SkipValue(3U);
                    });
                    if (!dnOk) return false;
                    staging.SetDeviceNickname(dn);
                    return true;
                });
            }
            if (key == "globalBase") {
                sawKnownRoot = true;
                hasGlobalBase = true;
                bool dummyCmd = false;
                return ParseProfileObject(reader, staging.globalBase, false, false, dummyCmd);
            }
            if (key == "profiles") {
                sawKnownRoot = true;
                return reader.ParseArray([&](size_t) -> bool {
                    RuleProfile prof{};
                    bool dummyCmd = false;
                    if (!ParseProfileObject(reader, prof, false, false, dummyCmd)) return false;
                    staging.profiles.push_back(std::move(prof));
                    return true;
                });
            }
            return reader.SkipValue(1U);
        });

        reader.SkipWs();
        if (!parsedRoot || !reader.AtEnd() || !sawKnownRoot || (!hasGlobalBase && staging.profiles.empty())) {
            return false;
        }

        SanitizeRuleWorkspace(staging);
        outWorkspace = std::move(staging);
        return true;
    } catch (...) {
        return false;
    }
}

bool SaveWorkspaceToJsonFile(
    const wchar_t* path,
    const mask::rules::RuleWorkspace& workspace
) noexcept {
    try {
        std::string utf8;
        if (!SerializeWorkspaceToJson(workspace, utf8)) return false;
        return WriteFileAtomicUtf8(path, utf8);
    } catch (...) {
        return false;
    }
}

bool LoadWorkspaceFromJsonFile(
    const wchar_t* path,
    mask::rules::RuleWorkspace& outWorkspace
) noexcept {
    if (path == nullptr || path[0] == L'\0') return false;
    try {
        std::string utf8;
        if (ReadFileUtf8(path, utf8) && DeserializeWorkspaceFromJson(utf8, outWorkspace)) {
            return true;
        }
        const std::wstring bakPath = std::wstring(path) + L".bak";
        if (ReadFileUtf8(bakPath.c_str(), utf8) && DeserializeWorkspaceFromJson(utf8, outWorkspace)) {
            return true;
        }
        return false;
    } catch (...) {
        return false;
    }
}

// =====================================================================================
//  Single-Profile Export / Import
// =====================================================================================

bool SerializeProfileToJson(
    const mask::rules::RuleProfile& profile,
    std::string& outUtf8Json
) noexcept {
    try {
        std::string out;
        out.reserve(4096U);
        out.append("{\n");
        out.append("  \"app\": \"Mask\",\n");
        out.append("  \"kind\": \"profile\",\n");
        SerializeProfileBody(out, profile, 1);
        out.append("}\n");
        outUtf8Json = std::move(out);
        return true;
    } catch (...) {
        return false;
    }
}

bool DeserializeProfileFromJson(
    const std::string& utf8Json,
    mask::rules::RuleProfile& outProfile,
    bool& outHasImportedCommands
) noexcept {
    outHasImportedCommands = false;
    try {
        if (utf8Json.empty()) return false;

        JsonReader reader(utf8Json);
        RuleProfile parsed{};
        bool hasCmd = false;
        if (ParseProfileObject(reader, parsed, true, true, hasCmd)) {
            reader.SkipWs();
            if (reader.AtEnd()) {
                outProfile = std::move(parsed);
                outHasImportedCommands = hasCmd;
                return true;
            }
        }

        // Seamless upgrade fallback for legacy Mask v1/v2 JSON exports
        RuleProfile upgraded{};
        bool upgCmd = false;
        if (UpgradeLegacyJsonProfileToV3(utf8Json, upgraded, upgCmd)) {
            outProfile = std::move(upgraded);
            outHasImportedCommands = upgCmd;
            return true;
        }
        return false;
    } catch (...) {
        return false;
    }
}

bool ExportProfileToJsonFile(
    const wchar_t* path,
    const mask::rules::RuleProfile& profile
) noexcept {
    try {
        std::string utf8;
        if (!SerializeProfileToJson(profile, utf8)) return false;
        return WriteFileAtomicUtf8(path, utf8);
    } catch (...) {
        return false;
    }
}

bool ImportProfileFromJsonFile(
    const wchar_t* path,
    mask::rules::RuleProfile& outProfile,
    bool& outHasImportedCommands
) noexcept {
    outHasImportedCommands = false;
    try {
        std::string utf8;
        if (!ReadFileUtf8(path, utf8)) return false;
        return DeserializeProfileFromJson(utf8, outProfile, outHasImportedCommands);
    } catch (...) {
        return false;
    }
}

// =====================================================================================
//  Single-Rule Copy / Paste as JSON
// =====================================================================================

bool SerializeRuleToJson(
    const mask::rules::RuleChain& rule,
    std::string& outUtf8Json
) noexcept {
    try {
        std::string out;
        out.reserve(1024U);
        out.append("{\n");
        out.append("  \"schemaVersion\": "); AppendUint(out, kRuleSchemaVersion); out.append(",\n");
        out.append("  \"app\": \"Mask\",\n");
        out.append("  \"kind\": \"rule\",\n");
        out.append("  \"rule\":\n");
        SerializeRuleChain(out, rule, 1);
        out.push_back('\n');
        out.append("}\n");
        outUtf8Json = std::move(out);
        return true;
    } catch (...) {
        return false;
    }
}

bool DeserializeRuleFromJson(
    const std::string& utf8Json,
    mask::rules::RuleChain& outRule,
    bool& outHasImportedCommands
) noexcept {
    outHasImportedCommands = false;
    try {
        if (utf8Json.empty()) return false;

        // Try wrapped {"schemaVersion": 3, "app": "Mask", "kind": "rule", "rule": {...}}
        {
            JsonReader reader(utf8Json);
            RuleChain wrappedRule{};
            bool hasRuleObj = false;
            bool hasCmd = false;
            bool appOk = true;
            bool verOk = true;
            std::string strBuf;

            const bool ok = reader.ParseObject([&](std::string_view key) -> bool {
                if (key == "schemaVersion") {
                    uint64_t v = 0ULL;
                    if (!reader.ParseUint64(v)) return false;
                    verOk = (v == kRuleSchemaVersion);
                    return verOk;
                }
                if (key == "app") {
                    if (!reader.ParseString(strBuf)) return false;
                    appOk = (strBuf == "Mask");
                    return appOk;
                }
                if (key == "kind") {
                    if (!reader.ParseString(strBuf)) return false;
                    return (strBuf == "rule");
                }
                if (key == "rule") {
                    hasRuleObj = true;
                    return ParseRuleChainObject(reader, wrappedRule, true, hasCmd);
                }
                return reader.SkipValue(1U);
            });
            reader.SkipWs();
            if (ok && reader.AtEnd() && hasRuleObj && appOk && verOk) {
                outRule = std::move(wrappedRule);
                outHasImportedCommands = hasCmd;
                return true;
            }
        }

        // Fallback: bare RuleChain object
        {
            JsonReader reader(utf8Json);
            RuleChain bareRule{};
            bool hasCmd = false;
            if (ParseRuleChainObject(reader, bareRule, true, hasCmd)) {
                reader.SkipWs();
                if (reader.AtEnd()) {
                    outRule = std::move(bareRule);
                    outHasImportedCommands = hasCmd;
                    return true;
                }
            }
        }

        return false;
    } catch (...) {
        return false;
    }
}

// =====================================================================================
//  Self-Tests
// =====================================================================================

bool RunProfileJsonV3SelfTest() noexcept {
    try {
        RuleWorkspace ws{};
        ws.globalBase.name = "Global Base";
        LayerDef gLayer1{};
        gLayer1.id = 1U;
        gLayer1.name = "Global Nav";
        gLayer1.colorRgb = 0xA855F7U;
        gLayer1.mouseCurve.enabled = true;
        gLayer1.mouseCurve.sensMultiplier = 1.4f;
        gLayer1.gamepadProfile.enabled = true;
        gLayer1.gamepadProfile.stickToWasd = true;
        gLayer1.gamepadProfile.dualStageTrigger = true;
        ws.globalBase.layers.push_back(std::move(gLayer1));

        RuleChain gRule1 = CreateRuleFromTemplate(TemplateKind::SimpleRemap);
        gRule1.id = "global-capslock-nav";
        gRule1.name = "Global Caps -> Layer 1";
        gRule1.enabled = true;
        gRule1.pinned = true;
        gRule1.trigger.vkCode = VK_CAPITAL;
        gRule1.trigger.codeStr = "VK_CAPITAL";
        gRule1.actions[0].kind = ActionNodeKind::LayerAction;
        gRule1.actions[0].layerAction.mode = LayerActionMode::Momentary;
        gRule1.actions[0].layerAction.targetLayer = 1U;

        RuleChain gRule2 = CreateRuleFromTemplate(TemplateKind::BlankChain);
        gRule2.id = "global-shared-panic";
        gRule2.name = "Shared Base Rule";
        gRule2.enabled = true;
        ws.globalBase.rules.push_back(gRule1);
        ws.globalBase.rules.push_back(gRule2);

        ws.deviceNicknames.push_back(DeviceNickname{"dev-mouse-01", 0x046DU, 0xC08BU, "G502 Hero \u2605"});

        // Profile 0: inheritsGlobal = true, overrides global-shared-panic, tests all nodes
        RuleProfile p0{};
        p0.profileId = "prof-gaming";
        p0.name = "FPS \u6771\u4EAC";
        p0.inheritsGlobal = true;
        p0.autoSwitch = AutoSwitchConfig{true, "valorant.exe", "VALORANT"};
        LayerDef l15{};
        l15.id = 15U;
        l15.name = "Sniper Layer 15";
        l15.colorRgb = 0x38BDF8U;
        p0.layers.push_back(l15);

        RuleChain overrideRule = CreateRuleFromTemplate(TemplateKind::RapidFireRepeat);
        overrideRule.id = "global-shared-panic"; // Overrides globalBase rule by id!
        overrideRule.name = "Overridden Rapid 50k CPS";
        overrideRule.enabled = true;
        overrideRule.settings.priority = ChainPriority::Realtime;
        overrideRule.settings.concurrency = ConcurrencyPolicy::Parallel;
        overrideRule.settings.maxParallelInstances = 6U;
        overrideRule.settings.exclusiveMouseLock = true;
        overrideRule.settings.cooldownMs = 10U;
        overrideRule.settings.layerGateMask = (1U << 15U) | 1U;
        overrideRule.settings.deviceId = "dev-mouse-01";
        overrideRule.settings.speedScale = 1.5f;
        overrideRule.settings.jitter = JitterConfig{JitterMode::Gaussian, 12U}; // Must NOT serialize; ignored/Exact
        overrideRule.settings.feedback = FeedbackMode::AudioTick;
        overrideRule.trigger.mode = TriggerMode::Chord;
        overrideRule.trigger.AddSecondaryCode(VK_LSHIFT, "VK_LSHIFT");
        overrideRule.trigger.permissiveHold = true;
        overrideRule.actions[0].repeatOutput.timingMode = RepeatTimingMode::CpsDuty;
        overrideRule.actions[0].repeatOutput.cps = 50000.0;
        overrideRule.actions[0].repeatOutput.dutyPct = 100.0;
        overrideRule.actions[0].repeatOutput.jitterOverride = JitterConfig{JitterMode::Gaussian, 15U};
        overrideRule.actions[0].repeatOutput.SyncDownUpFromCpsDuty();
        if (!overrideRule.actions[0].repeatOutput.IsUnstableTiming()) {
            return false;
        }

        // Rich multi-condition & multi-action rule covering every ConditionKind & ActionNodeKind
        RuleChain rich{};
        rich.id = "rich-chain-all";
        rich.name = "Rich \"Quoted\" \\ Chain";
        rich.enabled = true;
        rich.category = CategoryHint::Sequence;
        rich.trigger.type = TriggerType::Key;
        rich.trigger.vkCode = 'A';
        rich.trigger.codeStr = "A";
        rich.trigger.mode = TriggerMode::Socd;
        rich.trigger.socdMode = SocdMode::AbsolutePrimary;
        rich.trigger.AddSecondaryCode('D', "D");

        rich.conditions.op = ConditionGroupOp::Or;
        ConditionNode cRoi{};
        cRoi.kind = ConditionKind::ScreenRoi;
        cRoi.onFail = ConditionFailPolicy::SkipNextNode;
        cRoi.screenRoi.colorSpace = ColorSpaceMode::CieLab;
        cRoi.screenRoi.matchMode = RoiMatchMode::TemplateSad;
        cRoi.screenRoi.matchRule = mask::core::ColorTriggerMatchRule::ZoneAverage;
        cRoi.screenRoi.anchor = RoiAnchor::CursorRelative;
        cRoi.screenRoi.offsetX = -12;
        cRoi.screenRoi.offsetY = 8;
        cRoi.screenRoi.templateSize = 32U;
        cRoi.screenRoi.templatePixels = {0xAAU, 0xBBU, 0xCCU, 0xDDU};
        cRoi.screenRoi.targetColor[0] = 55.5f;
        cRoi.screenRoi.tolerance[0] = 4.25f;
        cRoi.screenRoi.reactionDelayMs = 0.5;
        cRoi.screenRoi.reactionJitterMs = 1.25;

        ConditionNode cAudio{};
        cAudio.kind = ConditionKind::AudioPeak;
        cAudio.invert = true;
        cAudio.audioPeak.band = AudioBand::Low;
        cAudio.audioPeak.thresholdDb = -18.5f;
        cAudio.audioPeak.persistenceMs = 35U;

        ConditionNode cState{};
        cState.kind = ConditionKind::StateCheck;
        cState.stateCheck.kind = StateCheckKind::VarCompare;
        cState.stateCheck.varName = "ammo";
        cState.stateCheck.compareOp = CompareOp::Gt;
        cState.stateCheck.compareVal = 3.5;

        rich.conditions.nodes = {cRoi, cAudio, cState};

        ActionNode aKey{};
        aKey.kind = ActionNodeKind::KeyAction;
        aKey.keyAction.mode = KeyActionMode::Tap;
        aKey.keyAction.vkCode = 'E';
        aKey.keyAction.downMs = 0.0; // Zero ms preserved!
        aKey.keyAction.upMs = 0.0;
        aKey.keyAction.jitterOverride = JitterConfig{JitterMode::Uniform, 8U};

        ActionNode aPtr{};
        aPtr.kind = ActionNodeKind::PointerDelta;
        aPtr.pointerDelta.mode = PointerDeltaMode::RelativeBezier;
        aPtr.pointerDelta.curve = {{0.0f, 0.0f}, {5.5f, -3.25f}, {12.0f, -6.0f}, {20.0f, 0.0f}};
        aPtr.pointerDelta.durationMs = 14.5;
        aPtr.pointerDelta.smoothing = 0.75f;
        aPtr.pointerDelta.variancePx[0] = 1.5f;
        aPtr.pointerDelta.variancePx[1] = 2.0f;

        ActionNode aWait{};
        aWait.kind = ActionNodeKind::Wait;
        aWait.wait.waitMs = 0.0;
        aWait.wait.waitUntilCondition = true;
        aWait.wait.timeoutMs = 500U;
        aWait.wait.condition = cAudio;
        aWait.wait.jitterOverride = JitterConfig{JitterMode::Uniform, 5U};

        ActionNode aLoopS{};
        aLoopS.kind = ActionNodeKind::LoopStart;
        aLoopS.loopStart.count = 3U;
        aLoopS.loopStart.whileHeld = true;

        ActionNode aIf{};
        aIf.kind = ActionNodeKind::IfCheck;
        aIf.ifCheck.condition = cState;

        ActionNode aElse{}; aElse.kind = ActionNodeKind::ElseBranch;
        ActionNode aEndIf{}; aEndIf.kind = ActionNodeKind::EndIf;
        ActionNode aLoopE{}; aLoopE.kind = ActionNodeKind::LoopEnd;

        ActionNode aLayer{};
        aLayer.kind = ActionNodeKind::LayerAction;
        aLayer.layerAction.mode = LayerActionMode::OneShot;
        aLayer.layerAction.targetLayer = 15U;

        ActionNode aVar{};
        aVar.kind = ActionNodeKind::SetVar;
        aVar.setVar.name = "shots";
        aVar.setVar.op = SetVarOp::Inc;
        aVar.setVar.value = 1.0;

        ActionNode aCd{};
        aCd.kind = ActionNodeKind::StartCooldown;
        aCd.startCooldown.name = "burst";
        aCd.startCooldown.durationMs = 250U;

        ActionNode aGp{};
        aGp.kind = ActionNodeKind::GamepadOutput;
        aGp.gamepadOutput.target = GamepadOutputTarget::RightTrigger;
        aGp.gamepadOutput.value = 0.85f;
        aGp.gamepadOutput.isHold = true;

        ActionNode aRad{};
        aRad.kind = ActionNodeKind::RadialMenu;
        aRad.radialMenu.slices.push_back(RadialSlice{"Reload", "refresh", 0x38BDF8U, "Rule", "r1"});
        aRad.radialMenu.slices.push_back(RadialSlice{"Ping", "pin", 0xA855F7U, "Layer", "1"});

        ActionNode aWarp{};
        aWarp.kind = ActionNodeKind::WarpToMonitor;
        aWarp.warpToMonitor.monitorIdx = 1;

        ActionNode aSw{};
        aSw.kind = ActionNodeKind::SwitchProfile;
        aSw.switchProfile.profileId = "prof-work";

        ActionNode aLaunch{};
        aLaunch.kind = ActionNodeKind::LaunchProgram;
        aLaunch.command.commandText = "C:\\Tools\\App.exe --flag";
        aLaunch.command.untrustedImport = false; // Saved trusted in workspace, forced true on single-profile/rule import!

        ActionNode aCmd{};
        aCmd.kind = ActionNodeKind::RunCommand;
        aCmd.command.commandText = "echo \"hello\"\nline2";
        aCmd.command.untrustedImport = false;

        rich.actions = {aKey, aPtr, aWait, aLoopS, aIf, aElse, aEndIf, aLoopE,
                        aLayer, aVar, aCd, aGp, aRad, aWarp, aSw, aLaunch, aCmd};

        p0.rules.push_back(overrideRule);
        p0.rules.push_back(rich);

        RuleProfile p1{};
        p1.profileId = "prof-work";
        p1.name = "Work";
        p1.inheritsGlobal = false;

        ws.profiles = {p0, p1};
        ws.activeProfileIdx = 1U;

        // 1. Check ResolveEffectiveProfile inheritance + id override
        const RuleProfile eff0 = ws.ResolveEffectiveProfile(0U);
        const RuleProfile eff1 = ws.ResolveEffectiveProfile(1U);
        if (eff0.rules.size() != 3U ||
            eff0.rules[0].id != "global-capslock-nav" ||
            eff0.rules[1].id != "global-shared-panic" ||
            eff0.rules[1].name != "Overridden Rapid 50k CPS" ||
            eff0.rules[2].id != "rich-chain-all" ||
            eff0.FindLayer(1U) == nullptr ||
            eff0.FindLayer(15U) == nullptr ||
            !eff1.rules.empty()) {
            return false;
        }

        // 2. Workspace JSON roundtrip + atomic save & .bak recovery
        std::string wsJson;
        if (!SerializeWorkspaceToJson(ws, wsJson)) return false;
        if (wsJson.find("\"jitter\":") != std::string::npos) return false;
        RuleWorkspace wsLoaded{};
        if (!DeserializeWorkspaceFromJson(wsJson, wsLoaded)) return false;
        if (wsLoaded.activeProfileIdx != 1U ||
            wsLoaded.profiles.size() != 2U ||
            wsLoaded.globalBase.rules.size() != 2U ||
            wsLoaded.ResolveDeviceDisplayName("dev-mouse-01") != "G502 Hero \u2605" ||
            wsLoaded.profiles[0].rules[1].HasUntrustedCommands()) { // Trusted in workspace!
            return false;
        }

        const auto& lo = wsLoaded.profiles[0].rules[0];
        if (lo.settings.concurrency != ConcurrencyPolicy::Parallel ||
            lo.settings.maxParallelInstances != 6U ||
            !lo.settings.exclusiveMouseLock ||
            lo.settings.jitter.mode != JitterMode::Exact ||
            lo.settings.jitter.percent != 0U ||
            lo.actions.empty() ||
            !lo.actions[0].repeatOutput.jitterOverride.has_value() ||
            lo.actions[0].repeatOutput.jitterOverride->mode != JitterMode::Gaussian ||
            lo.actions[0].repeatOutput.jitterOverride->percent != 15U) {
            return false;
        }

        const auto& lr = wsLoaded.profiles[0].rules[1];
        if (lr.conditions.nodes.size() != 3U ||
            lr.conditions.nodes[0].screenRoi.colorSpace != ColorSpaceMode::CieLab ||
            lr.conditions.nodes[0].screenRoi.templatePixels.size() != 4U ||
            lr.conditions.nodes[0].screenRoi.reactionDelayMs != 0.5 ||
            lr.conditions.nodes[0].screenRoi.reactionJitterMs != 1.25 ||
            lr.conditions.nodes[1].audioPeak.thresholdDb != -18.5f ||
            lr.conditions.nodes[2].stateCheck.compareVal != 3.5 ||
            lr.actions.size() != 17U ||
            lr.actions[0].keyAction.downMs != 0.0 ||
            !lr.actions[0].keyAction.jitterOverride.has_value() ||
            lr.actions[0].keyAction.jitterOverride->mode != JitterMode::Uniform ||
            lr.actions[0].keyAction.jitterOverride->percent != 8U ||
            lr.actions[1].pointerDelta.curve.size() != 4U ||
            !lr.actions[2].wait.jitterOverride.has_value() ||
            lr.actions[2].wait.jitterOverride->mode != JitterMode::Uniform ||
            lr.actions[2].wait.jitterOverride->percent != 5U ||
            lr.actions[12].radialMenu.slices.size() != 2U ||
            lr.actions[16].command.commandText != "echo \"hello\"\nline2") {
            return false;
        }

        // Verify tolerant parsing of legacy JSON with settings.jitter & missing maxParallelInstances/exclusiveMouseLock
        {
            const std::string legacySettingsRuleJson = R"({
                "id": "legacy-settings-rule",
                "name": "Legacy Settings",
                "enabled": true,
                "settings": {
                    "priority": "Normal",
                    "concurrency": "Restart",
                    "jitter": { "mode": "Gaussian", "percent": 20 }
                },
                "trigger": { "type": "Key", "vkCode": 65, "mode": "Hold" },
                "actions": [
                    { "kind": "KeyAction", "mode": "Tap", "vkCode": 66, "downMs": 10, "upMs": 0, "jitterOverride": { "mode": "Uniform", "percent": 9 } }
                ]
            })";
            RuleChain legacyParsed{};
            bool legacyCmd = false;
            if (!DeserializeRuleFromJson(legacySettingsRuleJson, legacyParsed, legacyCmd) ||
                legacyParsed.settings.maxParallelInstances != 4U ||
                legacyParsed.settings.exclusiveMouseLock ||
                legacyParsed.settings.jitter.mode != JitterMode::Exact ||
                legacyParsed.settings.jitter.percent != 0U ||
                legacyParsed.actions.empty() ||
                !legacyParsed.actions[0].keyAction.jitterOverride.has_value() ||
                legacyParsed.actions[0].keyAction.jitterOverride->mode != JitterMode::Uniform ||
                legacyParsed.actions[0].keyAction.jitterOverride->percent != 9U) {
                return false;
            }
        }

        // Atomic save + .bak fallback test
        wchar_t tempDir[MAX_PATH]{};
        if (GetTempPathW(MAX_PATH, tempDir) > 0U) {
            wchar_t wsPath[MAX_PATH + 64]{};
            std::swprintf(wsPath, std::size(wsPath), L"%lsmask_ws_v3_test_%lu.json",
                          tempDir, static_cast<unsigned long>(GetCurrentProcessId()));
            const std::wstring bakPath = std::wstring(wsPath) + L".bak";
            const std::wstring tmpPath = std::wstring(wsPath) + L".tmp";
            DeleteFileW(wsPath);
            DeleteFileW(bakPath.c_str());
            DeleteFileW(tmpPath.c_str());

            if (!SaveWorkspaceToJsonFile(wsPath, ws)) return false;
            RuleWorkspace wsUpdated = ws;
            wsUpdated.activeProfileIdx = 0U;
            if (!SaveWorkspaceToJsonFile(wsPath, wsUpdated)) {
                DeleteFileW(wsPath); DeleteFileW(bakPath.c_str());
                return false;
            }
            // Verify .bak exists and corrupt primary falls back cleanly to .bak
            if (GetFileAttributesW(bakPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
                DeleteFileW(wsPath); DeleteFileW(bakPath.c_str());
                return false;
            }
            (void)WriteFileAtomicUtf8(wsPath, "{corrupt json");
            RuleWorkspace recovered{};
            const bool recOk = LoadWorkspaceFromJsonFile(wsPath, recovered);
            DeleteFileW(wsPath);
            DeleteFileW(bakPath.c_str());
            DeleteFileW(tmpPath.c_str());
            if (!recOk || recovered.profiles.size() != 2U) return false;
        }

        // 3. Single-profile export/import MUST force untrustedImport = true
        std::string profJson;
        if (!SerializeProfileToJson(p0, profJson)) return false;
        RuleProfile impProf{};
        bool profHasCmd = false;
        if (!DeserializeProfileFromJson(profJson, impProf, profHasCmd) ||
            !profHasCmd ||
            !impProf.rules[1].HasUntrustedCommands()) {
            return false;
        }

        // 4. Single-rule Copy as JSON MUST force untrustedImport = true
        std::string ruleJson;
        if (!SerializeRuleToJson(rich, ruleJson)) return false;
        RuleChain impRule{};
        bool ruleHasCmd = false;
        if (!DeserializeRuleFromJson(ruleJson, impRule, ruleHasCmd) ||
            !ruleHasCmd ||
            !impRule.HasUntrustedCommands()) {
            return false;
        }

        // 5. Invalid JSON must be rejected cleanly
        RuleWorkspace untouched = wsLoaded;
        const std::string badJsons[] = {
            "", "{bad", "[]",
            "{\"schemaVersion\": 99, \"app\": \"Mask\", \"profiles\": []}",
            "{\"schemaVersion\": 3, \"app\": \"Other\", \"profiles\": []}",
            "{\"schemaVersion\": 3, \"app\": \"Mask\", \"profiles\": []} trailing"
        };
        for (const auto& bj : badJsons) {
            if (DeserializeWorkspaceFromJson(bj, untouched)) return false;
        }
        if (untouched.activeProfileIdx != 1U) return false;

        return true;
    } catch (...) {
        return false;
    }
}

bool RunLegacyMigrationSelfTest() noexcept {
    try {
        wchar_t tempBase[MAX_PATH]{};
        const DWORD len = GetTempPathW(MAX_PATH, tempBase);
        if (len == 0U || len >= MAX_PATH - 64U) return false;

        const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
        wchar_t dir1[MAX_PATH + 64]{};
        wchar_t dir2[MAX_PATH + 64]{};
        std::swprintf(dir1, std::size(dir1), L"%lsmask_mig_v3_test1_%lu", tempBase, pid);
        std::swprintf(dir2, std::size(dir2), L"%lsmask_mig_v3_test2_%lu", tempBase, pid);
        CreateDirectoryW(dir1, nullptr);
        CreateDirectoryW(dir2, nullptr);

        auto writeBin = [](const std::wstring& path, const void* data, size_t sz) noexcept -> bool {
            const HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) return false;
            DWORD w = 0U;
            const bool ok = WriteFile(h, data, static_cast<DWORD>(sz), &w, nullptr) != FALSE && w == sz;
            CloseHandle(h);
            return ok;
        };

        auto cleanDir = [](const wchar_t* d) {
            const std::wstring pattern = std::wstring(d) + L"\\*";
            WIN32_FIND_DATAW fd{};
            const HANDLE hf = FindFirstFileW(pattern.c_str(), &fd);
            if (hf != INVALID_HANDLE_VALUE) {
                do {
                    if (std::wcscmp(fd.cFileName, L".") != 0 && std::wcscmp(fd.cFileName, L"..") != 0) {
                        DeleteFileW((std::wstring(d) + L"\\" + fd.cFileName).c_str());
                    }
                } while (FindNextFileW(hf, &fd) != FALSE);
                FindClose(hf);
            }
            RemoveDirectoryW(d);
        };

        struct Cleanup {
            const wchar_t* d1;
            const wchar_t* d2;
            void (*fn)(const wchar_t*);
            ~Cleanup() { fn(d1); fn(d2); }
        } guard{dir1, dir2, cleanDir};

        const std::wstring sDir1(dir1);
        const std::wstring sDir2(dir2);

        // Bank 0: profiles.bin (v1), sequences.bin (v2), triggers.bin (v1), remaps.bin (v2)
        {
            auto macros = std::make_unique<std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>>();
            (*macros)[0].slotIndex = 0U;
            (*macros)[0].enabled = true;
            (*macros)[0].triggerVk = VK_XBUTTON1;
            (*macros)[0].outputVk = VK_LBUTTON;
            (*macros)[0].mode = static_cast<uint8_t>(mask::core::MacroMode::HoldToLoop);
            (*macros)[0].dwellDurationNs = 0ULL;
            (*macros)[0].recoveryDurationNs = 10'000ULL; // 0.01 ms
            (*macros)[0].reserved[0] = 1U;
            mask::core::SetHumanizePercent((*macros)[0], 12U);
            wcscpy_s((*macros)[0].name, L"Zero Dwell");

            (*macros)[1].slotIndex = 1U;
            (*macros)[1].enabled = true;
            (*macros)[1].triggerVk = 'A';
            (*macros)[1].outputVk = 'D';
            (*macros)[1].mode = static_cast<uint8_t>(mask::core::MacroMode::SocdPair);
            (*macros)[1].reserved[0] = 1U;
            wcscpy_s((*macros)[1].name, L"Legacy SOCD");

            const size_t profBytes = 8U + sizeof(*macros);
            auto buf = std::make_unique<uint8_t[]>(profBytes);
            const uint32_t hdr[2]{0x4D41534BU, 1U}; // 'MASK' v1
            std::memcpy(buf.get(), hdr, 8U);
            std::memcpy(buf.get() + 8U, macros->data(), sizeof(*macros));
            if (!writeBin(sDir1 + L"\\profiles.bin", buf.get(), profBytes)) return false;
        }

        {
            struct SeqImg {
                uint32_t magic{0x4D534551U};
                uint32_t version{2U};
                uint32_t count{static_cast<uint32_t>(mask::core::kMaxComplexSequences)};
                uint32_t reserved{0U};
                std::array<mask::core::ComplexSequenceConfig, mask::core::kMaxComplexSequences> seqs{};
            };
            auto img = std::make_unique<SeqImg>();
            auto& q = img->seqs[0];
            q.inUse = true;
            q.enabled = true;
            q.triggerVk = VK_F7;
            q.stepCount = 2U;
            q.steps[0].kind = static_cast<uint8_t>(mask::core::ComplexStepKind::WaitMs);
            q.steps[0].durationMs = 0U;
            q.steps[1].kind = static_cast<uint8_t>(mask::core::ComplexStepKind::RunCommand);
            wcscpy_s(q.steps[1].text, L"whoami");
            mask::core::SetSequenceUntrustedImport(q, true);
            wcscpy_s(q.name, L"Legacy Seq");
            if (!writeBin(sDir1 + L"\\sequences.bin", img.get(), sizeof(SeqImg))) return false;
        }

        {
            struct TrigImg {
                uint32_t magic{0x4D545247U};
                uint32_t version{1U};
                uint32_t count{static_cast<uint32_t>(mask::core::kMaxColorTriggers)};
                uint32_t reserved{0U};
                std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers> trigs{};
            };
            auto img = std::make_unique<TrigImg>();
            auto& t = img->trigs[0];
            t.inUse = true;
            t.enabled = true;
            t.mode = 4U; // legacy out-of-range v1 -> migrates to MatchColor
            mask::core::SetTriggerMatchRule(t, mask::core::ColorTriggerMatchRule::ZoneAverage);
            t.r = 10U; t.g = 220U; t.b = 90U; t.tolerance = 30U;
            wcscpy_s(t.name, L"Legacy Trig");
            if (!writeBin(sDir1 + L"\\triggers.bin", img.get(), sizeof(TrigImg))) return false;
        }

        {
            struct RemapImg {
                uint32_t magic{0x4D524D50U};
                uint32_t version{2U};
                uint32_t count{static_cast<uint32_t>(mask::core::kMaxRemapRules)};
                uint32_t reserved{0U};
                std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> maps{};
            };
            auto img = std::make_unique<RemapImg>();
            auto& rm = img->maps[0];
            rm.inUse = true;
            rm.enabled = true;
            rm.suppressOriginal = true;
            rm.anyDevice = false;
            rm.deviceIdBytes[0] = 0xABU;
            wcscpy_s(rm.deviceLabel, L"Wooting 60HE");
            rm.layerIndex = 2U;
            rm.actionKind = static_cast<uint8_t>(mask::core::RemapLayerAction::RemapKey);
            rm.sourceVk = 'Q';
            rm.targetVk = 'E';
            wcscpy_s(rm.name, L"Legacy Remap");
            if (!writeBin(sDir1 + L"\\remaps.bin", img.get(), sizeof(RemapImg))) return false;
        }

        // Bank 1 (profiles_2.bin v3)
        {
            auto macros = std::make_unique<std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>>();
            (*macros)[0].slotIndex = 0U;
            (*macros)[0].enabled = true;
            (*macros)[0].triggerVk = VK_F6;
            (*macros)[0].outputVk = VK_LBUTTON;
            (*macros)[0].mode = static_cast<uint8_t>(mask::core::MacroMode::RepeatNTimes);
            (*macros)[0].repeatCount = 25000U;
            (*macros)[0].reserved[0] = 1U;
            wcscpy_s((*macros)[0].name, L"Bank 2 Burst");

            const size_t profBytes = 8U + sizeof(*macros);
            auto buf = std::make_unique<uint8_t[]>(profBytes);
            const uint32_t hdr[2]{0x4D41534BU, 3U};
            std::memcpy(buf.get(), hdr, 8U);
            std::memcpy(buf.get() + 8U, macros->data(), sizeof(*macros));
            if (!writeBin(sDir1 + L"\\profiles_2.bin", buf.get(), profBytes)) return false;
        }

        RuleWorkspace ws{};
        if (!MigrateLegacyBinsToWorkspace(dir1, ws)) return false;

        // Verify .bin -> .bin.bak backup preservation
        if (GetFileAttributesW((sDir1 + L"\\profiles.bin").c_str()) != INVALID_FILE_ATTRIBUTES ||
            GetFileAttributesW((sDir1 + L"\\profiles.bin.bak").c_str()) == INVALID_FILE_ATTRIBUTES ||
            GetFileAttributesW((sDir1 + L"\\sequences.bin.bak").c_str()) == INVALID_FILE_ATTRIBUTES ||
            GetFileAttributesW((sDir1 + L"\\triggers.bin.bak").c_str()) == INVALID_FILE_ATTRIBUTES ||
            GetFileAttributesW((sDir1 + L"\\remaps.bin.bak").c_str()) == INVALID_FILE_ATTRIBUTES ||
            GetFileAttributesW((sDir1 + L"\\profiles_2.bin.bak").c_str()) == INVALID_FILE_ATTRIBUTES) {
            return false;
        }

        if (ws.profiles.size() != 2U ||
            ws.profiles[0].rules.size() != 5U ||
            ws.profiles[1].rules.size() != 1U) {
            return false;
        }

        const auto& r0 = ws.profiles[0].rules[0];
        const auto& r1 = ws.profiles[0].rules[1];
        const auto& r2 = ws.profiles[0].rules[2];
        const auto& r3 = ws.profiles[0].rules[3];
        const auto& r4 = ws.profiles[0].rules[4];
        const auto& rBank2 = ws.profiles[1].rules[0];

        if (r0.actions.empty() || r0.actions[0].repeatOutput.downMs != 0.0 ||
            std::abs(r0.actions[0].repeatOutput.upMs - 0.01) > 1e-6 ||
            r0.settings.jitter.mode != JitterMode::Exact ||
            r0.settings.jitter.percent != 0U ||
            !r0.actions[0].repeatOutput.jitterOverride.has_value() ||
            r0.actions[0].repeatOutput.jitterOverride->percent != 12U ||
            r1.trigger.mode != TriggerMode::Socd || r1.trigger.secondaryCodes.size() != 1U ||
            !r2.HasUntrustedCommands() ||
            r3.conditions.nodes.empty() ||
            r3.conditions.nodes[0].screenRoi.matchMode != RoiMatchMode::ColorMatch ||
            r3.conditions.nodes[0].screenRoi.matchRule != mask::core::ColorTriggerMatchRule::ZoneAverage ||
            r4.settings.layerGateMask != (1U << 2U) ||
            ws.ResolveDeviceDisplayName(r4.settings.deviceId) != "Wooting 60HE" ||
            rBank2.actions.empty() || rBank2.actions[0].repeatOutput.repeats != 25000U) {
            return false;
        }

        // Case 2: .bak fallback recovery when primary profiles.bin is corrupt
        {
            auto macros = std::make_unique<std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>>();
            (*macros)[0].triggerVk = VK_F8;
            (*macros)[0].outputVk = 'K';
            (*macros)[0].enabled = true;
            (*macros)[0].reserved[0] = 1U;
            wcscpy_s((*macros)[0].name, L"Recovered Bak");
            const size_t profBytes = 8U + sizeof(*macros);
            auto buf = std::make_unique<uint8_t[]>(profBytes);
            const uint32_t hdr[2]{0x4D41534BU, 2U};
            std::memcpy(buf.get(), hdr, 8U);
            std::memcpy(buf.get() + 8U, macros->data(), sizeof(*macros));
            if (!writeBin(sDir2 + L"\\profiles.bin.bak", buf.get(), profBytes)) return false;
            if (!writeBin(sDir2 + L"\\profiles.bin", "bad", 3U)) return false;

            RuleWorkspace recWs{};
            if (!MigrateLegacyBinsToWorkspace(dir2, recWs) ||
                recWs.profiles.empty() ||
                recWs.profiles[0].rules.empty() ||
                recWs.profiles[0].rules[0].name != "Recovered Bak") {
                return false;
            }
        }

        return true;
    } catch (...) {
        return false;
    }
}

} // namespace mask::profile_json_v3
