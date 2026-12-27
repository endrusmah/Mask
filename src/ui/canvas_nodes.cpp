// Node card rendering for the Mask v3 monochrome node-graph canvas:
// symbol tile + full name, selection border, live flash, hazard stripes, compile warnings,
// port rows, one-line readout, inline micro-visualizations (PulseWave, TimingBar,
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

/// Port names are stored lowercase ("true", "body"); cards show them in sentence case.
std::wstring PortLabel(const char* raw) {
    std::wstring s = raw != nullptr ? WidenName(raw) : std::wstring();
    if (!s.empty()) {
        s[0] = static_cast<wchar_t>(std::towupper(s[0]));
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
        const bool live = selected && ctx.frame.loupe.valid;
        uint32_t shownRgb = targetRgb;
        if (live) { // The swatch shows the screen now, so the text names that color too
            shownRgb = ctx.frame.loupe.centerRgb & 0xFFFFFFU;
        }
        std::swprintf(hexBuf, 32, L"#%06X", shownRgb);
        const D2D1_RECT_F txtRect = D2D1::RectF(thumb.right + 8.0f, prevRect.top, prevRect.right - 6.0f, prevRect.bottom);
        ctx.canvas.TextEx(hexBuf, GpuCanvas::UiFont::MonoSmall, txtRect, pal.inkPrimary,
                          DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

        if (selected && ctx.frame.loupe.valid) {
            const wchar_t* tag = ctx.frame.loupe.matched ? L"Match" : L"On screen";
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

    ctx.canvas.FillRoundRect(sr, radius, pal.nodeBody, 1.0f);
    if (flash > 0.001f) {
        ctx.canvas.PushClip(D2D1::RectF(sr.left, sr.top, sr.right, sr.top + headerH));
        ctx.canvas.FillRoundRect(sr, radius, pal.inkPrimary, flash * 0.45f);
        ctx.canvas.PopClip();
    }

    const std::wstring generic = mask::graph::NodeTitle(node);
    const std::wstring title = node.name.empty() ? generic : WidenName(node.name);
    const bool isTrigger = (desc.flags & mask::graph::kNodeIsTrigger) != 0U;

    if (lowLod) {
        // Zoomed far out: only the name, never smaller than about 10 px.
        ctx.canvas.SetTextScale(std::max(z, 0.8f));
        ctx.canvas.TextEx(title.c_str(), GpuCanvas::UiFont::BodyStrong,
                          D2D1::RectF(sr.left + 8.0f, sr.top, sr.right - 6.0f, sr.bottom),
                          pal.inkPrimary, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
        ctx.canvas.SetTextScale(1.0f);
    } else {
        ctx.canvas.SetTextScale(z);
        const auto at = [&](float l, float t, float r, float b) {
            return D2D1::RectF(sr.left + l * z, sr.top + t * z, sr.left + r * z, sr.top + b * z);
        };
        const float w = wr.right - wr.left;

        // Symbol tile: flows start at the solid tiles.
        const D2D1_RECT_F tile = at(8.0f, 7.0f, 30.0f, 29.0f);
        ctx.canvas.FillRoundRect(tile, 5.0f * z, isTrigger ? pal.accentFill : pal.selectFill, alpha);
        if (!isTrigger) {
            ctx.canvas.StrokeRoundRect(ctx.canvas.SnapRectForStroke(tile), 5.0f * z, pal.nodeBorder, 1.0f, alpha);
        }
        DrawNodeGlyph(ctx.canvas, node.kind, at(12.0f, 11.0f, 26.0f, 25.0f), isTrigger ? pal.accentInk : pal.selectInk, alpha);

        float right = w - 10.0f;
        if (hasWarning) {
            DrawIcon(ctx.canvas, Icon::Warning, at(right - 14.0f, 11.0f, right, 25.0f), pal.inkPrimary, alpha);
            right -= 20.0f;
        }
        if (node.collapsed) {
            DrawIcon(ctx.canvas, Icon::ChevronDown, at(right - 10.0f, 13.0f, right, 23.0f), pal.inkSecondary, alpha);
            right -= 16.0f;
        }
        ctx.canvas.TextEx(title.c_str(), GpuCanvas::UiFont::BodyStrong, at(38.0f, 0.0f, right, metrics::kNodeHeaderH),
                          pal.inkPrimary, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

        const float divY = ctx.canvas.SnapCoord(sr.top + headerH);
        ctx.canvas.Line(sr.left, divY, sr.right, divY, pal.nodeDivider, 1.0f, alpha);
        if (node.untrusted || timingHazard) {
            FillHazard(ctx.canvas, at(1.0f, metrics::kNodeHeaderH - 3.0f, w - 1.0f, metrics::kNodeHeaderH),
                       pal.hazardA, pal.hazardB, std::max(3.0f, 5.0f * z), 0.0f);
        }

        if (!node.collapsed) {
            const uint8_t maxPorts = std::max<uint8_t>(std::max(desc.inputCount, desc.outputCount), 1U);
            const auto rowTop = [](uint8_t i) { return metrics::kNodeHeaderH + static_cast<float>(i) * metrics::kNodePortRowH; };

            // Only ports that need telling apart are labelled: a single "in" / "next" is obvious.
            float outLabelW = 0.0f;
            if (desc.outputCount > 1U && desc.outputs != nullptr) {
                for (uint8_t i = 0; i < desc.outputCount; ++i) {
                    const std::wstring lbl = PortLabel(desc.outputs[i]);
                    outLabelW = std::max(outLabelW, ctx.canvas.MeasureTextEx(lbl.c_str(), GpuCanvas::UiFont::Small) + 6.0f);
                    ctx.canvas.TextEx(lbl.c_str(), GpuCanvas::UiFont::Small,
                                      at(w * 0.5f, rowTop(i), w - metrics::kPortLabelInset, rowTop(i) + metrics::kNodePortRowH),
                                      pal.inkSecondary, DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
                }
            }
            for (uint8_t i = 1; i < desc.inputCount && desc.inputs != nullptr; ++i) {
                ctx.canvas.TextEx(PortLabel(desc.inputs[i]).c_str(), GpuCanvas::UiFont::Small,
                                  at(metrics::kPortLabelInset, rowTop(i), w * 0.5f, rowTop(i) + metrics::kNodePortRowH),
                                  pal.inkSecondary, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);
            }

            // One readout of the most important setting; a renamed node also says what it is.
            std::wstring summary = node.untrusted ? std::wstring(L"Needs your approval")
                                 : (timingHazard ? std::wstring(L"Extremely fast") : mask::graph::NodeSummary(node));
            if (!node.name.empty() && !node.untrusted && !timingHazard) {
                summary = summary.empty() ? generic : generic + L" \u00B7 " + summary;
            }
            ctx.canvas.TextEx(summary.c_str(), GpuCanvas::UiFont::Small,
                              at(metrics::kPortLabelInset, rowTop(0), w - metrics::kPortLabelInset - outLabelW,
                                 rowTop(0) + metrics::kNodePortRowH),
                              (node.untrusted || timingHazard) ? pal.inkPrimary : pal.inkSecondary,
                              DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, alpha);

            if (desc.preview != mask::graph::NodePreview::None) {
                const float top = rowTop(maxPorts) + 2.0f;
                RenderNodePreview(ctx, node, desc, at(10.0f, top, w - 10.0f, top + metrics::kNodePreviewH), selected, alpha);
            }
        }
        ctx.canvas.SetTextScale(1.0f);
    }

    // Card border: resting, hovered, selected.
    const D2D1_RECT_F snapped = ctx.canvas.SnapRectForStroke(sr);
    if (node.disabled) {
        ctx.canvas.StrokeDashedRect(snapped, radius, selected ? pal.borderActive : pal.borderHover, 1.0f, 1.0f);
    } else {
        ctx.canvas.StrokeRoundRect(snapped, radius, selected ? pal.borderActive : (hovered ? pal.borderHover : pal.nodeBorder),
                                   selected ? 2.0f : 1.0f, 1.0f);
    }

    // Ports (always rendered on card edges, even when collapsed or at low LOD).
    RenderNodePorts(ctx, state, rect, doc, node, desc, alpha);

    // Subtle inline diagnostic line below hovered node with a warning.
    if (!lowLod && hovered && diag != nullptr && !diag->message.empty()) {
        const float msgW = std::min(420.0f, ctx.canvas.MeasureTextEx(diag->message.c_str(), GpuCanvas::UiFont::Small) + 16.0f);
        const D2D1_RECT_F tip = D2D1::RectF(sr.left, sr.bottom + 6.0f, sr.left + msgW, sr.bottom + 30.0f);
        ctx.canvas.FillRoundRect(tip, metrics::kRadiusControl, pal.panelBg, 0.96f);
        ctx.canvas.StrokeRoundRect(ctx.canvas.SnapRectForStroke(tip), metrics::kRadiusControl, pal.borderHover, 1.0f, 1.0f);
        ctx.canvas.TextEx(diag->message.c_str(), GpuCanvas::UiFont::Small,
                          D2D1::RectF(tip.left + 8.0f, tip.top, tip.right - 6.0f, tip.bottom),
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
