#pragma once

// Private helpers shared by the ParallelRuleScheduler translation units
// (parallel_rule_scheduler*.cpp). Not part of the public engine API.

#include "engine/parallel_rule_scheduler.hpp"
#include "engine/parallel_output_hub.hpp"
#include "input/input_pipeline.hpp"

#include <avrt.h>
#include <intrin.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

namespace mask::runtime {
namespace prs_detail {

[[nodiscard]] inline uint32_t PopCount32(uint32_t x) noexcept {
    x = x - ((x >> 1U) & 0x55555555U);
    x = (x & 0x33333333U) + ((x >> 2U) & 0x33333333U);
    x = (x + (x >> 4U)) & 0x0F0F0F0FU;
    return (x * 0x01010101U) >> 24U;
}

[[nodiscard]] inline uint32_t PopCount64(uint64_t x) noexcept {
    x -= (x >> 1ULL) & 0x5555555555555555ULL;
    x = (x & 0x3333333333333333ULL) + ((x >> 2ULL) & 0x3333333333333333ULL);
    x = (x + (x >> 4ULL)) & 0x0F0F0F0F0F0F0F0FULL;
    return static_cast<uint32_t>((x * 0x0101010101010101ULL) >> 56ULL);
}

[[nodiscard]] inline uint64_t NextSetBitIndex64(uint64_t mask) noexcept {
    unsigned long index = 0;
    return _BitScanForward64(&index, mask) ? static_cast<uint64_t>(index) : 64ULL;
}

[[nodiscard]] inline bool EvalCompareDouble(double lhs, mask::rules::CompareOp op, double rhs) noexcept {
    switch (op) {
        case mask::rules::CompareOp::Eq: return lhs == rhs;
        case mask::rules::CompareOp::Ne: return lhs != rhs;
        case mask::rules::CompareOp::Gt: return lhs > rhs;
        case mask::rules::CompareOp::Ge: return lhs >= rhs;
        case mask::rules::CompareOp::Lt: return lhs < rhs;
        case mask::rules::CompareOp::Le: return lhs <= rhs;
        default: return false;
    }
}

[[nodiscard]] inline bool EvalCompareInt64(int64_t lhs, mask::rules::CompareOp op, int64_t rhs) noexcept {
    switch (op) {
        case mask::rules::CompareOp::Eq: return lhs == rhs;
        case mask::rules::CompareOp::Ne: return lhs != rhs;
        case mask::rules::CompareOp::Gt: return lhs > rhs;
        case mask::rules::CompareOp::Ge: return lhs >= rhs;
        case mask::rules::CompareOp::Lt: return lhs < rhs;
        case mask::rules::CompareOp::Le: return lhs <= rhs;
        default: return false;
    }
}

struct Point2d {
    double x{0.0};
    double y{0.0};
};

[[nodiscard]] inline Point2d EvalDeCasteljau(
    const mask::rules::Point2f* pts,
    uint32_t count,
    double t
) noexcept {
    if (pts == nullptr || count == 0U) {
        return Point2d{};
    }
    if (count == 1U) {
        return Point2d{static_cast<double>(pts[0].x), static_cast<double>(pts[0].y)};
    }
    constexpr size_t kMaxStackPts = 32U;
    const size_t n = (std::min<size_t>)(count, kMaxStackPts);
    Point2d buf[kMaxStackPts]{};
    for (size_t i = 0U; i < n; ++i) {
        buf[i].x = static_cast<double>(pts[i].x);
        buf[i].y = static_cast<double>(pts[i].y);
    }
    const double u = 1.0 - t;
    for (size_t r = 1U; r < n; ++r) {
        for (size_t i = 0U; i < n - r; ++i) {
            buf[i].x = u * buf[i].x + t * buf[i + 1U].x;
            buf[i].y = u * buf[i].y + t * buf[i + 1U].y;
        }
    }
    return buf[0];
}

[[nodiscard]] inline int16_t FloatAxisToInt16(float val) noexcept {
    const float clamped = std::clamp(val, -1.0f, 1.0f);
    if (clamped >= 0.0f) {
        return static_cast<int16_t>(std::llround(static_cast<double>(clamped) * 32767.0));
    }
    return static_cast<int16_t>(std::llround(static_cast<double>(clamped) * 32768.0));
}

[[nodiscard]] inline uint8_t FloatTriggerToUint8(float val) noexcept {
    const float clamped = std::clamp(val, 0.0f, 1.0f);
    return static_cast<uint8_t>(std::llround(static_cast<double>(clamped) * 255.0));
}

[[nodiscard]] inline bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0U; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb + ('a' - 'A'));
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline uint64_t NextLegacyDeadline(uint64_t previousTargetTsc, uint64_t nowTsc, uint64_t durationTsc) noexcept {
    constexpr uint64_t kMaxDead = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
    if (previousTargetTsc < kMaxDead && previousTargetTsc <= nowTsc) {
        const uint64_t ideal = previousTargetTsc + durationTsc;
        if (ideal > nowTsc) {
            return ideal;
        }
    }
    return nowTsc + durationTsc;
}

[[nodiscard]] inline bool IsImmediateScreenTap(const CompiledRuleSnapshot& snap, const CompiledRule& r) noexcept {
    return r.isAtomicSingleTap && !r.atomicTapDownNs && !r.cooldownNs &&
           r.concurrency != mask::rules::ConcurrencyPolicy::Ignore &&
           r.conditionCount == 1 && r.firstConditionIdx < snap.conditions.size() &&
           snap.conditions[r.firstConditionIdx].kind == mask::rules::ConditionKind::ScreenRoi &&
           !mask::input::InputDispatcher::IsWheelVirtualKey(r.atomicTapVk);
}

} // namespace prs_detail

using namespace prs_detail;

} // namespace mask::runtime
