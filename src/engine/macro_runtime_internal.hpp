#pragma once

// Private helpers shared by the MacroRuntime translation units (macro_runtime*.cpp).
// Baseline x64 SSE2 only: no AVX2 / BMI instructions here (see macro_runtime_avx2.cpp).

#include "engine/macro_runtime.hpp"

#include <emmintrin.h> // Baseline x64 SSE2 only (zero AVX2 / BMI1 / POPCNT instructions)
#include <intrin.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

namespace mask::runtime {
namespace mrt_detail {

[[nodiscard]] inline uint32_t PopCount64(uint64_t x) noexcept {
    x -= (x >> 1) & 0x5555555555555555ULL;
    x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
    x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
    return static_cast<uint32_t>((x * 0x0101010101010101ULL) >> 56);
}

[[nodiscard]] inline bool DetectAvx2Support() noexcept {
    int cpuInfo[4]{0, 0, 0, 0};
    __cpuid(cpuInfo, 0);
    const int maxLeaf = cpuInfo[0];

    bool osUsesXSaveXRestor = false;
    if (maxLeaf >= 1) {
        __cpuid(cpuInfo, 1);
        osUsesXSaveXRestor = (cpuInfo[2] & (1 << 27)) != 0; // OSXSAVE
        const bool avxSupported = (cpuInfo[2] & (1 << 28)) != 0;
        if (osUsesXSaveXRestor && avxSupported) {
            const unsigned long long xcrFeatureMask = _xgetbv(_XCR_XFEATURE_ENABLED_MASK);
            osUsesXSaveXRestor = ((xcrFeatureMask & 0x6ULL) == 0x6ULL);
        }
    }

    if (maxLeaf >= 7 && osUsesXSaveXRestor) {
        __cpuidex(cpuInfo, 7, 0);
        return (cpuInfo[1] & (1 << 5)) != 0; // EBX bit 5: AVX2
    }
    return false;
}

[[nodiscard]] inline bool DetectAvx2Bmi2Support() noexcept {
    int cpuInfo[4]{0, 0, 0, 0};
    __cpuid(cpuInfo, 0);
    const int maxLeaf = cpuInfo[0];

    bool osUsesXSaveXRestor = false;
    if (maxLeaf >= 1) {
        __cpuid(cpuInfo, 1);
        osUsesXSaveXRestor = (cpuInfo[2] & (1 << 27)) != 0;
        const bool avxSupported = (cpuInfo[2] & (1 << 28)) != 0;
        if (osUsesXSaveXRestor && avxSupported) {
            const unsigned long long xcrFeatureMask = _xgetbv(_XCR_XFEATURE_ENABLED_MASK);
            osUsesXSaveXRestor = ((xcrFeatureMask & 0x6ULL) == 0x6ULL);
        }
    }

    if (maxLeaf >= 7 && osUsesXSaveXRestor) {
        __cpuidex(cpuInfo, 7, 0);
        const bool hasAvx2 = (cpuInfo[1] & (1 << 5)) != 0; // EBX bit 5: AVX2
        const bool hasBmi2 = (cpuInfo[1] & (1 << 8)) != 0; // EBX bit 8: BMI2
        const bool hasBmi1 = (cpuInfo[1] & (1 << 3)) != 0; // EBX bit 3: BMI1
        return (hasAvx2 && hasBmi2 && hasBmi1);
    }
    return false;
}

/**
 * @brief SSE2 baseline evaluator across active 2-slot pairs for CPUs without AVX2.
 */
[[nodiscard]] inline uint64_t EvaluateExpiredMaskSse2Impl(
    const uint64_t* deadlines,
    uint64_t activeMask,
    uint64_t currentTsc
) noexcept {
    if (activeMask == 0ULL || deadlines == nullptr) {
        return 0ULL;
    }

    const __m128i vSignFlip   = _mm_set1_epi64x(static_cast<long long>(0x8000000080000000ULL));
    const __m128i vNowFlipped = _mm_xor_si128(
        _mm_set1_epi64x(static_cast<long long>(currentTsc)),
        vSignFlip);

    auto evalPair = [&](size_t pair) noexcept -> uint64_t {
        const __m128i vDead        = _mm_loadu_si128(reinterpret_cast<const __m128i*>(deadlines + (pair * 2)));
        const __m128i vDeadFlipped = _mm_xor_si128(vDead, vSignFlip);

        const __m128i cmp32        = _mm_cmpgt_epi32(vDeadFlipped, vNowFlipped);
        const __m128i eq32         = _mm_cmpeq_epi32(vDeadFlipped, vNowFlipped);
        const __m128i cmpLow       = _mm_shuffle_epi32(cmp32, _MM_SHUFFLE(2, 2, 0, 0));
        const __m128i cmpHi        = _mm_shuffle_epi32(cmp32, _MM_SHUFFLE(3, 3, 1, 1));
        const __m128i eqHi         = _mm_shuffle_epi32(eq32, _MM_SHUFFLE(3, 3, 1, 1));
        const __m128i deadGtNow64  = _mm_or_si128(cmpHi, _mm_and_si128(eqHi, cmpLow));

        const uint32_t gtMask2 = static_cast<uint32_t>(_mm_movemask_pd(_mm_castsi128_pd(deadGtNow64))) & 0x3U;
        const uint32_t geMask2 = (~gtMask2) & 0x3U;
        return static_cast<uint64_t>(geMask2) << (pair * 2);
    };

    if ((activeMask >> 2) == 0ULL) {
        return evalPair(0) & activeMask;
    }

    uint64_t expiredMask = 0ULL;
    for (size_t pair = 0; pair < 32; ++pair) {
        if (((activeMask >> (pair * 2)) & 0x3ULL) == 0ULL) {
            continue;
        }
        expiredMask |= evalPair(pair);
    }

    return expiredMask & activeMask;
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

} // namespace mrt_detail

using namespace mrt_detail;

} // namespace mask::runtime
