// Orthogonal Manhattan wire routing, hit-corridor math, inline pill badges, and live
// signal execution pulse/marching-ant rendering for the Mask v3 node-graph canvas.

#include "canvas_internal.hpp"
#include "ui/ui_gpu_renderer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwctype>

namespace mask::ui::canvas_detail {
namespace {

std::wstring WidenAsciiOrUtf8(const std::string& s) {
    std::wstring out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const auto b0 = static_cast<unsigned char>(s[i]);
        uint32_t cp = 0xFFFDU;
        size_t len = 1;
        if (b0 < 0x80U) {
            cp = b0;
        } else if ((b0 & 0xE0U) == 0xC0U) {
            len = 2;
        } else if ((b0 & 0xF0U) == 0xE0U) {
            len = 3;
        } else if ((b0 & 0xF8U) == 0xF0U) {
            len = 4;
        }
        if (len > 1) {
            if (i + len > s.size()) {
                len = 1;
            } else {
                cp = b0 & (0x7FU >> len);
                for (size_t k = 1; k < len; ++k) {
                    const auto b = static_cast<unsigned char>(s[i + k]);
                    if ((b & 0xC0U) != 0x80U) {
                        cp = 0xFFFDU;
                        len = 1;
                        break;
                    }
                    cp = (cp << 6) | (b & 0x3FU);
                }
            }
        }
        i += len;
        if (cp <= 0xFFFFU) {
            out.push_back(static_cast<wchar_t>(cp));
        } else {
            out.push_back(L'?');
        }
    }
    return out;
}

std::wstring ToUpper(std::wstring s) {
    for (wchar_t& c : s) {
        c = static_cast<wchar_t>(std::towupper(c));
    }
    return s;
}

void PushPoint(WirePolyline& pts, int& count, float x, float y) noexcept {
    if (count > 0) {
        const WirePoint& prev = pts[static_cast<size_t>(count - 1)];
        if (std::fabs(prev.x - x) < 0.01f && std::fabs(prev.y - y) < 0.01f) {
            return;
        }
    }
    if (count < static_cast<int>(pts.size())) {
        pts[static_cast<size_t>(count)] = {x, y};
        ++count;
    }
}

float DistPointToSegment(float px, float py, float x0, float y0, float x1, float y1) noexcept {
    const float dx = x1 - x0;
    const float dy = y1 - y0;
    const float lenSq = dx * dx + dy * dy;
    if (lenSq < 1e-6f) {
        const float ex = px - x0;
        const float ey = py - y0;
        return std::sqrt(ex * ex + ey * ey);
    }
    const float t = std::clamp(((px - x0) * dx + (py - y0) * dy) / lenSq, 0.0f, 1.0f);
    const float cx = x0 + t * dx;
    const float cy = y0 + t * dy;
    const float ex = px - cx;
    const float ey = py - cy;
    return std::sqrt(ex * ex + ey * ey);
}

std::wstring FormatDelayPill(double ms) {
    wchar_t buf[32]{};
    if (ms < 1.0) {
        std::swprintf(buf, 32, L"%.2f ms", ms);
    } else if (ms < 100.0) {
        std::swprintf(buf, 32, L"%.1f ms", ms);
    } else if (ms < 10000.0) {
        std::swprintf(buf, 32, L"%.0f ms", ms);
    } else {
        std::swprintf(buf, 32, L"%.1f s", ms / 1000.0);
    }
    return buf;
}

std::wstring LinkPillText(const mask::graph::GraphDocument& doc, const mask::graph::GraphLink& link) {
    if (!link.label.empty()) {
        return ToUpper(WidenAsciiOrUtf8(link.label));
    }
    if (link.delayMs > 0.0) {
        return FormatDelayPill(link.delayMs);
    }
    if (link.condition == mask::graph::EdgeCondition::Probability) {
        wchar_t buf[32]{};
        std::swprintf(buf, 32, L"%d%%", link.condArg);
        return buf;
    }
    if (link.condition == mask::graph::EdgeCondition::LayerIs) {
        wchar_t buf[32]{};
        std::swprintf(buf, 32, L"L%d", link.condArg);
        return buf;
    }
    if (link.condition == mask::graph::EdgeCondition::KeyHeld && link.condArg > 0) {
        return mask::graph::KeyDisplayName(static_cast<uint16_t>(link.condArg));
    }
    if (const mask::graph::GraphNode* src = doc.FindNode(link.fromNode)) {
        const mask::graph::NodeDesc& desc = mask::graph::Describe(src->kind);
        if (desc.outputCount > 1U && link.fromPort < desc.outputCount && desc.outputs != nullptr) {
            return ToUpper(WidenAsciiOrUtf8(desc.outputs[link.fromPort]));
        }
    }
    return {};
}

bool SegmentDirectionAtT(const WirePolyline& pts, int pointCount, float t, bool& outHorizontal) noexcept {
    if (pointCount < 2) {
        outHorizontal = true;
        return false;
    }
    const float total = OrthoPathLength(pts, pointCount);
    if (total < 1e-4f) {
        outHorizontal = true;
        return false;
    }
    const float target = std::clamp(t, 0.0f, 1.0f) * total;
    float accum = 0.0f;
    for (int i = 0; i + 1 < pointCount; ++i) {
        const WirePoint& a = pts[static_cast<size_t>(i)];
        const WirePoint& b = pts[static_cast<size_t>(i + 1)];
        const float dx = b.x - a.x;
        const float dy = b.y - a.y;
        const float segLen = std::fabs(dx) + std::fabs(dy);
        if (accum + segLen >= target || i + 2 == pointCount) {
            outHorizontal = std::fabs(dx) >= std::fabs(dy);
            return true;
        }
        accum += segLen;
    }
    outHorizontal = true;
    return false;
}

void PackFlatPoints(const WirePolyline& pts, int count, std::array<float, 16>& flat) noexcept {
    for (int i = 0; i < count; ++i) {
        flat[static_cast<size_t>(i * 2)]     = pts[static_cast<size_t>(i)].x;
        flat[static_cast<size_t>(i * 2 + 1)] = pts[static_cast<size_t>(i)].y;
    }
}

} // namespace

int RouteWireOrtho(float fromX, float fromY, float toX, float toY,
                   const D2D1_RECT_F& srcRect, const D2D1_RECT_F& dstRect,
                   WirePolyline& outPts) noexcept {
    int count = 0;

    // Forward S-bend whenever target input lies to the right of source output.
    if (toX >= fromX) {
        if (std::fabs(toY - fromY) < 0.5f) {
            PushPoint(outPts, count, fromX, fromY);
            PushPoint(outPts, count, toX, fromY);
            return count;
        }
        const float midX = (fromX + toX) * 0.5f;
        PushPoint(outPts, count, fromX, fromY);
        PushPoint(outPts, count, midX, fromY);
        PushPoint(outPts, count, midX, toY);
        PushPoint(outPts, count, toX, toY);
        return count;
    }

    // Backward loop: always clear both source and target node bodies cleanly.
    const float stubOutX = std::max(fromX, std::max(srcRect.right, dstRect.right)) + kWireStub;
    const float stubInX  = std::min(toX, std::min(srcRect.left, dstRect.left)) - kWireStub;

    const float topBound = std::min(srcRect.top, dstRect.top) - kLoopClearance;
    const float botBound = std::max(srcRect.bottom, dstRect.bottom) + kLoopClearance;
    const float avgY = (fromY + toY) * 0.5f;
    const float distTop = std::fabs(avgY - topBound);
    const float distBot = std::fabs(botBound - avgY);
    const float routeY = (distTop <= distBot) ? topBound : botBound;

    PushPoint(outPts, count, fromX, fromY);
    PushPoint(outPts, count, stubOutX, fromY);
    PushPoint(outPts, count, stubOutX, routeY);
    PushPoint(outPts, count, stubInX, routeY);
    PushPoint(outPts, count, stubInX, toY);
    PushPoint(outPts, count, toX, toY);
    return count;
}

float DistanceToOrthoPath(float px, float py, const WirePolyline& pts, int pointCount) noexcept {
    if (pointCount <= 0) {
        return 1e9f;
    }
    if (pointCount == 1) {
        const float dx = px - pts[0].x;
        const float dy = py - pts[0].y;
        return std::sqrt(dx * dx + dy * dy);
    }
    float best = 1e9f;
    for (int i = 0; i + 1 < pointCount; ++i) {
        const WirePoint& a = pts[static_cast<size_t>(i)];
        const WirePoint& b = pts[static_cast<size_t>(i + 1)];
        best = std::min(best, DistPointToSegment(px, py, a.x, a.y, b.x, b.y));
    }
    return best;
}

float OrthoPathLength(const WirePolyline& pts, int pointCount) noexcept {
    float total = 0.0f;
    for (int i = 0; i + 1 < pointCount; ++i) {
        const WirePoint& a = pts[static_cast<size_t>(i)];
        const WirePoint& b = pts[static_cast<size_t>(i + 1)];
        total += std::fabs(b.x - a.x) + std::fabs(b.y - a.y);
    }
    return total;
}

WirePoint PointOnOrthoPath(const WirePolyline& pts, int pointCount, float t) noexcept {
    if (pointCount <= 0) {
        return {};
    }
    if (pointCount == 1 || t <= 0.0f) {
        return pts[0];
    }
    if (t >= 1.0f) {
        return pts[static_cast<size_t>(pointCount - 1)];
    }
    const float total = OrthoPathLength(pts, pointCount);
    if (total < 1e-4f) {
        return pts[0];
    }
    const float target = t * total;
    float accum = 0.0f;
    for (int i = 0; i + 1 < pointCount; ++i) {
        const WirePoint& a = pts[static_cast<size_t>(i)];
        const WirePoint& b = pts[static_cast<size_t>(i + 1)];
        const float segLen = std::fabs(b.x - a.x) + std::fabs(b.y - a.y);
        if (segLen > 1e-5f && accum + segLen >= target) {
            const float localT = (target - accum) / segLen;
            return {a.x + (b.x - a.x) * localT, a.y + (b.y - a.y) * localT};
        }
        accum += segLen;
    }
    return pts[static_cast<size_t>(pointCount - 1)];
}

int BuildLinkScreenPath(const CanvasState& state, const D2D1_RECT_F& rect,
                        const mask::graph::GraphDocument& doc, const mask::graph::GraphLink& link,
                        WirePolyline& outScreenPts) noexcept {
    const mask::graph::GraphNode* fromNode = doc.FindNode(link.fromNode);
    const mask::graph::GraphNode* toNode   = doc.FindNode(link.toNode);
    if (fromNode == nullptr || toNode == nullptr) {
        return 0;
    }
    float fx = 0.0f, fy = 0.0f, tx = 0.0f, ty = 0.0f;
    PortPosWorld(*fromNode, true, link.fromPort, fx, fy);
    PortPosWorld(*toNode, false, link.toPort, tx, ty);

    const D2D1_RECT_F srcRect = NodeWorldRect(*fromNode);
    const D2D1_RECT_F dstRect = NodeWorldRect(*toNode);

    WirePolyline worldPts{};
    const int count = RouteWireOrtho(fx, fy, tx, ty, srcRect, dstRect, worldPts);
    for (int i = 0; i < count; ++i) {
        outScreenPts[static_cast<size_t>(i)] = {
            WorldToScreenX(state, rect, worldPts[static_cast<size_t>(i)].x),
            WorldToScreenY(state, rect, worldPts[static_cast<size_t>(i)].y)
        };
    }
    return count;
}

bool IsPortConnected(const mask::graph::GraphDocument& doc,
                     mask::graph::NodeId nodeId, bool isOutput, uint8_t portIdx) noexcept {
    for (const mask::graph::GraphLink& link : doc.Data().links) {
        if (isOutput) {
            if (link.fromNode == nodeId && link.fromPort == portIdx) {
                return true;
            }
        } else {
            if (link.toNode == nodeId && link.toPort == portIdx) {
                return true;
            }
        }
    }
    return false;
}

void RenderCanvasWires(ViewCtx& ctx, CanvasState& state, const D2D1_RECT_F& rect) noexcept {
    if (ctx.frame.doc == nullptr) {
        return;
    }
    const mask::graph::GraphDocument& doc = *ctx.frame.doc;
    const MonoPalette& pal = ctx.pal;
    const float elbowR = std::max(1.5f, metrics::kWireElbowRadius * state.zoom);
    const bool showPills = state.zoom >= metrics::kZoomLodThreshold;
    const float nowSec = ctx.frame.timeSec;

    for (const mask::graph::GraphLink& link : doc.Data().links) {
        WirePolyline pts{};
        const int count = BuildLinkScreenPath(state, rect, doc, link, pts);
        if (count < 2) {
            continue;
        }

        // Fast viewport bounds reject.
        float minX = pts[0].x, maxX = pts[0].x;
        float minY = pts[0].y, maxY = pts[0].y;
        for (int i = 1; i < count; ++i) {
            minX = std::min(minX, pts[static_cast<size_t>(i)].x);
            maxX = std::max(maxX, pts[static_cast<size_t>(i)].x);
            minY = std::min(minY, pts[static_cast<size_t>(i)].y);
            maxY = std::max(maxY, pts[static_cast<size_t>(i)].y);
        }
        const D2D1_RECT_F bounds = D2D1::RectF(minX - 40.0f, minY - 24.0f, maxX + 40.0f, maxY + 24.0f);
        if (!RectsOverlap(bounds, rect)) {
            continue;
        }

        const bool selected = (link.id == ctx.frame.selectedLink);
        const bool hovered  = (link.id == state.hoveredLink);
        const uint32_t color = selected ? pal.wireSelected : (hovered ? pal.wireHover : pal.wireRest);
        const float width = selected ? metrics::kWireSelectedW
                          : (hovered ? metrics::kWireHoverW : metrics::kWireRestW);
        const float alpha = link.muted ? 0.35f : 1.0f;

        std::array<float, 16> flat{};
        PackFlatPoints(pts, count, flat);

        // Base wire stroke.
        ctx.canvas.StrokeOrthoPath(flat.data(), count, elbowR, color, width, alpha, link.muted, 0.0f);

        // Live execution current / traveling pill pulses.
        if (!link.muted) {
            auto it = state.linkTelemetry.find(link.id);
            if (it != state.linkTelemetry.end()) {
                const CanvasLinkTelemetryTracker& tr = it->second;
                if (tr.rateHz > kHighRateHz) {
                    // >60Hz: smooth animated dashed marching-ant white current.
                    ctx.canvas.StrokeOrthoPath(flat.data(), count, elbowR, pal.borderActive,
                                               width + 0.5f, 0.92f, true, tr.dashOffset);
                    ctx.motion.RequestFrames(0.08f);
                } else {
                    for (const CanvasLinkPulse& p : tr.pulses) {
                        const float age = nowSec - p.startSec;
                        if (p.startSec > 0.0f && age >= 0.0f && age <= kPulseDurationSec) {
                            const float t = age / kPulseDurationSec;
                            const WirePoint pos = PointOnOrthoPath(pts, count, t);
                            bool horiz = true;
                            SegmentDirectionAtT(pts, count, t, horiz);
                            const float longHalf = std::max(4.0f, 6.0f * std::min(state.zoom, 1.35f));
                            const float shortHalf = std::max(1.8f, 2.5f * std::min(state.zoom, 1.35f));
                            const D2D1_RECT_F pill = horiz
                                ? D2D1::RectF(pos.x - longHalf, pos.y - shortHalf, pos.x + longHalf, pos.y + shortHalf)
                                : D2D1::RectF(pos.x - shortHalf, pos.y - longHalf, pos.x + shortHalf, pos.y + longHalf);
                            const float fade = 1.0f - (t * t * 0.25f);
                            ctx.canvas.FillRoundRect(pill, shortHalf, pal.borderActive, fade);
                            ctx.motion.RequestFrames(0.05f);
                        }
                    }
                }
            }
        }

        // Inline pill badge at midpoint.
        if (showPills) {
            const std::wstring pillText = LinkPillText(doc, link);
            if (!pillText.empty()) {
                const WirePoint mid = PointOnOrthoPath(pts, count, 0.5f);
                const float textW = ctx.canvas.MeasureTextEx(pillText.c_str(), GpuCanvas::UiFont::MonoSmall);
                const float pillW = std::max(28.0f, textW + 10.0f);
                const float pillH = 16.0f;
                const D2D1_RECT_F pr = D2D1::RectF(
                    mid.x - pillW * 0.5f, mid.y - pillH * 0.5f,
                    mid.x + pillW * 0.5f, mid.y + pillH * 0.5f);
                ctx.canvas.FillRoundRect(pr, metrics::kRadiusControl, pal.nodeBody, link.muted ? 0.65f : 0.96f);
                const D2D1_RECT_F spr = ctx.canvas.SnapRectForStroke(pr);
                ctx.canvas.StrokeRoundRect(spr, metrics::kRadiusControl, color, 1.0f, alpha);
                ctx.canvas.TextEx(pillText.c_str(), GpuCanvas::UiFont::MonoSmall, pr,
                                  selected ? pal.inkPrimary : pal.inkSecondary,
                                  DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
            }
        }
    }
}

void RenderCanvasDragWire(ViewCtx& ctx, const CanvasState& state, const D2D1_RECT_F& rect) noexcept {
    if (!state.wireDragging || ctx.frame.doc == nullptr || !state.wireFrom.Valid()) {
        return;
    }
    const mask::graph::GraphDocument& doc = *ctx.frame.doc;
    const mask::graph::GraphNode* fromNode = doc.FindNode(state.wireFrom.node);
    if (fromNode == nullptr) {
        return;
    }

    float startWx = 0.0f, startWy = 0.0f;
    PortPosWorld(*fromNode, state.wireFrom.isOutput, state.wireFrom.port, startWx, startWy);
    const D2D1_RECT_F startRect = NodeWorldRect(*fromNode);

    float endWx = state.wireCursorWorldX;
    float endWy = state.wireCursorWorldY;
    D2D1_RECT_F endRect = D2D1::RectF(endWx - 8.0f, endWy - 8.0f, endWx + 8.0f, endWy + 8.0f);
    const bool snapped = state.wireSnapTarget.Valid();
    if (snapped) {
        if (const mask::graph::GraphNode* targetNode = doc.FindNode(state.wireSnapTarget.node)) {
            PortPosWorld(*targetNode, state.wireSnapTarget.isOutput, state.wireSnapTarget.port, endWx, endWy);
            endRect = NodeWorldRect(*targetNode);
        }
    }

    WirePolyline worldPts{};
    int count = 0;
    if (state.wireFrom.isOutput) {
        count = RouteWireOrtho(startWx, startWy, endWx, endWy, startRect, endRect, worldPts);
    } else {
        // Dragging backward from an input port: route as output -> input so elbows stay natural.
        count = RouteWireOrtho(endWx, endWy, startWx, startWy, endRect, startRect, worldPts);
    }
    if (count < 2) {
        return;
    }

    std::array<float, 16> flat{};
    for (int i = 0; i < count; ++i) {
        flat[static_cast<size_t>(i * 2)]     = WorldToScreenX(state, rect, worldPts[static_cast<size_t>(i)].x);
        flat[static_cast<size_t>(i * 2 + 1)] = WorldToScreenY(state, rect, worldPts[static_cast<size_t>(i)].y);
    }

    const float elbowR = std::max(1.5f, metrics::kWireElbowRadius * state.zoom);
    const MonoPalette& pal = ctx.pal;
    ctx.canvas.StrokeOrthoPath(flat.data(), count, elbowR,
                               snapped ? pal.wireSelected : pal.wireHover,
                               snapped ? metrics::kWireHoverW : metrics::kWireRestW,
                               snapped ? 1.0f : 0.85f, !snapped, 0.0f);
}

} // namespace mask::ui::canvas_detail
