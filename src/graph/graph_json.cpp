// JSON mapping of graph nodes / links / bank settings (see include/graph/graph_json.hpp).

#include "graph/graph_json.hpp"

#include "engine/rule_model.hpp"
#include "graph/node_catalog.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string_view>

namespace mask::graph {
namespace {

constexpr size_t kMaxNameBytes  = 256U;
constexpr size_t kMaxLabelBytes = 64U;
constexpr size_t kMaxTextBytes  = 4096U;
constexpr float  kMaxCoord      = 1.0e6f;

/// Truncates on a UTF-8 code point boundary.
void ClampUtf8(std::string& s, size_t maxBytes) noexcept {
    if (s.size() <= maxBytes) {
        return;
    }
    size_t cut = maxBytes;
    while (cut > 0U && (static_cast<unsigned char>(s[cut]) & 0xC0U) == 0x80U) {
        --cut;
    }
    s.resize(cut);
}

double Finite(double v, double def) noexcept {
    return std::isfinite(v) ? v : def;
}

float Coord(double v) noexcept {
    return static_cast<float>(std::clamp(Finite(v, 0.0), -static_cast<double>(kMaxCoord), static_cast<double>(kMaxCoord)));
}

uint32_t ToId(const json::Value* v) noexcept {
    if (v == nullptr) {
        return 0U;
    }
    const double d = v->AsNum(0.0);
    if (!std::isfinite(d) || d < 1.0 || d > 2147483647.0 || d != std::floor(d)) {
        return 0U;
    }
    return static_cast<uint32_t>(d);
}

uint8_t ToPort(const json::Value* v) noexcept {
    if (v == nullptr) {
        return 0xFFU;
    }
    const double d = v->AsNum(-1.0);
    if (!std::isfinite(d) || d < 0.0 || d > 31.0) {
        return 0xFFU;
    }
    return static_cast<uint8_t>(d);
}

struct EnumName {
    const char* name;
    uint8_t     value;
};

constexpr EnumName kFlowNames[] = {{"sequential", 0}, {"parallel", 1}, {"cancel_previous", 2}};
constexpr EnumName kCondNames[] = {{"always", 0}, {"layer_is", 1}, {"key_held", 2}, {"probability", 3}};
constexpr EnumName kReleaseNames[] = {{"finish_run", 0}, {"stop_on_release", 1}};
constexpr EnumName kConcNames[] = {{"ignore", 0}, {"restart", 1}, {"queue", 2}, {"parallel", 3}};
constexpr EnumName kPrioNames[] = {{"low", 0}, {"normal", 1}, {"high", 2}, {"realtime", 3}};

template <size_t N>
const char* EnumToName(const EnumName (&table)[N], uint8_t value) noexcept {
    for (const EnumName& e : table) {
        if (e.value == value) {
            return e.name;
        }
    }
    return table[0].name;
}

template <size_t N>
uint8_t EnumFromJson(const EnumName (&table)[N], const json::Value* v, uint8_t def) noexcept {
    if (v == nullptr) {
        return def;
    }
    if (v->IsStr()) {
        for (const EnumName& e : table) {
            if (v->str == e.name) {
                return e.value;
            }
        }
        return def;
    }
    if (v->IsNum()) {
        const double d = v->number;
        for (const EnumName& e : table) {
            if (d == static_cast<double>(e.value)) {
                return e.value;
            }
        }
    }
    return def;
}

std::string ColorToHex(double num) {
    const auto rgb = static_cast<uint32_t>(std::clamp(Finite(num, 0.0), 0.0, 16777215.0));
    char buf[8];
    std::snprintf(buf, sizeof(buf), "#%06X", static_cast<unsigned>(rgb));
    return buf;
}

bool HexToColor(std::string_view s, double& out) noexcept {
    if (!s.empty() && s[0] == '#') {
        s.remove_prefix(1);
    }
    if (s.size() != 6U) {
        return false;
    }
    uint32_t v = 0;
    for (const char c : s) {
        v <<= 4;
        if (c >= '0' && c <= '9') { v |= static_cast<uint32_t>(c - '0'); }
        else if (c >= 'a' && c <= 'f') { v |= static_cast<uint32_t>(c - 'a' + 10); }
        else if (c >= 'A' && c <= 'F') { v |= static_cast<uint32_t>(c - 'A' + 10); }
        else { return false; }
    }
    out = static_cast<double>(v);
    return true;
}

json::Value ParamToJson(const ParamDesc& pd, const ParamValue& v) {
    switch (pd.type) {
    case ParamType::Bool:
        return json::Value::Bool(v.num != 0.0);
    case ParamType::Key: {
        json::Value k = json::Value::Object();
        k.Add("vk", json::Value::Num(v.num));
        std::string code = v.text;
        if (code.empty() && v.num > 0.0) {
            code = mask::rules::VkToCodeString(static_cast<uint16_t>(v.num));
        }
        k.Add("code", json::Value::Str(code));
        return k;
    }
    case ParamType::Color:
        return json::Value::Str(ColorToHex(v.num));
    case ParamType::Text:
    case ParamType::Path:
    case ParamType::Device:
        return json::Value::Str(v.text);
    case ParamType::Int:
    case ParamType::Float:
    case ParamType::Enum:
    case ParamType::Monitor:
    case ParamType::Layer:
    case ParamType::NodeRef:
        break;
    }
    return json::Value::Num(v.num);
}

/// Reads one param into `v` (already holding the default). Wrong JSON types keep the default.
void ParamFromJson(const ParamDesc& pd, const json::Value& j, ParamValue& v) {
    switch (pd.type) {
    case ParamType::Bool:
        v.num = j.AsBool(v.num != 0.0) ? 1.0 : 0.0;
        return;
    case ParamType::Key:
        if (j.IsObj()) {
            const json::Value* vk = j.Find("vk");
            const json::Value* code = j.Find("code");
            if (code != nullptr && code->IsStr()) {
                v.text = code->str;
            }
            if (vk != nullptr && vk->IsNum()) {
                v.num = vk->number;
            } else if (code != nullptr && code->IsStr()) {
                v.num = static_cast<double>(mask::rules::CodeStringToVk(code->str));
            }
        } else if (j.IsNum()) {
            v.num = j.number;
            v.text = v.num > 0.0 ? mask::rules::VkToCodeString(static_cast<uint16_t>(std::clamp(v.num, 0.0, 255.0))) : std::string{};
        } else if (j.IsStr()) {
            v.text = j.str;
            v.num = static_cast<double>(mask::rules::CodeStringToVk(j.str));
        }
        ClampUtf8(v.text, 64U);
        return;
    case ParamType::Color: {
        double c = 0.0;
        if (j.IsStr() && HexToColor(j.str, c)) {
            v.num = c;
        } else if (j.IsNum()) {
            v.num = j.number;
        }
        return;
    }
    case ParamType::Text:
    case ParamType::Path:
    case ParamType::Device:
        if (j.IsStr()) {
            v.text = j.str;
            ClampUtf8(v.text, kMaxTextBytes);
        }
        return;
    case ParamType::Int:
    case ParamType::Float:
    case ParamType::Enum:
    case ParamType::Monitor:
    case ParamType::Layer:
    case ParamType::NodeRef:
        if (j.IsNum() || j.IsBool()) {
            v.num = j.AsNum(v.num);
        }
        return;
    }
}

} // namespace

// =====================================================================================
//  Nodes
// =====================================================================================

json::Value NodeToJson(const GraphNode& node) {
    const NodeDesc& d = Describe(node.kind);
    json::Value o = json::Value::Object();
    o.Add("id", json::Value::Num(node.id));
    o.Add("type", json::Value::Str(d.typeKey));
    o.Add("x", json::Value::Num(node.x));
    o.Add("y", json::Value::Num(node.y));
    o.Add("name", json::Value::Str(node.name));
    o.Add("disabled", json::Value::Bool(node.disabled));
    o.Add("collapsed", json::Value::Bool(node.collapsed));
    o.Add("untrusted", json::Value::Bool(node.untrusted));
    json::Value params = json::Value::Object();
    for (uint16_t i = 0; i < d.paramCount; ++i) {
        const ParamValue def{d.params[i].def, d.params[i].defText != nullptr ? d.params[i].defText : ""};
        const ParamValue& v = i < node.params.size() ? node.params[i] : def;
        params.Add(d.params[i].key, ParamToJson(d.params[i], v));
    }
    o.Add("params", std::move(params));
    return o;
}

bool NodeFromJson(const json::Value& v, GraphNode& out) {
    if (!v.IsObj()) {
        return false;
    }
    const json::Value* type = v.Find("type");
    if (type == nullptr || !type->IsStr()) {
        return false;
    }
    const NodeDesc* d = FindNodeDescByTypeKey(type->str);
    if (d == nullptr) {
        return false;
    }
    GraphNode n{};
    n.id = ToId(v.Find("id"));
    n.kind = d->kind;
    n.x = Coord(v.NumOr("x", 0.0));
    n.y = Coord(v.NumOr("y", 0.0));
    n.name = v.StrOr("name", "");
    ClampUtf8(n.name, kMaxNameBytes);
    n.disabled = v.BoolOr("disabled", false);
    n.collapsed = v.BoolOr("collapsed", false);
    n.untrusted = v.BoolOr("untrusted", false);
    n.params = DefaultParams(d->kind);
    if (const json::Value* params = v.Find("params"); params != nullptr && params->IsObj()) {
        for (const json::Member& m : params->obj) {
            const int idx = FindParamIndex(d->kind, m.key);
            if (idx >= 0) {
                ParamFromJson(d->params[idx], m.value, n.params[static_cast<size_t>(idx)]);
            }
        }
    }
    NormalizeParams(n.kind, n.params);
    out = std::move(n);
    return true;
}

// =====================================================================================
//  Links
// =====================================================================================

void SanitizeLinkFields(GraphLink& l) noexcept {
    if (static_cast<uint8_t>(l.flow) > static_cast<uint8_t>(FlowMode::CancelPrevious)) {
        l.flow = FlowMode::Sequential;
    }
    if (static_cast<uint8_t>(l.condition) > static_cast<uint8_t>(EdgeCondition::Probability)) {
        l.condition = EdgeCondition::Unconditional;
    }
    l.delayMs = std::clamp(Finite(l.delayMs, 0.0), 0.0, 600000.0);
    l.delayJitterPct = std::min<uint8_t>(l.delayJitterPct, 100U);
    switch (l.condition) {
    case EdgeCondition::LayerIs:     l.condArg = std::clamp<int32_t>(l.condArg, 0, kLayerCount - 1); break;
    case EdgeCondition::KeyHeld:     l.condArg = std::clamp<int32_t>(l.condArg, 0, 255); break;
    case EdgeCondition::Probability: l.condArg = std::clamp<int32_t>(l.condArg, 0, 100); break;
    case EdgeCondition::Unconditional: break;
    }
    ClampUtf8(l.condText, 64U);       // Shrinking only: never allocates
    ClampUtf8(l.label, kMaxLabelBytes);
}

json::Value LinkToJson(const GraphLink& l) {
    json::Value o = json::Value::Object();
    o.Add("id", json::Value::Num(l.id));
    json::Value from = json::Value::Array();
    from.Push(json::Value::Num(l.fromNode));
    from.Push(json::Value::Num(l.fromPort));
    o.Add("from", std::move(from));
    json::Value to = json::Value::Array();
    to.Push(json::Value::Num(l.toNode));
    to.Push(json::Value::Num(l.toPort));
    o.Add("to", std::move(to));
    o.Add("flow", json::Value::Str(EnumToName(kFlowNames, static_cast<uint8_t>(l.flow))));
    o.Add("delayMs", json::Value::Num(l.delayMs));
    o.Add("jitter", json::Value::Num(l.delayJitterPct));
    o.Add("condition", json::Value::Str(EnumToName(kCondNames, static_cast<uint8_t>(l.condition))));
    o.Add("condArg", json::Value::Num(l.condArg));
    o.Add("condText", json::Value::Str(l.condText));
    o.Add("label", json::Value::Str(l.label));
    o.Add("muted", json::Value::Bool(l.muted));
    return o;
}

bool LinkFromJson(const json::Value& v, GraphLink& out) {
    if (!v.IsObj()) {
        return false;
    }
    const json::Value* from = v.Find("from");
    const json::Value* to = v.Find("to");
    if (from == nullptr || to == nullptr || !from->IsArr() || !to->IsArr()) {
        return false;
    }
    GraphLink l{};
    l.id = ToId(v.Find("id"));
    l.fromNode = ToId(from->At(0));
    l.toNode = ToId(to->At(0));
    const uint8_t fp = ToPort(from->At(1));
    const uint8_t tp = ToPort(to->At(1));
    if (l.fromNode == kInvalidNode || l.toNode == kInvalidNode || fp == 0xFFU || tp == 0xFFU) {
        return false;
    }
    l.fromPort = fp;
    l.toPort = tp;
    l.flow = static_cast<FlowMode>(EnumFromJson(kFlowNames, v.Find("flow"), 0));
    l.delayMs = v.NumOr("delayMs", 0.0);
    l.delayJitterPct = static_cast<uint8_t>(std::clamp(Finite(v.NumOr("jitter", 0.0), 0.0), 0.0, 100.0));
    l.condition = static_cast<EdgeCondition>(EnumFromJson(kCondNames, v.Find("condition"), 0));
    l.condArg = static_cast<int32_t>(std::clamp(Finite(v.NumOr("condArg", 0.0), 0.0), -1.0e6, 1.0e6));
    l.condText = v.StrOr("condText", "");
    l.label = v.StrOr("label", "");
    l.muted = v.BoolOr("muted", false);
    SanitizeLinkFields(l);
    out = std::move(l);
    return true;
}

// =====================================================================================
//  Bank settings & view
// =====================================================================================

json::Value BankToJson(const BankSettings& b) {
    json::Value o = json::Value::Object();
    o.Add("name", json::Value::Str(b.name));
    json::Value layers = json::Value::Array();
    for (const std::string& n : b.layerNames) {
        layers.Push(json::Value::Str(n));
    }
    o.Add("layerNames", std::move(layers));
    o.Add("startLayer", json::Value::Num(b.startLayer));
    o.Add("releasePolicy", json::Value::Str(EnumToName(kReleaseNames, static_cast<uint8_t>(b.releasePolicy))));
    o.Add("concurrency", json::Value::Str(EnumToName(kConcNames, static_cast<uint8_t>(b.concurrency))));
    o.Add("priority", json::Value::Str(EnumToName(kPrioNames, static_cast<uint8_t>(b.priority))));
    o.Add("autoSwitch", json::Value::Bool(b.autoSwitch));
    o.Add("autoSwitchExe", json::Value::Str(b.autoSwitchExe));
    return o;
}

void BankFromJson(const json::Value& v, BankSettings& out) {
    BankSettings b{};
    if (!v.IsObj()) {
        out = b;
        return;
    }
    b.name = v.StrOr("name", b.name);
    ClampUtf8(b.name, kMaxNameBytes);
    if (const json::Value* layers = v.Find("layerNames"); layers != nullptr && layers->IsArr()) {
        for (size_t i = 0; i < b.layerNames.size(); ++i) {
            if (const json::Value* e = layers->At(i); e != nullptr && e->IsStr()) {
                b.layerNames[i] = e->str;
                ClampUtf8(b.layerNames[i], 64U);
            }
        }
    }
    b.startLayer = static_cast<uint8_t>(std::clamp(Finite(v.NumOr("startLayer", 0.0), 0.0), 0.0, static_cast<double>(kLayerCount - 1U)));
    b.releasePolicy = static_cast<ReleasePolicy>(EnumFromJson(kReleaseNames, v.Find("releasePolicy"), static_cast<uint8_t>(b.releasePolicy)));
    b.concurrency = static_cast<FlowConcurrency>(EnumFromJson(kConcNames, v.Find("concurrency"), static_cast<uint8_t>(b.concurrency)));
    b.priority = static_cast<FlowPriority>(EnumFromJson(kPrioNames, v.Find("priority"), static_cast<uint8_t>(b.priority)));
    b.autoSwitch = v.BoolOr("autoSwitch", false);
    b.autoSwitchExe = v.StrOr("autoSwitchExe", "");
    ClampUtf8(b.autoSwitchExe, 512U);
    out = std::move(b);
}

json::Value ViewToJson(const GraphViewState& view) {
    json::Value o = json::Value::Object();
    o.Add("camX", json::Value::Num(view.camX));
    o.Add("camY", json::Value::Num(view.camY));
    o.Add("zoom", json::Value::Num(view.zoom));
    o.Add("gridSnap", json::Value::Bool(view.gridSnap));
    o.Add("leftCollapsed", json::Value::Bool(view.leftCollapsed));
    o.Add("rightCollapsed", json::Value::Bool(view.rightCollapsed));
    o.Add("leftWidth", json::Value::Num(view.leftWidth));
    o.Add("rightWidth", json::Value::Num(view.rightWidth));
    return o;
}

void ViewFromJson(const json::Value& v, GraphViewState& out) {
    GraphViewState s{};
    if (v.IsObj()) {
        s.camX = Coord(v.NumOr("camX", s.camX));
        s.camY = Coord(v.NumOr("camY", s.camY));
        s.zoom = static_cast<float>(std::clamp(Finite(v.NumOr("zoom", s.zoom), 1.0), 0.25, 2.5));
        s.gridSnap = v.BoolOr("gridSnap", s.gridSnap);
        s.leftCollapsed = v.BoolOr("leftCollapsed", s.leftCollapsed);
        s.rightCollapsed = v.BoolOr("rightCollapsed", s.rightCollapsed);
        s.leftWidth = static_cast<float>(std::clamp(Finite(v.NumOr("leftWidth", s.leftWidth), 240.0), 200.0, 320.0));
        s.rightWidth = static_cast<float>(std::clamp(Finite(v.NumOr("rightWidth", s.rightWidth), 310.0), 260.0, 420.0));
    }
    out = s;
}

} // namespace mask::graph
