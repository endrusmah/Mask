// Ready-made example flows (see graph_templates.hpp).

#include "graph/graph_templates.hpp"

#include "graph/graph_document.hpp"
#include "graph/graph_layout.hpp"
#include "graph/node_catalog.hpp"

#include <algorithm>

namespace mask::graph {

namespace {

constexpr FlowTemplate kTemplates[] = {
    {L"Autoclicker", L"Hold the back side button on your mouse to keep clicking", NodeKind::MouseClick},
    {L"Remap a key", L"Caps Lock acts as Left Shift. Pick any two keys", NodeKind::InputIntercept},
    {L"Click on a color", L"Hold the front side button to click when a color shows up", NodeKind::ColorMatch},
    {L"Repeat a key", L"Press F6 to tap a key every second, and again to stop", NodeKind::TimerInterval},
};

void SetNum(GraphNode& n, uint16_t idx, double value) { n.params[idx].num = value; }

void SetKey(GraphNode& n, uint16_t idx, uint16_t vk, const char* code) {
    n.params[idx].num = static_cast<double>(vk);
    n.params[idx].text = code;
}

} // namespace

std::span<const FlowTemplate> FlowTemplates() noexcept { return kTemplates; }

GraphData MakeTemplateGraph(size_t index) {
    GraphData d{};
    const auto add = [&](NodeKind kind, float x) -> GraphNode& {
        GraphNode n{};
        n.id = d.nextNodeId++;
        n.kind = kind;
        n.x = x;
        n.params = DefaultParams(kind);
        d.nodes.push_back(std::move(n));
        return d.nodes.back();
    };
    const size_t t = std::min(index, std::size(kTemplates) - 1U);
    switch (t) {
    case 0:
        add(NodeKind::MouseTrigger, 0.0f).name = "Autoclicker";
        SetNum(add(NodeKind::MouseClick, kLayoutColumnStep), p::MouseClick::Times, 0.0); // Until released
        break;
    case 1: {
        add(NodeKind::InputIntercept, 0.0f).name = "Remap";
        GraphNode& key = add(NodeKind::Keystroke, kLayoutColumnStep);
        SetKey(key, p::Keystroke::Key, 0xA0, "VK_LSHIFT");
        SetNum(key, p::Keystroke::Mode, static_cast<double>(KeyModeOpt::FollowTrigger));
        break;
    }
    case 2: {
        GraphNode& color = add(NodeKind::ColorMatch, 0.0f);
        color.name = "Click on a color";
        SetNum(color, p::ColorMatch::Arming, static_cast<double>(ArmingOpt::WhileKeyHeld));
        add(NodeKind::MouseClick, kLayoutColumnStep);
        break;
    }
    default: {
        GraphNode& timer = add(NodeKind::TimerInterval, 0.0f);
        timer.name = "Repeat a key";
        SetNum(timer, p::TimerInterval::Arming, static_cast<double>(ArmingOpt::ToggleKey));
        add(NodeKind::Keystroke, kLayoutColumnStep);
        break;
    }
    }
    GraphLink l{};
    l.id = d.nextLinkId++;
    l.fromNode = d.nodes[0].id;
    l.toNode = d.nodes[1].id;
    d.links.push_back(l);
    return d;
}

} // namespace mask::graph
