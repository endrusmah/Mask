// Human-readable node titles, card summaries and parameter value text.
// Plain English, uppercase on cards, no engineering jargon.

#include "graph/node_catalog.hpp"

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

std::wstring Widen(const std::string& s) {
    std::wstring out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<wchar_t>(c));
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
    if (ms < 1.0) {
        std::swprintf(buf, 48, L"%.3f ms", ms);
    } else if (ms < 100.0) {
        std::swprintf(buf, 48, L"%.1f ms", ms);
    } else if (ms < 10000.0) {
        std::swprintf(buf, 48, L"%.0f ms", ms);
    } else {
        std::swprintf(buf, 48, L"%.1f s", ms / 1000.0);
    }
    return buf;
}

std::wstring Param(const GraphNode& n, uint16_t idx) {
    const NodeDesc& d = Describe(n.kind);
    if (idx >= d.paramCount) {
        return {};
    }
    ParamValue v = idx < n.params.size() ? n.params[idx] : ParamValue{d.params[idx].def, d.params[idx].defText ? d.params[idx].defText : ""};
    return FormatParamValue(d, idx, v);
}

} // namespace

std::wstring KeyDisplayName(uint16_t vk) {
    switch (vk) {
    case 0x00: return L"NONE";
    case 0x01: return L"LMB";
    case 0x02: return L"RMB";
    case 0x04: return L"MMB";
    case 0x05: return L"MOUSE X1";
    case 0x06: return L"MOUSE X2";
    case 0x08: return L"BACKSPACE";
    case 0x09: return L"TAB";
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
    case 0x2D: return L"INSERT";
    case 0x2E: return L"DELETE";
    case 0x5B: return L"L-WIN";
    case 0x5C: return L"R-WIN";
    case 0xA0: return L"L-SHIFT";
    case 0xA1: return L"R-SHIFT";
    case 0xA2: return L"L-CTRL";
    case 0xA3: return L"R-CTRL";
    case 0xA4: return L"L-ALT";
    case 0xA5: return L"R-ALT";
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
    std::swprintf(buf, 24, L"KEY 0x%02X", static_cast<unsigned>(vk));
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
        return KeyDisplayName(static_cast<uint16_t>(value.num));
    case ParamType::Color:
        std::swprintf(buf, 96, L"#%06X", static_cast<unsigned>(value.num));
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
        std::swprintf(buf, 96, L"%.1f%s%s", value.num, pd.unit ? L" " : L"", pd.unit ? pd.unit : L"");
        return buf;
    case ParamType::Int:
        std::swprintf(buf, 96, L"%.0f%s%s", value.num, pd.unit ? L" " : L"", pd.unit ? pd.unit : L"");
        return buf;
    }
    return {};
}

std::wstring NodeTitle(const GraphNode& n) {
    const NodeDesc& d = Describe(n.kind);
    std::wstring t = d.titlePrefix;
    t += L": ";
    switch (n.kind) {
    case NodeKind::MouseTrigger: t += L"MOUSE " + Upper(Param(n, p::MouseTrigger::Button)); break;
    case NodeKind::KeyTrigger:   t += L"KEY " + Param(n, p::KeyTrigger::Key); break;
    case NodeKind::InputIntercept: t += Param(n, p::InputIntercept::Key); break;
    case NodeKind::IfElse:       t += L"IF " + Upper(Param(n, p::IfElse::Check)); break;
    case NodeKind::MouseClick:   t += Upper(Param(n, p::MouseClick::Action)) + L" " + Param(n, p::MouseClick::Button); break;
    case NodeKind::Keystroke:    t += Upper(Param(n, p::Keystroke::Mode)) + L" " + Param(n, p::Keystroke::Key); break;
    default:                     t += Upper(d.paletteName); break;
    }
    return t;
}

std::wstring NodeSummary(const GraphNode& n) {
    wchar_t buf[96];
    switch (n.kind) {
    case NodeKind::MouseTrigger: return Upper(Param(n, p::MouseTrigger::Mode));
    case NodeKind::KeyTrigger:   return Upper(Param(n, p::KeyTrigger::Mode));
    case NodeKind::ColorMatch:   return Param(n, p::ColorMatch::TargetColor) + L" \u00B1" + Param(n, p::ColorMatch::Tolerance);
    case NodeKind::TimerInterval: return L"EVERY " + Param(n, p::TimerInterval::IntervalMs);
    case NodeKind::LoopCount:
        if (ParamNum(n, p::LoopCount::Infinite) != 0.0) {
            return L"FOREVER";
        }
        std::swprintf(buf, 96, L"%.0f TIMES", ParamNum(n, p::LoopCount::Times));
        return buf;
    case NodeKind::MouseClick: {
        const double times = ParamNum(n, p::MouseClick::Times);
        if (times <= 0.0) {
            return L"UNTIL RELEASED";
        }
        std::swprintf(buf, 96, L"%.0f TIMES", times);
        return buf;
    }
    case NodeKind::Keystroke:  return Param(n, p::Keystroke::HoldMs);
    case NodeKind::Delay:      return Param(n, p::Delay::Ms);
    case NodeKind::Cooldown:   return Param(n, p::Cooldown::DurationMs);
    case NodeKind::RandomChance: return Param(n, p::RandomChance::Percent);
    case NodeKind::SwitchLayer: return Param(n, p::SwitchLayer::Layer);
    case NodeKind::StateGate:  return Upper(Param(n, p::StateGate::Name));
    case NodeKind::WaitForColor: return L"TIMEOUT " + Param(n, p::WaitForColor::TimeoutMs);
    case NodeKind::LaunchApp:  return Param(n, p::LaunchApp::Path);
    case NodeKind::RunCommand: return Param(n, p::RunCommand::Command);
    default: return {};
    }
}

} // namespace mask::graph
