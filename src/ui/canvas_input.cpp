// Canvas interaction handlers, port/node/link hit testing, magnetic wire snapping,
// palette node spawning, and the Quick-Add node search popover.

#include "canvas_internal.hpp"
#include "ui/ui_gpu_renderer.hpp"

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <string_view>

namespace mask::ui::canvas_detail {
namespace {

std::wstring ToLower(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t c : s) {
        out.push_back(static_cast<wchar_t>(std::towlower(c)));
    }
    return out;
}

std::wstring WidenKey(const char* s) {
    std::wstring out;
    if (s == nullptr) {
        return out;
    }
    for (const char* p = s; *p != '\0'; ++p) {
        out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*p)));
    }
    return out;
}

bool ContainsInsensitive(std::wstring_view haystack, std::wstring_view needleLower) {
    if (needleLower.empty()) {
        return true;
    }
    const std::wstring h = ToLower(haystack);
    return h.find(needleLower) != std::wstring::npos;
}

void ToggleNodeInSelection(std::vector<mask::graph::NodeId>& sel, mask::graph::NodeId id) noexcept {
    for (auto it = sel.begin(); it != sel.end(); ++it) {
        if (*it == id) {
            sel.erase(it);
            return;
        }
    }
    sel.push_back(id);
}

void EnsureQuickAddSelectionInView(CanvasQuickAddState& qa, int itemCount) noexcept {
    if (itemCount <= 0) {
        qa.selectedIndex = 0;
        qa.scrollY = 0.0f;
        return;
    }
    qa.selectedIndex = std::clamp(qa.selectedIndex, 0, itemCount - 1);
    const int visible = std::min(itemCount, kQuickAddMaxVisible);
    const float maxScroll = std::max(0.0f, static_cast<float>(itemCount - visible) * kQuickAddRowH);
    const float itemTop = static_cast<float>(qa.selectedIndex) * kQuickAddRowH;
    const float itemBot = itemTop + kQuickAddRowH;
    const float viewH = static_cast<float>(visible) * kQuickAddRowH;
    if (itemTop < qa.scrollY) {
        qa.scrollY = itemTop;
    } else if (itemBot > qa.scrollY + viewH) {
        qa.scrollY = itemBot - viewH;
    }
    qa.scrollY = std::clamp(qa.scrollY, 0.0f, maxScroll);
}

float PopoverListTop(const D2D1_RECT_F& box) noexcept {
    return box.top + kQuickAddSearchH + kQuickAddPad;
}

void SpawnAtWorld(CanvasState& state, mask::graph::GraphDocument& doc,
                  mask::graph::NodeKind kind, float worldX, float worldY,
                  mask::graph::NodeId& outNewNode) noexcept {
    const float sx = SnapToGrid(worldX, state.gridSnap);
    const float sy = SnapToGrid(worldY, state.gridSnap);
    outNewNode = doc.AddNode(kind, sx, sy);
}

} // namespace

std::vector<const mask::graph::NodeDesc*> FilterQuickAddNodes(const std::wstring& filter) {
    const std::wstring needle = ToLower(filter);
    std::vector<const mask::graph::NodeDesc*> out;
    const auto all = mask::graph::AllNodeDescs();
    out.reserve(all.size());
    for (const mask::graph::NodeDesc& d : all) {
        if (needle.empty()
            || ContainsInsensitive(d.paletteName != nullptr ? d.paletteName : L"", needle)
            || ContainsInsensitive(d.titlePrefix != nullptr ? d.titlePrefix : L"", needle)
            || ContainsInsensitive(mask::graph::CategoryLabel(d.category), needle)
            || ContainsInsensitive(d.blurb != nullptr ? d.blurb : L"", needle)
            || ContainsInsensitive(WidenKey(d.typeKey), needle)) {
            out.push_back(&d);
        }
    }
    return out;
}

D2D1_RECT_F QuickAddBoxRect(const CanvasState& state, const D2D1_RECT_F& canvasRect,
                            int itemCount) noexcept {
    const int visible = std::clamp(itemCount, 1, kQuickAddMaxVisible);
    const float h = kQuickAddSearchH + kQuickAddPad * 2.0f + static_cast<float>(visible) * kQuickAddRowH;
    float left = state.quickAdd.screenX;
    float top  = state.quickAdd.screenY;
    const float maxLeft = std::max(canvasRect.left + 8.0f, canvasRect.right - kQuickAddW - 8.0f);
    const float maxTop  = std::max(canvasRect.top + 8.0f, canvasRect.bottom - h - 8.0f);
    left = std::clamp(left, canvasRect.left + 8.0f, maxLeft);
    top  = std::clamp(top, canvasRect.top + 8.0f, maxTop);
    return D2D1::RectF(left, top, left + kQuickAddW, top + h);
}

void RenderQuickAddPopover(ViewCtx& ctx, CanvasState& state, const D2D1_RECT_F& rect) noexcept {
    if (!state.quickAdd.open) {
        return;
    }
    const MonoPalette& pal = ctx.pal;
    const Cmd searchCmd{CmdKind::QuickAddFilterEdit, 0, -1, 0.0};
    const bool editingSearch = ctx.frame.IsEditing(searchCmd);
    const std::wstring activeFilter = editingSearch ? ctx.frame.textEdit.buffer : state.quickAdd.filter;
    if (editingSearch && activeFilter != state.quickAdd.filter) {
        state.quickAdd.filter = activeFilter;
        state.quickAdd.selectedIndex = 0;
        state.quickAdd.scrollY = 0.0f;
    }

    const auto matches = FilterQuickAddNodes(activeFilter);
    const int matchCount = static_cast<int>(matches.size());
    EnsureQuickAddSelectionInView(state.quickAdd, matchCount);

    const D2D1_RECT_F box = QuickAddBoxRect(state, rect, std::max(matchCount, 1));
    ctx.hits.PushPassive(box);

    // Popover frame (monochrome elevated surface, crisp 1px border, no shadow).
    ctx.canvas.FillRoundRect(box, metrics::kRadiusControl, pal.panelBg, 0.98f);
    ctx.canvas.StrokeRoundRect(ctx.canvas.SnapRectForStroke(box), metrics::kRadiusControl, pal.borderHover, 1.0f, 1.0f);

    // Search field.
    const D2D1_RECT_F searchRect = D2D1::RectF(
        box.left + kQuickAddPad, box.top + kQuickAddPad,
        box.right - kQuickAddPad, box.top + kQuickAddSearchH);
    const float iconSize = 12.0f;
    const D2D1_RECT_F textRect = D2D1::RectF(searchRect.left + 20.0f, searchRect.top, searchRect.right, searchRect.bottom);
    ctx.canvas.FillRoundRect(searchRect, metrics::kRadiusControl, pal.surfaceElevated, 1.0f);
    ctx.canvas.StrokeRoundRect(ctx.canvas.SnapRectForStroke(searchRect), metrics::kRadiusControl,
                               editingSearch ? pal.borderActive : pal.borderSubtle, 1.0f, 1.0f);
    DrawIcon(ctx.canvas, Icon::Search,
             D2D1::RectF(searchRect.left + 6.0f, searchRect.top + (kQuickAddSearchH - kQuickAddPad - iconSize) * 0.5f,
                         searchRect.left + 6.0f + iconSize, searchRect.top + (kQuickAddSearchH - kQuickAddPad + iconSize) * 0.5f),
             pal.inkSecondary, 1.0f);

    const bool empty = activeFilter.empty();
    ctx.canvas.TextEx(empty ? L"Search nodes..." : activeFilter.c_str(),
                      GpuCanvas::UiFont::Mono, textRect,
                      empty ? pal.inkMuted : pal.inkPrimary,
                      DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, 1.0f);
    Hit searchHit{};
    searchHit.rect = searchRect;
    searchHit.cmd = searchCmd;
    searchHit.kind = HitKind::TextField;
    searchHit.cursor = HitCursor::IBeam;
    ctx.hits.Push(searchHit);

    // Divider below search input.
    const float divY = ctx.canvas.SnapCoord(box.top + kQuickAddSearchH + 2.0f);
    ctx.canvas.Line(box.left + 1.0f, divY, box.right - 1.0f, divY, pal.borderSubtle, 1.0f, 1.0f);

    const float listTop = PopoverListTop(box);
    const D2D1_RECT_F listClip = D2D1::RectF(box.left + 1.0f, listTop, box.right - 1.0f, box.bottom - kQuickAddPad);
    if (matches.empty()) {
        ctx.canvas.TextEx(L"No matching nodes", GpuCanvas::UiFont::Body, listClip, pal.inkMuted,
                          DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, 1.0f);
        return;
    }

    ctx.canvas.PushClip(listClip);
    for (int i = 0; i < matchCount; ++i) {
        const float rowTop = listTop + static_cast<float>(i) * kQuickAddRowH - state.quickAdd.scrollY;
        const float rowBot = rowTop + kQuickAddRowH;
        if (rowBot < listClip.top || rowTop > listClip.bottom) {
            continue;
        }
        const D2D1_RECT_F row = D2D1::RectF(box.left + kQuickAddPad, rowTop, box.right - kQuickAddPad, rowBot);
        const bool isSel = (i == state.quickAdd.selectedIndex);
        if (isSel) {
            ctx.canvas.FillRoundRect(row, metrics::kRadiusControl, pal.accentFill, 1.0f);
        }

        const mask::graph::NodeDesc& d = *matches[static_cast<size_t>(i)];
        const uint32_t mainInk = isSel ? pal.accentInk : pal.inkPrimary;
        const uint32_t subInk  = isSel ? pal.accentInk : pal.inkMuted;

        const float icSize = 11.0f;
        const float icY = row.top + (kQuickAddRowH - icSize) * 0.5f;
        DrawIcon(ctx.canvas, CategoryIcon(d.category),
                 D2D1::RectF(row.left + 6.0f, icY, row.left + 6.0f + icSize, icY + icSize), mainInk, 1.0f);

        ctx.canvas.TextEx(d.paletteName != nullptr ? d.paletteName : L"",
                          GpuCanvas::UiFont::Body,
                          D2D1::RectF(row.left + 23.0f, row.top, row.right - 68.0f, row.bottom),
                          mainInk, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, 1.0f);

        ctx.canvas.TextEx(mask::graph::CategoryLabel(d.category),
                          GpuCanvas::UiFont::MonoSmall,
                          D2D1::RectF(row.right - 68.0f, row.top, row.right - 6.0f, row.bottom),
                          subInk, DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, 1.0f);

        ctx.hits.PushClick(row, Cmd{CmdKind::QuickAddSelect, static_cast<int32_t>(d.kind), -1, 0.0});
    }
    ctx.canvas.PopClip();
}

bool HitTestPort(const CanvasState& state, const mask::graph::GraphDocument& doc,
                 const D2D1_RECT_F& rect, float sx, float sy,
                 float hitRadiusScreen, CanvasPortRef& outPort) noexcept {
    const auto& nodes = doc.Data().nodes;
    float bestDistSq = hitRadiusScreen * hitRadiusScreen;
    bool found = false;

    for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) {
        const mask::graph::GraphNode& node = *it;
        const mask::graph::NodeDesc& desc = mask::graph::Describe(node.kind);

        for (uint8_t i = 0; i < desc.outputCount; ++i) {
            float wx = 0.0f, wy = 0.0f;
            PortPosWorld(node, true, i, wx, wy);
            const float dx = sx - WorldToScreenX(state, rect, wx);
            const float dy = sy - WorldToScreenY(state, rect, wy);
            const float d2 = dx * dx + dy * dy;
            if (d2 <= bestDistSq) {
                bestDistSq = d2;
                outPort = {node.id, i, true};
                found = true;
            }
        }
        for (uint8_t i = 0; i < desc.inputCount; ++i) {
            float wx = 0.0f, wy = 0.0f;
            PortPosWorld(node, false, i, wx, wy);
            const float dx = sx - WorldToScreenX(state, rect, wx);
            const float dy = sy - WorldToScreenY(state, rect, wy);
            const float d2 = dx * dx + dy * dy;
            if (d2 <= bestDistSq) {
                bestDistSq = d2;
                outPort = {node.id, i, false};
                found = true;
            }
        }
    }
    return found;
}

bool FindSnapPort(const CanvasState& state, const mask::graph::GraphDocument& doc,
                  const D2D1_RECT_F& rect, const CanvasPortRef& from,
                  float cursorSx, float cursorSy,
                  CanvasPortRef& outTarget) noexcept {
    if (!from.Valid()) {
        return false;
    }
    const bool wantOutput = !from.isOutput;
    float bestDistSq = metrics::kPortSnapRadius * metrics::kPortSnapRadius;
    bool found = false;

    for (const mask::graph::GraphNode& node : doc.Data().nodes) {
        if (node.id == from.node) {
            continue;
        }
        const mask::graph::NodeDesc& desc = mask::graph::Describe(node.kind);
        const uint8_t count = wantOutput ? desc.outputCount : desc.inputCount;
        for (uint8_t i = 0; i < count; ++i) {
            const bool can = wantOutput
                ? doc.CanConnect(node.id, i, from.node, from.port)
                : doc.CanConnect(from.node, from.port, node.id, i);
            if (!can) {
                continue;
            }
            float wx = 0.0f, wy = 0.0f;
            PortPosWorld(node, wantOutput, i, wx, wy);
            const float dx = cursorSx - WorldToScreenX(state, rect, wx);
            const float dy = cursorSy - WorldToScreenY(state, rect, wy);
            const float d2 = dx * dx + dy * dy;
            if (d2 <= bestDistSq) {
                bestDistSq = d2;
                outTarget = {node.id, i, wantOutput};
                found = true;
            }
        }
    }
    return found;
}

mask::graph::NodeId HitTestNode(const CanvasState& state, const mask::graph::GraphDocument& doc,
                                const D2D1_RECT_F& rect, float sx, float sy) noexcept {
    const auto& nodes = doc.Data().nodes;
    for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) {
        const D2D1_RECT_F sr = WorldRectToScreen(state, rect, NodeWorldRect(*it));
        if (PointInRect(sx, sy, sr)) {
            return it->id;
        }
    }
    return mask::graph::kInvalidNode;
}

mask::graph::LinkId HitTestLink(const CanvasState& state, const mask::graph::GraphDocument& doc,
                                const D2D1_RECT_F& rect, float sx, float sy) noexcept {
    const float halfCorridor = metrics::kWireHitCorridor * 0.5f;
    float bestDist = halfCorridor;
    mask::graph::LinkId bestId = mask::graph::kInvalidLink;

    for (const mask::graph::GraphLink& link : doc.Data().links) {
        WirePolyline pts{};
        const int count = BuildLinkScreenPath(state, rect, doc, link, pts);
        if (count < 2) {
            continue;
        }
        const float d = DistanceToOrthoPath(sx, sy, pts, count);
        if (d <= bestDist) {
            bestDist = d;
            bestId = link.id;
        }
    }
    return bestId;
}

} // namespace mask::ui::canvas_detail

namespace mask::ui {

void OpenQuickAdd(CanvasState& state, float screenX, float screenY, float worldX, float worldY) noexcept {
    state.quickAdd.open = true;
    state.quickAdd.screenX = screenX;
    state.quickAdd.screenY = screenY;
    state.quickAdd.worldX = worldX;
    state.quickAdd.worldY = worldY;
    state.quickAdd.filter.clear();
    state.quickAdd.selectedIndex = 0;
    state.quickAdd.scrollY = 0.0f;
}

void CloseQuickAdd(CanvasState& state) noexcept {
    state.quickAdd.open = false;
    state.quickAdd.filter.clear();
    state.quickAdd.selectedIndex = 0;
    state.quickAdd.pendingFromNode = mask::graph::kInvalidNode;
    state.quickAdd.pendingFromPort = 0;
    state.quickAdd.pendingIsOutput = true;
    state.quickAdd.scrollY = 0.0f;
}

bool QuickAddFilterChanged(CanvasState& state, const std::wstring& filter) noexcept {
    if (state.quickAdd.filter == filter) {
        return false;
    }
    state.quickAdd.filter = filter;
    state.quickAdd.selectedIndex = 0;
    state.quickAdd.scrollY = 0.0f;
    return true;
}

bool QuickAddPick(CanvasState& state, mask::graph::GraphDocument& doc,
                  mask::graph::NodeKind kind, mask::graph::NodeId& outNewNode) noexcept {
    using namespace canvas_detail;
    const float sx = SnapToGrid(state.quickAdd.worldX, state.gridSnap);
    const float sy = SnapToGrid(state.quickAdd.worldY, state.gridSnap);

    const mask::graph::NodeId pendingNode = state.quickAdd.pendingFromNode;
    const uint8_t pendingPort = state.quickAdd.pendingFromPort;
    const bool pendingIsOut = state.quickAdd.pendingIsOutput;

    doc.BeginGroup();
    const mask::graph::NodeId id = doc.AddNode(kind, sx, sy);
    if (id != mask::graph::kInvalidNode && pendingNode != mask::graph::kInvalidNode) {
        const mask::graph::NodeDesc& desc = mask::graph::Describe(kind);
        if (pendingIsOut && desc.inputCount > 0U) {
            if (doc.CanConnect(pendingNode, pendingPort, id, 0)) {
                (void)doc.Connect(pendingNode, pendingPort, id, 0);
                if (const mask::graph::GraphNode* n = doc.FindNode(id)) {
                    float px = 0.0f, py = 0.0f;
                    PortPosWorld(*n, false, 0, px, py);
                    SpawnRipple(state, px, py, state.lastTimeSec);
                }
            }
        } else if (!pendingIsOut && desc.outputCount > 0U) {
            if (doc.CanConnect(id, 0, pendingNode, pendingPort)) {
                (void)doc.Connect(id, 0, pendingNode, pendingPort);
                if (const mask::graph::GraphNode* n = doc.FindNode(id)) {
                    float px = 0.0f, py = 0.0f;
                    PortPosWorld(*n, true, 0, px, py);
                    SpawnRipple(state, px, py, state.lastTimeSec);
                }
            }
        }
    }
    doc.EndGroup();

    CloseQuickAdd(state);
    outNewNode = id;
    return id != mask::graph::kInvalidNode;
}

CanvasAction HandleCanvasMouseDown(CanvasState& state, const UiFrame& frame,
                                   mask::graph::GraphDocument& doc, const D2D1_RECT_F& rect,
                                   float x, float y, int button, bool shift, bool spaceHeld,
                                   std::vector<mask::graph::NodeId>& selNodes,
                                   mask::graph::LinkId& selLink) noexcept {
    using namespace canvas_detail;
    state.lastRect = rect;
    state.lastCursorX = x;
    state.lastCursorY = y;
    state.lastTimeSec = frame.timeSec;

    // 1. Handle Quick-Add popover if open.
    if (state.quickAdd.open) {
        const auto matches = FilterQuickAddNodes(state.quickAdd.filter);
        const D2D1_RECT_F box = QuickAddBoxRect(state, rect, std::max(static_cast<int>(matches.size()), 1));
        if (PointInRect(x, y, box)) {
            if (button != 0) {
                return {CanvasActionKind::None, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                        mask::graph::NodeKind::MouseTrigger, false};
            }
            const D2D1_RECT_F searchRect = D2D1::RectF(
                box.left + kQuickAddPad, box.top + kQuickAddPad,
                box.right - kQuickAddPad, box.top + kQuickAddSearchH);
            if (PointInRect(x, y, searchRect)) {
                return {CanvasActionKind::RequestQuickAddTextEdit, mask::graph::kInvalidNode,
                        mask::graph::kInvalidLink, mask::graph::NodeKind::MouseTrigger, true};
            }
            const float listTop = PopoverListTop(box);
            if (y >= listTop) {
                const int idx = static_cast<int>(std::floor((y - listTop + state.quickAdd.scrollY) / kQuickAddRowH));
                if (idx >= 0 && idx < static_cast<int>(matches.size())) {
                    mask::graph::NodeId newId = mask::graph::kInvalidNode;
                    if (QuickAddPick(state, doc, matches[static_cast<size_t>(idx)]->kind, newId)) {
                        selNodes.clear();
                        selNodes.push_back(newId);
                        selLink = mask::graph::kInvalidLink;
                        return {CanvasActionKind::DocumentChanged, newId, mask::graph::kInvalidLink,
                                mask::graph::NodeKind::MouseTrigger, true};
                    }
                }
            }
            return {CanvasActionKind::None, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                    mask::graph::NodeKind::MouseTrigger, false};
        }
        CloseQuickAdd(state);
    }

    if (!PointInRect(x, y, rect)) {
        return {};
    }

    // 2. Panning (middle mouse button or Space + left button).
    if (button == 1 || (button == 0 && spaceHeld)) {
        state.panning = true;
        state.panStartScreenX = x;
        state.panStartScreenY = y;
        state.panStartCamX = state.camX;
        state.panStartCamY = state.camY;
        return {CanvasActionKind::None, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                mask::graph::NodeKind::MouseTrigger, true};
    }

    // 3. Right click: select node/link under cursor or open Quick-Add on empty canvas.
    if (button == 2) {
        const mask::graph::NodeId hitN = HitTestNode(state, doc, rect, x, y);
        if (hitN != mask::graph::kInvalidNode) {
            if (!IsNodeSelected(selNodes, hitN)) {
                selNodes.clear();
                selNodes.push_back(hitN);
                selLink = mask::graph::kInvalidLink;
                return {CanvasActionKind::SelectionChanged, hitN, mask::graph::kInvalidLink,
                        mask::graph::NodeKind::MouseTrigger, true};
            }
            return {};
        }
        const mask::graph::LinkId hitL = HitTestLink(state, doc, rect, x, y);
        if (hitL != mask::graph::kInvalidLink) {
            selNodes.clear();
            selLink = hitL;
            return {CanvasActionKind::SelectionChanged, mask::graph::kInvalidNode, hitL,
                    mask::graph::NodeKind::MouseTrigger, true};
        }
        OpenQuickAdd(state, x, y, ScreenToWorldX(state, rect, x), ScreenToWorldY(state, rect, y));
        return {CanvasActionKind::RequestQuickAddTextEdit, mask::graph::kInvalidNode,
                mask::graph::kInvalidLink, mask::graph::NodeKind::MouseTrigger, true};
    }

    if (button != 0) {
        return {};
    }

    // 4. Left button: ports first.
    CanvasPortRef hitPort{};
    const float portHitR = std::max(metrics::kPortRadiusHover + 3.0f, metrics::kPortRadiusHover * state.zoom + 3.0f);
    if (HitTestPort(state, doc, rect, x, y, portHitR, hitPort)) {
        state.wireDragging = true;
        state.wireFrom = hitPort;
        state.wireCursorWorldX = ScreenToWorldX(state, rect, x);
        state.wireCursorWorldY = ScreenToWorldY(state, rect, y);
        state.wireSnapTarget = {};
        return {CanvasActionKind::None, hitPort.node, mask::graph::kInvalidLink,
                mask::graph::NodeKind::MouseTrigger, true};
    }

    // 5. Nodes.
    const mask::graph::NodeId hitNode = HitTestNode(state, doc, rect, x, y);
    if (hitNode != mask::graph::kInvalidNode) {
        bool selChanged = false;
        if (shift) {
            ToggleNodeInSelection(selNodes, hitNode);
            selLink = mask::graph::kInvalidLink;
            selChanged = true;
        } else if (!IsNodeSelected(selNodes, hitNode) || selLink != mask::graph::kInvalidLink) {
            selNodes.clear();
            selNodes.push_back(hitNode);
            selLink = mask::graph::kInvalidLink;
            selChanged = true;
        }

        if (IsNodeSelected(selNodes, hitNode)) {
            state.draggingNodes = true;
            state.nodeDragHasMoved = false;
            state.nodeDragStartWorldX = ScreenToWorldX(state, rect, x);
            state.nodeDragStartWorldY = ScreenToWorldY(state, rect, y);
            state.draggedNodeOrigins.clear();
            state.draggedNodeOrigins.reserve(selNodes.size());
            for (mask::graph::NodeId id : selNodes) {
                if (const mask::graph::GraphNode* n = doc.FindNode(id)) {
                    state.draggedNodeOrigins.push_back({id, n->x, n->y});
                }
            }
        }

        return {selChanged ? CanvasActionKind::SelectionChanged : CanvasActionKind::None,
                hitNode, mask::graph::kInvalidLink, mask::graph::NodeKind::MouseTrigger, true};
    }

    // 6. Wires.
    const mask::graph::LinkId hitLink = HitTestLink(state, doc, rect, x, y);
    if (hitLink != mask::graph::kInvalidLink) {
        const bool changed = (selLink != hitLink) || !selNodes.empty();
        selNodes.clear();
        selLink = hitLink;
        return {changed ? CanvasActionKind::SelectionChanged : CanvasActionKind::None,
                mask::graph::kInvalidNode, hitLink, mask::graph::NodeKind::MouseTrigger, changed};
    }

    // 7. Empty canvas: start marquee selection.
    bool selChanged = false;
    if (!shift && (!selNodes.empty() || selLink != mask::graph::kInvalidLink)) {
        selNodes.clear();
        selLink = mask::graph::kInvalidLink;
        selChanged = true;
    }
    state.marqueeActive = true;
    state.marqueeStartX = x;
    state.marqueeStartY = y;
    state.marqueeEndX = x;
    state.marqueeEndY = y;
    state.marqueeAdditive = shift;
    return {selChanged ? CanvasActionKind::SelectionChanged : CanvasActionKind::None,
            mask::graph::kInvalidNode, mask::graph::kInvalidLink,
            mask::graph::NodeKind::MouseTrigger, true};
}

CanvasAction HandleCanvasMouseMove(CanvasState& state, const UiFrame& frame,
                                   mask::graph::GraphDocument& doc, const D2D1_RECT_F& rect,
                                   float x, float y, bool /*shift*/, bool /*spaceHeld*/,
                                   std::vector<mask::graph::NodeId>& selNodes,
                                   mask::graph::LinkId& selLink) noexcept {
    using namespace canvas_detail;
    state.lastRect = rect;
    state.lastCursorX = x;
    state.lastCursorY = y;
    state.lastTimeSec = frame.timeSec;

    // 1. Pan drag (direct update for crisp zero-lag feel).
    if (state.panning) {
        const float z = std::max(state.zoom, 0.001f);
        const float newCamX = state.panStartCamX - (x - state.panStartScreenX) / z;
        const float newCamY = state.panStartCamY - (y - state.panStartScreenY) / z;
        state.camX = newCamX;
        state.camY = newCamY;
        state.targetCamX = newCamX;
        state.targetCamY = newCamY;
        return {CanvasActionKind::None, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                mask::graph::NodeKind::MouseTrigger, true};
    }

    // 2. Wire drag with magnetic snapping.
    if (state.wireDragging) {
        state.wireCursorWorldX = ScreenToWorldX(state, rect, x);
        state.wireCursorWorldY = ScreenToWorldY(state, rect, y);
        CanvasPortRef snap{};
        if (FindSnapPort(state, doc, rect, state.wireFrom, x, y, snap)) {
            state.wireSnapTarget = snap;
        } else {
            state.wireSnapTarget = {};
        }
        return {CanvasActionKind::None, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                mask::graph::NodeKind::MouseTrigger, true};
    }

    // 3. Node drag with undo coalescing and optional grid snap.
    if (state.draggingNodes && !state.draggedNodeOrigins.empty()) {
        const float wx = ScreenToWorldX(state, rect, x);
        const float wy = ScreenToWorldY(state, rect, y);
        const float totalDx = wx - state.nodeDragStartWorldX;
        const float totalDy = wy - state.nodeDragStartWorldY;

        if (!state.nodeDragHasMoved && (std::fabs(totalDx) < 1.5f && std::fabs(totalDy) < 1.5f)) {
            return {};
        }

        const bool merge = state.nodeDragHasMoved;
        bool anyMoved = false;
        doc.BeginGroup();
        for (const CanvasDragNodeOrigin& orig : state.draggedNodeOrigins) {
            const float targetX = SnapToGrid(orig.startX + totalDx, state.gridSnap);
            const float targetY = SnapToGrid(orig.startY + totalDy, state.gridSnap);
            if (const mask::graph::GraphNode* n = doc.FindNode(orig.id)) {
                if (std::fabs(n->x - targetX) > 0.01f || std::fabs(n->y - targetY) > 0.01f) {
                    doc.SetNodePosition(orig.id, targetX, targetY, merge);
                    anyMoved = true;
                }
            }
        }
        doc.EndGroup();
        if (anyMoved) {
            state.nodeDragHasMoved = true;
            return {CanvasActionKind::DocumentChanged, state.draggedNodeOrigins.front().id,
                    mask::graph::kInvalidLink, mask::graph::NodeKind::MouseTrigger, true};
        }
        return {};
    }

    // 4. Marquee selection drag.
    if (state.marqueeActive) {
        state.marqueeEndX = x;
        state.marqueeEndY = y;
        const float mL = std::min(state.marqueeStartX, state.marqueeEndX);
        const float mR = std::max(state.marqueeStartX, state.marqueeEndX);
        const float mT = std::min(state.marqueeStartY, state.marqueeEndY);
        const float mB = std::max(state.marqueeStartY, state.marqueeEndY);
        const D2D1_RECT_F marqueeScreen = D2D1::RectF(mL, mT, mR, mB);

        if (!state.marqueeAdditive) {
            selNodes.clear();
        }
        for (const mask::graph::GraphNode& node : doc.Data().nodes) {
            const D2D1_RECT_F sr = WorldRectToScreen(state, rect, NodeWorldRect(node));
            if (RectsOverlap(sr, marqueeScreen) && !IsNodeSelected(selNodes, node.id)) {
                selNodes.push_back(node.id);
            }
        }
        if (!selNodes.empty()) {
            selLink = mask::graph::kInvalidLink;
        }
        return {CanvasActionKind::SelectionChanged, mask::graph::kInvalidNode, selLink,
                mask::graph::NodeKind::MouseTrigger, true};
    }

    // 5. Quick-Add hover tracking.
    if (state.quickAdd.open) {
        const auto matches = FilterQuickAddNodes(state.quickAdd.filter);
        const D2D1_RECT_F box = QuickAddBoxRect(state, rect, std::max(static_cast<int>(matches.size()), 1));
        if (PointInRect(x, y, box)) {
            const float listTop = PopoverListTop(box);
            if (y >= listTop) {
                const int idx = static_cast<int>(std::floor((y - listTop + state.quickAdd.scrollY) / kQuickAddRowH));
                if (idx >= 0 && idx < static_cast<int>(matches.size()) && idx != state.quickAdd.selectedIndex) {
                    state.quickAdd.selectedIndex = idx;
                    return {CanvasActionKind::None, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                            mask::graph::NodeKind::MouseTrigger, true};
                }
            }
            return {};
        }
    }

    // 6. Idle hover updates.
    const CanvasPortRef prevPort = state.hoveredPort;
    const mask::graph::NodeId prevNode = state.hoveredNode;
    const mask::graph::LinkId prevLink = state.hoveredLink;

    state.hoveredPort = {};
    state.hoveredNode = mask::graph::kInvalidNode;
    state.hoveredLink = mask::graph::kInvalidLink;

    if (PointInRect(x, y, rect)) {
        const float portHitR = std::max(metrics::kPortRadiusHover + 3.0f, metrics::kPortRadiusHover * state.zoom + 3.0f);
        if (!HitTestPort(state, doc, rect, x, y, portHitR, state.hoveredPort)) {
            state.hoveredNode = HitTestNode(state, doc, rect, x, y);
            if (state.hoveredNode == mask::graph::kInvalidNode) {
                state.hoveredLink = HitTestLink(state, doc, rect, x, y);
            }
        } else {
            state.hoveredNode = state.hoveredPort.node;
        }
    }

    const bool changed = !(prevPort == state.hoveredPort)
                      || (prevNode != state.hoveredNode)
                      || (prevLink != state.hoveredLink);
    return {CanvasActionKind::None, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
            mask::graph::NodeKind::MouseTrigger, changed};
}

CanvasAction HandleCanvasMouseUp(CanvasState& state, const UiFrame& frame,
                                 mask::graph::GraphDocument& doc, const D2D1_RECT_F& rect,
                                 float x, float y, int /*button*/,
                                 std::vector<mask::graph::NodeId>& selNodes,
                                 mask::graph::LinkId& selLink) noexcept {
    using namespace canvas_detail;
    state.lastRect = rect;
    state.lastCursorX = x;
    state.lastCursorY = y;
    state.lastTimeSec = frame.timeSec;

    if (state.panning) {
        state.panning = false;
        return {CanvasActionKind::None, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                mask::graph::NodeKind::MouseTrigger, true};
    }

    if (state.draggingNodes) {
        const bool moved = state.nodeDragHasMoved;
        state.draggingNodes = false;
        state.nodeDragHasMoved = false;
        state.draggedNodeOrigins.clear();
        return {moved ? CanvasActionKind::DocumentChanged : CanvasActionKind::None,
                mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                mask::graph::NodeKind::MouseTrigger, moved};
    }

    if (state.marqueeActive) {
        state.marqueeActive = false;
        return {CanvasActionKind::SelectionChanged, mask::graph::kInvalidNode, selLink,
                mask::graph::NodeKind::MouseTrigger, true};
    }

    if (state.wireDragging) {
        const CanvasPortRef from = state.wireFrom;
        const CanvasPortRef snap = state.wireSnapTarget;
        state.wireDragging = false;
        state.wireFrom = {};
        state.wireSnapTarget = {};

        if (snap.Valid()) {
            const mask::graph::NodeId srcNode = from.isOutput ? from.node : snap.node;
            const uint8_t srcPort             = from.isOutput ? from.port : snap.port;
            const mask::graph::NodeId dstNode = from.isOutput ? snap.node : from.node;
            const uint8_t dstPort             = from.isOutput ? snap.port : from.port;
            const mask::graph::LinkId linkId = doc.Connect(srcNode, srcPort, dstNode, dstPort);
            if (linkId != mask::graph::kInvalidLink) {
                if (const mask::graph::GraphNode* tn = doc.FindNode(snap.node)) {
                    float px = 0.0f, py = 0.0f;
                    PortPosWorld(*tn, snap.isOutput, snap.port, px, py);
                    SpawnRipple(state, px, py, frame.timeSec);
                }
                selNodes.clear();
                selLink = linkId;
                return {CanvasActionKind::DocumentChanged, mask::graph::kInvalidNode, linkId,
                        mask::graph::NodeKind::MouseTrigger, true};
            }
            return {};
        }

        // Dropped loose wire onto empty canvas -> open Quick-Add with pending connection!
        if (PointInRect(x, y, rect)) {
            const float wx = ScreenToWorldX(state, rect, x);
            const float wy = ScreenToWorldY(state, rect, y);
            OpenQuickAdd(state, x, y, wx, wy);
            state.quickAdd.pendingFromNode = from.node;
            state.quickAdd.pendingFromPort = from.port;
            state.quickAdd.pendingIsOutput = from.isOutput;
            return {CanvasActionKind::RequestQuickAddTextEdit, mask::graph::kInvalidNode,
                    mask::graph::kInvalidLink, mask::graph::NodeKind::MouseTrigger, true};
        }
        return {};
    }

    return {};
}

CanvasAction HandleCanvasDoubleClick(CanvasState& state, const UiFrame& /*frame*/,
                                     mask::graph::GraphDocument& doc, const D2D1_RECT_F& rect,
                                     float x, float y,
                                     std::vector<mask::graph::NodeId>& selNodes,
                                     mask::graph::LinkId& selLink) noexcept {
    using namespace canvas_detail;
    if (!PointInRect(x, y, rect)) {
        return {};
    }
    const mask::graph::NodeId hitN = HitTestNode(state, doc, rect, x, y);
    if (hitN != mask::graph::kInvalidNode) {
        selNodes.clear();
        selNodes.push_back(hitN);
        selLink = mask::graph::kInvalidLink;
        return {CanvasActionKind::OpenInspector, hitN, mask::graph::kInvalidLink,
                mask::graph::NodeKind::MouseTrigger, true};
    }
    const mask::graph::LinkId hitL = HitTestLink(state, doc, rect, x, y);
    if (hitL != mask::graph::kInvalidLink) {
        selNodes.clear();
        selLink = hitL;
        return {CanvasActionKind::OpenInspector, mask::graph::kInvalidNode, hitL,
                mask::graph::NodeKind::MouseTrigger, true};
    }
    OpenQuickAdd(state, x, y, ScreenToWorldX(state, rect, x), ScreenToWorldY(state, rect, y));
    return {CanvasActionKind::RequestQuickAddTextEdit, mask::graph::kInvalidNode,
            mask::graph::kInvalidLink, mask::graph::NodeKind::MouseTrigger, true};
}

CanvasAction HandleCanvasWheel(CanvasState& state, const D2D1_RECT_F& rect,
                               float x, float y, float delta) noexcept {
    using namespace canvas_detail;
    if (!PointInRect(x, y, rect) || std::fabs(delta) < 1e-4f) {
        return {};
    }

    if (state.quickAdd.open) {
        const auto matches = FilterQuickAddNodes(state.quickAdd.filter);
        const int count = static_cast<int>(matches.size());
        const D2D1_RECT_F box = QuickAddBoxRect(state, rect, std::max(count, 1));
        if (PointInRect(x, y, box)) {
            const int visible = std::min(count, kQuickAddMaxVisible);
            const float maxScroll = std::max(0.0f, static_cast<float>(count - visible) * kQuickAddRowH);
            const float step = (delta > 0.0f) ? -kQuickAddRowH : kQuickAddRowH;
            state.quickAdd.scrollY = std::clamp(state.quickAdd.scrollY + step, 0.0f, maxScroll);
            return {CanvasActionKind::None, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                    mask::graph::NodeKind::MouseTrigger, true};
        }
    }

    const float steps = delta / 120.0f;
    const float factor = std::pow(1.12f, steps);
    const float oldTargetZoom = std::max(state.targetZoom, metrics::kZoomMin);
    const float newTargetZoom = std::clamp(oldTargetZoom * factor, metrics::kZoomMin, metrics::kZoomMax);

    // Pin the world coordinate currently under the cursor.
    const float anchorWorldX = state.targetCamX + (x - rect.left) / oldTargetZoom;
    const float anchorWorldY = state.targetCamY + (y - rect.top) / oldTargetZoom;

    state.targetZoom = newTargetZoom;
    state.targetCamX = anchorWorldX - (x - rect.left) / newTargetZoom;
    state.targetCamY = anchorWorldY - (y - rect.top) / newTargetZoom;
    return {CanvasActionKind::None, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
            mask::graph::NodeKind::MouseTrigger, true};
}

CanvasAction HandleCanvasKeyDown(CanvasState& state, WPARAM vk, bool ctrl, bool shift) noexcept {
    using namespace canvas_detail;

    if (state.quickAdd.open) {
        const auto matches = FilterQuickAddNodes(state.quickAdd.filter);
        const int count = static_cast<int>(matches.size());
        if (vk == VK_ESCAPE) {
            CloseQuickAdd(state);
            return {CanvasActionKind::None, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                    mask::graph::NodeKind::MouseTrigger, true};
        }
        if (vk == VK_UP) {
            state.quickAdd.selectedIndex -= 1;
            EnsureQuickAddSelectionInView(state.quickAdd, count);
            return {CanvasActionKind::None, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                    mask::graph::NodeKind::MouseTrigger, true};
        }
        if (vk == VK_DOWN) {
            state.quickAdd.selectedIndex += 1;
            EnsureQuickAddSelectionInView(state.quickAdd, count);
            return {CanvasActionKind::None, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                    mask::graph::NodeKind::MouseTrigger, true};
        }
        return {};
    }

    if (ctrl && !shift && vk == 'Z') {
        return {CanvasActionKind::Undo, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                mask::graph::NodeKind::MouseTrigger, true};
    }
    if ((ctrl && vk == 'Y') || (ctrl && shift && vk == 'Z')) {
        return {CanvasActionKind::Redo, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                mask::graph::NodeKind::MouseTrigger, true};
    }
    if (ctrl && !shift && vk == 'C') {
        return {CanvasActionKind::Copy, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                mask::graph::NodeKind::MouseTrigger, false};
    }
    if (ctrl && !shift && vk == 'V') {
        return {CanvasActionKind::Paste, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                mask::graph::NodeKind::MouseTrigger, true};
    }
    if (ctrl && !shift && vk == 'D') {
        return {CanvasActionKind::Duplicate, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                mask::graph::NodeKind::MouseTrigger, true};
    }
    if (vk == VK_DELETE || vk == VK_BACK) {
        return {CanvasActionKind::Delete, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                mask::graph::NodeKind::MouseTrigger, true};
    }
    if (shift && !ctrl && vk == 'A') {
        float sx = state.lastCursorX;
        float sy = state.lastCursorY;
        if (!PointInRect(sx, sy, state.lastRect)) {
            sx = (state.lastRect.left + state.lastRect.right) * 0.5f;
            sy = (state.lastRect.top + state.lastRect.bottom) * 0.5f;
        }
        OpenQuickAdd(state, sx, sy,
                     ScreenToWorldX(state, state.lastRect, sx),
                     ScreenToWorldY(state, state.lastRect, sy));
        return {CanvasActionKind::RequestQuickAddTextEdit, mask::graph::kInvalidNode,
                mask::graph::kInvalidLink, mask::graph::NodeKind::MouseTrigger, true};
    }
    if (!ctrl && !shift && vk == 'F') {
        return {CanvasActionKind::FitView, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                mask::graph::NodeKind::MouseTrigger, true};
    }
    if (!ctrl && !shift && vk == 'L') {
        return {CanvasActionKind::AutoLayout, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                mask::graph::NodeKind::MouseTrigger, true};
    }
    if (!ctrl && !shift && vk == 'G') {
        return {CanvasActionKind::ToggleGridSnap, mask::graph::kInvalidNode, mask::graph::kInvalidLink,
                mask::graph::NodeKind::MouseTrigger, true};
    }
    return {};
}

bool SpawnPaletteNodeAtScreen(CanvasState& state, mask::graph::GraphDocument& doc,
                              mask::graph::NodeKind kind, const D2D1_RECT_F& rect,
                              float screenX, float screenY,
                              mask::graph::NodeId& outNewNode) noexcept {
    using namespace canvas_detail;
    const float wx = ScreenToWorldX(state, rect, screenX) - metrics::kNodeWidth * 0.5f;
    const float wy = ScreenToWorldY(state, rect, screenY) - metrics::kNodeHeaderH * 0.5f;
    SpawnAtWorld(state, doc, kind, wx, wy, outNewNode);
    return outNewNode != mask::graph::kInvalidNode;
}

bool SpawnPaletteNodeAtCenter(CanvasState& state, mask::graph::GraphDocument& doc,
                              mask::graph::NodeKind kind, const D2D1_RECT_F& rect,
                              mask::graph::NodeId& outNewNode) noexcept {
    const float cx = (rect.left + rect.right) * 0.5f;
    const float cy = (rect.top + rect.bottom) * 0.5f;
    return SpawnPaletteNodeAtScreen(state, doc, kind, rect, cx, cy, outNewNode);
}

} // namespace mask::ui
