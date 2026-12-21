// Schema v3 JSON writer: locale-independent primitives and the ConditionNode / ActionNode /
// RuleChain / RuleProfile serializers. Split from profile_json_v3.cpp (write side only).

#include "profile_json_v3_internal.hpp"

namespace mask::profile_json_v3::json_internal {

namespace {

void AppendBool(std::string& out, bool v) {
    out.append(v ? "true" : "false");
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

template <typename EnumT, size_t N>
[[nodiscard]] const char* EnumToStr(EnumT val, const std::pair<EnumT, const char*> (&tbl)[N]) noexcept {
    for (const auto& e : tbl) {
        if (e.first == val) return e.second;
    }
    return tbl[0].second;
}

} // namespace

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

void AppendUint(std::string& out, uint64_t v) {
    char buf[32]{};
    const auto res = std::to_chars(buf, buf + sizeof(buf), v);
    if (res.ec == std::errc{}) {
        out.append(buf, static_cast<size_t>(res.ptr - buf));
    } else {
        out.push_back('0');
    }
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

} // namespace mask::profile_json_v3::json_internal
