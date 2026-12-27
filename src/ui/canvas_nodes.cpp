// Node card rendering for the Mask v3 monochrome node-graph canvas:
// headers, inverted selection + 3px outer halo, live flash, hazard stripes, compile warnings,
// non-overlapping left/right port layout, inline micro-visualizations (PulseWave, TimingBar,
// Single Color Island ROI thumbnail), LOD simplification below 50% zoom, and spring ports.

#include "canvas_internal.hpp"
#include "graph/graph_compiler.hpp"
#include "ui/ui_gpu_renderer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <string>

namespace mask::ui::canvas_detail {
namespace {

std::wstring WidenName(const std::string& s) {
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

std::wstring UpperText(std::wstring s) {
    for (wchar_t& c : s) {
        c = static_cast<wchar_t>(std::towupper(c));
    }
    return s;
}

std::wstring ShortPortLabel(const char* raw) {
    if (raw == nullptr) {
        return {};
    }
    std::wstring s = UpperText(WidenName(raw));
    if (s == L"MATCHED") {
        return L"MATCH";
    }
    if (s == L"TIMEOUT") {
        return L"TOUT";
    }
    return s;
}

uint32_t ExtractTargetColorRgb(const mask::graph::GraphNode& node) noexcept {
    using namespace mask::graph;
    switch (node.kind) {
    case NodeKind::ColorMatch:
        return static_cast<uint32_t>(ParamNum(node, p::ColorMatch::TargetColor)) & 0xFFFFFFU;
    case NodeKind::WaitForColor:
        return static_cast<uint32_t>(ParamNum(node, p::WaitForColor::TargetColor)) & 0xFFFFFFU;
    case NodeKind::IfElse:
        return static_cast<uint32_t>(ParamNum(node, p::IfElse::TargetColor)) & 0xFFFFFFU;
    default:
        return 0xFF3232U;
    }
}

void ExtractPulseParams(const mask::graph::GraphNode& node, double& outHoldMs, double& outReleaseMs) noexcept {
    using namespace mask::graph;
    if (node.kind == NodeKind::MouseClick) {
        const auto timing = static_cast<int>(ParamNum(node, p::MouseClick::Timing));
        if (timing == static_cast<int>(ClickTimingOpt::CpsDuty)) {
            const double cps = std::max(0.1, ParamNum(node, p::MouseClick::Cps));
            const double duty = std::clamp(ParamNum(node, p::MouseClick::Duty), 1.0, 99.0) * 0.01;
            const double periodMs = 1000.0 / cps;
            outHoldMs = periodMs * duty;
            outReleaseMs = periodMs * (1.0 - duty);
        } else {
            outHoldMs = std::max(0.0, ParamNum(node, p::MouseClick::HoldMs));
            outReleaseMs = std::max(0.0, ParamNum(node, p::MouseClick::ReleaseMs));
        }
        return;
    }
    if (node.kind == NodeKind::Keystroke) {
        outHoldMs = std::max(0.0, ParamNum(node, p::Keystroke::HoldMs));
        outReleaseMs = std::max(0.0, ParamNum(node, p::Keystroke::GapMs));
        return;
    }
    outHoldMs = 18.0;
    outReleaseMs = 32.0;
}

double ExtractTimingMs(const mask::graph::GraphNode& node) noexcept {
    using namespace mask::graph;
    switch (node.kind) {
    case NodeKind::Delay:         return ParamNum(node, p::Delay::Ms);
    case NodeKind::TimerInterval: return ParamNum(node, p::TimerInterval::IntervalMs);
    case NodeKind::Cooldown:      return ParamNum(node, p::Cooldown::DurationMs);
    default:                      return 50.0;
    }
}

void RenderNodePreview(ViewCtx& ctx, const mask::graph::GraphNode& node,
                       const mask::graph::NodeDesc& desc, const D2D1_RECT_F& prevRect,
                       bool selected, float alpha) noexcept {
    const MonoPalette& pal = ctx.pal;
    switch (desc.preview) {
    case mask::graph::NodePreview::PulseWave: {
        double holdMs = 0.0, relMs = 0.0;
        ExtractPulseParams(node, holdMs, relMs);
        PulseWave(ctx.canvas, pal, prevRect, holdMs, relMs, alpha);
        break;
    }
    case mask::graph::NodePreview::TimingBar: {
        TimingBar(ctx.canvas, pal, prevRect, ExtractTimingMs(node), alpha);
        break;
    }
    case mask::graph::NodePreview::RoiThumb: {
        // Single Color Island: true-RGB 15x15 live thumbnail (or target swatch) framed by 1px inkPrimary.
        const float h = prevRect.bottom - prevRect.top;
        const float side = std::max(12.0f, h);
        const D2D1_RECT_F thumb = D2D1::RectF(prevRect.left, prevRect.top, prevRect.left + side, prevRect.top + side);
        const uint32_t targetRgb = ExtractTargetColorRgb(node);

        ctx.canvas.FillRoundRect(prevRect, metrics::kRadiusControl, pal.recessBg, alpha);
        if (selected && ctx.frame.loupe.valid) {
            ctx.canvas.DrawPixelGridBitmap(thumb, ctx.frame.loupe.pixels.data(), 15, 15, 0.0f, alpha);
        } else {
            ctx.canvas.FillRoundRect(thumb, 0.0f, targetRgb, alpha);
        }
        const D2D1_RECT_F st = ctx.canvas.SnapRectForStroke(thumb);
        ctx.canvas.StrokeRoundRect(st, 0.0f, pal.inkPrimary, 1.0f, alpha);

        wchar_t hexBuf[32]{};
        std::swprintf(hexBuf, 32, L"#%06X", targetRgb);
        const D2D1_RECT_F txtRect = D2D1::RectF(thumb.right + 8.0f, prevRect.top, prevRect.right - 6.0f, prevRect.bottom);
        ctx.canvas.TextEx(hexBuf, GpuCanvas::UiFont::MonoSmall, txtRect, pal.inkPrimary,
                          DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

        if (selected && ctx.frame.loupe.valid) {
            const wchar_t* tag = ctx.frame.loupe.matched ? L"MATCH" : L"LIVE";
            ctx.canvas.TextEx(tag, GpuCanvas::UiFont::MonoSmall, txtRect,
                              ctx.frame.loupe.matched ? pal.inkPrimary : pal.inkSecondary,
                              DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        }
        break;
    }
    case mask::graph::NodePreview::None:
    default:
        break;
    }
}

void RenderNodePorts(ViewCtx& ctx, const CanvasState& state, const D2D1_RECT_F& rect,
                     const mask::graph::GraphDocument& doc, const mask::graph::GraphNode& node,
                     const mask::graph::NodeDesc& desc, float alpha) noexcept {
    const MonoPalette& pal = ctx.pal;
    const float z = state.zoom;

    auto drawPort = [&](bool isOutput, uint8_t portIdx) {
        float wx = 0.0f, wy = 0.0f;
        PortPosWorld(node, isOutput, portIdx, wx, wy);
        const float sx = WorldToScreenX(state, rect, wx);
        const float sy = WorldToScreenY(state, rect, wy);

        const CanvasPortRef ref{node.id, portIdx, isOutput};
        const bool isHovered = (state.hoveredPort == ref);
        const bool isSnapTarget = state.wireDragging && (state.wireSnapTarget == ref);
        const bool isCompatible = state.wireDragging
                               && state.wireFrom.node != node.id
                               && state.wireFrom.isOutput != isOutput;
        const bool connected = IsPortConnected(doc, node.id, isOutput, portIdx);

        float targetR = isHovered ? metrics::kPortRadiusHover : metrics::kPortRadius;
        if (isCompatible || isSnapTarget) {
            targetR *= metrics::kPortDragScale;
        }
        const uint64_t animKey = MotionKey(isOutput ? "pout" : "pin", node.id, portIdx);
        const float radius = std::max(2.5f, ctx.motion.Animate(animKey, targetR, kSpringPort) * z);

        if (isSnapTarget) {
            ctx.canvas.StrokeCircle(sx, sy, radius + 4.0f, pal.borderActive, 1.25f, 0.9f);
        } else if (isCompatible) {
            ctx.canvas.StrokeCircle(sx, sy, radius + 2.5f, pal.borderHover, 1.0f, 0.55f);
        }

        if (!isOutput) {
            // Left edge: Input ONLY (solid filled circle).
            const uint32_t fill = (connected || isHovered || isSnapTarget)
                                ? pal.portInConnected : pal.portInIdle;
            ctx.canvas.FillCircle(sx, sy, radius, fill, alpha);
        } else {
            // Right edge: Output ONLY (hollow white ring).
            const uint32_t ring = (connected || isHovered || isSnapTarget)
                                ? pal.portOutRing : pal.portOutRingIdle;
            ctx.canvas.FillCircle(sx, sy, radius, pal.portOutCenter, alpha);
            ctx.canvas.StrokeCircle(sx, sy, radius, ring, std::max(1.25f, 1.5f * z), alpha);
        }
    };

    for (uint8_t i = 0; i < desc.inputCount; ++i) {
        drawPort(false, i);
    }
    for (uint8_t i = 0; i < desc.outputCount; ++i) {
        drawPort(true, i);
    }
}

void RenderNodeCard(ViewCtx& ctx, const CanvasState& state, const D2D1_RECT_F& rect,
                    const mask::graph::GraphDocument& doc, const mask::graph::GraphNode& node) noexcept {
    const MonoPalette& pal = ctx.pal;
    const mask::graph::NodeDesc& desc = mask::graph::Describe(node.kind);
    const D2D1_RECT_F wr = NodeWorldRect(node);
    const D2D1_RECT_F sr = WorldRectToScreen(state, rect, wr);

    // Viewport cull with generous margin for outer halo & port circles.
    const float margin = 24.0f * state.zoom + metrics::kPortSnapRadius;
    const D2D1_RECT_F cull = D2D1::RectF(sr.left - margin, sr.top - margin, sr.right + margin, sr.bottom + margin);
    if (!RectsOverlap(cull, rect)) {
        return;
    }

    const float z = state.zoom;
    const bool selected = ctx.frame.IsSelected(node.id);
    const bool hovered  = (state.hoveredNode == node.id);
    const bool lowLod   = (z < metrics::kZoomLodThreshold);
    const float alpha   = node.disabled ? 0.45f : 1.0f;
    const float radius  = std::max(2.0f, metrics::kRadiusNode * z);
    const float headerH = metrics::kNodeHeaderH * z;

    const bool timingHazard = mask::graph::NodeHasTimingHazard(node);
    const mask::graph::GraphDiagnostic* diag =
        (ctx.frame.compile != nullptr) ? ctx.frame.compile->FirstDiagnosticFor(node.id) : nullptr;
    const bool hasWarning = node.untrusted || timingHazard || (diag != nullptr);

    // Live header flash (160ms ease-out via MotionSystem::Flash).
    float flash = 0.0f;
    if (auto it = state.nodeTelemetry.find(node.id); it != state.nodeTelemetry.end()) {
        flash = ctx.motion.Flash(ctx.frame.timeSec, it->second.flashStartSec, kFlashDurationSec);
    }

    // Selected 3px outer double-line halo.
    if (selected) {
        const float haloOff = std::max(2.0f, metrics::kNodeSelectHalo * z);
        const D2D1_RECT_F halo = D2D1::RectF(sr.left - haloOff, sr.top - haloOff, sr.right + haloOff, sr.bottom + haloOff);
        ctx.canvas.StrokeRoundRect(ctx.canvas.SnapRectForStroke(halo), radius + haloOff, pal.borderActive, 1.0f, 0.92f);
    }

    // Card body fill.
    ctx.canvas.FillRoundRect(sr, radius, pal.nodeBody, alpha);

    // Header band (clipped inside top of card).
    const D2D1_RECT_F headerRect = D2D1::RectF(sr.left, sr.top, sr.right, sr.top + headerH);
    ctx.canvas.PushClip(headerRect);
    ctx.canvas.FillRoundRect(sr, radius, selected ? pal.accentFill : pal.surfaceElevated, alpha);
    if (flash > 0.001f) {
        const float flashAlpha = selected ? (flash * 0.28f) : (flash * 0.72f);
        ctx.canvas.FillRoundRect(sr, radius, pal.inkPrimary, flashAlpha);
    }
    ctx.canvas.PopClip();

    // Header divider line.
    const float divY = ctx.canvas.SnapCoord(sr.top + headerH);
    ctx.canvas.Line(sr.left, divY, sr.right, divY, selected ? pal.accentFill : pal.nodeDivider, 1.0f, alpha);

    // Hazard stripe strip along the bottom edge of header for untrusted or timing-hazard nodes.
    if (node.untrusted || timingHazard) {
        const float stripH = std::max(2.0f, 3.0f * z);
        const D2D1_RECT_F strip = D2D1::RectF(sr.left + 1.0f, sr.top + headerH - stripH, sr.right - 1.0f, sr.top + headerH);
        FillHazard(ctx.canvas, strip, pal.hazardA, pal.hazardB, std::max(3.0f, 5.0f * z), 0.0f);
    }

    const uint32_t hdrInk = selected ? pal.accentInk : pal.inkPrimary;
    const uint32_t hdrSub = selected ? pal.accentInk : pal.inkSecondary;

    // Header contents.
    const std::wstring idStr = mask::graph::NodeDisplayId(node.id);
    if (lowLod) {
        // Simplified LOD below 50% zoom: crisp ID + tiny category/warning marker.
        if (hasWarning) {
            const float ws = std::max(5.0f, 9.0f * z);
            ctx.canvas.FillRoundRect(D2D1::RectF(sr.right - ws - 4.0f, sr.top + (headerH - ws) * 0.5f,
                                                 sr.right - 4.0f, sr.top + (headerH + ws) * 0.5f),
                                     1.0f, pal.hazardA, alpha);
        }
        ctx.canvas.TextEx(idStr.c_str(), GpuCanvas::UiFont::MonoSmall,
                          D2D1::RectF(sr.left + 4.0f, sr.top, sr.right - 4.0f, sr.top + headerH),
                          hdrInk, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
    } else {
        const float padX = 7.0f * z;
        float cursorX = sr.left + padX;

        // Zero-padded ID (01..99).
        const float idW = 19.0f * z;
        ctx.canvas.TextEx(idStr.c_str(), GpuCanvas::UiFont::MonoSmall,
                          D2D1::RectF(cursorX, sr.top, cursorX + idW, sr.top + headerH),
                          hdrSub, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        cursorX += idW;

        // Category micro-glyph.
        const float iconSize = 11.0f * z;
        const float iconY = sr.top + (headerH - iconSize) * 0.5f;
        DrawIcon(ctx.canvas, CategoryIcon(desc.category),
                 D2D1::RectF(cursorX, iconY, cursorX + iconSize, iconY + iconSize), hdrInk, alpha);
        cursorX += iconSize + 5.0f * z;

        // Right-side warning / status slot.
        float rightEdge = sr.right - padX;
        if (hasWarning) {
            const float ws = 11.0f * z;
            const float wy = sr.top + (headerH - ws) * 0.5f;
            DrawIcon(ctx.canvas, Icon::Warning, D2D1::RectF(rightEdge - ws, wy, rightEdge, wy + ws), hdrInk, alpha);
            rightEdge -= ws + 4.0f * z;
        } else if (node.collapsed) {
            const float cs = 10.0f * z;
            const float cy = sr.top + (headerH - cs) * 0.5f;
            DrawIcon(ctx.canvas, Icon::ChevronRight, D2D1::RectF(rightEdge - cs, cy, rightEdge, cy + cs), hdrSub, alpha);
            rightEdge -= cs + 3.0f * z;
        }

        // Title: custom name (uppercased) if present, else catalog NodeTitle.
        const std::wstring title = !node.name.empty()
                                 ? UpperText(WidenName(node.name))
                                 : mask::graph::NodeTitle(node);
        ctx.canvas.TextEx(title.c_str(), GpuCanvas::UiFont::MonoBold,
                          D2D1::RectF(cursorX, sr.top, std::max(cursorX, rightEdge), sr.top + headerH),
                          hdrInk, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

        // Full body (ports labels, summary, micro-preview) when expanded.
        if (!node.collapsed) {
            const float w = wr.right - wr.left;
            const uint8_t maxPorts = std::max<uint8_t>(std::max(desc.inputCount, desc.outputCount), 1U);
            const float portsBandH = static_cast<float>(maxPorts) * metrics::kNodePortRowH;
            const float bodyBandH = std::max(portsBandH, metrics::kNodeTitleH + metrics::kNodeSummaryH);

            // Port labels with mathematically guaranteed kPortLabelColumnGap (24px) separation.
            const float leftColRight = sr.left + (w - metrics::kPortLabelColumnGap) * 0.5f * z;
            const float rightColLeft = sr.left + (w + metrics::kPortLabelColumnGap) * 0.5f * z;
            const float labelInset   = metrics::kPortLabelInset * z;

            for (uint8_t i = 0; i < desc.inputCount; ++i) {
                const float rowTop = sr.top + (metrics::kNodeHeaderH + static_cast<float>(i) * metrics::kNodePortRowH) * z;
                const float rowBot = rowTop + metrics::kNodePortRowH * z;
                const std::wstring lbl = ShortPortLabel(desc.inputs != nullptr ? desc.inputs[i] : nullptr);
                ctx.canvas.TextEx(lbl.c_str(), GpuCanvas::UiFont::MonoSmall,
                                  D2D1::RectF(sr.left + labelInset, rowTop, leftColRight, rowBot),
                                  pal.inkSecondary, DWRITE_TEXT_ALIGNMENT_LEADING,
                                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
            }
            for (uint8_t i = 0; i < desc.outputCount; ++i) {
                const float rowTop = sr.top + (metrics::kNodeHeaderH + static_cast<float>(i) * metrics::kNodePortRowH) * z;
                const float rowBot = rowTop + metrics::kNodePortRowH * z;
                const std::wstring lbl = ShortPortLabel(desc.outputs != nullptr ? desc.outputs[i] : nullptr);
                ctx.canvas.TextEx(lbl.c_str(), GpuCanvas::UiFont::MonoSmall,
                                  D2D1::RectF(rightColLeft, rowTop, sr.right - labelInset, rowBot),
                                  pal.inkSecondary, DWRITE_TEXT_ALIGNMENT_TRAILING,
                                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
            }

            // Concise summary readout.
            const std::wstring summary = node.untrusted ? std::wstring(L"APPROVAL REQUIRED")
                                       : (timingHazard ? std::wstring(L"EXTREME RATE")
                                                       : mask::graph::NodeSummary(node));
            if (!summary.empty()) {
                const uint32_t sumCol = (node.untrusted || timingHazard) ? pal.inkPrimary : pal.inkSecondary;
                if (maxPorts <= 1U) {
                    // Single-row node: dedicated summary strip strictly below the 24px port row.
                    const float sumTop = sr.top + (metrics::kNodeHeaderH + metrics::kNodeTitleH) * z;
                    const float sumBot = sumTop + metrics::kNodeSummaryH * z;
                    ctx.canvas.TextEx(summary.c_str(), GpuCanvas::UiFont::MonoSmall,
                                      D2D1::RectF(sr.left + labelInset, sumTop, sr.right - labelInset, sumBot),
                                      sumCol, DWRITE_TEXT_ALIGNMENT_LEADING,
                                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
                } else {
                    // Multi-row node: centered inside the guaranteed open gap between port label columns.
                    const float midLeft  = sr.left + 44.0f * z;
                    const float midRight = sr.right - 52.0f * z;
                    if (midRight > midLeft + 24.0f) {
                        const float sumTop = sr.top + metrics::kNodeHeaderH * z;
                        const float sumBot = sumTop + portsBandH * z;
                        ctx.canvas.TextEx(summary.c_str(), GpuCanvas::UiFont::MonoSmall,
                                          D2D1::RectF(midLeft, sumTop, midRight, sumBot),
                                          sumCol, DWRITE_TEXT_ALIGNMENT_CENTER,
                                          DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
                    }
                }
            }

            // Inline micro-visualization well.
            if (desc.preview != mask::graph::NodePreview::None) {
                const float prevTop = sr.top + (metrics::kNodeHeaderH + bodyBandH + 2.0f) * z;
                const float prevBot = prevTop + metrics::kNodePreviewH * z;
                const D2D1_RECT_F prevRect = D2D1::RectF(sr.left + 8.0f * z, prevTop, sr.right - 8.0f * z, prevBot);
                RenderNodePreview(ctx, node, desc, prevRect, selected, alpha);
            }
        }
    }

    // Card outer border.
    const D2D1_RECT_F snapped = ctx.canvas.SnapRectForStroke(sr);
    if (node.disabled) {
        ctx.canvas.StrokeDashedRect(snapped, radius, selected ? pal.borderActive : pal.nodeBorder, 1.0f, 0.45f);
    } else {
        const uint32_t borderCol = selected ? pal.borderActive : (hovered ? pal.borderHover : pal.nodeBorder);
        const float borderW = selected ? 1.5f : 1.0f;
        ctx.canvas.StrokeRoundRect(snapped, radius, borderCol, borderW, 1.0f);
    }

    // Ports (always rendered on card edges, even when collapsed or at low LOD).
    RenderNodePorts(ctx, state, rect, doc, node, desc, alpha);

    // Subtle inline diagnostic line below hovered node with a warning.
    if (!lowLod && hovered && diag != nullptr && !diag->message.empty()) {
        const float msgW = std::min(260.0f, ctx.canvas.MeasureTextEx(diag->message.c_str(), GpuCanvas::UiFont::MonoSmall) + 12.0f);
        const D2D1_RECT_F tip = D2D1::RectF(sr.left, sr.bottom + 5.0f, sr.left + msgW, sr.bottom + 23.0f);
        ctx.canvas.FillRoundRect(tip, metrics::kRadiusControl, pal.panelBg, 0.96f);
        ctx.canvas.StrokeRoundRect(ctx.canvas.SnapRectForStroke(tip), metrics::kRadiusControl, pal.borderHover, 1.0f, 1.0f);
        ctx.canvas.TextEx(diag->message.c_str(), GpuCanvas::UiFont::MonoSmall,
                          D2D1::RectF(tip.left + 6.0f, tip.top, tip.right - 6.0f, tip.bottom),
                          pal.inkPrimary, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, 1.0f);
    }
}

} // namespace

void RenderCanvasNodes(ViewCtx& ctx, const CanvasState& state, const D2D1_RECT_F& rect) noexcept {
    if (ctx.frame.doc == nullptr) {
        return;
    }
    const mask::graph::GraphDocument& doc = *ctx.frame.doc;
    for (const mask::graph::GraphNode& node : doc.Data().nodes) {
        RenderNodeCard(ctx, state, rect, doc, node);
    }
}

} // namespace mask::ui::canvas_detail
