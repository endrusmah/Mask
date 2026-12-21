// Inspector: node mode. Header block, inline diagnostics, hazard / trust gates, the live color
// loupe, catalog-driven parameter rows and the Mouse Click timing preview. Plus the Node*
// command handler.

#include "inspector_internal.hpp"

#include "engine/rule_model.hpp"
#include "graph/graph_compiler.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <unordered_map>

namespace mask::ui::insp {

using namespace mask::graph;

namespace {

// ---- Static option tables per catalog Enum param ----------------------------------------

struct EnumTables {
    std::vector<std::wstring>   upper;
    std::vector<const wchar_t*> upperPtr;
    std::vector<double>         values;
    std::vector<DropdownOption> opts;
};

const EnumTables& EnumFor(const ParamDesc& pd) {
    static std::unordered_map<const ParamDesc*, std::unique_ptr<EnumTables>> cache;
    auto it = cache.find(&pd);
    if (it != cache.end()) {
        return *it->second;
    }
    auto t = std::make_unique<EnumTables>();
    for (uint8_t i = 0; i < pd.optionCount; ++i) {
        t->upper.push_back(UpperCopy(pd.options[i].label));
        t->values.push_back(static_cast<double>(pd.options[i].value));
        t->opts.push_back(DropdownOption{pd.options[i].label, static_cast<double>(pd.options[i].value)});
    }
    for (const std::wstring& s : t->upper) {
        t->upperPtr.push_back(s.c_str());
    }
    const EnumTables& ref = *t;
    cache.emplace(&pd, std::move(t));
    return ref;
}

OptionCache& DeviceOptions() { static OptionCache c; return c; }
OptionCache& MonitorOptions() { static OptionCache c; return c; }
OptionCache& FlowRefOptions() { static OptionCache c; return c; }

bool IsColorNode(const GraphNode& n) {
    if (n.kind == NodeKind::ColorMatch || n.kind == NodeKind::WaitForColor) {
        return true;
    }
    return n.kind == NodeKind::IfElse &&
           static_cast<int>(ParamNum(n, p::IfElse::Check)) == static_cast<int>(IfCheckOpt::ColorMatches);
}

int ColorParamIndex(const GraphNode& n) { return FindParamIndex(n.kind, "color"); }
int RadiusParamIndex(const GraphNode& n) { return FindParamIndex(n.kind, "radius"); }
int AnchorParamIndex(const GraphNode& n) { return FindParamIndex(n.kind, "anchor"); }

int DecimalsFor(const ParamDesc& pd, double value) {
    if (pd.type == ParamType::Int) {
        return 0;
    }
    if ((pd.flags & kParamSubMs) != 0U) {
        return value < 1.0 ? 3 : 2;
    }
    if (pd.unit != nullptr && std::wcscmp(pd.unit, L"ms") == 0) {
        return 1;
    }
    if (pd.step >= 1.0) {
        return 0;
    }
    if (pd.step >= 0.1) {
        return 1;
    }
    return pd.step >= 0.01 ? 2 : 3;
}

std::wstring HazardText(const GraphNode& n) {
    using mask::ui::hazard::kCpsThreshold;
    using mask::ui::hazard::kMinPulseMs;
    if (n.kind == NodeKind::MouseClick) {
        const bool cpsMode = static_cast<int>(ParamNum(n, p::MouseClick::Timing)) == static_cast<int>(ClickTimingOpt::CpsDuty);
        double cps = 0.0;
        if (cpsMode) {
            cps = ParamNum(n, p::MouseClick::Cps);
        } else {
            const double hold = ParamNum(n, p::MouseClick::HoldMs);
            const double rel = ParamNum(n, p::MouseClick::ReleaseMs);
            if (hold < kMinPulseMs || rel < kMinPulseMs) {
                return L"PULSE UNDER 0.05 ms";
            }
            cps = (hold + rel) > 0.0 ? 1000.0 / (hold + rel) : 0.0;
        }
        if (cps > kCpsThreshold) {
            return L"EXTREME RATE: " + Thousands(std::round(cps), 0) + L" CPS";
        }
    }
    return L"PULSE UNDER 0.05 ms";
}

void DrawDiagnostic(Flow& f, const GraphDiagnostic& d) {
    const float textW = f.Width() - 30.0f;
    const std::vector<std::wstring> lines = WrapText(f.ctx.canvas, d.message, GpuCanvas::UiFont::Body, textW);
    const float h = std::max(kRowH, 8.0f + kLineH * static_cast<float>(std::max<size_t>(lines.size(), 1U)));
    const D2D1_RECT_F r = f.Take(h, 6.0f);
    if (!f.Visible(r)) {
        return;
    }
    const bool error = d.severity == DiagSeverity::Error;
    const uint32_t ink = error ? f.ctx.pal.inkPrimary : f.ctx.pal.inkSecondary;
    f.ctx.canvas.FillRoundRect(r, metrics::kRadiusControl, f.ctx.pal.surfaceElevated);
    f.ctx.canvas.StrokeRoundRect(Snap(f.ctx.canvas, r), 2.0f, error ? f.ctx.pal.borderActive : f.ctx.pal.borderHover);
    DrawIcon(f.ctx.canvas, Icon::Warning, D2D1::RectF(r.left + 7.0f, r.top + 7.0f, r.left + 21.0f, r.top + 21.0f), ink);
    float y = r.top + 4.0f + (h - 8.0f - kLineH * static_cast<float>(lines.size())) * 0.5f;
    for (const std::wstring& l : lines) {
        f.ctx.canvas.TextEx(l.c_str(), GpuCanvas::UiFont::Body, D2D1::RectF(r.left + 28.0f, y, r.right - 6.0f, y + kLineH), ink);
        y += kLineH;
    }
}

// ---- Parameter rows ------------------------------------------------------------------------

void LayerRow(Flow& f, const wchar_t* label, const BankSettings& bank, int current, const Cmd& cmd) {
    static const wchar_t* const kL[] = {L"L0", L"L1", L"L2", L"L3"};
    static const double kV[] = {0.0, 1.0, 2.0, 3.0};
    // Use the bank's layer names as segment labels when all of them are short enough.
    std::wstring names[kLayerCount];
    const wchar_t* named[kLayerCount]{};
    for (size_t i = 0; i < kLayerCount; ++i) {
        names[i] = UpperCopy(Widen(bank.layerNames[i]));
        named[i] = names[i].c_str();
    }
    bool useNames = true;
    for (size_t i = 0; i < kLayerCount; ++i) {
        if (names[i].empty() || names[i].size() > 6) {
            useNames = false;
        }
    }
    const bool fits = useNames && SegmentsFit(f.ctx.canvas, named, 4, f.ControlWidth());
    const RowArea a = Row(f, label);
    if (a.visible) {
        Segmented(f.ctx, a.ctl, fits ? named : kL, kV, 4, static_cast<double>(current), cmd);
    }
    if (!fits) {
        const D2D1_RECT_F cap = f.Take(14.0f, 2.0f);
        if (f.Visible(cap)) {
            const std::wstring c = LayerCaption(bank, current);
            f.ctx.canvas.TextEx(c.c_str(), GpuCanvas::UiFont::MonoSmall,
                                D2D1::RectF(cap.left + f.labelW, cap.top, cap.right, cap.bottom), f.ctx.pal.inkMuted);
        }
    }
}

void DeviceRow(Flow& f, const wchar_t* label, const GraphNode& n, uint16_t idx, const Cmd& cmd) {
    const UiFrame& fr = f.ctx.frame;
    const std::string& cur = ParamText(n, idx);
    std::vector<std::wstring> labels{L"ALL DEVICES"};
    std::vector<double> values{0.0};
    std::vector<std::string> ids;
    double current = 0.0;
    for (size_t i = 0; i < fr.devices.size(); ++i) {
        labels.push_back(fr.devices[i].label);
        values.push_back(static_cast<double>(i + 1));
        ids.push_back(fr.devices[i].id);
        if (!cur.empty() && cur != "any" && fr.devices[i].id == cur) {
            current = static_cast<double>(i + 1);
        }
    }
    if (!cur.empty() && cur != "any" && current == 0.0) {
        labels.push_back(L"Saved device (not connected)");
        values.push_back(-1.0);
        current = -1.0;
    }
    uint16_t count = 0;
    const DropdownOption* opts = DeviceOptions().Update(labels, values, count);
    Shared().deviceIds = std::move(ids);
    const RowArea a = Row(f, label);
    if (a.visible) {
        Dropdown(f.ctx, a.ctl, opts, count, current, cmd);
    }
}

void MonitorRow(Flow& f, const wchar_t* label, int current, const Cmd& cmd) {
    const UiFrame& fr = f.ctx.frame;
    std::vector<std::wstring> labels;
    std::vector<double> values;
    const size_t n = std::min<size_t>(fr.monitors.size(), 8U);
    for (size_t i = 0; i < n; ++i) {
        labels.push_back(fr.monitors[i].label);
        values.push_back(static_cast<double>(i));
    }
    if (n == 0) {
        for (int i = 0; i < 8; ++i) {
            wchar_t buf[24];
            std::swprintf(buf, 24, L"Monitor %d", i + 1);
            labels.emplace_back(buf);
            values.push_back(static_cast<double>(i));
        }
    } else if (current >= static_cast<int>(n)) {
        wchar_t buf[48];
        std::swprintf(buf, 48, L"Monitor %d (not connected)", current + 1);
        labels.emplace_back(buf);
        values.push_back(static_cast<double>(current));
    }
    uint16_t count = 0;
    const DropdownOption* opts = MonitorOptions().Update(labels, values, count);
    const RowArea a = Row(f, label);
    if (a.visible) {
        Dropdown(f.ctx, a.ctl, opts, count, static_cast<double>(current), cmd);
    }
}

void FlowRefRow(Flow& f, const wchar_t* label, const GraphDocument& doc, const GraphNode& self, double current,
                const Cmd& cmd) {
    std::vector<std::wstring> labels{L"None"};
    std::vector<double> values{0.0};
    bool found = current <= 0.0;
    for (const GraphNode& n : doc.Data().nodes) {
        if (n.id == self.id || (Describe(n.kind).flags & kNodeIsTrigger) == 0U) {
            continue;
        }
        std::wstring name = n.name.empty() ? NodeTitle(n) : UpperCopy(Widen(n.name));
        labels.push_back(L"#" + NodeDisplayId(n.id) + L" " + name);
        values.push_back(static_cast<double>(n.id));
        if (static_cast<double>(n.id) == current) {
            found = true;
        }
    }
    if (!found) {
        labels.push_back(L"#" + NodeDisplayId(static_cast<NodeId>(current)) + L" (deleted)");
        values.push_back(current);
    }
    uint16_t count = 0;
    const DropdownOption* opts = FlowRefOptions().Update(labels, values, count);
    const RowArea a = Row(f, label);
    if (a.visible) {
        Dropdown(f.ctx, a.ctl, opts, count, current, cmd);
    }
}

void ColorRow(Flow& f, const wchar_t* label, const GraphNode& n, uint16_t idx) {
    const auto rgb = static_cast<uint32_t>(ParamNum(n, idx)) & 0xFFFFFFU;
    const RowArea a = Row(f, label);
    if (a.visible) {
        const D2D1_RECT_F& c = a.ctl;
        const D2D1_RECT_F sw = D2D1::RectF(c.left, c.top + 2.0f, c.left + 20.0f, c.bottom - 2.0f);
        const D2D1_RECT_F eye = D2D1::RectF(c.right - kIconBtn, c.top, c.right, c.bottom);
        const D2D1_RECT_F hex = D2D1::RectF(sw.right + 6.0f, c.top, eye.left - 6.0f, c.bottom);
        ColorSwatch(f.ctx, sw, rgb);
        TextField(f.ctx, hex, HexColor(rgb), L"#RRGGBB",
                  Cmd{CmdKind::NodeParamSet, static_cast<int32_t>(n.id), static_cast<int32_t>(idx), 0.0});
        IconButton(f.ctx, eye, Icon::Eyedropper, Cmd{CmdKind::NodePickColor, static_cast<int32_t>(n.id), -1, 0.0},
                   f.ctx.frame.eyedropperActive, L"Pick color and spot from the screen");
    }
    const int anchorIdx = AnchorParamIndex(n);
    if (anchorIdx >= 0 && IsParamVisible(Describe(n.kind), n.params, static_cast<uint16_t>(anchorIdx))) {
        const bool centered = static_cast<int>(ParamNum(n, static_cast<uint16_t>(anchorIdx))) ==
                              static_cast<int>(AnchorOpt::ScreenCenter);
        const D2D1_RECT_F r = f.Take(kRowH);
        if (f.Visible(r)) {
            const D2D1_RECT_F b = CenterCtl(D2D1::RectF(r.left + f.labelW, r.top, r.right, r.bottom));
            Button(f.ctx, b, L"LOCK CENTER", Cmd{CmdKind::NodeLockCenter, static_cast<int32_t>(n.id), -1, 0.0},
                   ButtonStyle::Outline, centered, Icon::Crosshair);
        }
    }
}

void ParamRow(Flow& f, const GraphDocument& doc, const GraphNode& n, uint16_t idx) {
    const NodeDesc& desc = Describe(n.kind);
    const ParamDesc& pd = desc.params[idx];
    const Cmd set{CmdKind::NodeParamSet, static_cast<int32_t>(n.id), static_cast<int32_t>(idx), 0.0};
    const double num = ParamNum(n, idx);
    switch (pd.type) {
    case ParamType::Bool: {
        Cmd c = set;
        c.value = num != 0.0 ? 0.0 : 1.0;
        ToggleRow(f, pd.label, num != 0.0, c);
        break;
    }
    case ParamType::Int:
    case ParamType::Float: {
        NumberSpec s{};
        s.value = num;
        s.min = pd.min;
        s.max = pd.max;
        s.step = pd.step;
        s.decimals = DecimalsFor(pd, num);
        s.unit = pd.unit;
        s.logScale = (pd.flags & kParamLogScale) != 0U;
        NumberRow(f, pd.label, s, set);
        if (n.kind == NodeKind::MouseClick && idx == p::MouseClick::Times && num <= 0.0) {
            const D2D1_RECT_F cap = f.Take(14.0f, 2.0f);
            if (f.Visible(cap)) {
                f.ctx.canvas.TextEx(L"0 = repeat while the trigger is held", GpuCanvas::UiFont::MonoSmall,
                                    D2D1::RectF(cap.left + f.labelW, cap.top, cap.right, cap.bottom), f.ctx.pal.inkMuted);
            }
        }
        break;
    }
    case ParamType::Enum: {
        const EnumTables& t = EnumFor(pd);
        ChoiceSpec s{};
        s.labels = t.upperPtr.data();
        s.values = t.values.data();
        s.count = static_cast<int>(t.values.size());
        s.current = num;
        s.options = t.opts.data();
        s.optionCount = static_cast<uint16_t>(t.opts.size());
        ChoiceRow(f, pd.label, s, set);
        break;
    }
    case ParamType::Key: {
        const auto vk = static_cast<uint16_t>(num);
        std::wstring name = KeyDisplayName(vk);
        if (vk == 0U) {
            name = n.kind == NodeKind::WhileHeld ? L"SAME AS TRIGGER" : L"NOT SET";
        }
        const RowArea a = Row(f, pd.label);
        if (a.visible) {
            KeyCapture(f.ctx, a.ctl, vk, name,
                       Cmd{CmdKind::NodeParamCapture, static_cast<int32_t>(n.id), static_cast<int32_t>(idx), 0.0});
        }
        break;
    }
    case ParamType::Color:
        ColorRow(f, pd.label, n, idx);
        break;
    case ParamType::Text: {
        const RowArea a = Row(f, pd.label);
        if (a.visible) {
            const wchar_t* ph = n.kind == NodeKind::RunCommand ? L"Command to run" : L"Type here";
            TextField(f.ctx, a.ctl, Widen(ParamText(n, idx)), ph, set);
        }
        break;
    }
    case ParamType::Path: {
        const RowArea a = Row(f, pd.label);
        if (a.visible) {
            const D2D1_RECT_F browse = D2D1::RectF(a.ctl.right - kIconBtn, a.ctl.top, a.ctl.right, a.ctl.bottom);
            TextField(f.ctx, D2D1::RectF(a.ctl.left, a.ctl.top, browse.left - 6.0f, a.ctl.bottom), Widen(ParamText(n, idx)),
                      L"Choose a program", set);
            IconButton(f.ctx, browse, Icon::Folder,
                       Cmd{CmdKind::NodeBrowsePath, static_cast<int32_t>(n.id), static_cast<int32_t>(idx), 0.0}, false,
                       L"Browse");
        }
        break;
    }
    case ParamType::Device:
        DeviceRow(f, pd.label, n, idx, set);
        break;
    case ParamType::Monitor:
        MonitorRow(f, pd.label, static_cast<int>(num), set);
        break;
    case ParamType::Layer:
        LayerRow(f, pd.label, doc.Data().bank, static_cast<int>(num), set);
        break;
    case ParamType::NodeRef:
        FlowRefRow(f, pd.label, doc, n, num, set);
        break;
    }
}

void ClickPreview(Flow& f, const GraphNode& n) {
    const bool cpsMode = static_cast<int>(ParamNum(n, p::MouseClick::Timing)) == static_cast<int>(ClickTimingOpt::CpsDuty);
    double hold = 0.0;
    double rel = 0.0;
    double cps = 0.0;
    if (cpsMode) {
        cps = std::max(ParamNum(n, p::MouseClick::Cps), 0.0001);
        const double period = 1000.0 / cps;
        const double duty = std::clamp(ParamNum(n, p::MouseClick::Duty), 1.0, 99.0) / 100.0;
        hold = period * duty;
        rel = period - hold;
    } else {
        hold = ParamNum(n, p::MouseClick::HoldMs);
        rel = ParamNum(n, p::MouseClick::ReleaseMs);
        cps = (hold + rel) > 0.0 ? 1000.0 / (hold + rel) : 0.0;
    }
    f.Space(4.0f);
    const D2D1_RECT_F wave = f.Take(44.0f, 4.0f);
    if (f.Visible(wave)) {
        PulseWave(f.ctx.canvas, f.ctx.pal, wave, hold, rel);
    }
    const D2D1_RECT_F r = f.Take(18.0f, 2.0f);
    if (!f.Visible(r)) {
        return;
    }
    wchar_t buf[96];
    if (cpsMode) {
        std::swprintf(buf, 96, L"HOLD %.2f ms / RELEASE %.2f ms", hold, rel);
    } else if (hold + rel <= 0.0) {
        std::swprintf(buf, 96, L"= NO WAIT BETWEEN CLICKS");
    } else {
        const std::wstring c = Thousands(cps, cps >= 100.0 ? 0 : 1);
        std::swprintf(buf, 96, L"= %ls CPS", c.c_str());
    }
    f.ctx.canvas.TextEx(buf, GpuCanvas::UiFont::MonoBold, r, f.ctx.pal.inkPrimary, DWRITE_TEXT_ALIGNMENT_TRAILING);
}

} // namespace

// =====================================================================================
//  Render
// =====================================================================================

void RenderMultiNodeMode(Flow& f, size_t count) {
    f.Space(10.0f);
    const D2D1_RECT_F t = f.Take(24.0f, 4.0f);
    if (f.Visible(t)) {
        wchar_t buf[64];
        std::swprintf(buf, 64, L"%zu NODES SELECTED", count);
        f.ctx.canvas.TextEx(buf, GpuCanvas::UiFont::MonoLarge, t, f.ctx.pal.inkPrimary);
    }
    Paragraph(f, L"Select a single node to edit its settings. You can delete or duplicate the whole selection here.",
              f.ctx.pal.inkSecondary);
    f.Space(8.0f);
    ButtonPair(f, L"DUPLICATE", Cmd{CmdKind::NodeDuplicate, -1, -1, 0.0}, ButtonStyle::Outline, Icon::Duplicate,
               L"DELETE", Cmd{CmdKind::NodeDelete, -1, -1, 0.0}, ButtonStyle::Hazard, Icon::Trash);
}

void RenderNodeMode(Flow& f, const GraphDocument& doc, const GraphNode& n) {
    ViewCtx& ctx = f.ctx;
    const MonoPalette& pal = ctx.pal;
    const NodeDesc& desc = Describe(n.kind);
    const auto id = static_cast<int32_t>(n.id);
    const bool isTrigger = (desc.flags & kNodeIsTrigger) != 0U;

    // ---- Header block: id pill + title + enable switch ----
    f.Space(8.0f);
    {
        const D2D1_RECT_F r = f.Take(28.0f, 2.0f);
        if (f.Visible(r)) {
            const std::wstring did = NodeDisplayId(n.id);
            const float pillW = std::max(28.0f, ctx.canvas.MeasureTextEx(did.c_str(), GpuCanvas::UiFont::MonoBold) + 12.0f);
            const D2D1_RECT_F pill = D2D1::RectF(r.left, r.top + 4.0f, r.left + pillW, r.bottom - 4.0f);
            ctx.canvas.FillRoundRect(pill, metrics::kRadiusControl, pal.accentFill);
            ctx.canvas.TextEx(did.c_str(), GpuCanvas::UiFont::MonoBold, pill, pal.accentInk, DWRITE_TEXT_ALIGNMENT_CENTER);
            const float cy = std::floor((r.top + r.bottom) * 0.5f - kToggleH * 0.5f);
            const D2D1_RECT_F tog = D2D1::RectF(r.right - kToggleW, cy, r.right, cy + kToggleH);
            Toggle(ctx, tog, !n.disabled, Cmd{CmdKind::NodeToggleDisabled, id, -1, 0.0});
            const std::wstring title = NodeTitle(n);
            ctx.canvas.TextEx(title.c_str(), GpuCanvas::UiFont::MonoBold,
                              D2D1::RectF(pill.right + 8.0f, r.top, tog.left - 8.0f, r.bottom),
                              n.disabled ? pal.inkMuted : pal.inkPrimary);
        }
    }
    {
        const D2D1_RECT_F r = f.Take(16.0f, 4.0f);
        if (f.Visible(r)) {
            std::wstring sub = std::wstring(CategoryLabel(desc.category)) + L" / " + UpperCopy(desc.paletteName);
            if (n.disabled) {
                sub += L"  \u00B7  BYPASSED";
            }
            ctx.canvas.TextEx(sub.c_str(), GpuCanvas::UiFont::MonoSmall, r, pal.inkSecondary);
        }
    }
    {
        const RowArea a = Row(f, isTrigger ? L"Flow name" : L"Name");
        if (a.visible) {
            TextField(ctx, a.ctl, Widen(n.name), isTrigger ? L"Unnamed flow" : L"Optional label",
                      Cmd{CmdKind::NodeRename, id, -1, 0.0});
        }
    }
    if (desc.blurb != nullptr) {
        f.Space(2.0f);
        Paragraph(f, desc.blurb, pal.inkSecondary);
    }

    // ---- Diagnostics, hazards, trust gate ----
    bool spaced = false;
    const auto gap = [&]() {
        if (!spaced) {
            f.Space(6.0f);
            spaced = true;
        }
    };
    if (const UiFrame& fr = ctx.frame; fr.compile != nullptr) {
        for (const GraphDiagnostic& d : fr.compile->diagnostics) {
            if (d.node == n.id && !d.message.empty()) {
                gap();
                DrawDiagnostic(f, d);
            }
        }
    }
    if (NodeHasTimingHazard(n)) {
        gap();
        const D2D1_RECT_F r = f.Take(kRowH, 6.0f);
        if (f.Visible(r)) {
            const std::wstring t = HazardText(n);
            HazardBanner(ctx, r, t.c_str());
        }
    }
    if (n.untrusted && (desc.flags & kNodeRunsCommand) != 0U) {
        gap();
        const D2D1_RECT_F r = f.Take(kRowH, 4.0f);
        if (f.Visible(r)) {
            const wchar_t* full = L"IMPORTED COMMAND \u2014 NOT YET TRUSTED";
            const bool fits = ctx.canvas.MeasureTextEx(full, GpuCanvas::UiFont::MonoBold) + 28.0f <= f.Width();
            HazardBanner(ctx, r, fits ? full : L"NOT YET TRUSTED");
        }
        Paragraph(f, L"This command came from an imported file. It will not run until you review it and confirm.",
                  pal.inkSecondary);
        const D2D1_RECT_F b = f.Take(kRowH, 4.0f);
        if (f.Visible(b)) {
            Button(ctx, CenterCtl(b), L"TRUST THIS COMMAND", Cmd{CmdKind::NodeTrustCommand, id, -1, 0.0},
                   ButtonStyle::Primary, false, Icon::Lock);
        }
    }

    // ---- Live color loupe (the single color island) ----
    if (IsColorNode(n)) {
        Section(f, L"LIVE PREVIEW");
        const int ci = ColorParamIndex(n);
        const int ri = RadiusParamIndex(n);
        const auto target = ci >= 0 ? static_cast<uint32_t>(ParamNum(n, static_cast<uint16_t>(ci))) : 0U;
        const int radius = ri >= 0 ? static_cast<int>(ParamNum(n, static_cast<uint16_t>(ri))) : 2;
        const D2D1_RECT_F r = f.Take(112.0f, 4.0f);
        if (f.Visible(r)) {
            ColorLoupe(ctx, r, ctx.frame.loupe, target, radius);
        }
    }

    // ---- Parameters (catalog driven) ----
    const wchar_t* section = nullptr;
    bool sectionPending = false;
    for (uint16_t i = 0; i < desc.paramCount; ++i) {
        const ParamDesc& pd = desc.params[i];
        if (pd.section != nullptr) {
            section = pd.section;
            sectionPending = true;
        }
        if (!IsParamVisible(desc, n.params, i)) {
            continue;
        }
        if (sectionPending) {
            Section(f, section != nullptr ? section : L"SETTINGS");
            sectionPending = false;
        } else if (section == nullptr && i == 0) {
            Section(f, L"SETTINGS");
        }
        ParamRow(f, doc, n, i);
        if (n.kind == NodeKind::MouseClick && i == p::MouseClick::Jitter) {
            ClickPreview(f, n);
        }
    }

    // ---- Footer actions ----
    f.Space(14.0f);
    {
        const D2D1_RECT_F d = f.Take(1.0f, 10.0f);
        if (f.Visible(d)) {
            Divider(ctx, d);
        }
    }
    ButtonPair(f, L"DUPLICATE", Cmd{CmdKind::NodeDuplicate, id, -1, 0.0}, ButtonStyle::Outline, Icon::Duplicate,
               L"DELETE", Cmd{CmdKind::NodeDelete, id, -1, 0.0}, ButtonStyle::Hazard, Icon::Trash);
}

// =====================================================================================
//  Commands
// =====================================================================================

namespace {

std::vector<NodeId> TargetsOf(const Cmd& cmd) {
    if (cmd.a > 0) {
        return {static_cast<NodeId>(cmd.a)};
    }
    return Shared().selection;
}

bool ApplyKey(GraphDocument& doc, const GraphNode& n, uint16_t idx, uint16_t vk, const std::wstring* text) {
    ParamValue v = idx < n.params.size() ? n.params[idx] : ParamValue{};
    if (text != nullptr && !text->empty()) {
        const std::string code = Narrow(*text);
        const uint16_t parsed = mask::rules::CodeStringToVk(code);
        if (parsed != 0U) {
            vk = parsed;
        }
    }
    vk = static_cast<uint16_t>(vk & 0xFFU);
    v.num = static_cast<double>(vk);
    v.text = vk != 0U ? mask::rules::VkToCodeString(vk) : std::string();
    doc.SetParam(n.id, idx, v, false);
    return true;
}

bool ApplyParam(EditorServices& svc, const Cmd& cmd, const std::wstring* text) {
    GraphDocument& doc = svc.Doc();
    const GraphNode* node = doc.FindNode(static_cast<NodeId>(cmd.a));
    if (node == nullptr || cmd.b < 0) {
        return true;
    }
    const NodeDesc& desc = Describe(node->kind);
    const auto idx = static_cast<uint16_t>(cmd.b);
    if (idx >= desc.paramCount) {
        return true;
    }
    const ParamDesc& pd = desc.params[idx];
    ParamValue v = idx < node->params.size() ? node->params[idx] : ParamValue{pd.def, pd.defText ? pd.defText : ""};
    const bool hasText = text != nullptr;
    bool merge = false;

    switch (pd.type) {
    case ParamType::Bool:
        v.num = cmd.value != 0.0 ? 1.0 : 0.0;
        break;
    case ParamType::Int:
    case ParamType::Float:
    case ParamType::Monitor:
    case ParamType::Layer:
    case ParamType::NodeRef:
    case ParamType::Enum: {
        double x = cmd.value;
        if (hasText) {
            if (!ParseNumber(*text, x)) {
                svc.Toast(L"Enter a number");
                return true;
            }
        }
        if (!std::isfinite(x)) {
            return true;
        }
        if (pd.type == ParamType::Enum) {
            bool ok = false;
            for (uint8_t o = 0; o < pd.optionCount; ++o) {
                ok = ok || static_cast<double>(pd.options[o].value) == x;
            }
            if (!ok) {
                return true;
            }
        } else if (pd.type == ParamType::NodeRef) {
            x = std::max(0.0, std::round(x));
        } else {
            // A log slider cannot reach a zero minimum: its left end means "zero".
            if (!hasText && (pd.flags & kParamLogScale) != 0U && pd.min <= 0.0 && x <= LogSliderMin(pd.min, pd.step) * 1.0001) {
                x = pd.min;
            }
            x = std::clamp(x, pd.min, pd.max);
            if (pd.type != ParamType::Float) {
                x = std::round(x);
            }
            merge = pd.type == ParamType::Int || pd.type == ParamType::Float;
        }
        v.num = x;
        break;
    }
    case ParamType::Key:
        return ApplyKey(doc, *node, idx, static_cast<uint16_t>(std::clamp(cmd.value, 0.0, 255.0)), text);
    case ParamType::Color: {
        uint32_t rgb = static_cast<uint32_t>(std::clamp(cmd.value, 0.0, 16777215.0));
        if (hasText && !ParseHexColor(*text, rgb)) {
            svc.Toast(L"Use a hex color like #FF3232");
            return true;
        }
        v.num = static_cast<double>(rgb & 0xFFFFFFU);
        merge = true;
        break;
    }
    case ParamType::Text:
    case ParamType::Path:
        if (!hasText) {
            return true;
        }
        v.text = Narrow(*text);
        if (v.text.size() > 4096U) {
            v.text.resize(4096U);
        }
        break;
    case ParamType::Device: {
        if (hasText) {
            v.text = text->empty() ? std::string("any") : Narrow(*text);
            break;
        }
        const int k = static_cast<int>(cmd.value);
        const std::vector<std::string>& ids = Shared().deviceIds;
        if (k == 0) {
            v.text = "any";
        } else if (k > 0 && static_cast<size_t>(k) <= ids.size()) {
            v.text = ids[static_cast<size_t>(k) - 1U];
        } else {
            return true; // "Saved device (not connected)": keep the stored id
        }
        break;
    }
    }
    if (idx < node->params.size() && node->params[idx] == v) {
        return true;
    }
    doc.SetParam(node->id, idx, v, merge);
    return true;
}

} // namespace

bool HandleNodeCmd(EditorServices& svc, const Cmd& cmd, const std::wstring* text) {
    GraphDocument& doc = svc.Doc();
    const auto id = static_cast<NodeId>(cmd.a > 0 ? cmd.a : 0);
    switch (cmd.kind) {
    case CmdKind::NodeParamSet:
        return ApplyParam(svc, cmd, text);
    case CmdKind::NodeParamCapture: {
        const GraphNode* n = doc.FindNode(id);
        if (n == nullptr || cmd.b < 0) {
            return true;
        }
        if (cmd.value > 0.0) { // Capture result delivered on the capture command itself
            return ApplyKey(doc, *n, static_cast<uint16_t>(cmd.b), static_cast<uint16_t>(std::clamp(cmd.value, 0.0, 255.0)),
                            text);
        }
        svc.BeginKeyCapture(cmd);
        return true;
    }
    case CmdKind::NodePickColor:
        if (doc.FindNode(id) != nullptr) {
            svc.StartEyedropper(id);
        }
        return true;
    case CmdKind::NodeLockCenter: {
        const GraphNode* n = doc.FindNode(id);
        if (n == nullptr) {
            return true;
        }
        const int ai = FindParamIndex(n->kind, "anchor");
        if (ai >= 0) {
            ParamValue v = static_cast<size_t>(ai) < n->params.size() ? n->params[static_cast<size_t>(ai)] : ParamValue{};
            v.num = static_cast<double>(AnchorOpt::ScreenCenter);
            doc.SetParam(id, static_cast<uint16_t>(ai), v, false);
            svc.Toast(L"Locked to screen center");
        }
        return true;
    }
    case CmdKind::NodeToggleDisabled:
        if (const GraphNode* n = doc.FindNode(id)) {
            doc.SetNodeDisabled(id, !n->disabled);
        }
        return true;
    case CmdKind::NodeToggleCollapsed:
        if (const GraphNode* n = doc.FindNode(id)) {
            doc.SetNodeCollapsed(id, !n->collapsed);
        }
        return true;
    case CmdKind::NodeRename:
        if (const GraphNode* n = doc.FindNode(id); n != nullptr && text != nullptr) {
            std::wstring w = *text;
            while (!w.empty() && (w.back() == L' ' || w.back() == L'\t')) {
                w.pop_back();
            }
            while (!w.empty() && (w.front() == L' ' || w.front() == L'\t')) {
                w.erase(0, 1);
            }
            if (w.size() > 48U) {
                w.resize(48U);
            }
            std::string name = Narrow(w);
            if (name != n->name) {
                doc.RenameNode(id, std::move(name));
            }
        }
        return true;
    case CmdKind::NodeDelete: {
        std::vector<NodeId> ids = TargetsOf(cmd);
        std::erase_if(ids, [&](NodeId x) { return doc.FindNode(x) == nullptr; });
        if (!ids.empty()) {
            doc.DeleteNodes(ids);
            svc.SelectNone();
        }
        return true;
    }
    case CmdKind::NodeDuplicate: {
        std::vector<NodeId> ids = TargetsOf(cmd);
        std::erase_if(ids, [&](NodeId x) { return doc.FindNode(x) == nullptr; });
        if (!ids.empty()) {
            const std::vector<NodeId> out = doc.Duplicate(ids, 24.0f, 24.0f);
            if (!out.empty()) {
                svc.SelectNode(out.front());
            }
        }
        return true;
    }
    case CmdKind::NodeTrustCommand: {
        const GraphNode* n = doc.FindNode(id);
        if (n != nullptr && n->untrusted && svc.ConfirmTrustCommand(id)) {
            doc.SetNodeTrusted(id);
            svc.Toast(L"Command trusted");
        }
        return true;
    }
    case CmdKind::NodeBrowsePath:
        if (doc.FindNode(id) != nullptr && cmd.b >= 0) {
            svc.BrowseForPath(id, static_cast<uint16_t>(cmd.b));
        }
        return true;
    default:
        return false;
    }
}

} // namespace mask::ui::insp
