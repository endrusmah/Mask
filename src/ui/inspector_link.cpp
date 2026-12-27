// Inspector: connection (wire) mode and the Link* command handler.

#include "inspector_internal.hpp"

#include "engine/rule_model.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace mask::ui::insp {

using namespace mask::graph;

namespace {

std::wstring PortName(const NodeDesc& d, bool output, uint8_t port) {
    const char* const* names = output ? d.outputs : d.inputs;
    const uint8_t count = output ? d.outputCount : d.inputCount;
    if (names == nullptr || port >= count) {
        return output ? L"out" : L"in";
    }
    return Widen(names[port]);
}

void EndpointRow(Flow& f, const wchar_t* label, const GraphNode* n, bool output, uint8_t port) {
    const D2D1_RECT_F r = f.Take(22.0f, 0.0f);
    if (!f.Visible(r)) {
        return;
    }
    const D2D1_RECT_F area = LabeledRow(f.ctx, r, label, 48.0f);
    std::wstring text = L"(missing)";
    if (n != nullptr) {
        text = NodeTitle(*n);
        const NodeDesc& d = Describe(n->kind);
        if ((output ? d.outputCount : d.inputCount) > 1U) { // The port only matters when there is a choice
            text += L" \u00B7 " + PortName(d, output, port);
        }
    }
    f.ctx.canvas.TextEx(text.c_str(), GpuCanvas::UiFont::BodyStrong, area, f.ctx.pal.inkPrimary);
}

} // namespace

void RenderLinkMode(Flow& f, const GraphDocument& doc, const GraphLink& l) {
    ViewCtx& ctx = f.ctx;
    const MonoPalette& pal = ctx.pal;
    const auto id = static_cast<int32_t>(l.id);
    const GraphNode* from = doc.FindNode(l.fromNode);
    const GraphNode* to = doc.FindNode(l.toNode);

    // ---- Endpoints ----
    f.Space(8.0f);
    EndpointRow(f, L"From", from, true, l.fromPort);
    EndpointRow(f, L"To", to, false, l.toPort);
    if (l.muted) {
        f.Space(4.0f);
        const D2D1_RECT_F r = f.Take(18.0f, 0.0f);
        if (f.Visible(r)) {
            ctx.canvas.TextEx(L"Turned off: nothing passes here", GpuCanvas::UiFont::Body, r, pal.inkSecondary);
        }
    }

    // ---- Flow mode ----
    Section(f, L"How the next node runs");
    {
        static const wchar_t* const kFull[] = {L"In order", L"Side by side", L"Restart"};
        static const wchar_t* const kShort[] = {L"In order", L"Together", L"Restart"};
        static const DropdownOption kOpts[] = {{L"In order", 0.0}, {L"Side by side", 1.0}, {L"Restart", 2.0}};
        ChoiceSpec s{};
        s.labels = kFull;
        s.shortLabels = kShort;
        s.count = 3;
        s.current = static_cast<double>(l.flow);
        s.options = kOpts;
        s.optionCount = 3;
        ChoiceRow(f, L"Mode", s, Cmd{CmdKind::LinkSetFlow, id, -1, 0.0});
        const wchar_t* help = L"The next node starts after this one finishes.";
        if (l.flow == FlowMode::Parallel) {
            help = L"The next node starts right away, alongside other branches.";
        } else if (l.flow == FlowMode::CancelPrevious) {
            help = L"Restarts the next node if it is still running.";
        }
        Paragraph(f, help, pal.inkMuted, GpuCanvas::UiFont::Body);
    }

    // ---- Timing ----
    Section(f, L"Timing");
    {
        NumberSpec s{};
        s.value = l.delayMs;
        s.min = 0.0;
        s.max = 1000.0;
        s.step = 0.1;
        s.decimals = l.delayMs < 10.0 ? 2 : 1;
        s.unit = L"ms";
        s.logScale = true;
        NumberRow(f, L"Delay", s, Cmd{CmdKind::LinkSetDelay, id, -1, 0.0});
    }
    {
        static const wchar_t* const kJ[] = {L"None", L"\u00B15%", L"\u00B110%", L"\u00B120%"};
        static const double kV[] = {0.0, 5.0, 10.0, 20.0};
        static const DropdownOption kOpts[] = {{L"None", 0.0}, {L"\u00B15%", 5.0}, {L"\u00B110%", 10.0}, {L"\u00B120%", 20.0}};
        ChoiceSpec s{};
        s.labels = kJ;
        s.values = kV;
        s.count = 4;
        s.current = static_cast<double>(l.delayJitterPct);
        s.options = kOpts;
        s.optionCount = 4;
        ChoiceRow(f, L"Vary delay", s, Cmd{CmdKind::LinkSetJitter, id, -1, 0.0});
    }

    // ---- Condition ----
    Section(f, L"Condition");
    {
        static const wchar_t* const kFull[] = {L"Always", L"Layer", L"Key held", L"Chance"};
        static const wchar_t* const kShort[] = {L"Always", L"Layer", L"Key", L"Chance"};
        static const DropdownOption kOpts[] = {
            {L"Always", 0.0}, {L"On a layer", 1.0}, {L"While a key is held", 2.0}, {L"By chance", 3.0}};
        ChoiceSpec s{};
        s.labels = kFull;
        s.shortLabels = kShort;
        s.count = 4;
        s.current = static_cast<double>(l.condition);
        s.options = kOpts;
        s.optionCount = 4;
        ChoiceRow(f, L"Pass when", s, Cmd{CmdKind::LinkSetCondition, id, -1, 0.0});
    }
    const Cmd argCmd{CmdKind::LinkSetConditionArg, id, -1, 0.0};
    switch (l.condition) {
    case EdgeCondition::LayerIs: {
        static const wchar_t* const kL[] = {L"0", L"1", L"2", L"3"};
        static const double kV[] = {0.0, 1.0, 2.0, 3.0};
        const RowArea a = Row(f, L"Layer");
        if (a.visible) {
            Segmented(ctx, a.ctl, kL, kV, 4, static_cast<double>(l.condArg), argCmd);
        }
        const D2D1_RECT_F cap = f.Take(14.0f, 2.0f);
        if (f.Visible(cap)) {
            const std::wstring c = LayerCaption(doc.Data().bank, l.condArg);
            ctx.canvas.TextEx(c.c_str(), GpuCanvas::UiFont::Small,
                              D2D1::RectF(cap.left + f.labelW, cap.top, cap.right, cap.bottom), pal.inkMuted);
        }
        break;
    }
    case EdgeCondition::KeyHeld: {
        const RowArea a = Row(f, L"Key");
        if (a.visible) {
            const auto vk = static_cast<uint16_t>(std::clamp(l.condArg, 0, 255));
            KeyCapture(ctx, a.ctl, vk, vk != 0U ? KeyDisplayName(vk) : std::wstring(L"Click to set"),
                       Cmd{CmdKind::LinkCaptureKey, id, -1, 0.0});
        }
        break;
    }
    case EdgeCondition::Probability: {
        NumberSpec s{};
        s.value = static_cast<double>(l.condArg);
        s.min = 0.0;
        s.max = 100.0;
        s.step = 1.0;
        s.decimals = 0;
        s.unit = L"%";
        NumberRow(f, L"Chance", s, argCmd);
        break;
    }
    case EdgeCondition::Unconditional:
    default:
        break;
    }

    // ---- Label & mute ----
    Section(f, L"Label");
    {
        const RowArea a = Row(f, L"Text");
        if (a.visible) {
            TextField(ctx, a.ctl, Widen(l.label), L"Shown on the connection", Cmd{CmdKind::LinkSetLabel, id, -1, 0.0});
        }
    }
    ToggleRow(f, L"Turn this connection off", l.muted, Cmd{CmdKind::LinkToggleMute, id, -1, 0.0});

    f.Space(14.0f);
    {
        const D2D1_RECT_F d = f.Take(1.0f, 10.0f);
        if (f.Visible(d)) {
            Divider(ctx, d);
        }
    }
    const D2D1_RECT_F b = f.Take(kRowH);
    if (f.Visible(b)) {
        Button(ctx, CenterCtl(b), L"Delete connection", Cmd{CmdKind::LinkDelete, id, -1, 0.0}, ButtonStyle::Hazard, false,
               Icon::Trash);
    }
}

// =====================================================================================
//  Commands
// =====================================================================================

namespace {

bool NumberFrom(EditorServices& svc, const Cmd& cmd, const std::wstring* text, double& out) {
    out = cmd.value;
    if (text != nullptr && !ParseNumber(*text, out)) {
        svc.Toast(L"Enter a number");
        return false;
    }
    return std::isfinite(out);
}

void SetKeyArg(GraphLink& l, uint16_t vk, const std::wstring* text) {
    if (text != nullptr && !text->empty()) {
        const uint16_t parsed = mask::rules::CodeStringToVk(Narrow(*text));
        if (parsed != 0U) {
            vk = parsed;
        }
    }
    vk = static_cast<uint16_t>(vk & 0xFFU);
    l.condArg = vk;
    l.condText = vk != 0U ? mask::rules::VkToCodeString(vk) : std::string();
}

} // namespace

bool HandleLinkCmd(EditorServices& svc, const Cmd& cmd, const std::wstring* text) {
    GraphDocument& doc = svc.Doc();
    const GraphLink* cur = doc.FindLink(static_cast<LinkId>(cmd.a > 0 ? cmd.a : 0));
    switch (cmd.kind) {
    case CmdKind::LinkSetFlow:
    case CmdKind::LinkSetDelay:
    case CmdKind::LinkSetJitter:
    case CmdKind::LinkSetCondition:
    case CmdKind::LinkSetConditionArg:
    case CmdKind::LinkCaptureKey:
    case CmdKind::LinkSetLabel:
    case CmdKind::LinkToggleMute:
    case CmdKind::LinkDelete:
        break;
    default:
        return false;
    }
    if (cur == nullptr) {
        return true;
    }
    GraphLink l = *cur;
    bool merge = false;
    switch (cmd.kind) {
    case CmdKind::LinkSetFlow:
        l.flow = static_cast<FlowMode>(std::clamp(static_cast<int>(cmd.value), 0, 2));
        break;
    case CmdKind::LinkSetDelay: {
        double ms = 0.0;
        if (!NumberFrom(svc, cmd, text, ms)) {
            return true;
        }
        if (text == nullptr && ms <= LogSliderMin(0.0, 0.1) * 1.0001) {
            ms = 0.0; // Left end of the log slider
        }
        l.delayMs = std::clamp(ms, 0.0, 60000.0);
        merge = true;
        break;
    }
    case CmdKind::LinkSetJitter: {
        static constexpr int kAllowed[] = {0, 5, 10, 20, 35};
        const int want = static_cast<int>(std::lround(cmd.value));
        int best = 0;
        for (int a : kAllowed) {
            if (std::abs(a - want) < std::abs(best - want)) {
                best = a;
            }
        }
        l.delayJitterPct = static_cast<uint8_t>(best);
        break;
    }
    case CmdKind::LinkSetCondition: {
        const auto c = static_cast<EdgeCondition>(std::clamp(static_cast<int>(cmd.value), 0, 3));
        if (c != l.condition) {
            l.condition = c;
            l.condText.clear();
            l.condArg = c == EdgeCondition::Probability ? 50 : 0;
            if (c == EdgeCondition::LayerIs) {
                l.condArg = 1;
            }
        }
        break;
    }
    case CmdKind::LinkSetConditionArg: {
        if (l.condition == EdgeCondition::KeyHeld) {
            SetKeyArg(l, static_cast<uint16_t>(std::clamp(cmd.value, 0.0, 255.0)), text);
            break;
        }
        double v = 0.0;
        if (!NumberFrom(svc, cmd, text, v)) {
            return true;
        }
        if (l.condition == EdgeCondition::LayerIs) {
            l.condArg = std::clamp(static_cast<int32_t>(std::lround(v)), 0, static_cast<int32_t>(kLayerCount) - 1);
        } else {
            l.condArg = std::clamp(static_cast<int32_t>(std::lround(v)), 0, 100);
            merge = true;
        }
        break;
    }
    case CmdKind::LinkCaptureKey:
        if (cmd.value > 0.0) {
            SetKeyArg(l, static_cast<uint16_t>(std::clamp(cmd.value, 0.0, 255.0)), text);
            break;
        }
        svc.BeginKeyCapture(cmd);
        return true;
    case CmdKind::LinkSetLabel: {
        if (text == nullptr) {
            return true;
        }
        std::wstring w = *text;
        if (w.size() > 32U) {
            w.resize(32U);
        }
        l.label = Narrow(w);
        break;
    }
    case CmdKind::LinkToggleMute:
        l.muted = !l.muted;
        break;
    case CmdKind::LinkDelete: {
        const LinkId del[] = {l.id};
        doc.DeleteLinks(del);
        svc.SelectNone();
        return true;
    }
    default:
        return false;
    }
    if (!(l == *cur)) {
        doc.UpdateLink(l, merge);
    }
    return true;
}

} // namespace mask::ui::insp
