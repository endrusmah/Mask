// GraphDocument: snapshot-based undo/redo over GraphData, clipboard fragments, auto-layout entry
// point and graph sanitization.
//
// Undo model: every undoable edit calls Commit() *before* mutating, which pushes a snapshot of
// the pre-edit data (unless merging into the previous step or inside an already-dirty group).
// Undo/Redo swap whole snapshots but always keep the *current* view state, so camera / panel /
// grid changes are never undone. Edits that would not change anything return early and leave
// no history entry.

#include "graph/graph_document.hpp"

#include "graph/graph_json.hpp"
#include "graph/graph_layout.hpp"
#include "graph/json_lite.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace mask::graph {
namespace {

constexpr size_t kMaxHistory        = 256U;
constexpr size_t kHistoryByteBudget = 96U * 1024U * 1024U; // Rough cap for very large graphs
constexpr size_t kMinHistoryKept    = 16U;
constexpr size_t kMaxLinksPerGraph  = kMaxNodesPerGraph * 8U;
constexpr NodeId kMaxValidId        = 0x7FFFFFFFU;
constexpr const char* kFragmentSchema = "mask.graph.fragment";
constexpr const char* kGraphSchema    = "mask.graph";

enum Tag : int { kTagAdd = 1, kTagDelete, kTagMove, kTagConnect, kTagDeleteLinks, kTagLink,
                 kTagParam, kTagFlags, kTagRename, kTagBank, kTagPaste, kTagLayout };

// Hash of the last fragment produced by CopyToClipboardText in this process. A paste whose
// text matches keeps the command nodes' trust flags; any other text (another app, a web page)
// is treated like an import and its Launch App / Run Command nodes come in untrusted.
std::atomic<uint64_t> g_lastCopyHash{0};

uint64_t Fnv1a(std::string_view s) noexcept {
    uint64_t h = 1469598103934665603ULL;
    for (const char c : s) {
        h ^= static_cast<unsigned char>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

GraphNode* Find(GraphData& d, NodeId id) noexcept {
    for (GraphNode& n : d.nodes) {
        if (n.id == id) {
            return &n;
        }
    }
    return nullptr;
}

GraphLink* FindLinkMut(GraphData& d, LinkId id) noexcept {
    for (GraphLink& l : d.links) {
        if (l.id == id) {
            return &l;
        }
    }
    return nullptr;
}

size_t EstimateBytes(const GraphData& d) noexcept {
    size_t bytes = sizeof(GraphData) + d.links.size() * (sizeof(GraphLink) + 16U);
    for (const GraphNode& n : d.nodes) {
        bytes += sizeof(GraphNode) + n.name.size() + n.params.size() * (sizeof(ParamValue) + 8U);
    }
    return bytes;
}

uint64_t HashIds(std::span<const NodeId> ids) noexcept {
    uint64_t h = 1469598103934665603ULL;
    for (const NodeId id : ids) {
        h ^= id;
        h *= 1099511628211ULL;
    }
    return h;
}

bool SanitizeCoord(float& v) noexcept {
    if (!std::isfinite(v)) {
        v = 0.0f;
        return true;
    }
    v = std::clamp(v, -1.0e6f, 1.0e6f);
    return false;
}

bool LinkPortsValid(const GraphData& d, const GraphLink& l) noexcept {
    const GraphNode* a = nullptr;
    const GraphNode* b = nullptr;
    for (const GraphNode& n : d.nodes) {
        if (n.id == l.fromNode) { a = &n; }
        if (n.id == l.toNode) { b = &n; }
    }
    return a != nullptr && b != nullptr && a != b &&
           l.fromPort < Describe(a->kind).outputCount && l.toPort < Describe(b->kind).inputCount;
}

bool SameEndpoints(const GraphLink& a, const GraphLink& b) noexcept {
    return a.fromNode == b.fromNode && a.fromPort == b.fromPort && a.toNode == b.toNode && a.toPort == b.toPort;
}

/// Inserts `nodes` (with their own ids) and `links` (referring to those ids) into `d` with
/// fresh ids, offset by (dx, dy). NodeRef params pointing inside the set are remapped.
/// Returns the new node ids in input order.
std::vector<NodeId> InsertFragment(GraphData& d, std::vector<GraphNode> nodes, const std::vector<GraphLink>& links,
                                   float dx, float dy) {
    std::unordered_map<NodeId, NodeId> remap;
    std::vector<NodeId> out;
    out.reserve(nodes.size());
    const size_t room = kMaxNodesPerGraph > d.nodes.size() ? kMaxNodesPerGraph - d.nodes.size() : 0U;
    if (nodes.size() > room) {
        nodes.resize(room);
    }
    const size_t firstNew = d.nodes.size();
    for (GraphNode& n : nodes) {
        const NodeId oldId = n.id;
        n.id = d.nextNodeId++;
        if (oldId != kInvalidNode) {
            remap.emplace(oldId, n.id);
        }
        n.x += dx;
        n.y += dy;
        SanitizeCoord(n.x);
        SanitizeCoord(n.y);
        out.push_back(n.id);
        d.nodes.push_back(std::move(n));
    }
    for (size_t i = firstNew; i < d.nodes.size(); ++i) {
        GraphNode& n = d.nodes[i];
        const NodeDesc& desc = Describe(n.kind);
        for (uint16_t p = 0; p < desc.paramCount && p < n.params.size(); ++p) {
            if (desc.params[p].type == ParamType::NodeRef) {
                const auto it = remap.find(static_cast<NodeId>(n.params[p].num));
                if (it != remap.end()) {
                    n.params[p].num = static_cast<double>(it->second);
                }
            }
        }
    }
    for (const GraphLink& src : links) {
        if (d.links.size() >= kMaxLinksPerGraph) {
            break;
        }
        const auto f = remap.find(src.fromNode);
        const auto t = remap.find(src.toNode);
        if (f == remap.end() || t == remap.end()) {
            continue;
        }
        GraphLink l = src;
        l.fromNode = f->second;
        l.toNode = t->second;
        SanitizeLinkFields(l);
        if (!LinkPortsValid(d, l)) {
            continue;
        }
        const bool dup = std::any_of(d.links.begin(), d.links.end(), [&](const GraphLink& e) { return SameEndpoints(e, l); });
        if (dup) {
            continue;
        }
        l.id = d.nextLinkId++;
        d.links.push_back(std::move(l));
    }
    return out;
}

} // namespace

GraphDocument::GraphDocument() = default;

// =====================================================================================
//  Read access
// =====================================================================================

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
    if (from == to || data_.links.size() >= kMaxLinksPerGraph) {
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

// =====================================================================================
//  History core
// =====================================================================================

void GraphDocument::Commit(int kindTag, uint64_t target, bool merge) {
    // Called BEFORE mutating: pushes the pre-edit snapshot unless merging into the last step.
    ++revision_;
    redo_.clear();
    if (groupDepth_ > 0) {
        if (!groupDirty_) {
            undo_.push_back(data_);
            groupDirty_ = true;
        }
        lastKindTag_ = -1;
    } else {
        if (merge && kindTag == lastKindTag_ && target == lastTarget_ && !undo_.empty()) {
            return;
        }
        undo_.push_back(data_);
        lastKindTag_ = kindTag;
        lastTarget_ = target;
    }
    // History cap: entry count, plus a rough memory budget for huge graphs.
    const size_t perSnapshot = std::max<size_t>(EstimateBytes(data_), 1U);
    while (undo_.size() > kMaxHistory ||
           (undo_.size() > kMinHistoryKept && undo_.size() * perSnapshot > kHistoryByteBudget)) {
        undo_.erase(undo_.begin());
    }
}

// =====================================================================================
//  Structural edits
// =====================================================================================

NodeId GraphDocument::AddNode(NodeKind kind, float x, float y) {
    if (data_.nodes.size() >= kMaxNodesPerGraph || FindNodeDesc(kind) == nullptr ||
        data_.nextNodeId >= kMaxValidId) {
        return kInvalidNode;
    }
    Commit(kTagAdd, 0, false);
    GraphNode n{};
    n.id = data_.nextNodeId++;
    n.kind = kind;
    n.x = x;
    n.y = y;
    SanitizeCoord(n.x);
    SanitizeCoord(n.y);
    n.params = DefaultParams(kind);
    data_.nodes.push_back(std::move(n));
    return data_.nodes.back().id;
}

void GraphDocument::DeleteNodes(std::span<const NodeId> ids) {
    std::unordered_set<NodeId> del;
    for (const NodeId id : ids) {
        if (FindNode(id) != nullptr) {
            del.insert(id);
        }
    }
    if (del.empty()) {
        return;
    }
    Commit(kTagDelete, 0, false);
    std::erase_if(data_.nodes, [&](const GraphNode& n) { return del.contains(n.id); });
    std::erase_if(data_.links, [&](const GraphLink& l) { return del.contains(l.fromNode) || del.contains(l.toNode); });
}

void GraphDocument::MoveNodes(std::span<const NodeId> ids, float dx, float dy, bool merge) {
    if (ids.empty() || !std::isfinite(dx) || !std::isfinite(dy) || (dx == 0.0f && dy == 0.0f)) {
        return;
    }
    const bool any = std::any_of(ids.begin(), ids.end(), [&](NodeId id) { return FindNode(id) != nullptr; });
    if (!any) {
        return;
    }
    Commit(kTagMove, ids.size() == 1 ? ids[0] : (HashIds(ids) | 0x8000000000000000ULL), merge);
    for (const NodeId id : ids) {
        if (GraphNode* n = Find(data_, id)) {
            n->x += dx;
            n->y += dy;
            SanitizeCoord(n->x);
            SanitizeCoord(n->y);
        }
    }
}

void GraphDocument::SetNodePosition(NodeId id, float x, float y, bool merge) {
    const GraphNode* cur = FindNode(id);
    if (cur == nullptr || !std::isfinite(x) || !std::isfinite(y) || (cur->x == x && cur->y == y)) {
        return;
    }
    Commit(kTagMove, id, merge);
    GraphNode* n = Find(data_, id);
    n->x = x;
    n->y = y;
    SanitizeCoord(n->x);
    SanitizeCoord(n->y);
}

LinkId GraphDocument::Connect(NodeId from, uint8_t fromPort, NodeId to, uint8_t toPort) {
    if (!CanConnect(from, fromPort, to, toPort) || data_.nextLinkId >= kMaxValidId) {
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
    std::unordered_set<LinkId> del;
    for (const LinkId id : ids) {
        if (FindLink(id) != nullptr) {
            del.insert(id);
        }
    }
    if (del.empty()) {
        return;
    }
    Commit(kTagDeleteLinks, 0, false);
    std::erase_if(data_.links, [&](const GraphLink& l) { return del.contains(l.id); });
}

void GraphDocument::UpdateLink(const GraphLink& link, bool merge) {
    const GraphLink* cur = FindLink(link.id);
    if (cur == nullptr) {
        return;
    }
    // Endpoints are immutable through UpdateLink: rewire = delete + connect.
    GraphLink next = link;
    next.fromNode = cur->fromNode;
    next.fromPort = cur->fromPort;
    next.toNode = cur->toNode;
    next.toPort = cur->toPort;
    SanitizeLinkFields(next);
    if (next == *cur) {
        return;
    }
    Commit(kTagLink, link.id, merge);
    *FindLinkMut(data_, link.id) = std::move(next);
}

// =====================================================================================
//  Node edits
// =====================================================================================

void GraphDocument::SetParam(NodeId id, uint16_t paramIdx, const ParamValue& value, bool merge) {
    const GraphNode* cur = FindNode(id);
    if (cur == nullptr || paramIdx >= Describe(cur->kind).paramCount) {
        return;
    }
    std::vector<ParamValue> params = cur->params;
    NormalizeParams(cur->kind, params);
    params[paramIdx] = value;
    NormalizeParams(cur->kind, params);
    if (params == cur->params) {
        return;
    }
    Commit(kTagParam, (static_cast<uint64_t>(id) << 16) | paramIdx, merge);
    Find(data_, id)->params = std::move(params);
}

void GraphDocument::SetNodeDisabled(NodeId id, bool disabled) {
    const GraphNode* cur = FindNode(id);
    if (cur != nullptr && cur->disabled != disabled) {
        Commit(kTagFlags, id, false);
        Find(data_, id)->disabled = disabled;
    }
}

void GraphDocument::SetNodeCollapsed(NodeId id, bool collapsed) {
    const GraphNode* cur = FindNode(id);
    if (cur != nullptr && cur->collapsed != collapsed) {
        Commit(kTagFlags, id, false);
        Find(data_, id)->collapsed = collapsed;
    }
}

void GraphDocument::SetNodeTrusted(NodeId id) {
    const GraphNode* cur = FindNode(id);
    if (cur != nullptr && cur->untrusted) {
        Commit(kTagFlags, id, false);
        Find(data_, id)->untrusted = false;
    }
}

void GraphDocument::RenameNode(NodeId id, std::string name) {
    const GraphNode* cur = FindNode(id);
    if (cur == nullptr) {
        return;
    }
    if (name.size() > 256U) {
        size_t cut = 256U;
        while (cut > 0U && (static_cast<unsigned char>(name[cut]) & 0xC0U) == 0x80U) {
            --cut;
        }
        name.resize(cut);
    }
    if (cur->name == name) {
        return;
    }
    Commit(kTagRename, id, false);
    Find(data_, id)->name = std::move(name);
}

void GraphDocument::SetBankSettings(const BankSettings& bank, bool merge) {
    BankSettings next = bank;
    next.startLayer = std::min<uint8_t>(next.startLayer, kLayerCount - 1U);
    if (static_cast<uint8_t>(next.releasePolicy) > 1U) { next.releasePolicy = ReleasePolicy::FinishRun; }
    if (static_cast<uint8_t>(next.concurrency) > 3U) { next.concurrency = FlowConcurrency::Restart; }
    if (static_cast<uint8_t>(next.priority) > 3U) { next.priority = FlowPriority::Normal; }
    if (next == data_.bank) {
        return;
    }
    Commit(kTagBank, 0, merge);
    data_.bank = std::move(next);
}

// =====================================================================================
//  Clipboard & duplication
// =====================================================================================

std::string GraphDocument::CopyToClipboardText(std::span<const NodeId> ids) const {
    std::unordered_set<NodeId> set;
    json::Value nodes = json::Value::Array();
    for (const NodeId id : ids) {
        const GraphNode* n = FindNode(id);
        if (n != nullptr && set.insert(id).second) {
            nodes.Push(NodeToJson(*n));
        }
    }
    if (set.empty()) {
        return {};
    }
    json::Value links = json::Value::Array();
    for (const GraphLink& l : data_.links) {
        if (set.contains(l.fromNode) && set.contains(l.toNode)) {
            links.Push(LinkToJson(l));
        }
    }
    json::Value root = json::Value::Object();
    root.Add("schema", json::Value::Str(kFragmentSchema));
    root.Add("version", json::Value::Num(kGraphSchemaVersion));
    root.Add("nodes", std::move(nodes));
    root.Add("links", std::move(links));
    std::string text = json::Write(root, false);
    g_lastCopyHash.store(Fnv1a(text), std::memory_order_relaxed);
    return text;
}

std::vector<NodeId> GraphDocument::PasteFromClipboardText(std::string_view text, float x, float y) {
    if (text.empty() || !std::isfinite(x) || !std::isfinite(y)) {
        return {};
    }
    // Clipboard text may carry trailing NULs / whitespace from other apps.
    while (!text.empty() && (text.back() == '\0' || text.back() == ' ' || text.back() == '\n' ||
                             text.back() == '\r' || text.back() == '\t')) {
        text.remove_suffix(1);
    }
    json::Value root;
    if (!json::Parse(text, root, nullptr) || !root.IsObj()) {
        return {};
    }
    if (const json::Value* schema = root.Find("schema"); schema != nullptr) {
        if (!schema->IsStr() || (schema->str != kFragmentSchema && schema->str != kGraphSchema)) {
            return {};
        }
    }
    const json::Value* jn = root.Find("nodes");
    if (jn == nullptr || !jn->IsArr()) {
        return {};
    }
    const bool internal = Fnv1a(text) == g_lastCopyHash.load(std::memory_order_relaxed);
    std::vector<GraphNode> nodes;
    std::unordered_set<NodeId> seenIds;
    for (const json::Value& v : jn->arr) {
        if (nodes.size() >= kMaxNodesPerGraph) {
            break;
        }
        GraphNode n{};
        if (!NodeFromJson(v, n)) {
            continue;
        }
        if (n.id != kInvalidNode && !seenIds.insert(n.id).second) {
            n.id = kInvalidNode; // Duplicate id inside the fragment: paste unlinked
        }
        if ((Describe(n.kind).flags & kNodeRunsCommand) != 0U && !internal) {
            n.untrusted = true;
        }
        nodes.push_back(std::move(n));
    }
    if (nodes.empty() || data_.nodes.size() >= kMaxNodesPerGraph) {
        return {};
    }
    std::vector<GraphLink> links;
    if (const json::Value* jl = root.Find("links"); jl != nullptr && jl->IsArr()) {
        for (const json::Value& v : jl->arr) {
            if (links.size() >= kMaxLinksPerGraph) {
                break;
            }
            GraphLink l{};
            if (LinkFromJson(v, l)) {
                links.push_back(std::move(l));
            }
        }
    }
    float minX = nodes[0].x;
    float minY = nodes[0].y;
    for (const GraphNode& n : nodes) {
        minX = std::min(minX, n.x);
        minY = std::min(minY, n.y);
    }
    Commit(kTagPaste, 0, false);
    return InsertFragment(data_, std::move(nodes), links, x - minX, y - minY);
}

std::vector<NodeId> GraphDocument::Duplicate(std::span<const NodeId> ids, float dx, float dy) {
    std::unordered_set<NodeId> set;
    std::vector<GraphNode> nodes;
    for (const NodeId id : ids) {
        const GraphNode* n = FindNode(id);
        if (n != nullptr && set.insert(id).second) {
            nodes.push_back(*n);
        }
    }
    if (nodes.empty() || data_.nodes.size() >= kMaxNodesPerGraph || !std::isfinite(dx) || !std::isfinite(dy)) {
        return {};
    }
    std::vector<GraphLink> links;
    for (const GraphLink& l : data_.links) {
        if (set.contains(l.fromNode) && set.contains(l.toNode)) {
            links.push_back(l);
        }
    }
    Commit(kTagPaste, 0, false);
    return InsertFragment(data_, std::move(nodes), links, dx, dy);
}

// =====================================================================================
//  Layout
// =====================================================================================

void GraphDocument::AutoLayout() {
    if (data_.nodes.empty()) {
        return;
    }
    GraphData next = data_;
    ComputeAutoLayout(next);
    if (next.nodes == data_.nodes) {
        return;
    }
    Commit(kTagLayout, 0, false);
    data_.nodes = std::move(next.nodes);
}

// =====================================================================================
//  History
// =====================================================================================

bool GraphDocument::CanUndo() const noexcept { return groupDepth_ == 0 && !undo_.empty(); }
bool GraphDocument::CanRedo() const noexcept { return groupDepth_ == 0 && !redo_.empty(); }

bool GraphDocument::Undo() {
    if (!CanUndo()) {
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
    if (!CanRedo()) {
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
    groupDepth_ = 0;
    groupDirty_ = false;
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

// =====================================================================================
//  Sanitization & starter content
// =====================================================================================

void SanitizeGraph(GraphData& data) {
    data.schemaVersion = kGraphSchemaVersion;
    std::erase_if(data.nodes, [](const GraphNode& n) {
        return FindNodeDesc(n.kind) == nullptr || n.id == kInvalidNode || n.id >= kMaxValidId;
    });
    if (data.nodes.size() > kMaxNodesPerGraph) {
        data.nodes.resize(kMaxNodesPerGraph);
    }
    NodeId maxNode = 0;
    std::unordered_set<NodeId> seen;
    std::unordered_map<NodeId, NodeKind> kinds;
    for (GraphNode& n : data.nodes) {
        if (!seen.insert(n.id).second) {
            n.id = kInvalidNode;
            continue;
        }
        NormalizeParams(n.kind, n.params);
        SanitizeCoord(n.x);
        SanitizeCoord(n.y);
        if (n.name.size() > 256U) {
            n.name.resize(256U);
        }
        if ((Describe(n.kind).flags & kNodeRunsCommand) == 0U) {
            n.untrusted = false;
        }
        maxNode = std::max(maxNode, n.id);
    }
    std::erase_if(data.nodes, [](const GraphNode& n) { return n.id == kInvalidNode; });
    for (const GraphNode& n : data.nodes) {
        kinds.emplace(n.id, n.kind);
    }

    LinkId maxLink = 0;
    std::unordered_set<LinkId> seenLinks;
    std::set<std::tuple<NodeId, uint8_t, NodeId, uint8_t>> seenEnds;
    std::erase_if(data.links, [&](const GraphLink& l) {
        if (l.id == kInvalidLink || l.id >= kMaxValidId || !seenLinks.insert(l.id).second) {
            return true;
        }
        const auto a = kinds.find(l.fromNode);
        const auto b = kinds.find(l.toNode);
        if (a == kinds.end() || b == kinds.end() || l.fromNode == l.toNode ||
            l.fromPort >= Describe(a->second).outputCount || l.toPort >= Describe(b->second).inputCount) {
            return true;
        }
        // Exact duplicate wires (same ports both ends) collapse to the first.
        if (!seenEnds.insert(std::make_tuple(l.fromNode, l.fromPort, l.toNode, l.toPort)).second) {
            return true;
        }
        return false;
    });
    if (data.links.size() > kMaxLinksPerGraph) {
        data.links.resize(kMaxLinksPerGraph);
    }
    for (GraphLink& l : data.links) {
        SanitizeLinkFields(l);
        maxLink = std::max(maxLink, l.id);
    }
    data.nextNodeId = std::clamp<NodeId>(data.nextNodeId, maxNode + 1U, kMaxValidId);
    data.nextLinkId = std::clamp<LinkId>(data.nextLinkId, maxLink + 1U, kMaxValidId);

    GraphViewState& v = data.view;
    SanitizeCoord(v.camX);
    SanitizeCoord(v.camY);
    v.zoom = std::isfinite(v.zoom) ? std::clamp(v.zoom, 0.25f, 2.5f) : 1.0f;
    v.leftWidth = std::isfinite(v.leftWidth) ? std::clamp(v.leftWidth, 200.0f, 320.0f) : 240.0f;
    v.rightWidth = std::isfinite(v.rightWidth) ? std::clamp(v.rightWidth, 260.0f, 420.0f) : 310.0f;

    BankSettings& b = data.bank;
    b.startLayer = std::min<uint8_t>(b.startLayer, kLayerCount - 1U);
    if (static_cast<uint8_t>(b.releasePolicy) > 1U) { b.releasePolicy = ReleasePolicy::FinishRun; }
    if (static_cast<uint8_t>(b.concurrency) > 3U) { b.concurrency = FlowConcurrency::Restart; }
    if (static_cast<uint8_t>(b.priority) > 3U) { b.priority = FlowPriority::Normal; }
}

GraphData MakeStarterGraph(size_t bankIndex) {
    GraphData d{};
    char name[16];
    std::snprintf(name, sizeof(name), "Profile %zu", bankIndex + 1U);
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
        click.x = 400.0f;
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

} // namespace mask::graph
