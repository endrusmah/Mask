// AVX2 versions of the screen checks that run on every new frame without a preview.
// Used only when the CPU has AVX2 (checked once at run time); otherwise, and for areas that hang over the
// edge of the captured patch, the checks in pixel_trigger_vision.cpp run as before. Every kernel does the same
// arithmetic in the same order as those, so both give the same answer for every pixel (see the self-test here).

#include "pixel_trigger_internal.hpp"

#include <immintrin.h>

namespace mask::triggers::pixel_internal {

namespace {

using mask::rules::ColorSpaceMode;
using mask::rules::RoiMatchMode;

[[nodiscard]] bool DetectAvx2() noexcept {
    int r[4]{};
    __cpuid(r, 0);
    if (r[0] < 7) return false;
    __cpuid(r, 1);
    constexpr int kNeeded = (1 << 27) | (1 << 28); // the system saves the wide registers, and AVX exists
    if ((r[2] & kNeeded) != kNeeded || (_xgetbv(_XCR_XFEATURE_ENABLED_MASK) & 6ULL) != 6ULL) return false;
    __cpuidex(r, 7, 0);
    return (r[1] & (1 << 5)) != 0;
}

const bool g_hasAvx2 = DetectAvx2();

// Picks the first `count` of eight pixels, for the end of a row.
[[nodiscard]] __m256i LaneMask(int count) noexcept {
    alignas(32) static constexpr int32_t kLanes[16] = {-1, -1, -1, -1, -1, -1, -1, -1, 0, 0, 0, 0, 0, 0, 0, 0};
    return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(kLanes + 8 - count));
}

[[nodiscard]] __m256 Abs(__m256 v) noexcept { return _mm256_andnot_ps(_mm256_set1_ps(-0.0f), v); }

struct Limits { // one colour and how far a pixel may be from it
    __m256 c0, c1, c2, t0, t1, t2;
};

// All-ones for each pixel within the limits, as PixelTriggerEngine::RgbToHsv and the scalar check compute it.
[[nodiscard]] __m256i WithinHsv(__m256i px, const Limits& lim) noexcept {
    const __m256i byte = _mm256_set1_epi32(255);
    const __m256i ri = _mm256_and_si256(_mm256_srli_epi32(px, 16), byte);
    const __m256i gi = _mm256_and_si256(_mm256_srli_epi32(px, 8), byte);
    const __m256i bi = _mm256_and_si256(px, byte);
    const __m256i maxI = _mm256_max_epi32(ri, _mm256_max_epi32(gi, bi));
    const __m256i delI = _mm256_sub_epi32(maxI, _mm256_min_epi32(ri, _mm256_min_epi32(gi, bi)));
    const __m256 maxF = _mm256_cvtepi32_ps(maxI), del = _mm256_cvtepi32_ps(delI);
    const __m256 zero = _mm256_setzero_ps(), full = _mm256_set1_ps(360.0f);

    const __m256 v = _mm256_mul_ps(maxF, _mm256_set1_ps(100.0f / 255.0f));
    // A black pixel divides by zero: the mask turns that into the 0 the scalar code returns.
    const __m256 s = _mm256_and_ps(_mm256_mul_ps(del, _mm256_div_ps(_mm256_set1_ps(100.0f), maxF)),
                                   _mm256_cmp_ps(maxF, zero, _CMP_NEQ_OQ));
    const __m256 k = _mm256_div_ps(_mm256_set1_ps(60.0f), del);
    const auto part = [&](__m256i a, __m256i b) { return _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_sub_epi32(a, b)), k); };
    __m256 hr = part(gi, bi);
    hr = _mm256_add_ps(hr, _mm256_and_ps(full, _mm256_cmp_ps(hr, zero, _CMP_LT_OQ)));
    const __m256 hg = _mm256_add_ps(_mm256_set1_ps(120.0f), part(bi, ri));
    const __m256 hb = _mm256_add_ps(_mm256_set1_ps(240.0f), part(ri, gi));
    __m256 h = _mm256_blendv_ps(hb, hg, _mm256_castsi256_ps(_mm256_cmpeq_epi32(maxI, gi)));
    h = _mm256_blendv_ps(h, hr, _mm256_castsi256_ps(_mm256_cmpeq_epi32(maxI, ri)));
    h = _mm256_sub_ps(h, _mm256_and_ps(full, _mm256_cmp_ps(h, full, _CMP_GE_OQ)));
    h = _mm256_and_ps(h, _mm256_cmp_ps(del, zero, _CMP_NEQ_OQ));

    __m256 dh = Abs(_mm256_sub_ps(h, lim.c0));
    dh = _mm256_blendv_ps(dh, _mm256_sub_ps(full, dh), _mm256_cmp_ps(dh, _mm256_set1_ps(180.0f), _CMP_GT_OQ));
    const __m256 ok = _mm256_and_ps(_mm256_cmp_ps(dh, lim.t0, _CMP_LE_OQ),
        _mm256_and_ps(_mm256_cmp_ps(Abs(_mm256_sub_ps(s, lim.c1)), lim.t1, _CMP_LE_OQ),
                      _mm256_cmp_ps(Abs(_mm256_sub_ps(v, lim.c2)), lim.t2, _CMP_LE_OQ)));
    return _mm256_castps_si256(ok);
}

[[nodiscard]] __m256i WithinLab(__m256i px, const Limits& lim, const LabTables& lut) noexcept {
    const __m256i byte = _mm256_set1_epi32(255);
    const __m256i r = _mm256_and_si256(_mm256_srli_epi32(px, 16), byte);
    const __m256i g = _mm256_and_si256(_mm256_srli_epi32(px, 8), byte);
    const __m256i b = _mm256_and_si256(px, byte);
    const auto curve = [&](const float* const t[3]) {
        const __m256 v = _mm256_add_ps(_mm256_add_ps(_mm256_i32gather_ps(t[0], r, 4), _mm256_i32gather_ps(t[1], g, 4)),
                                       _mm256_i32gather_ps(t[2], b, 4));
        const __m256 at = _mm256_min_ps(_mm256_mul_ps(v, _mm256_set1_ps(1024.0f)), _mm256_set1_ps(1024.0f));
        const __m256i i = _mm256_cvttps_epi32(at);
        const __m256 lo = _mm256_i32gather_ps(lut.f, i, 4);
        const __m256 hi = _mm256_i32gather_ps(
            lut.f, _mm256_min_epi32(_mm256_add_epi32(i, _mm256_set1_epi32(1)), _mm256_set1_epi32(1024)), 4);
        return _mm256_add_ps(lo, _mm256_mul_ps(_mm256_sub_ps(at, _mm256_cvtepi32_ps(i)), _mm256_sub_ps(hi, lo)));
    };
    const __m256 fx = curve(lut.x), fy = curve(lut.y), fz = curve(lut.z);
    const __m256 dl = _mm256_sub_ps(_mm256_sub_ps(_mm256_mul_ps(_mm256_set1_ps(116.0f), fy), _mm256_set1_ps(16.0f)), lim.c0);
    const __m256 da = _mm256_sub_ps(_mm256_mul_ps(_mm256_set1_ps(500.0f), _mm256_sub_ps(fx, fy)), lim.c1);
    const __m256 db = _mm256_sub_ps(_mm256_mul_ps(_mm256_set1_ps(200.0f), _mm256_sub_ps(fy, fz)), lim.c2);
    const __m256 sq = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(dl, dl), _mm256_mul_ps(da, da)), _mm256_mul_ps(db, db));
    return _mm256_castps_si256(_mm256_cmp_ps(sq, lim.t0, _CMP_LE_OQ)); // t0 holds the squared tolerance
}

// Calls test(pixels, index of the first one) for each group of up to eight pixels; true as soon as a lane is set.
template <typename Test>
[[nodiscard]] bool AnyInArea(const uint32_t* first, size_t stride, int width, int height, const Test& test) noexcept {
    const int tail = width & 7;
    const __m256i tailMask = LaneMask(tail);
    bool hit = false;
    for (int y = 0; y < height && !hit; ++y) {
        const auto* row = reinterpret_cast<const int*>(first + static_cast<size_t>(y) * stride);
        const size_t base = static_cast<size_t>(y) * static_cast<size_t>(width);
        __m256i found = _mm256_setzero_si256();
        int x = 0;
        for (; x + 8 <= width; x += 8) {
            const __m256i px = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x));
            found = _mm256_or_si256(found, test(px, base + static_cast<size_t>(x), _mm256_set1_epi32(-1)));
        }
        if (tail != 0) { // reads nothing past the end of the row
            const __m256i px = _mm256_maskload_epi32(row + x, tailMask);
            found = _mm256_or_si256(found, _mm256_and_si256(tailMask, test(px, base + static_cast<size_t>(x), tailMask)));
        }
        hit = _mm256_testz_si256(found, found) == 0;
    }
    return hit;
}

// Rounded average colour of the area, as 0x00RRGGBB.
[[nodiscard]] uint32_t AverageArea(const uint32_t* first, size_t stride, int width, int height) noexcept {
    const __m256i zero = _mm256_setzero_si256();
    // Each channel is moved together so one instruction sums eight of its bytes.
    const __m256i group = _mm256_setr_epi8(0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, -1, -1, -1, -1,
                                           0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, -1, -1, -1, -1);
    const __m256i gOnly = _mm256_set1_epi64x(static_cast<long long>(0xFFFFFFFF00000000ULL));
    __m256i sumBr = zero, sumG = zero;
    const int tail = width & 7;
    const __m256i tailMask = LaneMask(tail);
    const auto add = [&](__m256i px) {
        const __m256i p = _mm256_shuffle_epi8(px, group);
        sumBr = _mm256_add_epi64(sumBr, _mm256_sad_epu8(_mm256_andnot_si256(gOnly, p), zero));
        sumG  = _mm256_add_epi64(sumG, _mm256_sad_epu8(_mm256_and_si256(gOnly, p), zero));
    };
    for (int y = 0; y < height; ++y) {
        const auto* row = reinterpret_cast<const int*>(first + static_cast<size_t>(y) * stride);
        int x = 0;
        for (; x + 8 <= width; x += 8) add(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x)));
        if (tail != 0) add(_mm256_maskload_epi32(row + x, tailMask));
    }
    alignas(32) uint64_t br[4], gg[4];
    _mm256_store_si256(reinterpret_cast<__m256i*>(br), sumBr);
    _mm256_store_si256(reinterpret_cast<__m256i*>(gg), sumG);
    const uint32_t n = static_cast<uint32_t>(width * height);
    const auto mean = [n](uint64_t sum) { return (static_cast<uint32_t>(sum) + n / 2U) / n; };
    return (mean(br[1] + br[3]) << 16U) | (mean(gg[0] + gg[2]) << 8U) | mean(br[0] + br[2]);
}

void GrayscaleArea(const uint32_t* first, size_t stride, int span, uint8_t* out) noexcept {
    const __m256i brMask = _mm256_set1_epi32(0x00FF00FF), byte = _mm256_set1_epi32(255);
    const __m256i brW = _mm256_set1_epi32((77 << 16) | 29), gW = _mm256_set1_epi32(150), half = _mm256_set1_epi32(128);
    const auto gray = [&](const uint32_t* p) {
        const __m256i px = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
        const __m256i br = _mm256_madd_epi16(_mm256_and_si256(px, brMask), brW);
        const __m256i g  = _mm256_madd_epi16(_mm256_and_si256(_mm256_srli_epi32(px, 8), byte), gW);
        return _mm256_srli_epi32(_mm256_add_epi32(_mm256_add_epi32(br, g), half), 8);
    };
    const __m256i order = _mm256_setr_epi32(0, 4, 1, 5, 0, 0, 0, 0);
    for (int y = 0; y < span; ++y) {
        const uint32_t* row = first + static_cast<size_t>(y) * stride;
        for (int x = 0; x < span; x += 16) {
            const __m256i words = _mm256_packus_epi32(gray(row + x), gray(row + x + 8));
            const __m256i bytes = _mm256_permutevar8x32_epi32(_mm256_packus_epi16(words, words), order);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + y * span + x), _mm256_castsi256_si128(bytes));
        }
    }
}

struct ZeroUpper { // the rest of the program is built for SSE, which is slow while the wide halves are in use
    ~ZeroUpper() { _mm256_zeroupper(); }
};

} // namespace

bool HasAvx2Checks() noexcept { return g_hasAvx2; }

bool AnyInRgbWindowAvx2(const uint32_t* first, int width, int height, uint32_t lower, uint32_t upper) noexcept {
    const ZeroUpper cleanup;
    const __m256i lo = _mm256_set1_epi32(static_cast<int>(lower)), hi = _mm256_set1_epi32(static_cast<int>(upper));
    return AnyInArea(first, kPatchSize, width, height, [&](__m256i px, size_t, __m256i) {
        const __m256i outside = _mm256_or_si256(_mm256_subs_epu8(lo, px), _mm256_subs_epu8(px, hi));
        return _mm256_cmpeq_epi32(outside, _mm256_setzero_si256());
    });
}

bool TryMatchAvx2(const mask::runtime::CompiledScreenRoi& roi, const mask::runtime::CompiledRuleSnapshot* snap,
                  const uint8_t* explicitTemplate, const PixelPatch& patch, int32_t centerX, int32_t centerY,
                  VisionAnalyzer::VisionState& vs, bool& matched) noexcept {
    if (!g_hasAvx2) return false;
    const bool isTemplate = roi.matchMode == RoiMatchMode::TemplateSad;
    const int radius = isTemplate ? (roi.templateSize == 32U ? 16 : 8) : (std::min<int>)(roi.radiusPx, kMaxZoneRadius);
    if (radius == 0) return false; // a single pixel is quicker without this
    const int span = isTemplate ? radius * 2 : radius * 2 + 1;
    const int left = centerX - radius - patch.originScreenX, top = centerY - radius - patch.originScreenY;
    if (left < 0 || top < 0 || left + span > patch.width || top + span > patch.height) return false;
    const uint32_t* first = patch.pixels + top * kPatchSize + left;

    if (isTemplate) {
        const uint8_t* tpl = explicitTemplate;
        if (tpl == nullptr && snap != nullptr)
            tpl = span == 32 ? snap->GetTemplate32x32Data(roi.template32Index) : snap->GetTemplate16x16Data(roi.template16Index);
        if (tpl == nullptr || (roi.templateByteCount == 0U && explicitTemplate == nullptr)) return false;
        alignas(32) uint8_t crop[1024];
        GrayscaleArea(first, kPatchSize, span, crop);
        _mm256_zeroupper();
        const uint32_t sad = span == 32 ? mask::runtime::ComputeTemplateSad32x32(crop, tpl)
                                        : mask::runtime::ComputeTemplateSad16x16(crop, tpl);
        const float tol = (std::max)(0.0f, roi.tolerance[0]);
        const float diff = tol <= 255.0f ? static_cast<float>(sad) / static_cast<float>(span * span) : static_cast<float>(sad);
        vs.hasBaseline = false;
        matched = diff <= tol;
        return true;
    }

    const bool change = roi.matchMode == RoiMatchMode::ColorChange;
    // The first look at an area only remembers it: leave that to the ordinary check.
    if (change && (!vs.hasBaseline || vs.baseCenterX != centerX || vs.baseCenterY != centerY ||
                   vs.baseRad != static_cast<uint8_t>(radius) || vs.baseColorSpace != roi.colorSpace ||
                   vs.baseMatchRule != roi.matchRule)) return false;
    const bool average = roi.matchRule == mask::core::ColorTriggerMatchRule::ZoneAverage;
    if (!change && !average && roi.colorSpace == ColorSpaceMode::Rgb) return false; // RgbWindow does these

    const ZeroUpper cleanup;
    const float tol0 = (std::max)(0.0f, roi.tolerance[0]);
    const float tol1 = (std::max)(0.0f, roi.tolerance[1]);
    const float tol2 = (std::max)(0.0f, roi.tolerance[2]);

    uint32_t mean = 0U;
    if (average) {
        mean = AverageArea(first, kPatchSize, span, span);
        first = &mean;
    }
    const int width = average ? 1 : span, height = average ? 1 : span;

    if (roi.colorSpace == ColorSpaceMode::Rgb) {
        const auto tolByte = [](float t) { return static_cast<int>((std::min)(t, 255.0f)); };
        const __m256i tol = _mm256_set1_epi32((tolByte(tol0) << 16) | (tolByte(tol1) << 8) | tolByte(tol2));
        uint32_t target = 0U;
        for (int c = 0; c < 3; ++c)
            target = (target << 8U) | static_cast<uint32_t>(std::lround(std::clamp(roi.targetColor[c], 0.0f, 255.0f)));
        if (average && change)
            target = (static_cast<uint32_t>(vs.baseAvgR) << 16U) | (static_cast<uint32_t>(vs.baseAvgG) << 8U) | vs.baseAvgB;
        const __m256i fixed = _mm256_set1_epi32(static_cast<int>(target));
        const bool perPixel = change && !average;
        matched = AnyInArea(first, kPatchSize, width, height, [&](__m256i px, size_t at, __m256i lanes) {
            const __m256i ref = perPixel
                ? _mm256_maskload_epi32(reinterpret_cast<const int*>(vs.baselinePixels.data() + at), lanes) : fixed;
            const __m256i diff = _mm256_or_si256(_mm256_subs_epu8(px, ref), _mm256_subs_epu8(ref, px));
            const __m256i over = _mm256_subs_epu8(diff, tol); // zero for a pixel within the limits
            return change ? over : _mm256_cmpeq_epi32(over, _mm256_setzero_si256());
        });
        if (!change) vs.hasBaseline = false;
        return true;
    }

    const bool lab = roi.colorSpace == ColorSpaceMode::CieLab;
    float c0 = roi.targetColor[0], c1 = roi.targetColor[1], c2 = roi.targetColor[2];
    if (change) {
        c0 = vs.baseAvgC0; c1 = vs.baseAvgC1; c2 = vs.baseAvgC2;
    } else if (!lab && !(c0 >= 0.0f && c0 < 360.0f)) {
        return false; // a hue that still has to be wrapped
    }
    Limits lim{_mm256_set1_ps(c0), _mm256_set1_ps(c1), _mm256_set1_ps(c2),
               _mm256_set1_ps(lab ? tol0 * tol0 : tol0), _mm256_set1_ps(tol1), _mm256_set1_ps(tol2)};
    const LabTables tables = GetLabTables();
    const bool perPixel = change && !average;
    const __m256i flip = change ? _mm256_set1_epi32(-1) : _mm256_setzero_si256();
    matched = AnyInArea(first, kPatchSize, width, height, [&](__m256i px, size_t at, __m256i lanes) {
        if (perPixel) {
            lim.c0 = _mm256_maskload_ps(vs.baseC0.data() + at, lanes);
            lim.c1 = _mm256_maskload_ps(vs.baseC1.data() + at, lanes);
            lim.c2 = _mm256_maskload_ps(vs.baseC2.data() + at, lanes);
        }
        return _mm256_xor_si256(flip, lab ? WithinLab(px, lim, tables) : WithinHsv(px, lim));
    });
    if (!change) vs.hasBaseline = false;
    return true;
}

// Same answer as the scalar check on made-up patches, for every colour space, mode and rule.
bool RunAvx2ChecksSelfTest() noexcept {
    if (!g_hasAvx2) return true;
    auto patch = std::make_unique<PixelPatch>();
    auto fast  = std::make_unique<VisionAnalyzer::VisionState>();
    auto slow  = std::make_unique<VisionAnalyzer::VisionState>();
    patch->valid = true;
    patch->width = patch->height = kPatchSize;
    uint64_t seed = 0x9E3779B97F4A7C15ULL;
    uint8_t tpl[1024];
    uint32_t handled = 0U, hits = 0U;
    for (uint32_t i = 0; i < 24'000U; ++i) {
        const uint64_t rnd = NextReactionPrng(seed);
        const uint32_t base = static_cast<uint32_t>(rnd) & 0xFFFFFFU;
        // From nearly flat to pure noise, so that the limits are met, just met and missed.
        const uint32_t noise = (i % 5U == 0U) ? 0xFFFFFFU : 0x010101U * ((1U << (i % 5U)) - 1U);
        for (auto& p : patch->pixels) p = base ^ (static_cast<uint32_t>(NextReactionPrng(seed)) & noise);
        for (auto& t : tpl) t = static_cast<uint8_t>((base >> 8U) ^ (NextReactionPrng(seed) & noise));

        mask::runtime::CompiledScreenRoi roi{};
        roi.colorSpace = static_cast<ColorSpaceMode>((rnd >> 24U) % 3U);
        roi.matchMode  = (rnd >> 28U) % 8U == 0U ? RoiMatchMode::TemplateSad
                       : ((rnd >> 32U) & 1U) != 0U ? RoiMatchMode::ColorChange : RoiMatchMode::ColorMatch;
        roi.matchRule  = ((rnd >> 33U) & 1U) != 0U ? mask::core::ColorTriggerMatchRule::ZoneAverage
                                                    : mask::core::ColorTriggerMatchRule::AnyPixel;
        roi.radiusPx     = static_cast<uint8_t>(1U + (rnd >> 34U) % 15U);
        roi.templateSize = ((rnd >> 40U) & 1U) != 0U ? 32U : 16U;
        const uint32_t like = base ^ (static_cast<uint32_t>(rnd >> 41U) & 0x030303U);
        PixelTriggerEngine::RgbToTargetColor(roi.colorSpace, static_cast<uint8_t>(like >> 16U),
                                             static_cast<uint8_t>(like >> 8U), static_cast<uint8_t>(like), roi.targetColor);
        for (auto& t : roi.tolerance) t = static_cast<float>(NextReactionPrng(seed) % 200U) * 0.1f;

        if (roi.matchMode == RoiMatchMode::ColorChange) { // both remember the same first look
            fast->Reset();
            slow->Reset();
            for (auto* vs : {fast.get(), slow.get()})
                (void)VisionAnalyzer::AnalyzeCompiledRoi(roi, nullptr, nullptr, *patch, 16, 16, true, *vs, nullptr);
            for (auto& p : patch->pixels)
                if (NextReactionPrng(seed) % 64U == 0U) p ^= static_cast<uint32_t>(NextReactionPrng(seed)) & 0x0F0F0FU;
        }
        bool matched = false;
        const bool done = TryMatchAvx2(roi, nullptr, tpl, *patch, 16, 16, *fast, matched);
        const auto want = VisionAnalyzer::AnalyzeCompiledRoi(roi, nullptr, tpl, *patch, 16, 16, true, *slow, nullptr);
        if (!done) {
            RgbWindow window; // its wider areas use AVX2 too
            window.Prepare(roi);
            if (window.Matches(*patch, 16, 16, roi.radiusPx) != want.matched) return false;
            continue;
        }
        ++handled;
        hits += want.matched ? 1U : 0U;
        if (matched != want.matched) return false;
    }
    return handled > 15'000U && hits > 1'000U && hits + 1'000U < handled;
}

} // namespace mask::triggers::pixel_internal
