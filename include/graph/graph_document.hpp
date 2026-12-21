#pragma once

// Editable node graph with a full undo/redo history (one GraphDocument per profile bank).
//
// All structural and parameter edits go through these methods so they are undoable and bump
// `Revision()`, which the app watches to recompile and autosave. View state (camera, panel
// widths, grid snap) lives in `Data().view` and is edited directly through `MutableView()`;
// it is saved but never recorded in undo history and does not bump `Revision()`.
//
// "merge" arguments: pass true for continuous gestures (slider drags, node drags) so the whole
// gesture collapses into one undo step. A merge only combines with the immediately previous
// step of the same kind on the same target.

#include "graph/graph_types.hpp"
#include "graph/node_catalog.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mask::graph {

class GraphDocument {
public:
    GraphDocument();

    // ---- Read access --------------------------------------------------------------------
    [[nodiscard]] const GraphData& Data() const noexcept { return data_; }
    [[nodiscard]] const GraphNode* FindNode(NodeId id) const noexcept;
    [[nodiscard]] const GraphLink* FindLink(LinkId id) const noexcept;
    /// Links attached to a node (either end).
    [[nodiscard]] std::vector<LinkId> LinksOf(NodeId id) const;
    /// True when `to` can receive a link from `from` (port ranges valid, no self link,
    /// not an exact duplicate).
    [[nodiscard]] bool CanConnect(NodeId from, uint8_t fromPort, NodeId to, uint8_t toPort) const noexcept;

    // ---- Structural edits (undoable) ----------------------------------------------------
    NodeId AddNode(NodeKind kind, float x, float y);
    void   DeleteNodes(std::span<const NodeId> ids);          // Also removes attached links
    void   MoveNodes(std::span<const NodeId> ids, float dx, float dy, bool merge);
    void   SetNodePosition(NodeId id, float x, float y, bool merge);
    LinkId Connect(NodeId from, uint8_t fromPort, NodeId to, uint8_t toPort); // 0 if invalid
    void   DeleteLinks(std::span<const LinkId> ids);
    void   UpdateLink(const GraphLink& link, bool merge);    // Replaces the link with the same id

    // ---- Node edits (undoable) ----------------------------------------------------------
    void SetParam(NodeId id, uint16_t paramIdx, const ParamValue& value, bool merge);
    void SetNodeDisabled(NodeId id, bool disabled);
    void SetNodeCollapsed(NodeId id, bool collapsed);
    void SetNodeTrusted(NodeId id);                          // Clears `untrusted` after approval
    void RenameNode(NodeId id, std::string name);
    void SetBankSettings(const BankSettings& bank, bool merge);

    // ---- Clipboard & duplication ---------------------------------------------------------
    /// Serializes the given nodes plus links fully inside the set (UTF-8 JSON fragment).
    [[nodiscard]] std::string CopyToClipboardText(std::span<const NodeId> ids) const;
    /// Pastes a fragment with fresh ids, placing its bounding box top-left at (x, y).
    /// Command nodes from the clipboard keep their trust flag. Returns the new node ids.
    std::vector<NodeId> PasteFromClipboardText(std::string_view text, float x, float y);
    std::vector<NodeId> Duplicate(std::span<const NodeId> ids, float dx, float dy);

    // ---- Layout -------------------------------------------------------------------------
    /// Arranges flows left-to-right by depth, stacking independent flows vertically. Undoable.
    void AutoLayout();

    // ---- History ------------------------------------------------------------------------
    [[nodiscard]] bool CanUndo() const noexcept;
    [[nodiscard]] bool CanRedo() const noexcept;
    bool Undo();
    bool Redo();
    void ClearHistory() noexcept;
    /// Groups every edit until EndGroup into one undo step (nesting allowed).
    void BeginGroup();
    void EndGroup();

    /// Increments on every content change (not on view changes). Drives recompile + autosave.
    [[nodiscard]] uint64_t Revision() const noexcept { return revision_; }
    /// Increments on view-state changes (camera, panels) so the app can autosave them lazily.
    [[nodiscard]] uint64_t ViewRevision() const noexcept { return viewRevision_; }

    // ---- Whole-document operations -------------------------------------------------------
    /// Replaces everything (load / import). Normalizes params, drops dangling links, fixes
    /// next ids. Clears history.
    void Reset(GraphData data);
    [[nodiscard]] GraphViewState& MutableView() noexcept { ++viewRevision_; return data_.view; }

private:
    void Commit(int kindTag, uint64_t target, bool merge);

    GraphData              data_{};
    std::vector<GraphData> undo_{};
    std::vector<GraphData> redo_{};
    int                    groupDepth_{0};
    bool                   groupDirty_{false};
    int                    lastKindTag_{-1};
    uint64_t               lastTarget_{0};
    uint64_t               revision_{1};
    uint64_t               viewRevision_{1};
};

/// Sanitizes untrusted graph data in place (unknown kinds dropped, params normalized, dangling
/// or out-of-range links removed, ids repaired, node count capped). Used by Reset and loaders.
void SanitizeGraph(GraphData& data);

/// Default content for a fresh bank: a small working example (mouse X1 -> click LMB).
[[nodiscard]] GraphData MakeStarterGraph(size_t bankIndex);

/// Self-test for document edits, undo/redo, clipboard and sanitization.
[[nodiscard]] bool RunGraphDocumentSelfTest() noexcept;

} // namespace mask::graph
