// Top-level renderer, camera sync/fit, live telemetry tracking, infinite dot grid,
// port drop ripple rings, and headless self-test for the Mask v3 node-graph canvas.

#include "canvas_internal.hpp"
#include "inspector_internal.hpp"
#include "graph/graph_templates.hpp"
#include "core/graph_telemetry.hpp"
#include "graph/graph_compiler.hpp"
#include "ui/ui_gpu_renderer.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace mask::ui {
namespace {

using namespace canvas_detail;

void StepCameraGlide(CanvasState& state, MotionSystem& motion) noexcept {
    if (!state.cameraInitialized) {
        state.camX = state.targetCamX;
        state.camY = state.targetCamY;
        state.zoom = state.targetZoom;
        state.cameraInitialized = true;
        return;
    }
    if (state.panning) {
        return;
    }
    if (motion.Quality() == MotionQuality::Off) {
        state.camX = state.targetCamX;
        state.camY = state.targetCamY;
        state.zoom = state.targetZoom;
        return;
    }
    const float alpha = ExpDecayAlpha(kCamGlideRate, motion.Dt());
    state.camX = Lerp(state.camX, state.targetCamX, alpha);
    state.camY = Lerp(state.camY, state.targetCamY, alpha);
    state.zoom = Lerp(state.zoom, state.targetZoom, alpha);

    const bool settled = std::fabs(state.camX - state.targetCamX) < 0.08f
                      && std::fabs(state.camY - state.targetCamY) < 0.08f
                      && std::fabs(state.zoom - state.targetZoom) < 0.0008f;
    if (settled) {
        state.camX = state.targetCamX;
        state.camY = state.targetCamY;
        state.zoom = state.targetZoom;
    } else {
        motion.RequestFrames(0.05f);
    }
}

void UpdateCanvasTelemetry(CanvasState& state, const UiFrame& frame, MotionSystem& motion) noexcept {
    if (frame.doc == nullptr) {
        return;
    }
    const mask::graph::GraphDocument& doc = *frame.doc;
    const uint64_t rev = doc.Revision();
    if (rev != state.lastTelemetryDocRev) {
        // Prune stale node/link tracker entries on structural changes.
        for (auto it = state.nodeTelemetry.begin(); it != state.nodeTelemetry.end();) {
            if (doc.FindNode(it->first) == nullptr) {
                it = state.nodeTelemetry.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = state.linkTelemetry.begin(); it != state.linkTelemetry.end();) {
            if (doc.FindLink(it->first) == nullptr) {
                it = state.linkTelemetry.erase(it);
            } else {
                ++it;
            }
        }
        state.lastTelemetryDocRev = rev;
    }

    const float nowSec = frame.timeSec;
    const float dtSec = std::clamp(frame.dtSec, 0.001f, 0.1f);

    if (frame.telemetry != nullptr && frame.compile != nullptr) {
        const mask::core::GraphTelemetry& tel = *frame.telemetry;

        for (const mask::graph::GraphNode& node : doc.Data().nodes) {
            const uint16_t slot = frame.compile->SlotFor(node.id);
            if (slot == mask::core::kNoTelemetrySlot || slot >= mask::core::kGraphTelemetrySlots) {
                continue;
            }
            const uint32_t count = tel.execCount[slot].load(std::memory_order_relaxed);
            const uint64_t tsc   = tel.lastExecTsc[slot].load(std::memory_order_relaxed);

            CanvasNodeTelemetryTracker& tr = state.nodeTelemetry[node.id];
            if (!tr.initialized) {
                tr.lastExecCount = count;
                tr.lastExecTsc = tsc;
                tr.initialized = true;
                continue;
            }

            const uint32_t delta = count - tr.lastExecCount; // Wrap-safe unsigned delta
            tr.lastExecCount = count;
            tr.lastExecTsc = tsc;

            if (delta > 0U) {
                const float elapsed = std::max(nowSec - tr.lastExecTimeSec, 0.004f);
                const float instHz = static_cast<float>(delta) / elapsed;
                tr.rateHz = (tr.rateHz <= 0.0f) ? instHz : Lerp(tr.rateHz, instHz, 0.45f);
                tr.lastExecTimeSec = nowSec;
                tr.flashStartSec = nowSec;
                motion.RequestFrames(kFlashDurationSec);

                // Propagate signal pulse to outgoing links.
                for (const mask::graph::GraphLink& link : doc.Data().links) {
                    if (link.fromNode != node.id || link.muted) {
                        continue;
                    }
                    CanvasLinkTelemetryTracker& ltr = state.linkTelemetry[link.id];
                    ltr.rateHz = (ltr.rateHz <= 0.0f) ? instHz : Lerp(ltr.rateHz, instHz, 0.45f);
                    ltr.lastFireSec = nowSec;
                    ltr.pulses[ltr.nextPulse % CanvasLinkTelemetryTracker::kMaxPulses].startSec = nowSec;
                    ltr.nextPulse = static_cast<uint8_t>((ltr.nextPulse + 1U) % CanvasLinkTelemetryTracker::kMaxPulses);
                    motion.RequestFrames(kPulseDurationSec);
                }
            } else {
                // Smoothly decay rate estimates when idle.
                const float idleAge = nowSec - tr.lastExecTimeSec;
                if (idleAge > 0.12f) {
                    tr.rateHz *= 0.72f;
                    if (tr.rateHz < 0.5f) {
                        tr.rateHz = 0.0f;
                    }
                }
            }
        }
    }

    // Advance marching-ant offset and decay link rates.
    for (auto& [id, ltr] : state.linkTelemetry) {
        (void)id;
        const float idleAge = nowSec - ltr.lastFireSec;
        if (idleAge > 0.12f) {
            ltr.rateHz *= 0.75f;
            if (ltr.rateHz < 0.5f) {
                ltr.rateHz = 0.0f;
            }
        }
        if (ltr.rateHz > kHighRateHz) {
            ltr.dashOffset = std::fmod(ltr.dashOffset - dtSec * 48.0f, 16.0f);
            motion.RequestFrames(0.08f);
        }
    }
}

void RenderDotGrid(GpuCanvas& canvas, const CanvasState& state, const MonoPalette& pal,
                   const D2D1_RECT_F& rect) noexcept {
    // One dot per snap step; the step grows when zoomed out so dots stay at least 14 px apart.
    int step = 1;
    while (metrics::kGridMinor * static_cast<float>(step) * state.zoom < 14.0f) {
        step *= (step == 1) ? 5 : 2;
    }
    const float world = metrics::kGridMinor * static_cast<float>(step);
    const int gx0 = static_cast<int>(std::floor(ScreenToWorldX(state, rect, rect.left) / world));
    const int gx1 = static_cast<int>(std::ceil(ScreenToWorldX(state, rect, rect.right) / world));
    const int gy0 = static_cast<int>(std::floor(ScreenToWorldY(state, rect, rect.top) / world));
    const int gy1 = static_cast<int>(std::ceil(ScreenToWorldY(state, rect, rect.bottom) / world));

    static std::vector<float> minor; // UI thread only; keeps its capacity between frames
    static std::vector<float> major;
    minor.clear();
    major.clear();
    for (int gy = gy0; gy <= gy1; ++gy) {
        const float sy = canvas.SnapCoord(WorldToScreenY(state, rect, static_cast<float>(gy) * world));
        for (int gx = gx0; gx <= gx1; ++gx) {
            std::vector<float>& out = (gx % 5 == 0 && gy % 5 == 0) ? major : minor;
            out.push_back(canvas.SnapCoord(WorldToScreenX(state, rect, static_cast<float>(gx) * world)));
            out.push_back(sy);
        }
    }
    canvas.FillDots(minor.data(), minor.size() / 2U, 0.6f, pal.gridMajor);
    canvas.FillDots(major.data(), major.size() / 2U, 1.1f, pal.gridMajor);
}

void RenderRipples(ViewCtx& ctx, CanvasState& state, const D2D1_RECT_F& rect) noexcept {
    const float nowSec = ctx.frame.timeSec;
    for (CanvasRipple& r : state.ripples) {
        if (!r.active) {
            continue;
        }
        const float age = nowSec - r.startSec;
        if (age < 0.0f || age >= kRippleDurationSec) {
            if (age >= kRippleDurationSec) {
                r.active = false;
            }
            continue;
        }
        const float t = EaseOutCubic(age / kRippleDurationSec);
        const float radius = Lerp(kRippleStartRadius, kRippleEndRadius, t) * state.zoom;
        const float alpha = 1.0f - t;
        const float sx = WorldToScreenX(state, rect, r.worldX);
        const float sy = WorldToScreenY(state, rect, r.worldY);
        ctx.canvas.StrokeCircle(sx, sy, radius, ctx.pal.borderActive, 1.25f, alpha);
        ctx.motion.RequestFrames(0.05f);
    }
}

/// First-run help: a short explanation and one card per ready-made flow.
void RenderEmptyHint(ViewCtx& ctx, const D2D1_RECT_F& rect) noexcept {
    using F = GpuCanvas::UiFont;
    const MonoPalette& pal = ctx.pal;
    const auto templates = mask::graph::FlowTemplates();
    const float availW = rect.right - rect.left - 48.0f;
    const float availH = rect.bottom - rect.top - 32.0f;
    if (availW < 240.0f || availH < 80.0f) {
        return;
    }
    constexpr float kGap = 12.0f;
    constexpr float kCardH = 76.0f;
    const int cols = availW >= 560.0f ? 2 : 1;
    const float w = std::min(availW, cols == 2 ? 620.0f : 320.0f);
    const float cardW = std::floor((w - kGap * static_cast<float>(cols - 1)) / static_cast<float>(cols));
    const int rows = (static_cast<int>(templates.size()) + cols - 1) / cols;
    const float gridH = static_cast<float>(rows) * (kCardH + kGap) - kGap;
    const bool showCards = availH >= gridH + 130.0f;
    const float h = 60.0f + (showCards ? 24.0f + gridH + 46.0f : 30.0f);
    const float x = std::floor((rect.left + rect.right - w) * 0.5f);
    float y = std::floor((rect.top + rect.bottom - h) * 0.5f);

    ctx.canvas.TextEx(L"Build your first flow", F::Title, D2D1::RectF(x, y, x + w, y + 28.0f), pal.inkPrimary, DWRITE_TEXT_ALIGNMENT_CENTER);
    ctx.canvas.TextEx(cols == 2 ? L"A trigger starts it. Actions such as clicks and key presses follow, from left to right."
                                : L"A trigger starts it, actions follow.",
                      F::Body, D2D1::RectF(x, y + 32.0f, x + w, y + 52.0f), pal.inkSecondary, DWRITE_TEXT_ALIGNMENT_CENTER);
    y += 60.0f;
    if (showCards) {
        y += 24.0f;
        for (size_t i = 0; i < templates.size(); ++i) {
            const auto col = static_cast<float>(static_cast<int>(i) % cols);
            const auto row = static_cast<float>(static_cast<int>(i) / cols);
            const float cx = x + col * (cardW + kGap);
            const float cy = y + row * (kCardH + kGap);
            const D2D1_RECT_F card = D2D1::RectF(cx, cy, cx + cardW, cy + kCardH);
            const Cmd cmd{CmdKind::LoadTemplate, static_cast<int32_t>(i)};
            const bool hover = ctx.frame.IsHovered(cmd);
            ctx.canvas.FillRoundRect(card, metrics::kRadiusNode, hover ? pal.surfaceElevated : pal.nodeBody);
            ctx.canvas.StrokeRoundRect(ctx.canvas.SnapRectForStroke(card), metrics::kRadiusNode, hover ? pal.borderActive : pal.borderHover);
            DrawNodeGlyph(ctx.canvas, templates[i].icon, D2D1::RectF(cx + 16.0f, cy + 14.0f, cx + 34.0f, cy + 32.0f), pal.inkPrimary);
            ctx.canvas.TextEx(templates[i].name, F::BodyStrong, D2D1::RectF(cx + 46.0f, cy + 13.0f, card.right - 12.0f, cy + 33.0f), pal.inkPrimary);
            const auto lines = insp::WrapText(ctx.canvas, templates[i].blurb, F::Small, cardW - 58.0f);
            float ly = cy + 34.0f;
            for (const std::wstring& line : lines) {
                ctx.canvas.TextEx(line.c_str(), F::Small, D2D1::RectF(cx + 46.0f, ly, card.right - 8.0f, ly + 16.0f), pal.inkSecondary);
                ly += 16.0f;
            }
            ctx.hits.PushClick(card, cmd);
        }
        y += gridH + 20.0f;
    }
    ctx.canvas.TextEx(L"Or right-click anywhere to add a node yourself", F::Small, D2D1::RectF(x, y, x + w, y + 20.0f), pal.inkMuted,
                      DWRITE_TEXT_ALIGNMENT_CENTER);
}

} // namespace

void SyncCanvasFromViewState(CanvasState& state, const mask::graph::GraphViewState& view) noexcept {
    const float z = std::clamp(view.zoom, metrics::kZoomMin, metrics::kZoomMax);
    state.camX = view.camX;
    state.camY = view.camY;
    state.zoom = z;
    state.targetCamX = view.camX;
    state.targetCamY = view.camY;
    state.targetZoom = z;
    state.gridSnap = view.gridSnap;
    state.cameraInitialized = true;
}

void SyncViewStateFromCanvas(const CanvasState& state, mask::graph::GraphViewState& view) noexcept {
    view.camX = state.targetCamX;
    view.camY = state.targetCamY;
    view.zoom = std::clamp(state.targetZoom, metrics::kZoomMin, metrics::kZoomMax);
    view.gridSnap = state.gridSnap;
}

void FitCanvasToView(CanvasState& state, const mask::graph::GraphDocument& doc,
                     const D2D1_RECT_F& rect, bool selectedOnly,
                     const std::vector<mask::graph::NodeId>& selected) noexcept {
    const float vw = std::max(100.0f, rect.right - rect.left);
    const float vh = std::max(100.0f, rect.bottom - rect.top);
    const auto& nodes = doc.Data().nodes;

    bool any = false;
    float minX = 0.0f, minY = 0.0f, maxX = 0.0f, maxY = 0.0f;

    for (const mask::graph::GraphNode& n : nodes) {
        if (selectedOnly && !selected.empty() && !IsNodeSelected(selected, n.id)) {
            continue;
        }
        const D2D1_RECT_F r = NodeWorldRect(n);
        if (!any) {
            minX = r.left;
            minY = r.top;
            maxX = r.right;
            maxY = r.bottom;
            any = true;
        } else {
            minX = std::min(minX, r.left);
            minY = std::min(minY, r.top);
            maxX = std::max(maxX, r.right);
            maxY = std::max(maxY, r.bottom);
        }
    }

    if (!any) {
        state.targetZoom = 1.0f;
        state.targetCamX = -vw * 0.5f;
        state.targetCamY = -vh * 0.5f;
        return;
    }

    const float pad = std::min(48.0f, std::min(vw, vh) * 0.08f);
    const float bw = std::max(metrics::kNodeWidth, maxX - minX);
    const float bh = std::max(80.0f, maxY - minY);
    const float zx = (vw - pad * 2.0f) / bw;
    const float zy = (vh - pad * 2.0f) / bh;
    const float newZoom = std::clamp(std::min(zx, zy), metrics::kZoomMin, 1.0f);

    const float cx = (minX + maxX) * 0.5f;
    const float cy = (minY + maxY) * 0.5f;
    state.targetZoom = newZoom;
    state.targetCamX = cx - (vw * 0.5f) / newZoom;
    state.targetCamY = cy - (vh * 0.5f) / newZoom;
}

void RenderCanvas(ViewCtx& ctx, CanvasState& state, const D2D1_RECT_F& rect) noexcept {
    state.lastRect = rect;
    state.lastTimeSec = ctx.frame.timeSec;

    StepCameraGlide(state, ctx.motion);
    UpdateCanvasTelemetry(state, ctx.frame, ctx.motion);

    // Passive background hit pushed before Quick-Add popover hits so popover sits on top.
    ctx.hits.PushPassive(rect);

    ctx.canvas.PushClip(rect);
    ctx.canvas.FillRoundRect(rect, 0.0f, ctx.pal.canvasBg, 1.0f);

    RenderDotGrid(ctx.canvas, state, ctx.pal, rect);

    if (ctx.frame.doc != nullptr && ctx.frame.doc->Data().nodes.empty()) {
        RenderEmptyHint(ctx, rect);
    }

    RenderCanvasWires(ctx, state, rect);
    RenderCanvasDragWire(ctx, state, rect);
    RenderCanvasNodes(ctx, state, rect);
    RenderRipples(ctx, state, rect);

    // Marquee selection rectangle.
    if (state.marqueeActive) {
        const D2D1_RECT_F mr = D2D1::RectF(
            std::min(state.marqueeStartX, state.marqueeEndX),
            std::min(state.marqueeStartY, state.marqueeEndY),
            std::max(state.marqueeStartX, state.marqueeEndX),
            std::max(state.marqueeStartY, state.marqueeEndY));
        ctx.canvas.FillRoundRect(mr, 0.0f, ctx.pal.borderActive, 0.06f);
        ctx.canvas.StrokeDashedRect(ctx.canvas.SnapRectForStroke(mr), 0.0f, ctx.pal.borderActive, 1.0f, 0.85f);
    }

    ctx.canvas.PopClip();

    // Quick-Add node search popover rendered on top of canvas.
    RenderQuickAddPopover(ctx, state, rect);
}

bool RunCanvasSelfTest() noexcept {
    const D2D1_RECT_F viewRect = D2D1::RectF(240.0f, 44.0f, 1240.0f, 744.0f);

    // 1. World <-> screen pan/zoom roundtrip across multiple zooms and camera offsets.
    constexpr float kZooms[] = {0.25f, 0.50f, 1.0f, 1.75f, 2.50f};
    constexpr float kWorldPts[][2] = {{-520.5f, -310.25f}, {0.0f, 0.0f}, {320.0f, 180.0f}, {1840.75f, 990.5f}};
    for (float z : kZooms) {
        CanvasState s{};
        s.camX = -135.5f;
        s.camY = 42.25f;
        s.zoom = z;
        for (const auto& pt : kWorldPts) {
            const float sx = WorldToScreenX(s, viewRect, pt[0]);
            const float sy = WorldToScreenY(s, viewRect, pt[1]);
            const float rx = ScreenToWorldX(s, viewRect, sx);
            const float ry = ScreenToWorldY(s, viewRect, sy);
            if (std::fabs(rx - pt[0]) > 0.05f || std::fabs(ry - pt[1]) > 0.05f) {
                return false;
            }
        }
    }

    // 2. Port layout strictly left (inputs) / right (outputs) and non-overlapping for every node kind.
    for (const mask::graph::NodeDesc& desc : mask::graph::AllNodeDescs()) {
        for (int col = 0; col < 2; ++col) {
            mask::graph::GraphNode node{};
            node.id = 1U;
            node.kind = desc.kind;
            node.x = 120.0f;
            node.y = 80.0f;
            node.collapsed = (col == 1);
            node.params = mask::graph::DefaultParams(desc.kind);

            const D2D1_RECT_F nr = NodeWorldRect(node);
            std::vector<WirePoint> inPts;
            std::vector<WirePoint> outPts;

            for (uint8_t i = 0; i < desc.inputCount; ++i) {
                float px = 0.0f, py = 0.0f;
                PortPosWorld(node, false, i, px, py);
                if (std::fabs(px - nr.left) > 0.001f) {
                    return false;
                }
                if (py <= nr.top + metrics::kNodeHeaderH || py >= nr.bottom) {
                    return false;
                }
                for (const WirePoint& prev : inPts) {
                    if (std::fabs(py - prev.y) < metrics::kNodePortRowH - 0.5f) {
                        return false;
                    }
                }
                inPts.push_back({px, py});
            }

            for (uint8_t i = 0; i < desc.outputCount; ++i) {
                float px = 0.0f, py = 0.0f;
                PortPosWorld(node, true, i, px, py);
                if (std::fabs(px - nr.right) > 0.001f) {
                    return false;
                }
                if (py <= nr.top + metrics::kNodeHeaderH || py >= nr.bottom) {
                    return false;
                }
                for (const WirePoint& prev : outPts) {
                    if (std::fabs(py - prev.y) < metrics::kNodePortRowH - 0.5f) {
                        return false;
                    }
                }
                outPts.push_back({px, py});
            }

            // Inputs and outputs must remain separated by full card width.
            if (!inPts.empty() && !outPts.empty()) {
                if (outPts[0].x - inPts[0].x < metrics::kNodeWidth - 0.5f) {
                    return false;
                }
            }
        }
    }

    // 3. Orthogonal wire routing: zero diagonal segments; backward loop clears node bodies.
    auto checkOrtho = [](const WirePolyline& pts, int count) noexcept -> bool {
        if (count < 2) {
            return false;
        }
        for (int i = 0; i + 1 < count; ++i) {
            const float dx = std::fabs(pts[static_cast<size_t>(i + 1)].x - pts[static_cast<size_t>(i)].x);
            const float dy = std::fabs(pts[static_cast<size_t>(i + 1)].y - pts[static_cast<size_t>(i)].y);
            if (dx > 0.01f && dy > 0.01f) {
                return false; // Diagonal segment forbidden
            }
        }
        return true;
    };

    auto segIntersectsRectInterior = [](WirePoint a, WirePoint b, const D2D1_RECT_F& r) noexcept -> bool {
        const float eps = 0.5f;
        const float il = r.left + eps;
        const float ir = r.right - eps;
        const float it = r.top + eps;
        const float ib = r.bottom - eps;
        if (std::fabs(a.y - b.y) < 0.01f) {
            const float minX = std::min(a.x, b.x);
            const float maxX = std::max(a.x, b.x);
            return a.y > it && a.y < ib && maxX > il && minX < ir;
        }
        const float minY = std::min(a.y, b.y);
        const float maxY = std::max(a.y, b.y);
        return a.x > il && a.x < ir && maxY > it && minY < ib;
    };

    // Forward bent wire
    {
        const D2D1_RECT_F src = D2D1::RectF(0.0f, 0.0f, 200.0f, 100.0f);
        const D2D1_RECT_F dst = D2D1::RectF(360.0f, 140.0f, 560.0f, 240.0f);
        WirePolyline pts{};
        const int n = RouteWireOrtho(src.right, 36.0f, dst.left, 176.0f, src, dst, pts);
        if (!checkOrtho(pts, n)) {
            return false;
        }
    }

    // Narrow positive-gap forward wire (must not pierce either node body)
    {
        const D2D1_RECT_F src = D2D1::RectF(0.0f, 0.0f, 200.0f, 100.0f);
        const D2D1_RECT_F dst = D2D1::RectF(220.0f, 10.0f, 420.0f, 110.0f);
        WirePolyline pts{};
        const int n = RouteWireOrtho(src.right, 36.0f, dst.left, 60.0f, src, dst, pts);
        if (!checkOrtho(pts, n)) {
            return false;
        }
        for (int i = 0; i + 1 < n; ++i) {
            const WirePoint a = pts[static_cast<size_t>(i)];
            const WirePoint b = pts[static_cast<size_t>(i + 1)];
            if (segIntersectsRectInterior(a, b, src) || segIntersectsRectInterior(a, b, dst)) {
                return false;
            }
        }
    }

    // Backward loop wire (separated and horizontally overlapping)
    {
        const D2D1_RECT_F src = D2D1::RectF(400.0f, 100.0f, 600.0f, 200.0f);
        const D2D1_RECT_F dst = D2D1::RectF(80.0f, 120.0f, 280.0f, 220.0f);
        WirePolyline pts{};
        const int n = RouteWireOrtho(src.right, 136.0f, dst.left, 156.0f, src, dst, pts);
        if (!checkOrtho(pts, n)) {
            return false;
        }
        for (int i = 0; i + 1 < n; ++i) {
            const WirePoint a = pts[static_cast<size_t>(i)];
            const WirePoint b = pts[static_cast<size_t>(i + 1)];
            if (segIntersectsRectInterior(a, b, src) || segIntersectsRectInterior(a, b, dst)) {
                return false;
            }
        }
    }
    {
        const D2D1_RECT_F src = D2D1::RectF(100.0f, 100.0f, 300.0f, 200.0f);
        const D2D1_RECT_F dst = D2D1::RectF(200.0f, 260.0f, 400.0f, 360.0f);
        WirePolyline pts{};
        const int n = RouteWireOrtho(src.right, 136.0f, dst.left, 296.0f, src, dst, pts);
        if (!checkOrtho(pts, n)) {
            return false;
        }
        for (int i = 0; i + 1 < n; ++i) {
            const WirePoint a = pts[static_cast<size_t>(i)];
            const WirePoint b = pts[static_cast<size_t>(i + 1)];
            if (segIntersectsRectInterior(a, b, src) || segIntersectsRectInterior(a, b, dst)) {
                return false;
            }
        }
    }

    // 4. Wire hit-corridor detection (10px corridor => 5px half-width).
    {
        const D2D1_RECT_F src = D2D1::RectF(0.0f, 0.0f, 200.0f, 100.0f);
        const D2D1_RECT_F dst = D2D1::RectF(320.0f, 0.0f, 520.0f, 100.0f);
        WirePolyline pts{};
        const int n = RouteWireOrtho(src.right, 36.0f, dst.left, 36.0f, src, dst, pts);
        if (!checkOrtho(pts, n)) {
            return false;
        }
        const float half = metrics::kWireHitCorridor * 0.5f;
        if (DistanceToOrthoPath(260.0f, 36.0f, pts, n) > 0.01f) {
            return false;
        }
        if (DistanceToOrthoPath(260.0f, 40.5f, pts, n) > half) {
            return false;
        }
        if (DistanceToOrthoPath(260.0f, 43.0f, pts, n) <= half) {
            return false;
        }
    }

    // 5. Quick-Add filter & FitCanvasToView sanity.
    {
        const auto all = FilterQuickAddNodes(L"");
        if (all.size() != mask::graph::AllNodeDescs().size()) {
            return false;
        }
        const auto clicks = FilterQuickAddNodes(L"click");
        if (clicks.empty()) {
            return false;
        }
        mask::graph::GraphDocument doc;
        doc.Reset(mask::graph::MakeStarterGraph(0));
        CanvasState s{};
        FitCanvasToView(s, doc, viewRect, false, {});
        if (s.targetZoom < metrics::kZoomMin || s.targetZoom > metrics::kZoomMax) {
            return false;
        }
    }

    return true;
}

} // namespace mask::ui
