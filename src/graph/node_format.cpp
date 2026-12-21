// Human-readable node titles, card summaries and parameter value text.
// Plain English, uppercase on cards, no engineering jargon.
//
// Card title = "<PREFIX>: <WHAT>" ("TRIGGER: MOUSE X1", "BRANCH: IF KEY HELD", "ACTION: CLICK LMB");
// card summary = one short readout ("128 TIMES", "18.0 ms", "L-SHIFT"). Units stay lowercase.

#include "graph/node_catalog.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <cwctype>

namespace mask::graph {
namespace {

std::wstring Upper(std::wstring s) {
    for (wchar_t& c : s) {
        c = static_cast<wchar_t>(std::towupper(c));
    }
    return s;
}

/// UTF-8 -> UTF-16 (invalid sequences become U+FFFD). No Windows dependency.
std::wstring Widen(const std::string& s) {
    std::wstring out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const auto b0 = static_cast<unsigned char>(s[i]);
        uint32_t cp = 0xFFFDU;
        size_t len = 1;
        if (b0 < 0x80U) {
            cp = b0;
        } else if ((b0 & 0xE0U) == 0xC0U) {
            len = 2;
        } else if ((b0 & 0xF0U) == 0xE0U) {
            len = 3;
        } else if ((b0 & 0xF8U) == 0xF0U) {
            len = 4;
        }
        if (len > 1) {
            if (i + len > s.size()) {
                len = 1;
            } else {
                cp = b0 & (0x7FU >> len);
                for (size_t k = 1; k < len; ++k) {
                    const auto b = static_cast<unsigned char>(s[i + k]);
                    if ((b & 0xC0U) != 0x80U) {
                        cp = 0xFFFDU;
                        len = 1;
                        break;
                    }
                    cp = (cp << 6) | (b & 0x3FU);
                }
            }
        }
        i += len;
        if (cp >= 0x10000U && cp <= 0x10FFFFU) {
            cp -= 0x10000U;
            out.push_back(static_cast<wchar_t>(0xD800U + (cp >> 10)));
            out.push_back(static_cast<wchar_t>(0xDC00U + (cp & 0x3FFU)));
        } else {
            out.push_back(static_cast<wchar_t>(cp > 0x10FFFFU ? 0xFFFDU : cp));
        }
    }
    return out;
}

const wchar_t* OptionLabel(const ParamDesc& pd, double value) {
    for (uint8_t i = 0; i < pd.optionCount; ++i) {
        if (static_cast<double>(pd.options[i].value) == value) {
            return pd.options[i].label;
        }
    }
    return L"?";
}

std::wstring Ms(double ms) {
    wchar_t buf[48];
    if (ms <= 0.0) {
        return L"0 ms";
    }
    if (ms < 1.0) {
        std::swprintf(buf, 48, L"%.3f ms", ms);
    } else if (ms < 100.0) {
        std::swprintf(buf, 48, L"%.1f ms", ms);
    } else if (ms < 10000.0) {
        std::swprintf(buf, 48, L"%.0f ms", ms);
    } else if (ms < 600000.0) {
        std::swprintf(buf, 48, L"%.1f s", ms / 1000.0);
    } else {
        std::swprintf(buf, 48, L"%.1f min", ms / 60000.0);
    }
    return buf;
}

std::wstring Count(double n, const wchar_t* one, const wchar_t* many) {
    wchar_t buf[48];
    if (n == 1.0) {
        return one;
    }
    std::swprintf(buf, 48, L"%.0f %s", n, many);
    return buf;
}

std::wstring Num(double v) {
    wchar_t buf[32];
    std::swprintf(buf, 32, L"%.0f", v);
    return buf;
}

std::wstring Signed(double v) {
    wchar_t buf[32];
    std::swprintf(buf, 32, L"%+.0f", v);
    return buf;
}

ParamValue ValueOf(const GraphNode& n, uint16_t idx) {
    const NodeDesc& d = Describe(n.kind);
    if (idx < n.params.size()) {
        return n.params[idx];
    }
    if (idx < d.paramCount) {
        return ParamValue{d.params[idx].def, d.params[idx].defText != nullptr ? d.params[idx].defText : ""};
    }
    return {};
}

std::wstring Param(const GraphNode& n, uint16_t idx) {
    const NodeDesc& d = Describe(n.kind);
    if (idx >= d.paramCount) {
        return {};
    }
    return FormatParamValue(d, idx, ValueOf(n, idx));
}

int Opt(const GraphNode& n, uint16_t idx) {
    return static_cast<int>(ParamNum(n, idx));
}

std::wstring Jitter(const GraphNode& n, uint16_t idx) {
    const double j = ParamNum(n, idx);
    if (j <= 0.0) {
        return {};
    }
    wchar_t buf[24];
    std::swprintf(buf, 24, L" \u00B1%.0f%%", j);
    return buf;
}

std::wstring KeyOrTrigger(const GraphNode& n, uint16_t idx) {
    const double vk = ParamNum(n, idx);
    return vk <= 0.0 ? std::wstring(L"TRIGGER KEY") : KeyDisplayName(static_cast<uint16_t>(vk));
}

std::wstring ColorReadout(const GraphNode& n, uint16_t color, uint16_t tolerance) {
    return Param(n, color) + L" \u00B1" + Num(ParamNum(n, tolerance));
}

std::wstring Units(double v, const wchar_t* unit, const wchar_t* fmt) {
    wchar_t buf[64];
    std::swprintf(buf, 64, fmt, v);
    std::wstring s = buf;
    if (unit != nullptr && *unit != L'\0') {
        if (std::wcscmp(unit, L"%") != 0) {
            s += L' ';
        }
        s += unit;
    }
    return s;
}

} // namespace

std::wstring KeyDisplayName(uint16_t vk) {
    switch (vk) {
    case 0x00: return L"NONE";
    case 0x01: return L"LMB";
    case 0x02: return L"RMB";
    case 0x03: return L"BREAK";
    case 0x04: return L"MMB";
    case 0x05: return L"MOUSE X1";
    case 0x06: return L"MOUSE X2";
    case 0x08: return L"BACKSPACE";
    case 0x09: return L"TAB";
    case 0x0C: return L"CLEAR";
    case 0x0D: return L"ENTER";
    case 0x10: return L"SHIFT";
    case 0x11: return L"CTRL";
    case 0x12: return L"ALT";
    case 0x13: return L"PAUSE";
    case 0x14: return L"CAPS LOCK";
    case 0x1B: return L"ESC";
    case 0x20: return L"SPACE";
    case 0x21: return L"PAGE UP";
    case 0x22: return L"PAGE DOWN";
    case 0x23: return L"END";
    case 0x24: return L"HOME";
    case 0x25: return L"LEFT";
    case 0x26: return L"UP";
    case 0x27: return L"RIGHT";
    case 0x28: return L"DOWN";
    case 0x2C: return L"PRINT SCREEN";
    case 0x2D: return L"INSERT";
    case 0x2E: return L"DELETE";
    case 0x2F: return L"HELP";
    case 0x5B: return L"L-WIN";
    case 0x5C: return L"R-WIN";
    case 0x5D: return L"MENU";
    case 0x5F: return L"SLEEP";
    case 0x6A: return L"NUM *";
    case 0x6B: return L"NUM +";
    case 0x6C: return L"NUM ENTER";
    case 0x6D: return L"NUM -";
    case 0x6E: return L"NUM .";
    case 0x6F: return L"NUM /";
    case 0x90: return L"NUM LOCK";
    case 0x91: return L"SCROLL LOCK";
    case 0xA0: return L"L-SHIFT";
    case 0xA1: return L"R-SHIFT";
    case 0xA2: return L"L-CTRL";
    case 0xA3: return L"R-CTRL";
    case 0xA4: return L"L-ALT";
    case 0xA5: return L"R-ALT";
    case 0xA6: return L"BROWSER BACK";
    case 0xA7: return L"BROWSER FORWARD";
    case 0xA8: return L"BROWSER REFRESH";
    case 0xA9: return L"BROWSER STOP";
    case 0xAA: return L"BROWSER SEARCH";
    case 0xAB: return L"BROWSER FAVORITES";
    case 0xAC: return L"BROWSER HOME";
    case 0xAD: return L"MUTE";
    case 0xAE: return L"VOLUME DOWN";
    case 0xAF: return L"VOLUME UP";
    case 0xB0: return L"NEXT TRACK";
    case 0xB1: return L"PREVIOUS TRACK";
    case 0xB2: return L"STOP MEDIA";
    case 0xB3: return L"PLAY / PAUSE";
    case 0xB4: return L"MAIL";
    case 0xB5: return L"MEDIA SELECT";
    case 0xB6: return L"APP 1";
    case 0xB7: return L"APP 2";
    case 0xBA: return L";";
    case 0xBB: return L"=";
    case 0xBC: return L",";
    case 0xBD: return L"-";
    case 0xBE: return L".";
    case 0xBF: return L"/";
    case 0xC0: return L"`";
    case 0xDB: return L"[";
    case 0xDC: return L"\\";
    case 0xDD: return L"]";
    case 0xDE: return L"'";
    case 0xE2: return L"< >";
    default: break;
    }
    wchar_t buf[24];
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) {
        buf[0] = static_cast<wchar_t>(vk);
        buf[1] = L'\0';
        return buf;
    }
    if (vk >= 0x70 && vk <= 0x87) {
        std::swprintf(buf, 24, L"F%u", static_cast<unsigned>(vk - 0x70 + 1));
        return buf;
    }
    if (vk >= 0x60 && vk <= 0x69) {
        std::swprintf(buf, 24, L"NUM %u", static_cast<unsigned>(vk - 0x60));
        return buf;
    }
    std::swprintf(buf, 24, L"KEY %u", static_cast<unsigned>(vk));
    return buf;
}

std::wstring NodeDisplayId(NodeId id) {
    wchar_t buf[16];
    std::swprintf(buf, 16, L"%02u", static_cast<unsigned>(id));
    return buf;
}

std::wstring FormatParamValue(const NodeDesc& desc, uint16_t idx, const ParamValue& value) {
    if (idx >= desc.paramCount) {
        return {};
    }
    const ParamDesc& pd = desc.params[idx];
    wchar_t buf[96];
    switch (pd.type) {
    case ParamType::Bool:
        return value.num != 0.0 ? L"On" : L"Off";
    case ParamType::Enum:
        return OptionLabel(pd, value.num);
    case ParamType::Key:
        return KeyDisplayName(static_cast<uint16_t>(std::clamp(value.num, 0.0, 65535.0)));
    case ParamType::Color:
        std::swprintf(buf, 96, L"#%06X", static_cast<unsigned>(std::clamp(value.num, 0.0, 16777215.0)));
        return buf;
    case ParamType::Monitor:
        std::swprintf(buf, 96, L"Monitor %d", static_cast<int>(value.num) + 1);
        return buf;
    case ParamType::Layer:
        std::swprintf(buf, 96, L"L%d", static_cast<int>(value.num));
        return buf;
    case ParamType::NodeRef:
        if (value.num <= 0.0) {
            return L"None";
        }
        return L"#" + NodeDisplayId(static_cast<NodeId>(value.num));
    case ParamType::Device:
        return (value.text.empty() || value.text == "any") ? std::wstring(L"All devices") : Widen(value.text);
    case ParamType::Text:
    case ParamType::Path:
        return Widen(value.text);
    case ParamType::Float:
        if (pd.unit != nullptr && std::wcscmp(pd.unit, L"ms") == 0) {
            return Ms(value.num);
        }
        return Units(value.num, pd.unit, std::fabs(value.num - std::round(value.num)) < 1e-9 && std::fabs(value.num) >= 100.0
                                             ? L"%.0f" : L"%.1f");
    case ParamType::Int:
        return Units(value.num, pd.unit, L"%.0f");
    }
    return {};
}

std::wstring NodeTitle(const GraphNode& n) {
    const NodeDesc& d = Describe(n.kind);
    std::wstring t = d.titlePrefix;
    t += L": ";
    switch (n.kind) {
    case NodeKind::MouseTrigger:
        t += L"MOUSE " + Upper(Param(n, p::MouseTrigger::Button));
        break;
    case NodeKind::KeyTrigger:
        t += L"KEY " + Param(n, p::KeyTrigger::Key);
        break;
    case NodeKind::ColorMatch:
        t += Opt(n, p::ColorMatch::Detect) == static_cast<int>(DetectOpt::ColorChanged) ? L"COLOR CHANGE" : L"COLOR MATCH";
        break;
    case NodeKind::TimerInterval:
        t += L"TIMER";
        break;
    case NodeKind::InputIntercept:
        t += Param(n, p::InputIntercept::Key);
        break;
    case NodeKind::AudioLevel:
        t += L"SOUND LEVEL";
        break;

    case NodeKind::IfElse:
        t += L"IF ";
        if (ParamNum(n, p::IfElse::Negate) != 0.0) {
            t += L"NOT ";
        }
        t += Upper(Param(n, p::IfElse::Check));
        break;
    case NodeKind::WhileHeld:
        t += L"WHILE HELD";
        break;
    case NodeKind::LoopCount:
        t += L"REPEAT";
        break;
    case NodeKind::StateGate:
        switch (static_cast<GateOpOpt>(Opt(n, p::StateGate::Op))) {
        case GateOpOpt::Toggle:    t += L"TOGGLE GATE"; break;
        case GateOpOpt::SetOn:     t += L"GATE ON"; break;
        case GateOpOpt::SetOff:    t += L"GATE OFF"; break;
        case GateOpOpt::PassIfOn:  t += L"IF GATE ON"; break;
        case GateOpOpt::PassIfOff: t += L"IF GATE OFF"; break;
        default:                   t += L"GATE"; break;
        }
        break;
    case NodeKind::RandomChance:
        t += L"RANDOM";
        break;
    case NodeKind::Cooldown:
        t += L"ONCE PER";
        break;

    case NodeKind::MouseClick: {
        const auto action = static_cast<ClickActionOpt>(Opt(n, p::MouseClick::Action));
        const wchar_t* verb = action == ClickActionOpt::Press     ? L"PRESS "
                            : action == ClickActionOpt::Release   ? L"RELEASE "
                            : action == ClickActionOpt::Double    ? L"DOUBLE CLICK "
                                                                  : L"CLICK ";
        t += verb + Param(n, p::MouseClick::Button);
        break;
    }
    case NodeKind::Keystroke: {
        const auto mode = static_cast<KeyModeOpt>(Opt(n, p::Keystroke::Mode));
        const wchar_t* verb = mode == KeyModeOpt::Press   ? L"PRESS "
                            : mode == KeyModeOpt::Release ? L"RELEASE "
                            : mode == KeyModeOpt::Tap     ? L"TAP "
                                                          : L"HOLD ";
        t += verb + Param(n, p::Keystroke::Key);
        break;
    }
    case NodeKind::MouseMove:
        t += Opt(n, p::MouseMove::Mode) == static_cast<int>(MoveModeOpt::Absolute) ? L"MOVE MOUSE TO" : L"MOVE MOUSE";
        break;
    case NodeKind::MouseScroll:
        t += L"SCROLL " + Upper(Param(n, p::MouseScroll::Direction));
        break;
    case NodeKind::Delay:
        t += L"DELAY";
        break;
    case NodeKind::WaitForColor:
        t += L"FOR COLOR";
        break;
    case NodeKind::WarpToMonitor:
        t += L"WARP TO " + Upper(Param(n, p::WarpToMonitor::Monitor));
        break;
    case NodeKind::LaunchApp:
        t += L"LAUNCH APP";
        break;
    case NodeKind::RunCommand:
        t += L"RUN COMMAND";
        break;

    case NodeKind::SwitchLayer:
        t += L"LAYER " + Param(n, p::SwitchLayer::Layer);
        break;
    case NodeKind::ToggleFlow:
        switch (static_cast<FlowOpOpt>(Opt(n, p::ToggleFlow::Op))) {
        case FlowOpOpt::Enable:  t += L"ENABLE FLOW"; break;
        case FlowOpOpt::Disable: t += L"DISABLE FLOW"; break;
        default:                 t += L"TOGGLE FLOW"; break;
        }
        break;
    case NodeKind::StopHalt:
        switch (static_cast<StopScopeOpt>(Opt(n, p::StopHalt::Scope))) {
        case StopScopeOpt::EntireFlow: t += L"STOP FLOW"; break;
        case StopScopeOpt::AllFlows:   t += L"STOP ALL"; break;
        default:                       t += L"STOP BRANCH"; break;
        }
        break;
    default:
        t += Upper(d.paletteName);
        break;
    }
    return t;
}

std::wstring NodeSummary(const GraphNode& n) {
    switch (n.kind) {
    case NodeKind::MouseTrigger: {
        std::wstring s = Upper(Param(n, p::MouseTrigger::Mode));
        if (ParamNum(n, p::MouseTrigger::Suppress) != 0.0) {
            s += L" \u00B7 BLOCKED";
        }
        return s;
    }
    case NodeKind::KeyTrigger: {
        std::wstring s = Upper(Param(n, p::KeyTrigger::Mode));
        if (ParamNum(n, p::KeyTrigger::Suppress) != 0.0) {
            s += L" \u00B7 BLOCKED";
        }
        return s;
    }
    case NodeKind::ColorMatch:
        return ColorReadout(n, p::ColorMatch::TargetColor, p::ColorMatch::Tolerance);
    case NodeKind::TimerInterval:
        return L"EVERY " + Param(n, p::TimerInterval::IntervalMs);
    case NodeKind::InputIntercept:
        return (ParamNum(n, p::InputIntercept::Suppress) != 0.0 ? std::wstring(L"BLOCK") : std::wstring(L"PASS"))
               + L" ON " + Param(n, p::InputIntercept::Layer);
    case NodeKind::AudioLevel:
        return L"LOUDER THAN " + Param(n, p::AudioLevel::ThresholdDb);

    case NodeKind::IfElse:
        switch (static_cast<IfCheckOpt>(Opt(n, p::IfElse::Check))) {
        case IfCheckOpt::KeyHeld:      return KeyOrTrigger(n, p::IfElse::Key);
        case IfCheckOpt::ColorMatches: return ColorReadout(n, p::IfElse::TargetColor, p::IfElse::Tolerance);
        case IfCheckOpt::LayerIs:      return Param(n, p::IfElse::Layer);
        case IfCheckOpt::StateGateIs:  return Upper(Param(n, p::IfElse::GateName));
        case IfCheckOpt::FlowActive:   return L"FLOW " + Param(n, p::IfElse::FlowRef);
        case IfCheckOpt::RandomChance: return Param(n, p::IfElse::Chance);
        }
        return {};
    case NodeKind::WhileHeld:
        return KeyOrTrigger(n, p::WhileHeld::Key);
    case NodeKind::LoopCount:
        if (ParamNum(n, p::LoopCount::Infinite) != 0.0) {
            return L"FOREVER";
        }
        return Count(ParamNum(n, p::LoopCount::Times), L"ONCE", L"TIMES");
    case NodeKind::StateGate:
        return Upper(Param(n, p::StateGate::Name));
    case NodeKind::RandomChance:
        return Param(n, p::RandomChance::Percent);
    case NodeKind::Cooldown:
        return Param(n, p::Cooldown::DurationMs);

    case NodeKind::MouseClick: {
        const auto action = static_cast<ClickActionOpt>(Opt(n, p::MouseClick::Action));
        if (action == ClickActionOpt::Press || action == ClickActionOpt::Release) {
            return {};
        }
        const double times = ParamNum(n, p::MouseClick::Times);
        if (times <= 0.0) {
            return L"UNTIL RELEASED";
        }
        return Count(times, L"ONCE", L"TIMES");
    }
    case NodeKind::Keystroke: {
        const auto mode = static_cast<KeyModeOpt>(Opt(n, p::Keystroke::Mode));
        switch (mode) {
        case KeyModeOpt::Tap: {
            const double times = ParamNum(n, p::Keystroke::Times);
            if (times > 1.0) {
                return Count(times, L"ONCE", L"TIMES") + L" \u00B7 " + Param(n, p::Keystroke::HoldMs);
            }
            return Param(n, p::Keystroke::HoldMs);
        }
        case KeyModeOpt::HoldFor:       return Param(n, p::Keystroke::HoldMs);
        case KeyModeOpt::Press:         return L"KEY DOWN";
        case KeyModeOpt::Release:       return L"KEY UP";
        case KeyModeOpt::FollowTrigger: return L"WHILE TRIGGER HELD";
        }
        return {};
    }
    case NodeKind::MouseMove:
        if (Opt(n, p::MouseMove::Mode) == static_cast<int>(MoveModeOpt::Absolute)) {
            return Num(ParamNum(n, p::MouseMove::AbsX)) + L", " + Num(ParamNum(n, p::MouseMove::AbsY)) + L" px";
        }
        return Signed(ParamNum(n, p::MouseMove::Dx)) + L", " + Signed(ParamNum(n, p::MouseMove::Dy)) + L" px";
    case NodeKind::MouseScroll:
        return Count(ParamNum(n, p::MouseScroll::Ticks), L"1 TICK", L"TICKS");
    case NodeKind::Delay:
        return Param(n, p::Delay::Ms) + Jitter(n, p::Delay::Jitter);
    case NodeKind::WaitForColor:
        return ColorReadout(n, p::WaitForColor::TargetColor, p::WaitForColor::Tolerance) + L" \u00B7 " +
               Param(n, p::WaitForColor::TimeoutMs);
    case NodeKind::WarpToMonitor:
        return Upper(Param(n, p::WarpToMonitor::Placement));
    case NodeKind::LaunchApp: {
        std::wstring path = Param(n, p::LaunchApp::Path);
        const size_t slash = path.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            path = path.substr(slash + 1U); // File name reads best on a card
        }
        return path.empty() ? std::wstring(L"NO PROGRAM SET") : path;
    }
    case NodeKind::RunCommand: {
        const std::wstring cmd = Param(n, p::RunCommand::Command);
        return cmd.empty() ? std::wstring(L"NO COMMAND SET") : cmd;
    }

    case NodeKind::SwitchLayer:
        return Upper(Param(n, p::SwitchLayer::Mode));
    case NodeKind::ToggleFlow:
        return ParamNum(n, p::ToggleFlow::Target) > 0.0 ? L"FLOW " + Param(n, p::ToggleFlow::Target)
                                                         : std::wstring(L"NO FLOW SET");
    case NodeKind::StopHalt:
        return {};
    }
    return {};
}

} // namespace mask::graph
