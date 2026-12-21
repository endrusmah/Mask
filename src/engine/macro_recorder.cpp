#include "engine/macro_recorder.hpp"

#include <algorithm>
#include <cmath>
#include <thread>

namespace mask::recorder {

namespace {

[[nodiscard]] double QuantizeMs(double ms, double grid) noexcept {
    if (!std::isfinite(ms) || ms <= 0.0) {
        return 0.0;
    }
    if (!std::isfinite(grid) || grid <= 0.0) {
        return ms;
    }
    const double snapped = std::round(ms / grid) * grid;
    return (snapped < 1.0) ? 1.0 : snapped;
}

[[nodiscard]] double ScaleMs(double ms, double invFactor) noexcept {
    if (!std::isfinite(ms) || ms <= 0.0) {
        return 0.0;
    }
    return ms * invFactor;
}

struct CompileItem {
    enum class Kind : uint8_t {
        Button      = 0,
        Wheel       = 1,
        MoveSegment = 2
    };

    Kind                              kind{Kind::Button};
    uint16_t                          vk{0};
    bool                              isDown{false};
    int32_t                           wheel{0};
    double                            startMs{0.0};
    double                            endMs{0.0};
    float                             totalDx{0.0f};
    float                             totalDy{0.0f};
    std::vector<mask::rules::Point2f> curvePts{};
};

void CoalesceRelativeCurves(
    mask::rules::PointerDeltaData& dst,
    const mask::rules::PointerDeltaData& src
) {
    auto extractEnd = [](const mask::rules::PointerDeltaData& pd) noexcept -> mask::rules::Point2f {
        if (pd.curve.empty()) {
            return {0.0f, 0.0f};
        }
        return pd.curve.back();
    };

    const mask::rules::Point2f endA = extractEnd(dst);
    const mask::rules::Point2f endB = extractEnd(src);
    const mask::rules::Point2f totalEnd{ endA.x + endB.x, endA.y + endB.y };

    std::vector<mask::rules::Point2f> merged;
    merged.reserve(dst.curve.size() + src.curve.size() + 2U);
    if (dst.curve.empty()) {
        merged.push_back({0.0f, 0.0f});
    } else {
        for (const auto& p : dst.curve) {
            merged.push_back(p);
        }
    }

    if (src.curve.empty()) {
        merged.push_back(totalEnd);
    } else {
        for (size_t i = 0U; i < src.curve.size(); ++i) {
            const auto& p = src.curve[i];
            if (i == 0U && std::fabs(p.x) < 1e-4f && std::fabs(p.y) < 1e-4f) {
                continue;
            }
            merged.push_back({ endA.x + p.x, endA.y + p.y });
        }
    }

    if (merged.size() > 16U) {
        std::vector<mask::rules::Point2f> sampled;
        sampled.reserve(9U);
        sampled.push_back(merged.front());
        constexpr size_t kInterior = 7U;
        const size_t maxIdx = merged.size() - 1U;
        for (size_t k = 1U; k <= kInterior; ++k) {
            const size_t idx = (k * maxIdx) / (kInterior + 1U);
            sampled.push_back(merged[idx]);
        }
        sampled.push_back(totalEnd);
        merged = std::move(sampled);
    }

    if (merged.size() < 3U) {
        const mask::rules::Point2f first = merged.empty() ? mask::rules::Point2f{0.0f, 0.0f} : merged.front();
        merged = {
            first,
            { (first.x + totalEnd.x) * 0.5f, (first.y + totalEnd.y) * 0.5f },
            totalEnd
        };
    } else {
        merged.back() = totalEnd;
    }

    dst.curve = std::move(merged);
    dst.durationMs = std::max(0.0, dst.durationMs) + std::max(0.0, src.durationMs);
    dst.smoothing = (dst.smoothing + src.smoothing) * 0.5f;
    dst.variancePx[0] = (std::max)(dst.variancePx[0], src.variancePx[0]);
    dst.variancePx[1] = (std::max)(dst.variancePx[1], src.variancePx[1]);
}

[[nodiscard]] mask::rules::ActionNode MakeWaitNode(double waitMs) {
    mask::rules::ActionNode w{};
    w.kind = mask::rules::ActionNodeKind::Wait;
    w.wait.waitMs = std::max(0.0, waitMs);
    w.wait.waitUntilCondition = false;
    return w;
}

} // namespace

void MacroRecorder::StartRecording(bool capturePointerDeltas, bool captureKeyTimings) noexcept {
    AcquireSRWLockExclusive(&lock_);
    capturePointerDeltas_.store(capturePointerDeltas, std::memory_order_release);
    captureKeyTimings_.store(captureKeyTimings, std::memory_order_release);
    hasFirstTimestamp_ = false;
    prevTsc_ = 0ULL;
    accumMs_ = 0.0;
    ClearHeldKeysLocked();
    rawEvents_.clear();
    if (rawEvents_.capacity() < 256U) {
        rawEvents_.reserve(256U);
    }
    recording_.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&lock_);
}

void MacroRecorder::DiscardRecording() noexcept {
    AcquireSRWLockExclusive(&lock_);
    recording_.store(false, std::memory_order_release);
    hasFirstTimestamp_ = false;
    prevTsc_ = 0ULL;
    accumMs_ = 0.0;
    ClearHeldKeysLocked();
    rawEvents_.clear();
    ReleaseSRWLockExclusive(&lock_);
}

size_t MacroRecorder::CapturedEventCount() const noexcept {
    AcquireSRWLockShared(&lock_);
    const size_t n = rawEvents_.size();
    ReleaseSRWLockShared(&lock_);
    return n;
}

bool MacroRecorder::IsKeyHeldLocked(uint16_t vk) const noexcept {
    if (vk < 256U) {
        return heldLowVks_[vk] != 0U;
    }
    return std::find(heldExtendedVks_.begin(), heldExtendedVks_.end(), vk) != heldExtendedVks_.end();
}

void MacroRecorder::SetKeyHeldLocked(uint16_t vk, bool held) noexcept {
    if (vk < 256U) {
        heldLowVks_[vk] = held ? 1U : 0U;
        return;
    }
    const auto it = std::find(heldExtendedVks_.begin(), heldExtendedVks_.end(), vk);
    if (held) {
        if (it == heldExtendedVks_.end()) {
            heldExtendedVks_.push_back(vk);
        }
    } else if (it != heldExtendedVks_.end()) {
        *it = heldExtendedVks_.back();
        heldExtendedVks_.pop_back();
    }
}

void MacroRecorder::ClearHeldKeysLocked() noexcept {
    heldLowVks_.fill(0U);
    heldExtendedVks_.clear();
}

void MacroRecorder::OnInputTransition(
    uint16_t vk,
    bool isDown,
    int32_t dx,
    int32_t dy,
    int32_t wheel,
    uint64_t timestampTsc,
    double tscTicksPerMs
) noexcept {
    if (!recording_.load(std::memory_order_acquire)) {
        return;
    }

    const bool recMove = capturePointerDeltas_.load(std::memory_order_acquire);
    int32_t effectiveWheel = wheel;
    uint16_t effectiveVk = vk;
    if (effectiveVk == mask::core::kVkWheelUp) {
        if (isDown && effectiveWheel == 0) {
            effectiveWheel = WHEEL_DELTA;
        }
        effectiveVk = 0U;
    } else if (effectiveVk == mask::core::kVkWheelDown) {
        if (isDown && effectiveWheel == 0) {
            effectiveWheel = -WHEEL_DELTA;
        }
        effectiveVk = 0U;
    }

    const bool hasButton = (effectiveVk != 0U);
    const bool hasWheel  = (effectiveWheel != 0);
    const bool hasMove   = recMove && (dx != 0 || dy != 0);
    if (!hasButton && !hasWheel && !hasMove) {
        return;
    }

    const double validTicksPerMs = (std::isfinite(tscTicksPerMs) && tscTicksPerMs > 0.0)
        ? tscTicksPerMs
        : 1.0;

    AcquireSRWLockExclusive(&lock_);
    if (!recording_.load(std::memory_order_relaxed)) {
        ReleaseSRWLockExclusive(&lock_);
        return;
    }

    if (!hasFirstTimestamp_) {
        hasFirstTimestamp_ = true;
        prevTsc_ = timestampTsc;
        accumMs_ = 0.0;
    } else if (timestampTsc > prevTsc_) {
        accumMs_ += static_cast<double>(timestampTsc - prevTsc_) / validTicksPerMs;
        prevTsc_ = timestampTsc;
    }

    const double eventTimeMs = accumMs_;

    if (hasButton && rawEvents_.size() < kDefaultMaxRecordedEvents) {
        const bool wasHeld = IsKeyHeldLocked(effectiveVk);
        if (isDown) {
            if (!wasHeld) {
                SetKeyHeldLocked(effectiveVk, true);
                RawEvent ev{};
                ev.kind   = RawEventKind::Button;
                ev.vk     = effectiveVk;
                ev.isDown = true;
                ev.timeMs = eventTimeMs;
                rawEvents_.push_back(ev);
            }
        } else {
            if (wasHeld) {
                SetKeyHeldLocked(effectiveVk, false);
                RawEvent ev{};
                ev.kind   = RawEventKind::Button;
                ev.vk     = effectiveVk;
                ev.isDown = false;
                ev.timeMs = eventTimeMs;
                rawEvents_.push_back(ev);
            }
        }
    }

    if (hasMove && rawEvents_.size() < kDefaultMaxRecordedEvents) {
        RawEvent ev{};
        ev.kind   = RawEventKind::Move;
        ev.dx     = dx;
        ev.dy     = dy;
        ev.timeMs = eventTimeMs;
        rawEvents_.push_back(ev);
    }

    if (hasWheel && rawEvents_.size() < kDefaultMaxRecordedEvents) {
        RawEvent ev{};
        ev.kind   = RawEventKind::Wheel;
        ev.wheel  = effectiveWheel;
        ev.timeMs = eventTimeMs;
        rawEvents_.push_back(ev);
    }

    ReleaseSRWLockExclusive(&lock_);
}

std::vector<mask::rules::ActionNode> MacroRecorder::StopRecording() {
    std::vector<RawEvent> captured;
    bool keepTimings = true;

    AcquireSRWLockExclusive(&lock_);
    recording_.store(false, std::memory_order_release);
    keepTimings = captureKeyTimings_.load(std::memory_order_acquire);
    captured = std::move(rawEvents_);
    rawEvents_.clear();
    hasFirstTimestamp_ = false;
    prevTsc_ = 0ULL;
    accumMs_ = 0.0;
    ClearHeldKeysLocked();
    ReleaseSRWLockExclusive(&lock_);

    std::vector<mask::rules::ActionNode> actions;
    if (captured.empty()) {
        return actions;
    }

    // Pass 1: Group consecutive Move samples into clean PointerDelta segments.
    std::vector<CompileItem> items;
    items.reserve(captured.size());

    for (size_t i = 0U; i < captured.size();) {
        const RawEvent& ev = captured[i];
        if (ev.kind == RawEventKind::Button) {
            CompileItem item{};
            item.kind    = CompileItem::Kind::Button;
            item.vk      = ev.vk;
            item.isDown  = ev.isDown;
            item.startMs = ev.timeMs;
            item.endMs   = ev.timeMs;
            items.push_back(std::move(item));
            ++i;
            continue;
        }
        if (ev.kind == RawEventKind::Wheel) {
            CompileItem item{};
            item.kind    = CompileItem::Kind::Wheel;
            item.wheel   = ev.wheel;
            item.startMs = ev.timeMs;
            item.endMs   = ev.timeMs;
            items.push_back(std::move(item));
            ++i;
            continue;
        }

        // Merge consecutive Move samples belonging to a continuous pointer stroke.
        CompileItem seg{};
        seg.kind    = CompileItem::Kind::MoveSegment;
        seg.startMs = ev.timeMs;
        seg.endMs   = ev.timeMs;

        double sumDx = 0.0;
        double sumDy = 0.0;
        std::vector<std::pair<double, mask::rules::Point2f>> samples;
        samples.reserve(16U);

        double prevMoveMs = ev.timeMs;
        while (i < captured.size() && captured[i].kind == RawEventKind::Move) {
            const RawEvent& mv = captured[i];
            const double gap = mv.timeMs - prevMoveMs;
            const double span = mv.timeMs - seg.startMs;
            if (!samples.empty() && keepTimings &&
                (gap > kPointerCoalesceGapMs || span > kPointerSegmentMaxMs)) {
                break;
            }
            sumDx += static_cast<double>(mv.dx);
            sumDy += static_cast<double>(mv.dy);
            samples.push_back({ mv.timeMs, { static_cast<float>(sumDx), static_cast<float>(sumDy) } });
            seg.endMs  = mv.timeMs;
            prevMoveMs = mv.timeMs;
            ++i;
        }

        seg.totalDx = static_cast<float>(sumDx);
        seg.totalDy = static_cast<float>(sumDy);
        const mask::rules::Point2f endPt{ seg.totalDx, seg.totalDy };
        mask::rules::Point2f midPt{ seg.totalDx * 0.5f, seg.totalDy * 0.5f };
        if (samples.size() >= 3U) {
            midPt = samples[samples.size() / 2U].second;
        }
        seg.curvePts = { {0.0f, 0.0f}, midPt, endPt };
        items.push_back(std::move(seg));
    }

    // Pass 2: Emit ActionNodes with inter-event Wait gaps and short Tap consolidation.
    bool hasLastTime = false;
    double lastEndMs = 0.0;

    auto appendGapIfNeeded = [&](double nextStartMs) {
        if (keepTimings && hasLastTime) {
            const double gapMs = nextStartMs - lastEndMs;
            if (gapMs > 1e-6) {
                actions.push_back(MakeWaitNode(gapMs));
            }
        }
    };

    for (size_t i = 0U; i < items.size();) {
        const CompileItem& cur = items[i];

        if (cur.kind == CompileItem::Kind::Button) {
            if (cur.isDown && (i + 1U) < items.size() &&
                items[i + 1U].kind == CompileItem::Kind::Button &&
                !items[i + 1U].isDown &&
                items[i + 1U].vk == cur.vk) {
                const double holdMs = std::max(0.0, items[i + 1U].startMs - cur.startMs);
                if (!keepTimings || holdMs <= kDefaultTapHoldLimitMs) {
                    appendGapIfNeeded(cur.startMs);

                    mask::rules::ActionNode node{};
                    node.kind              = mask::rules::ActionNodeKind::KeyAction;
                    node.keyAction.mode    = mask::rules::KeyActionMode::Tap;
                    node.keyAction.vkCode  = cur.vk;
                    node.keyAction.codeStr = mask::rules::VkToCodeString(cur.vk);
                    node.keyAction.downMs  = keepTimings ? holdMs : kDefaultTapDurationMs;
                    node.keyAction.upMs    = 0.0;
                    actions.push_back(std::move(node));

                    lastEndMs   = items[i + 1U].endMs;
                    hasLastTime = true;
                    i += 2U;
                    continue;
                }
            }

            appendGapIfNeeded(cur.startMs);
            mask::rules::ActionNode node{};
            node.kind              = mask::rules::ActionNodeKind::KeyAction;
            node.keyAction.mode    = cur.isDown
                ? mask::rules::KeyActionMode::DownOnly
                : mask::rules::KeyActionMode::UpOnly;
            node.keyAction.vkCode  = cur.vk;
            node.keyAction.codeStr = mask::rules::VkToCodeString(cur.vk);
            node.keyAction.downMs  = 0.0;
            node.keyAction.upMs    = 0.0;
            actions.push_back(std::move(node));

            lastEndMs   = cur.endMs;
            hasLastTime = true;
            ++i;
            continue;
        }

        if (cur.kind == CompileItem::Kind::Wheel) {
            appendGapIfNeeded(cur.startMs);
            mask::rules::ActionNode node{};
            node.kind                     = mask::rules::ActionNodeKind::PointerDelta;
            node.pointerDelta.mode        = mask::rules::PointerDeltaMode::Scroll;
            node.pointerDelta.scrollWheel = cur.wheel;
            node.pointerDelta.scrollPan   = 0;
            node.pointerDelta.durationMs  = 0.0;
            actions.push_back(std::move(node));

            lastEndMs   = cur.endMs;
            hasLastTime = true;
            ++i;
            continue;
        }

        // MoveSegment
        appendGapIfNeeded(cur.startMs);
        mask::rules::ActionNode node{};
        node.kind                    = mask::rules::ActionNodeKind::PointerDelta;
        node.pointerDelta.mode       = mask::rules::PointerDeltaMode::RelativeBezier;
        node.pointerDelta.curve      = cur.curvePts;
        node.pointerDelta.durationMs = keepTimings ? std::max(0.0, cur.endMs - cur.startMs) : 10.0;
        node.pointerDelta.smoothing  = 0.25f;
        actions.push_back(std::move(node));

        lastEndMs   = cur.endMs;
        hasLastTime = true;
        ++i;
    }

    return actions;
}

void MacroRecorder::QuantizeTimings(std::vector<mask::rules::ActionNode>& actions, uint32_t gridMs) noexcept {
    if (gridMs == 0U) {
        return;
    }
    const double grid = static_cast<double>(gridMs);

    for (auto& node : actions) {
        switch (node.kind) {
            case mask::rules::ActionNodeKind::KeyAction:
                node.keyAction.downMs = QuantizeMs(node.keyAction.downMs, grid);
                node.keyAction.upMs   = QuantizeMs(node.keyAction.upMs, grid);
                break;

            case mask::rules::ActionNodeKind::RepeatOutput:
                if (node.repeatOutput.timingMode == mask::rules::RepeatTimingMode::CpsDuty) {
                    node.repeatOutput.SyncDownUpFromCpsDuty();
                }
                node.repeatOutput.downMs = QuantizeMs(node.repeatOutput.downMs, grid);
                node.repeatOutput.upMs   = QuantizeMs(node.repeatOutput.upMs, grid);
                node.repeatOutput.SyncCpsDutyFromDownUp();
                break;

            case mask::rules::ActionNodeKind::PointerDelta:
                node.pointerDelta.durationMs = QuantizeMs(node.pointerDelta.durationMs, grid);
                break;

            case mask::rules::ActionNodeKind::Wait:
                if (!node.wait.waitUntilCondition) {
                    node.wait.waitMs = QuantizeMs(node.wait.waitMs, grid);
                }
                break;

            case mask::rules::ActionNodeKind::GamepadOutput:
                node.gamepadOutput.durationMs = QuantizeMs(node.gamepadOutput.durationMs, grid);
                break;

            default:
                break;
        }
    }
}

void MacroRecorder::StripMicroPauses(std::vector<mask::rules::ActionNode>& actions, uint32_t minPauseMs) {
    const double threshold = static_cast<double>(minPauseMs);

    std::vector<mask::rules::ActionNode> out;
    out.reserve(actions.size());

    for (auto& node : actions) {
        if (node.kind == mask::rules::ActionNodeKind::Wait &&
            !node.wait.waitUntilCondition &&
            node.wait.waitMs < threshold) {
            continue;
        }

        if (!out.empty() &&
            out.back().kind == mask::rules::ActionNodeKind::PointerDelta &&
            node.kind == mask::rules::ActionNodeKind::PointerDelta &&
            out.back().pointerDelta.mode == node.pointerDelta.mode) {
            auto& prevPd = out.back().pointerDelta;
            const auto& curPd = node.pointerDelta;

            if (prevPd.mode == mask::rules::PointerDeltaMode::RelativeBezier) {
                CoalesceRelativeCurves(prevPd, curPd);
                continue;
            }
            if (prevPd.mode == mask::rules::PointerDeltaMode::Scroll) {
                prevPd.scrollWheel += curPd.scrollWheel;
                prevPd.scrollPan   += curPd.scrollPan;
                prevPd.durationMs   = std::max(0.0, prevPd.durationMs) + std::max(0.0, curPd.durationMs);
                continue;
            }
            if (prevPd.mode == mask::rules::PointerDeltaMode::AbsoluteMove) {
                prevPd.absX       = curPd.absX;
                prevPd.absY       = curPd.absY;
                prevPd.durationMs = std::max(0.0, prevPd.durationMs) + std::max(0.0, curPd.durationMs);
                continue;
            }
        }

        out.push_back(std::move(node));
    }

    actions = std::move(out);
}

void MacroRecorder::ScalePlaybackSpeed(std::vector<mask::rules::ActionNode>& actions, float speedFactor) noexcept {
    const float safeSpeed = std::isfinite(speedFactor)
        ? std::clamp(speedFactor, 0.25f, 4.0f)
        : 1.0f;
    const double invFactor = 1.0 / static_cast<double>(safeSpeed);

    for (auto& node : actions) {
        switch (node.kind) {
            case mask::rules::ActionNodeKind::KeyAction:
                node.keyAction.downMs = ScaleMs(node.keyAction.downMs, invFactor);
                node.keyAction.upMs   = ScaleMs(node.keyAction.upMs, invFactor);
                break;

            case mask::rules::ActionNodeKind::RepeatOutput:
                if (node.repeatOutput.timingMode == mask::rules::RepeatTimingMode::CpsDuty) {
                    if (std::isfinite(node.repeatOutput.cps) && node.repeatOutput.cps > 0.0) {
                        node.repeatOutput.cps *= static_cast<double>(safeSpeed);
                    }
                    node.repeatOutput.SyncDownUpFromCpsDuty();
                } else {
                    node.repeatOutput.downMs = ScaleMs(node.repeatOutput.downMs, invFactor);
                    node.repeatOutput.upMs   = ScaleMs(node.repeatOutput.upMs, invFactor);
                    node.repeatOutput.SyncCpsDutyFromDownUp();
                }
                break;

            case mask::rules::ActionNodeKind::PointerDelta:
                node.pointerDelta.durationMs = ScaleMs(node.pointerDelta.durationMs, invFactor);
                break;

            case mask::rules::ActionNodeKind::Wait:
                if (!node.wait.waitUntilCondition) {
                    node.wait.waitMs = ScaleMs(node.wait.waitMs, invFactor);
                }
                break;

            case mask::rules::ActionNodeKind::GamepadOutput:
                node.gamepadOutput.durationMs = ScaleMs(node.gamepadOutput.durationMs, invFactor);
                break;

            default:
                break;
        }
    }
}

bool MacroRecorder::RunRecorderSelfTest() noexcept {
    constexpr double kTicksPerMs = 3'000'000.0;
    const auto tscAt = [](double ms) noexcept -> uint64_t {
        return 10'000'000ULL + static_cast<uint64_t>(ms * kTicksPerMs);
    };
    const auto approxEq = [](double a, double b, double eps = 1e-4) noexcept -> bool {
        return std::fabs(a - b) <= eps;
    };

    // 1. Live recording: orphan Up ignored, auto-repeat Down deduplicated, short Tap consolidated,
    //    interleaved Shift Down/Up preserved, PointerDelta segments, micro-pause, and Wheel scroll.
    MacroRecorder rec;
    rec.StartRecording(true, true);
    if (!rec.IsRecording()) return false;

    rec.OnInputTransition('Z', false, 0, 0, 0, tscAt(0.0), kTicksPerMs);         // orphan Up -> ignored
    rec.OnInputTransition(VK_LSHIFT, true, 0, 0, 0, tscAt(0.0), kTicksPerMs);    // Shift Down @ 0ms
    rec.OnInputTransition(VK_LSHIFT, true, 0, 0, 0, tscAt(5.0), kTicksPerMs);    // repeat Down -> ignored
    rec.OnInputTransition('A', true, 0, 0, 0, tscAt(12.0), kTicksPerMs);         // 'A' Down @ 12ms
    rec.OnInputTransition('A', false, 0, 0, 0, tscAt(29.0), kTicksPerMs);        // 'A' Up @ 29ms (17ms Tap)
    rec.OnInputTransition(VK_LSHIFT, false, 0, 0, 0, tscAt(32.0), kTicksPerMs);  // Shift Up @ 32ms (gap 3ms)
    rec.OnInputTransition(0, false, 10, -4, 0, tscAt(60.0), kTicksPerMs);        // Move1 @ 60ms (gap 28ms)
    rec.OnInputTransition(0, false, 14, -6, 0, tscAt(68.0), kTicksPerMs);        // Move1 cont @ 68ms (dur 8ms)
    rec.OnInputTransition(0, false, 6, 2, 0, tscAt(71.0), kTicksPerMs);          // Micro-gap? <=16ms -> coalesced in same seg!
    rec.OnInputTransition(0, false, 12, 8, 0, tscAt(95.0), kTicksPerMs);         // Move2 @ 95ms (gap 24ms > 16ms)
    rec.OnInputTransition(0, false, 0, 0, 120, tscAt(100.0), kTicksPerMs);       // Wheel +120 @ 100ms (gap 5ms)
    rec.OnInputTransition(VK_LBUTTON, true, 0, 0, 0, tscAt(124.0), kTicksPerMs); // Mouse Down @ 124ms (gap 24ms)
    rec.OnInputTransition(VK_LBUTTON, false, 0, 0, 0, tscAt(140.0), kTicksPerMs);// Mouse Up @ 140ms (16ms Tap)

    auto actions = rec.StopRecording();
    if (rec.IsRecording()) return false;

    // Expected:
    // 0: KeyAction DownOnly VK_LSHIFT
    // 1: Wait 12ms
    // 2: KeyAction Tap 'A' (17ms, up=0)
    // 3: Wait 3ms
    // 4: KeyAction UpOnly VK_LSHIFT
    // 5: Wait 28ms
    // 6: PointerDelta RelativeBezier (30, -8), dur=11ms
    // 7: Wait 24ms
    // 8: PointerDelta RelativeBezier (12, 8), dur=0ms
    // 9: Wait 5ms
    // 10: PointerDelta Scroll (120)
    // 11: Wait 24ms
    // 12: KeyAction Tap VK_LBUTTON (16ms, up=0)
    if (actions.size() != 13U) return false;
    if (actions[0].kind != mask::rules::ActionNodeKind::KeyAction ||
        actions[0].keyAction.mode != mask::rules::KeyActionMode::DownOnly ||
        actions[0].keyAction.vkCode != VK_LSHIFT) return false;
    if (actions[1].kind != mask::rules::ActionNodeKind::Wait || !approxEq(actions[1].wait.waitMs, 12.0)) return false;
    if (actions[2].kind != mask::rules::ActionNodeKind::KeyAction ||
        actions[2].keyAction.mode != mask::rules::KeyActionMode::Tap ||
        actions[2].keyAction.vkCode != 'A' ||
        !approxEq(actions[2].keyAction.downMs, 17.0) ||
        !approxEq(actions[2].keyAction.upMs, 0.0)) return false;
    if (actions[3].kind != mask::rules::ActionNodeKind::Wait || !approxEq(actions[3].wait.waitMs, 3.0)) return false;
    if (actions[4].kind != mask::rules::ActionNodeKind::KeyAction ||
        actions[4].keyAction.mode != mask::rules::KeyActionMode::UpOnly ||
        actions[4].keyAction.vkCode != VK_LSHIFT) return false;
    if (actions[5].kind != mask::rules::ActionNodeKind::Wait || !approxEq(actions[5].wait.waitMs, 28.0)) return false;
    if (actions[6].kind != mask::rules::ActionNodeKind::PointerDelta ||
        actions[6].pointerDelta.mode != mask::rules::PointerDeltaMode::RelativeBezier ||
        actions[6].pointerDelta.curve.size() < 3U ||
        !approxEq(actions[6].pointerDelta.curve.back().x, 30.0) ||
        !approxEq(actions[6].pointerDelta.curve.back().y, -8.0) ||
        !approxEq(actions[6].pointerDelta.durationMs, 11.0)) return false;
    if (actions[7].kind != mask::rules::ActionNodeKind::Wait || !approxEq(actions[7].wait.waitMs, 24.0)) return false;
    if (actions[8].kind != mask::rules::ActionNodeKind::PointerDelta ||
        !approxEq(actions[8].pointerDelta.curve.back().x, 12.0) ||
        !approxEq(actions[8].pointerDelta.curve.back().y, 8.0) ||
        !approxEq(actions[8].pointerDelta.durationMs, 0.0)) return false;
    if (actions[9].kind != mask::rules::ActionNodeKind::Wait || !approxEq(actions[9].wait.waitMs, 5.0)) return false;
    if (actions[10].kind != mask::rules::ActionNodeKind::PointerDelta ||
        actions[10].pointerDelta.mode != mask::rules::PointerDeltaMode::Scroll ||
        actions[10].pointerDelta.scrollWheel != 120) return false;
    if (actions[12].kind != mask::rules::ActionNodeKind::KeyAction ||
        actions[12].keyAction.mode != mask::rules::KeyActionMode::Tap ||
        actions[12].keyAction.vkCode != VK_LBUTTON) return false;

    // 2. QuantizeTimings(10ms grid): 12->10, 17->20, 3->1 (min >= 1 unless originally 0),
    //    28->30, 11->10, 24->20, 0->0, 5->10, 24->20, 16->20, upMs(0)->0
    auto quantized = actions;
    QuantizeTimings(quantized, 10U);
    if (!approxEq(quantized[1].wait.waitMs, 10.0)) return false;
    if (!approxEq(quantized[2].keyAction.downMs, 20.0)) return false;
    if (!approxEq(quantized[2].keyAction.upMs, 0.0)) return false;
    if (!approxEq(quantized[3].wait.waitMs, 1.0)) return false;
    if (!approxEq(quantized[5].wait.waitMs, 30.0)) return false;
    if (!approxEq(quantized[6].pointerDelta.durationMs, 10.0)) return false;
    if (!approxEq(quantized[8].pointerDelta.durationMs, 0.0)) return false;
    if (!approxEq(quantized[9].wait.waitMs, 10.0)) return false;

    // 3. StripMicroPauses(25ms): removes Wait < 25ms (12, 3, 24, 5, 24) and keeps Wait 28ms;
    //    removing Wait(24ms) between Move1 (30,-8, 11ms) and Move2 (12,8, 0ms) coalesces them to (42,0, 11ms)!
    auto stripped = actions;
    StripMicroPauses(stripped, 25U);
    if (stripped.size() != 7U) return false;
    if (stripped[3].kind != mask::rules::ActionNodeKind::Wait || !approxEq(stripped[3].wait.waitMs, 28.0)) return false;
    if (stripped[4].kind != mask::rules::ActionNodeKind::PointerDelta ||
        stripped[4].pointerDelta.mode != mask::rules::PointerDeltaMode::RelativeBezier ||
        !approxEq(stripped[4].pointerDelta.curve.back().x, 42.0) ||
        !approxEq(stripped[4].pointerDelta.curve.back().y, 0.0) ||
        !approxEq(stripped[4].pointerDelta.durationMs, 11.0)) return false;
    if (stripped[5].kind != mask::rules::ActionNodeKind::PointerDelta ||
        stripped[5].pointerDelta.mode != mask::rules::PointerDeltaMode::Scroll) return false;

    // 4. ScalePlaybackSpeed: 2.0x halves durations, 0.5x doubles them back.
    auto scaled = quantized;
    ScalePlaybackSpeed(scaled, 2.0f);
    if (!approxEq(scaled[1].wait.waitMs, 5.0)) return false;
    if (!approxEq(scaled[2].keyAction.downMs, 10.0)) return false;
    if (!approxEq(scaled[2].keyAction.upMs, 0.0)) return false;
    if (!approxEq(scaled[5].wait.waitMs, 15.0)) return false;
    if (!approxEq(scaled[6].pointerDelta.durationMs, 5.0)) return false;

    ScalePlaybackSpeed(scaled, 0.5f);
    if (!approxEq(scaled[1].wait.waitMs, 10.0)) return false;
    if (!approxEq(scaled[2].keyAction.downMs, 20.0)) return false;
    if (!approxEq(scaled[5].wait.waitMs, 30.0)) return false;
    if (!approxEq(scaled[6].pointerDelta.durationMs, 10.0)) return false;

    // 5. capturePointerDeltas = false & captureKeyTimings = false + multi-thread stress
    rec.StartRecording(false, false);
    std::thread producer([&]() {
        rec.OnInputTransition('W', true, 50, 50, 0, tscAt(1000.0), kTicksPerMs);
        rec.OnInputTransition('W', false, 50, 50, 0, tscAt(1200.0), kTicksPerMs);
    });
    producer.join();
    auto cleanNoTiming = rec.StopRecording();
    if (cleanNoTiming.size() != 1U ||
        cleanNoTiming[0].kind != mask::rules::ActionNodeKind::KeyAction ||
        cleanNoTiming[0].keyAction.mode != mask::rules::KeyActionMode::Tap ||
        !approxEq(cleanNoTiming[0].keyAction.downMs, kDefaultTapDurationMs)) {
        return false;
    }

    return true;
}

} // namespace mask::recorder
