// Human-readable node titles, card summaries and parameter value text.
// Plain English in sentence case, no engineering jargon.
//
// Card title = what the node does ("Mouse X1", "If key held", "Left click"); the category is shown
// by the card's icon, never spelled out. Card summary = one short readout ("128 times", "18.0 ms").

#include "graph/node_catalog.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <cwctype>

namespace mask::graph {
namespace {

std::wstring Lower(std::wstring s) {
    for (wchar_t& c : s) {
        c = static_cast<wchar_t>(std::towlower(c));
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
    return vk <= 0.0 ? std::wstring(L"Trigger key") : KeyDisplayName(static_cast<uint16_t>(vk));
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
    case 0x00: return L"None";
    case 0x01: return L"Left mouse";
    case 0x02: return L"Right mouse";
    case 0x03: return L"Break";
    case 0x04: return L"Middle mouse";
    case 0x05: return L"Mouse X1";
    case 0x06: return L"Mouse X2";
    case 0x08: return L"Backspace";
    case 0x09: return L"Tab";
    case 0x0C: return L"Clear";
    case 0x0D: return L"Enter";
    case 0x10: return L"Shift";
    case 0x11: return L"Ctrl";
    case 0x12: return L"Alt";
    case 0x13: return L"Pause";
    case 0x14: return L"Caps Lock";
    case 0x1B: return L"Esc";
    case 0x20: return L"Space";
    case 0x21: return L"Page Up";
    case 0x22: return L"Page Down";
    case 0x23: return L"End";
    case 0x24: return L"Home";
    case 0x25: return L"Left";
    case 0x26: return L"Up";
    case 0x27: return L"Right";
    case 0x28: return L"Down";
    case 0x2C: return L"Print Screen";
    case 0x2D: return L"Insert";
    case 0x2E: return L"Delete";
    case 0x2F: return L"Help";
    case 0x5B: return L"Left Win";
    case 0x5C: return L"Right Win";
    case 0x5D: return L"Menu";
    case 0x5F: return L"Sleep";
    case 0x6A: return L"Num *";
    case 0x6B: return L"Num +";
    case 0x6C: return L"Num Enter";
    case 0x6D: return L"Num -";
    case 0x6E: return L"Num .";
    case 0x6F: return L"Num /";
    case 0x90: return L"Num Lock";
    case 0x91: return L"Scroll Lock";
    case 0xA0: return L"Left Shift";
    case 0xA1: return L"Right Shift";
    case 0xA2: return L"Left Ctrl";
    case 0xA3: return L"Right Ctrl";
    case 0xA4: return L"Left Alt";
    case 0xA5: return L"Right Alt";
    case 0xA6: return L"Browser Back";
    case 0xA7: return L"Browser Forward";
    case 0xA8: return L"Browser Refresh";
    case 0xA9: return L"Browser Stop";
    case 0xAA: return L"Browser Search";
    case 0xAB: return L"Browser Favorites";
    case 0xAC: return L"Browser Home";
    case 0xAD: return L"Mute";
    case 0xAE: return L"Volume Down";
    case 0xAF: return L"Volume Up";
    case 0xB0: return L"Next Track";
    case 0xB1: return L"Previous Track";
    case 0xB2: return L"Stop Media";
    case 0xB3: return L"Play / Pause";
    case 0xB4: return L"Mail";
    case 0xB5: return L"Media Select";
    case 0xB6: return L"App 1";
    case 0xB7: return L"App 2";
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
        std::swprintf(buf, 24, L"Num %u", static_cast<unsigned>(vk - 0x60));
        return buf;
    }
    std::swprintf(buf, 24, L"Key %u", static_cast<unsigned>(vk));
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
    switch (n.kind) {
    case NodeKind::MouseTrigger:
        return KeyDisplayName(static_cast<uint16_t>(ParamNum(n, p::MouseTrigger::Button))) +
               (ParamNum(n, p::MouseTrigger::Button) < 5.0 ? L" button" : L"");
    case NodeKind::KeyTrigger:
        return Param(n, p::KeyTrigger::Key) + L" key";
    case NodeKind::ColorMatch:
        return Opt(n, p::ColorMatch::Detect) == static_cast<int>(DetectOpt::ColorChanged) ? L"Color changes" : L"Color appears";
    case NodeKind::TimerInterval:
        return L"Timer";
    case NodeKind::InputIntercept:
        return L"Catch " + Param(n, p::InputIntercept::Key);
    case NodeKind::AudioLevel:
        return L"Sound level";

    case NodeKind::IfElse: {
        std::wstring check = Param(n, p::IfElse::Check);
        if (!check.empty()) {
            check[0] = static_cast<wchar_t>(std::towlower(check[0]));
        }
        return (ParamNum(n, p::IfElse::Negate) != 0.0 ? L"If not: " : L"If ") + check;
    }
    case NodeKind::WhileHeld:
        return L"While held";
    case NodeKind::LoopCount:
        return L"Repeat";
    case NodeKind::StateGate:
        switch (static_cast<GateOpOpt>(Opt(n, p::StateGate::Op))) {
        case GateOpOpt::Toggle:    return L"Toggle switch";
        case GateOpOpt::SetOn:     return L"Turn switch on";
        case GateOpOpt::SetOff:    return L"Turn switch off";
        case GateOpOpt::PassIfOn:  return L"If switch is on";
        case GateOpOpt::PassIfOff: return L"If switch is off";
        }
        return L"Switch";
    case NodeKind::RandomChance:
        return L"Random chance";
    case NodeKind::Cooldown:
        return L"Cooldown";

    case NodeKind::MouseClick: {
        const std::wstring button = Lower(Param(n, p::MouseClick::Button));
        switch (static_cast<ClickActionOpt>(Opt(n, p::MouseClick::Action))) {
        case ClickActionOpt::Press:   return L"Press " + button + L" button";
        case ClickActionOpt::Release: return L"Release " + button + L" button";
        case ClickActionOpt::Double:  return L"Double " + button + L" click";
        default: break;
        }
        std::wstring t = Param(n, p::MouseClick::Button) + L" click";
        return t;
    }
    case NodeKind::Keystroke: {
        const auto mode = static_cast<KeyModeOpt>(Opt(n, p::Keystroke::Mode));
        const wchar_t* verb = mode == KeyModeOpt::Press   ? L"Press "
                            : mode == KeyModeOpt::Release ? L"Release "
                            : mode == KeyModeOpt::Tap     ? L"Tap "
                                                          : L"Hold ";
        return verb + Param(n, p::Keystroke::Key);
    }
    case NodeKind::MouseMove:
        return Opt(n, p::MouseMove::Mode) == static_cast<int>(MoveModeOpt::Absolute) ? L"Move mouse to" : L"Move mouse by";
    case NodeKind::MouseScroll:
        return L"Scroll " + Lower(Param(n, p::MouseScroll::Direction));
    case NodeKind::Delay:
        return L"Wait";
    case NodeKind::WaitForColor:
        return L"Wait for color";
    case NodeKind::WarpToMonitor:
        return L"Jump to " + Param(n, p::WarpToMonitor::Monitor);
    case NodeKind::LaunchApp:
        return L"Launch app";
    case NodeKind::RunCommand:
        return L"Run command";

    case NodeKind::SwitchLayer:
        return L"Switch to layer " + Num(ParamNum(n, p::SwitchLayer::Layer));
    case NodeKind::ToggleFlow:
        switch (static_cast<FlowOpOpt>(Opt(n, p::ToggleFlow::Op))) {
        case FlowOpOpt::Enable:  return L"Enable flow";
        case FlowOpOpt::Disable: return L"Disable flow";
        default:                 return L"Toggle flow";
        }
    case NodeKind::StopHalt:
        switch (static_cast<StopScopeOpt>(Opt(n, p::StopHalt::Scope))) {
        case StopScopeOpt::EntireFlow: return L"Stop this flow";
        case StopScopeOpt::AllFlows:   return L"Stop everything";
        default:                       return L"Stop this branch";
        }
    }
    return d.paletteName;
}

std::wstring NodeSummary(const GraphNode& n) {
    switch (n.kind) {
    case NodeKind::MouseTrigger: {
        std::wstring s = Param(n, p::MouseTrigger::Mode);
        if (ParamNum(n, p::MouseTrigger::Suppress) != 0.0) {
            s += L" \u00B7 input blocked";
        }
        return s;
    }
    case NodeKind::KeyTrigger: {
        std::wstring s = Param(n, p::KeyTrigger::Mode);
        if (ParamNum(n, p::KeyTrigger::Suppress) != 0.0) {
            s += L" \u00B7 input blocked";
        }
        return s;
    }
    case NodeKind::ColorMatch:
        return ColorReadout(n, p::ColorMatch::TargetColor, p::ColorMatch::Tolerance);
    case NodeKind::TimerInterval:
        return L"Every " + Param(n, p::TimerInterval::IntervalMs);
    case NodeKind::InputIntercept:
        return (ParamNum(n, p::InputIntercept::Suppress) != 0.0 ? std::wstring(L"Blocked") : std::wstring(L"Passed on"))
               + L" \u00B7 layer " + Num(ParamNum(n, p::InputIntercept::Layer));
    case NodeKind::AudioLevel:
        return L"Louder than " + Param(n, p::AudioLevel::ThresholdDb);

    case NodeKind::IfElse:
        switch (static_cast<IfCheckOpt>(Opt(n, p::IfElse::Check))) {
        case IfCheckOpt::KeyHeld:      return KeyOrTrigger(n, p::IfElse::Key);
        case IfCheckOpt::ColorMatches: return ColorReadout(n, p::IfElse::TargetColor, p::IfElse::Tolerance);
        case IfCheckOpt::LayerIs:      return Param(n, p::IfElse::Layer);
        case IfCheckOpt::StateGateIs:  return Param(n, p::IfElse::GateName);
        case IfCheckOpt::FlowActive:   return L"Flow " + Param(n, p::IfElse::FlowRef);
        case IfCheckOpt::RandomChance: return Param(n, p::IfElse::Chance);
        }
        return {};
    case NodeKind::WhileHeld:
        return KeyOrTrigger(n, p::WhileHeld::Key);
    case NodeKind::LoopCount:
        if (ParamNum(n, p::LoopCount::Infinite) != 0.0) {
            return L"Forever";
        }
        return Count(ParamNum(n, p::LoopCount::Times), L"Once", L"times");
    case NodeKind::StateGate:
        return Param(n, p::StateGate::Name);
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
            return L"Until released";
        }
        return Count(times, L"Once", L"times");
    }
    case NodeKind::Keystroke: {
        const auto mode = static_cast<KeyModeOpt>(Opt(n, p::Keystroke::Mode));
        switch (mode) {
        case KeyModeOpt::Tap: {
            const double times = ParamNum(n, p::Keystroke::Times);
            if (times > 1.0) {
                return Count(times, L"Once", L"times") + L" \u00B7 " + Param(n, p::Keystroke::HoldMs);
            }
            return Param(n, p::Keystroke::HoldMs);
        }
        case KeyModeOpt::HoldFor:       return Param(n, p::Keystroke::HoldMs);
        case KeyModeOpt::Press:         return L"Stays down";
        case KeyModeOpt::Release:       return L"Lets go";
        case KeyModeOpt::FollowTrigger: return L"While trigger is held";
        }
        return {};
    }
    case NodeKind::MouseMove:
        if (Opt(n, p::MouseMove::Mode) == static_cast<int>(MoveModeOpt::Absolute)) {
            return Num(ParamNum(n, p::MouseMove::AbsX)) + L", " + Num(ParamNum(n, p::MouseMove::AbsY)) + L" px";
        }
        return Signed(ParamNum(n, p::MouseMove::Dx)) + L", " + Signed(ParamNum(n, p::MouseMove::Dy)) + L" px";
    case NodeKind::MouseScroll:
        return Count(ParamNum(n, p::MouseScroll::Ticks), L"1 tick", L"ticks");
    case NodeKind::Delay:
        return Param(n, p::Delay::Ms) + Jitter(n, p::Delay::Jitter);
    case NodeKind::WaitForColor:
        return ColorReadout(n, p::WaitForColor::TargetColor, p::WaitForColor::Tolerance) + L" \u00B7 " +
               Param(n, p::WaitForColor::TimeoutMs);
    case NodeKind::WarpToMonitor:
        return Param(n, p::WarpToMonitor::Placement);
    case NodeKind::LaunchApp: {
        std::wstring path = Param(n, p::LaunchApp::Path);
        const size_t slash = path.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            path = path.substr(slash + 1U); // File name reads best on a card
        }
        return path.empty() ? std::wstring(L"No program chosen") : path;
    }
    case NodeKind::RunCommand: {
        const std::wstring cmd = Param(n, p::RunCommand::Command);
        return cmd.empty() ? std::wstring(L"No command set") : cmd;
    }

    case NodeKind::SwitchLayer:
        return Param(n, p::SwitchLayer::Mode);
    case NodeKind::ToggleFlow:
        return ParamNum(n, p::ToggleFlow::Target) > 0.0 ? L"Flow " + Param(n, p::ToggleFlow::Target)
                                                         : std::wstring(L"No flow chosen");
    case NodeKind::StopHalt:
        return {};
    }
    return {};
}

} // namespace mask::graph
