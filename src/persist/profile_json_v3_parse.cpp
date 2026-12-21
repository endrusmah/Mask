// Schema v3 JSON reader: JsonReader token methods, enum field parsing and the
// ConditionNode / ActionNode / RuleChain / Layer / RuleProfile object parsers.
// Split from profile_json_v3.cpp (read side only).

#include "profile_json_v3_internal.hpp"

namespace mask::profile_json_v3::json_internal {

namespace {

inline constexpr size_t   kMaxJsonNestingDepth = 48U;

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

} // namespace

// ---- JsonReader ----------------------------------------------------------------------

bool JsonReader::ConsumeNull() noexcept {
    SkipWs();
    if (src_.substr(pos_, 4U) == "null") {
        pos_ += 4U;
        return true;
    }
    return false;
}

bool JsonReader::ParseBool(bool& out) noexcept {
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

bool JsonReader::ParseString(std::string& out) {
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

bool JsonReader::ParseUint64(uint64_t& out) noexcept {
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

bool JsonReader::ParseInt64(int64_t& out) noexcept {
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

bool JsonReader::ParseDouble(double& out) noexcept {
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

bool JsonReader::ParseFloat(float& out) noexcept {
    double d = 0.0;
    if (!ParseDouble(d)) return false;
    out = static_cast<float>(d);
    return std::isfinite(out);
}

bool JsonReader::SkipValue(size_t depth) {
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

bool JsonReader::ParseHex4(uint32_t& out) noexcept {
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

bool JsonReader::ParseDigitsExact(uint64_t& out) noexcept {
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

bool JsonReader::ValidateAndAdvanceNumber() noexcept {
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

namespace {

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


} // namespace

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

} // namespace mask::profile_json_v3::json_internal
