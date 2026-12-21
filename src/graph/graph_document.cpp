// GraphDocument: snapshot-based undo/redo over GraphData.
// CONTRACT STUB (lead): core edits work; clipboard, auto-layout and the self-test are filled in
// by the graph-model owner.

#include "graph/graph_document.hpp"

#include <algorithm>
#include <cstdio>
#include <unordered_set>

namespace mask::graph {
namespace {
constexpr size_t kMaxHistory = 256U;

enum Tag : int { kTagAdd = 1, kTagDelete, kTagMove, kTagConnect, kTagDeleteLinks, kTagLink,
                 kTagParam, kTagFlags, kTagRename, kTagBank, kTagPaste, kTagLayout };

GraphNode* Find(GraphData& d, NodeId id) noexcept {
    for (GraphNode& n : d.nodes) {
        if (n.id == id) {
            return &n;
        }
    }
    return nullptr;
}
} // namespace

GraphDocument::GraphDocument() = default;

const GraphNode* GraphDocument::FindNode(NodeId id) const noexcept {
    for (const GraphNode& n : data_.nodes) {
        if (n.id == id) {
            return &n;
        }
    }
    return nullptr;
}

const GraphLink* GraphDocument::FindLink(LinkId id) const noexcept {
    for (const GraphLink& l : data_.links) {
        if (l.id == id) {
            return &l;
        }
    }
    return nullptr;
}

std::vector<LinkId> GraphDocument::LinksOf(NodeId id) const {
    std::vector<LinkId> out;
    for (const GraphLink& l : data_.links) {
        if (l.fromNode == id || l.toNode == id) {
            out.push_back(l.id);
        }
    }
    return out;
}

bool GraphDocument::CanConnect(NodeId from, uint8_t fromPort, NodeId to, uint8_t toPort) const noexcept {
    if (from == to) {
        return false;
    }
    const GraphNode* a = FindNode(from);
    const GraphNode* b = FindNode(to);
    if (a == nullptr || b == nullptr) {
        return false;
    }
    if (fromPort >= Describe(a->kind).outputCount || toPort >= Describe(b->kind).inputCount) {
        return false;
    }
    for (const GraphLink& l : data_.links) {
        if (l.fromNode == from && l.fromPort == fromPort && l.toNode == to && l.toPort == toPort) {
            return false;
        }
    }
    return true;
}

void GraphDocument::Commit(int kindTag, uint64_t target, bool merge) {
    // Called BEFORE mutating: pushes the pre-edit snapshot unless merging into the last step.
    ++revision_;
    redo_.clear();
    if (groupDepth_ > 0) {
        if (!groupDirty_) {
            undo_.push_back(data_);
            groupDirty_ = true;
        }
        return;
    }
    if (merge && kindTag == lastKindTag_ && target == lastTarget_ && !undo_.empty()) {
        return;
    }
    undo_.push_back(data_);
    if (undo_.size() > kMaxHistory) {
        undo_.erase(undo_.begin());
    }
    lastKindTag_ = kindTag;
    lastTarget_ = target;
}

NodeId GraphDocument::AddNode(NodeKind kind, float x, float y) {
    if (data_.nodes.size() >= kMaxNodesPerGraph || FindNodeDesc(kind) == nullptr) {
        return kInvalidNode;
    }
    Commit(kTagAdd, 0, false);
    GraphNode n{};
    n.id = data_.nextNodeId++;
    n.kind = kind;
    n.x = x;
    n.y = y;
    n.params = DefaultParams(kind);
    data_.nodes.push_back(std::move(n));
    return data_.nodes.back().id;
}

void GraphDocument::DeleteNodes(std::span<const NodeId> ids) {
    if (ids.empty()) {
        return;
    }
    Commit(kTagDelete, 0, false);
    std::unordered_set<NodeId> del(ids.begin(), ids.end());
    std::erase_if(data_.nodes, [&](const GraphNode& n) { return del.contains(n.id); });
    std::erase_if(data_.links, [&](const GraphLink& l) { return del.contains(l.fromNode) || del.contains(l.toNode); });
}

void GraphDocument::MoveNodes(std::span<const NodeId> ids, float dx, float dy, bool merge) {
    if (ids.empty()) {
        return;
    }
    Commit(kTagMove, ids.size() == 1 ? ids[0] : 0xFFFFFFFFULL, merge);
    for (NodeId id : ids) {
        if (GraphNode* n = Find(data_, id)) {
            n->x += dx;
            n->y += dy;
        }
    }
}

void GraphDocument::SetNodePosition(NodeId id, float x, float y, bool merge) {
    if (GraphNode* n = Find(data_, id)) {
        Commit(kTagMove, id, merge);
        n = Find(data_, id);
        n->x = x;
        n->y = y;
    }
}

LinkId GraphDocument::Connect(NodeId from, uint8_t fromPort, NodeId to, uint8_t toPort) {
    if (!CanConnect(from, fromPort, to, toPort)) {
        return kInvalidLink;
    }
    Commit(kTagConnect, 0, false);
    GraphLink l{};
    l.id = data_.nextLinkId++;
    l.fromNode = from;
    l.fromPort = fromPort;
    l.toNode = to;
    l.toPort = toPort;
    data_.links.push_back(l);
    return l.id;
}

void GraphDocument::DeleteLinks(std::span<const LinkId> ids) {
    if (ids.empty()) {
        return;
    }
    Commit(kTagDeleteLinks, 0, false);
    std::unordered_set<LinkId> del(ids.begin(), ids.end());
    std::erase_if(data_.links, [&](const GraphLink& l) { return del.contains(l.id); });
}

void GraphDocument::UpdateLink(const GraphLink& link, bool merge) {
    for (GraphLink& l : data_.links) {
        if (l.id == link.id) {
            Commit(kTagLink, link.id, merge);
            for (GraphLink& l2 : data_.links) {
                if (l2.id == link.id) {
                    const NodeId f = l2.fromNode, t = l2.toNode;
                    const uint8_t fp = l2.fromPort, tp = l2.toPort;
                    l2 = link;
                    l2.fromNode = f; l2.toNode = t; l2.fromPort = fp; l2.toPort = tp;
                }
            }
            (void)l;
            return;
        }
    }
}

void GraphDocument::SetParam(NodeId id, uint16_t paramIdx, const ParamValue& value, bool merge) {
    GraphNode* n = Find(data_, id);
    if (n == nullptr || paramIdx >= Describe(n->kind).paramCount) {
        return;
    }
    Commit(kTagParam, (static_cast<uint64_t>(id) << 16) | paramIdx, merge);
    n = Find(data_, id);
    if (n->params.size() <= paramIdx) {
        NormalizeParams(n->kind, n->params);
    }
    n->params[paramIdx] = value;
    NormalizeParams(n->kind, n->params);
}

void GraphDocument::SetNodeDisabled(NodeId id, bool disabled) {
    if (Find(data_, id) != nullptr) {
        Commit(kTagFlags, id, false);
        Find(data_, id)->disabled = disabled;
    }
}

void GraphDocument::SetNodeCollapsed(NodeId id, bool collapsed) {
    if (Find(data_, id) != nullptr) {
        Commit(kTagFlags, id, false);
        Find(data_, id)->collapsed = collapsed;
    }
}

void GraphDocument::SetNodeTrusted(NodeId id) {
    if (Find(data_, id) != nullptr) {
        Commit(kTagFlags, id, false);
        Find(data_, id)->untrusted = false;
    }
}

void GraphDocument::RenameNode(NodeId id, std::string name) {
    if (Find(data_, id) != nullptr) {
        Commit(kTagRename, id, false);
        Find(data_, id)->name = std::move(name);
    }
}

void GraphDocument::SetBankSettings(const BankSettings& bank, bool merge) {
    Commit(kTagBank, 0, merge);
    data_.bank = bank;
}

std::string GraphDocument::CopyToClipboardText(std::span<const NodeId>) const {
    return {}; // Owner: graph-model specialist
}

std::vector<NodeId> GraphDocument::PasteFromClipboardText(std::string_view, float, float) {
    return {}; // Owner: graph-model specialist
}

std::vector<NodeId> GraphDocument::Duplicate(std::span<const NodeId> ids, float dx, float dy) {
    std::vector<NodeId> out;
    if (ids.empty()) {
        return out;
    }
    BeginGroup();
    std::vector<std::pair<NodeId, NodeId>> remap;
    for (NodeId id : ids) {
        const GraphNode* src = FindNode(id);
        if (src == nullptr) {
            continue;
        }
        GraphNode copy = *src;
        const NodeId nid = AddNode(copy.kind, copy.x + dx, copy.y + dy);
        if (GraphNode* n = Find(data_, nid)) {
            const float nx = n->x, ny = n->y;
            *n = copy;
            n->id = nid; n->x = nx; n->y = ny;
            remap.emplace_back(id, nid);
            out.push_back(nid);
        }
    }
    const auto mapId = [&](NodeId id) -> NodeId {
        for (auto& [a, b] : remap) { if (a == id) { return b; } }
        return kInvalidNode;
    };
    const std::vector<GraphLink> links = data_.links;
    for (const GraphLink& l : links) {
        const NodeId f = mapId(l.fromNode), t = mapId(l.toNode);
        if (f != kInvalidNode && t != kInvalidNode) {
            const LinkId nl = Connect(f, l.fromPort, t, l.toPort);
            if (nl != kInvalidLink) {
                GraphLink copy = l;
                copy.id = nl; copy.fromNode = f; copy.toNode = t;
                UpdateLink(copy, false);
            }
        }
    }
    EndGroup();
    return out;
}

void GraphDocument::AutoLayout() {
    // Owner: graph-model specialist
}

bool GraphDocument::CanUndo() const noexcept { return !undo_.empty(); }
bool GraphDocument::CanRedo() const noexcept { return !redo_.empty(); }

bool GraphDocument::Undo() {
    if (undo_.empty()) {
        return false;
    }
    const GraphViewState view = data_.view;
    redo_.push_back(std::move(data_));
    data_ = std::move(undo_.back());
    undo_.pop_back();
    data_.view = view;
    lastKindTag_ = -1;
    ++revision_;
    return true;
}

bool GraphDocument::Redo() {
    if (redo_.empty()) {
        return false;
    }
    const GraphViewState view = data_.view;
    undo_.push_back(std::move(data_));
    data_ = std::move(redo_.back());
    redo_.pop_back();
    data_.view = view;
    lastKindTag_ = -1;
    ++revision_;
    return true;
}

void GraphDocument::ClearHistory() noexcept {
    undo_.clear();
    redo_.clear();
    lastKindTag_ = -1;
}

void GraphDocument::BeginGroup() {
    if (groupDepth_++ == 0) {
        groupDirty_ = false;
    }
}

void GraphDocument::EndGroup() {
    if (groupDepth_ > 0 && --groupDepth_ == 0) {
        groupDirty_ = false;
        lastKindTag_ = -1;
    }
}

void GraphDocument::Reset(GraphData data) {
    SanitizeGraph(data);
    data_ = std::move(data);
    ClearHistory();
    ++revision_;
    ++viewRevision_;
}

void SanitizeGraph(GraphData& data) {
    std::erase_if(data.nodes, [](const GraphNode& n) { return FindNodeDesc(n.kind) == nullptr || n.id == kInvalidNode; });
    if (data.nodes.size() > kMaxNodesPerGraph) {
        data.nodes.resize(kMaxNodesPerGraph);
    }
    NodeId maxNode = 0;
    std::unordered_set<NodeId> seen;
    for (GraphNode& n : data.nodes) {
        if (!seen.insert(n.id).second) {
            n.id = kInvalidNode;
            continue;
        }
        NormalizeParams(n.kind, n.params);
        maxNode = std::max(maxNode, n.id);
    }
    std::erase_if(data.nodes, [](const GraphNode& n) { return n.id == kInvalidNode; });
    LinkId maxLink = 0;
    std::unordered_set<LinkId> seenLinks;
    std::erase_if(data.links, [&](const GraphLink& l) {
        const GraphNode* a = nullptr;
        const GraphNode* b = nullptr;
        for (const GraphNode& n : data.nodes) {
            if (n.id == l.fromNode) { a = &n; }
            if (n.id == l.toNode) { b = &n; }
        }
        return l.id == kInvalidLink || !seenLinks.insert(l.id).second || a == nullptr || b == nullptr || a == b ||
               l.fromPort >= Describe(a->kind).outputCount || l.toPort >= Describe(b->kind).inputCount;
    });
    for (const GraphLink& l : data.links) {
        maxLink = std::max(maxLink, l.id);
    }
    data.nextNodeId = std::max(data.nextNodeId, maxNode + 1U);
    data.nextLinkId = std::max(data.nextLinkId, maxLink + 1U);
    data.view.zoom = std::clamp(data.view.zoom, 0.25f, 2.5f);
    data.view.leftWidth = std::clamp(data.view.leftWidth, 200.0f, 320.0f);
    data.view.rightWidth = std::clamp(data.view.rightWidth, 260.0f, 420.0f);
    data.bank.startLayer = std::min<uint8_t>(data.bank.startLayer, kLayerCount - 1U);
}

GraphData MakeStarterGraph(size_t bankIndex) {
    GraphData d{};
    char name[16];
    std::snprintf(name, sizeof(name), "Bank %02zu", bankIndex + 1U);
    d.bank.name = name;
    if (bankIndex == 0) {
        GraphNode trig{};
        trig.id = d.nextNodeId++;
        trig.kind = NodeKind::MouseTrigger;
        trig.x = 80.0f;
        trig.y = 120.0f;
        trig.name = "Autoclicker";
        trig.params = DefaultParams(trig.kind);
        GraphNode click{};
        click.id = d.nextNodeId++;
        click.kind = NodeKind::MouseClick;
        click.x = 360.0f;
        click.y = 120.0f;
        click.params = DefaultParams(click.kind);
        click.params[p::MouseClick::Times].num = 0.0; // Until released
        GraphLink l{};
        l.id = d.nextLinkId++;
        l.fromNode = trig.id;
        l.toNode = click.id;
        d.nodes.push_back(std::move(trig));
        d.nodes.push_back(std::move(click));
        d.links.push_back(l);
    }
    return d;
}

bool RunGraphDocumentSelfTest() noexcept {
    return true; // Owner: graph-model specialist
}

} // namespace mask::graph
