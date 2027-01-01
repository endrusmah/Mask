// Color-space math and the VisionAnalyzer pixel loops of PixelTriggerEngine.
// Split from pixel_trigger_engine.cpp: RgbToHsv/RgbToLab are called per pixel from the
// analyzer loops, so the LUTs, conversions and analyzers share this translation unit.

#include "pixel_trigger_internal.hpp"

namespace mask::triggers::pixel_internal {

namespace {

// =====================================================================================
//  Compact Precomputed Color Space LUTs (HSV & CIELAB, L1-cache friendly)
// =====================================================================================

struct HsvLut {
    float valScale100[256]{};
    float invMax100[256]{};
    float hue60OverDelta[256]{};

    HsvLut() noexcept {
        valScale100[0]    = 0.0f;
        invMax100[0]      = 0.0f;
        hue60OverDelta[0] = 0.0f;
        for (int i = 1; i < 256; ++i) {
            const float fi     = static_cast<float>(i);
            valScale100[i]     = fi * (100.0f / 255.0f);
            invMax100[i]       = 100.0f / fi;
            hue60OverDelta[i]  = 60.0f / fi;
        }
    }
};

struct LabLut {
    static constexpr size_t kCieFSteps = 1024U;
    float xR[256]{}, xG[256]{}, xB[256]{};
    float yR[256]{}, yG[256]{}, yB[256]{};
    float zR[256]{}, zG[256]{}, zB[256]{};
    float fLut[kCieFSteps + 1U]{};

    LabLut() noexcept {
        constexpr double kXn = 0.95047;
        constexpr double kYn = 1.00000;
        constexpr double kZn = 1.08883;

        for (int i = 0; i < 256; ++i) {
            const double c   = static_cast<double>(i) / 255.0;
            const double lin = (c <= 0.04045)
                ? (c / 12.92)
                : std::pow((c + 0.055) / 1.055, 2.4);

            xR[i] = static_cast<float>(lin * (0.4124564 / kXn));
            xG[i] = static_cast<float>(lin * (0.3575761 / kXn));
            xB[i] = static_cast<float>(lin * (0.1804375 / kXn));

            yR[i] = static_cast<float>(lin * (0.2126729 / kYn));
            yG[i] = static_cast<float>(lin * (0.7151522 / kYn));
            yB[i] = static_cast<float>(lin * (0.0721750 / kYn));

            zR[i] = static_cast<float>(lin * (0.0193339 / kZn));
            zG[i] = static_cast<float>(lin * (0.1191920 / kZn));
            zB[i] = static_cast<float>(lin * (0.9503041 / kZn));
        }

        constexpr double kEps   = 216.0 / 24389.0;
        constexpr double kKappa = 24389.0 / 27.0;
        for (size_t i = 0U; i <= kCieFSteps; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(kCieFSteps);
            const double f = (t > kEps)
                ? std::cbrt(t)
                : ((kKappa * t + 16.0) / 116.0);
            fLut[i] = static_cast<float>(f);
        }
    }

    [[nodiscard]] float EvalF(float t) const noexcept {
        if (t <= 0.0f) {
            return fLut[0];
        }
        if (t >= 1.0f) {
            return fLut[kCieFSteps];
        }
        const float scaled = t * static_cast<float>(kCieFSteps);
        const size_t idx   = static_cast<size_t>(scaled);
        const float frac   = scaled - static_cast<float>(idx);
        const float a      = fLut[idx];
        const float b      = fLut[(idx < kCieFSteps) ? (idx + 1U) : kCieFSteps];
        return a + frac * (b - a);
    }
};

[[nodiscard]] const HsvLut& GetHsvLut() noexcept {
    static const HsvLut s_lut{};
    return s_lut;
}

[[nodiscard]] const LabLut& GetLabLut() noexcept {
    static const LabLut s_lut{};
    return s_lut;
}

[[nodiscard]] float WrapHue360(float deg) noexcept {
    if (deg >= 0.0f && deg < 360.0f) {
        return deg;
    }
    float h = std::fmod(deg, 360.0f);
    if (h < 0.0f) {
        h += 360.0f;
    }
    if (h >= 360.0f) {
        h = 0.0f;
    }
    return h;
}

[[nodiscard]] float HueDiffWrapped(float h1Wrapped, float h2Wrapped) noexcept {
    const float d = std::fabsf(h1Wrapped - h2Wrapped);
    return (d > 180.0f) ? (360.0f - d) : d;
}

} // namespace

LabTables GetLabTables() noexcept {
    const LabLut& t = GetLabLut();
    return {{t.xR, t.xG, t.xB}, {t.yR, t.yG, t.yB}, {t.zR, t.zG, t.zB}, t.fLut};
}

// ---- VisionAnalyzer ------------------------------------------------------------------

VisionAnalyzer::VisionResult VisionAnalyzer::AnalyzeRgbLoupe(const mask::core::ColorTriggerConfig& cfg,
                                                             const uint32_t* first, uint8_t* mask) noexcept {
    const auto zero = _mm_setzero_si128();
    const auto target = _mm_set1_epi32((cfg.r << 16) | (cfg.g << 8) | cfg.b);
    const auto rgb = _mm_set1_epi32(0x00ffffff);
    const auto tol = _mm_set1_epi32(cfg.tolerance);
    auto sums = zero;
    auto best = _mm_set1_epi32(255);
    for (int y = 0; y < 15; ++y) {
        const auto* row = first + y*kPatchSize;
        auto group = [&](int offset) {
            const auto px = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + offset));
            const auto unique = offset == 11 ? _mm_and_si128(px, _mm_set_epi32(-1,-1,-1,0)) : px;
            sums = _mm_add_epi16(sums, _mm_add_epi16(_mm_unpacklo_epi8(unique, zero),
                                                       _mm_unpackhi_epi8(unique, zero)));
            const auto d = _mm_and_si128(rgb, _mm_or_si128(_mm_subs_epu8(px,target),
                                                            _mm_subs_epu8(target,px)));
            auto m = _mm_max_epu8(d, _mm_srli_epi32(d,8));
            m = _mm_and_si128(_mm_max_epu8(m, _mm_srli_epi32(d,16)), _mm_set1_epi32(255));
            best = _mm_min_epu8(best, m);
            if (mask) {
                const auto hit = _mm_cmpeq_epi32(_mm_subs_epu8(m, tol),zero);
                const auto values = _mm_or_si128(_mm_set1_epi32(1), _mm_and_si128(hit,_mm_set1_epi32(2)));
                const auto packed = _mm_packus_epi16(_mm_packs_epi32(values,zero),zero);
                const int bytes = _mm_cvtsi128_si32(packed);
                std::memcpy(mask + y*15 + offset, &bytes, 4);
            }
        };
        group(0); group(4); group(8); group(11);
    }
    sums = _mm_add_epi16(sums, _mm_srli_si128(sums,8));
    best = _mm_min_epu8(best, _mm_srli_si128(best,8));
    best = _mm_min_epu8(best, _mm_srli_si128(best,4));
    VisionResult result{};
    result.delta = static_cast<uint32_t>(_mm_cvtsi128_si32(best));
    result.matched = result.delta <= cfg.tolerance;
    result.sampledR = static_cast<uint8_t>((_mm_extract_epi16(sums,2)+112)/225);
    result.sampledG = static_cast<uint8_t>((_mm_extract_epi16(sums,1)+112)/225);
    result.sampledB = static_cast<uint8_t>((_mm_extract_epi16(sums,0)+112)/225);
    return result;
}

VisionAnalyzer::VisionResult VisionAnalyzer::AnalyzeRoi(
    const mask::core::ColorTriggerConfig& cfg,
    const PixelPatch& patch,
    int32_t centerScreenX,
    int32_t centerScreenY,
    bool armed,
    VisionState& vs,
    uint8_t* outLoupeMask15x15
) noexcept {
    VisionResult res{};
    if (outLoupeMask15x15 != nullptr) {
        std::memset(outLoupeMask15x15, 0, kGridCount);
    }
    if (!patch.valid) {
        vs.hasBaseline = false;
        return res;
    }

    const int32_t rad  = static_cast<int32_t>(std::min<uint8_t>(cfg.sampleRadius, static_cast<uint8_t>(kMaxLoupeRadius)));
    const auto mode    = static_cast<mask::core::ColorTriggerMode>(cfg.mode);
    const auto rule    = mask::core::GetTriggerMatchRule(cfg);
    const uint32_t tol = static_cast<uint32_t>(cfg.tolerance);

    const bool isColorChanged = (mode == mask::core::ColorTriggerMode::ColorChanged);
    if (!isColorChanged || !armed) {
        vs.hasBaseline = false;
    } else if (vs.hasBaseline &&
               (vs.baseCenterX != centerScreenX ||
                vs.baseCenterY != centerScreenY ||
                vs.baseRad != static_cast<uint8_t>(rad))) {
        vs.hasBaseline = false;
    }

    const bool seedBaseline = isColorChanged && armed && !vs.hasBaseline;

    if (!isColorChanged && rule == mask::core::ColorTriggerMatchRule::AnyPixel && rad == 7) {
        const int x = centerScreenX - patch.originScreenX - 7;
        const int y = centerScreenY - patch.originScreenY - 7;
        if (x >= 0 && y >= 0 && x+15 <= patch.width && y+15 <= patch.height)
            return AnalyzeRgbLoupe(cfg, patch.pixels + y*kPatchSize + x, outLoupeMask15x15);
    }

    uint32_t sumR = 0U, sumG = 0U, sumB = 0U;
    uint32_t totalPix   = 0U;
    uint32_t matchedPix = 0U;
    uint32_t minDelta   = 255U;
    uint32_t peakDelta  = 0U;

    for (int32_t dy = -rad; dy <= rad; ++dy) {
        const int32_t sy = centerScreenY + dy;
        for (int32_t dx = -rad; dx <= rad; ++dx) {
            const int32_t sx   = centerScreenX + dx;
            const uint32_t rgb = patch.SampleClamped(sx, sy);
            const uint8_t pr   = static_cast<uint8_t>((rgb >> 16) & 0xFFU);
            const uint8_t pg   = static_cast<uint8_t>((rgb >> 8) & 0xFFU);
            const uint8_t pb   = static_cast<uint8_t>(rgb & 0xFFU);

            const size_t gIdx = static_cast<size_t>((dy + kMaxLoupeRadius) * kMaxSpan + (dx + kMaxLoupeRadius));
            ++totalPix;
            sumR += pr;
            sumG += pg;
            sumB += pb;

            uint8_t maskVal = 1U;
            if (isColorChanged) {
                if (seedBaseline) {
                    vs.baselinePixels[gIdx] = rgb;
                } else if (armed) {
                    const uint32_t base     = vs.baselinePixels[gIdx];
                    const uint8_t br        = static_cast<uint8_t>((base >> 16) & 0xFFU);
                    const uint8_t bg        = static_cast<uint8_t>((base >> 8) & 0xFFU);
                    const uint8_t bb        = static_cast<uint8_t>(base & 0xFFU);
                    const uint32_t pixDelta = ChebyshevDelta(pr, pg, pb, br, bg, bb);
                    if (pixDelta > peakDelta) {
                        peakDelta = pixDelta;
                    }
                    if (rule == mask::core::ColorTriggerMatchRule::AnyPixel && pixDelta > tol) {
                        ++matchedPix;
                        maskVal = 3U;
                    }
                }
            } else {
                const uint32_t pixDelta = ChebyshevDelta(pr, pg, pb, cfg.r, cfg.g, cfg.b);
                if (pixDelta < minDelta) {
                    minDelta = pixDelta;
                }
                if (rule == mask::core::ColorTriggerMatchRule::AnyPixel && pixDelta <= tol) {
                    ++matchedPix;
                    maskVal = 3U;
                }
            }

            if (outLoupeMask15x15 != nullptr) {
                outLoupeMask15x15[gIdx] = maskVal;
            }
        }
    }

    if (totalPix == 0U) {
        return res;
    }

    const uint8_t avgR = static_cast<uint8_t>((sumR + totalPix / 2U) / totalPix);
    const uint8_t avgG = static_cast<uint8_t>((sumG + totalPix / 2U) / totalPix);
    const uint8_t avgB = static_cast<uint8_t>((sumB + totalPix / 2U) / totalPix);
    res.sampledR = avgR;
    res.sampledG = avgG;
    res.sampledB = avgB;

    if (isColorChanged) {
        if (!armed) {
            res.delta   = 0U;
            res.matched = false;
        } else if (seedBaseline) {
            vs.baseAvgR    = avgR;
            vs.baseAvgG    = avgG;
            vs.baseAvgB    = avgB;
            vs.baseCenterX = centerScreenX;
            vs.baseCenterY = centerScreenY;
            vs.baseRad     = static_cast<uint8_t>(rad);
            vs.hasBaseline = true;
            res.delta      = 0U;
            res.matched    = false;
        } else if (rule == mask::core::ColorTriggerMatchRule::ZoneAverage) {
            const uint32_t avgDelta = ChebyshevDelta(avgR, avgG, avgB, vs.baseAvgR, vs.baseAvgG, vs.baseAvgB);
            res.delta   = avgDelta;
            res.matched = (avgDelta > tol);
        } else {
            res.delta   = peakDelta;
            res.matched = (matchedPix > 0U);
        }
    } else {
        if (rule == mask::core::ColorTriggerMatchRule::ZoneAverage) {
            const uint32_t avgDelta = ChebyshevDelta(avgR, avgG, avgB, cfg.r, cfg.g, cfg.b);
            res.delta   = avgDelta;
            res.matched = (avgDelta <= tol);
        } else {
            res.delta   = minDelta;
            res.matched = (matchedPix > 0U);
        }
    }

    if (outLoupeMask15x15 != nullptr &&
        rule == mask::core::ColorTriggerMatchRule::ZoneAverage &&
        res.matched) {
        for (int32_t dy = -rad; dy <= rad; ++dy) {
            for (int32_t dx = -rad; dx <= rad; ++dx) {
                const size_t gIdx = static_cast<size_t>((dy + kMaxLoupeRadius) * kMaxSpan + (dx + kMaxLoupeRadius));
                outLoupeMask15x15[gIdx] = 3U;
            }
        }
    }

    return res;
}

inline VisionAnalyzer::VisionResult VisionAnalyzer::EvaluateAtomicPixel1x1(
    const mask::runtime::CompiledScreenRoi& roi,
    const PixelPatch& patch,
    int32_t centerScreenX,
    int32_t centerScreenY,
    bool armed,
    VisionState& vs
) noexcept {
    VisionResult res{};
    const uint32_t rgb = patch.SampleClamped(centerScreenX, centerScreenY);
    const uint8_t pr   = static_cast<uint8_t>((rgb >> 16) & 0xFFU);
    const uint8_t pg   = static_cast<uint8_t>((rgb >> 8) & 0xFFU);
    const uint8_t pb   = static_cast<uint8_t>(rgb & 0xFFU);
    res.sampledR       = pr;
    res.sampledG       = pg;
    res.sampledB       = pb;

    const bool isColorChange = (roi.matchMode == mask::rules::RoiMatchMode::ColorChange);
    const auto colorSpace    = roi.colorSpace;

    if (!isColorChange) {
        vs.hasBaseline = false;
        if (colorSpace == mask::rules::ColorSpaceMode::Rgb) {
            const int32_t trInt   = static_cast<int32_t>(std::lround(std::clamp(roi.targetColor[0], 0.0f, 255.0f)));
            const int32_t tgInt   = static_cast<int32_t>(std::lround(std::clamp(roi.targetColor[1], 0.0f, 255.0f)));
            const int32_t tbInt   = static_cast<int32_t>(std::lround(std::clamp(roi.targetColor[2], 0.0f, 255.0f)));
            const int32_t tolRInt = static_cast<int32_t>(std::floor((std::min)((std::max)(0.0f, roi.tolerance[0]), 255.0f)));
            const int32_t tolGInt = static_cast<int32_t>(std::floor((std::min)((std::max)(0.0f, roi.tolerance[1]), 255.0f)));
            const int32_t tolBInt = static_cast<int32_t>(std::floor((std::min)((std::max)(0.0f, roi.tolerance[2]), 255.0f)));
            const int32_t dr      = std::abs(static_cast<int32_t>(pr) - trInt);
            const int32_t dg      = std::abs(static_cast<int32_t>(pg) - tgInt);
            const int32_t db      = std::abs(static_cast<int32_t>(pb) - tbInt);
            const int32_t maxRg   = (dr > dg) ? dr : dg;
            res.delta             = static_cast<uint32_t>((maxRg > db) ? maxRg : db);
            res.matched           = armed && (dr <= tolRInt) && (dg <= tolGInt) && (db <= tolBInt);
            return res;
        }
        if (colorSpace == mask::rules::ColorSpaceMode::Hsv) {
            const float tol0    = (std::max)(0.0f, roi.tolerance[0]);
            const float tol1    = (std::max)(0.0f, roi.tolerance[1]);
            const float tol2    = (std::max)(0.0f, roi.tolerance[2]);
            const float target0 = WrapHue360(roi.targetColor[0]);
            float h = 0.0f, s = 0.0f, v = 0.0f;
            PixelTriggerEngine::RgbToHsv(pr, pg, pb, h, s, v);
            const float dH = HueDiffWrapped(h, target0);
            const float dS = std::fabsf(s - roi.targetColor[1]);
            const float dV = std::fabsf(v - roi.targetColor[2]);
            res.delta      = static_cast<uint32_t>(std::lround((std::max)(dH, (std::max)(dS, dV))));
            res.matched    = armed && (dH <= tol0) && (dS <= tol1) && (dV <= tol2);
            return res;
        }
        // CieLab
        const float tol0     = (std::max)(0.0f, roi.tolerance[0]);
        const float labTolSq = tol0 * tol0;
        float l = 0.0f, a = 0.0f, bb = 0.0f;
        PixelTriggerEngine::RgbToLab(pr, pg, pb, l, a, bb);
        const float dL  = l - roi.targetColor[0];
        const float da  = a - roi.targetColor[1];
        const float db  = bb - roi.targetColor[2];
        const float de2 = dL * dL + da * da + db * db;
        res.delta       = static_cast<uint32_t>(std::lround(std::sqrt((std::max)(0.0f, de2))));
        res.matched     = armed && (de2 <= labTolSq);
        return res;
    }

    // ColorChange 1x1
    if (!armed) {
        vs.hasBaseline = false;
        res.delta      = 0U;
        res.matched    = false;
        return res;
    }
    if (vs.hasBaseline &&
        (vs.baseCenterX != centerScreenX ||
         vs.baseCenterY != centerScreenY ||
         vs.baseRad != 0U ||
         vs.baseColorSpace != colorSpace ||
         vs.baseMatchRule != roi.matchRule)) {
        vs.hasBaseline = false;
    }
    if (!vs.hasBaseline) {
        vs.baselinePixels[0] = rgb;
        vs.baseAvgR          = pr;
        vs.baseAvgG          = pg;
        vs.baseAvgB          = pb;
        if (colorSpace == mask::rules::ColorSpaceMode::Hsv) {
            PixelTriggerEngine::RgbToHsv(pr, pg, pb, vs.baseC0[0], vs.baseC1[0], vs.baseC2[0]);
            vs.baseAvgC0 = vs.baseC0[0];
            vs.baseAvgC1 = vs.baseC1[0];
            vs.baseAvgC2 = vs.baseC2[0];
        } else if (colorSpace == mask::rules::ColorSpaceMode::CieLab) {
            PixelTriggerEngine::RgbToLab(pr, pg, pb, vs.baseC0[0], vs.baseC1[0], vs.baseC2[0]);
            vs.baseAvgC0 = vs.baseC0[0];
            vs.baseAvgC1 = vs.baseC1[0];
            vs.baseAvgC2 = vs.baseC2[0];
        }
        vs.baseCenterX    = centerScreenX;
        vs.baseCenterY    = centerScreenY;
        vs.baseRad        = 0U;
        vs.baseColorSpace = colorSpace;
        vs.baseMatchRule  = roi.matchRule;
        vs.hasBaseline    = true;
        res.delta         = 0U;
        res.matched       = false;
        return res;
    }

    if (colorSpace == mask::rules::ColorSpaceMode::Hsv) {
        const float tol0 = (std::max)(0.0f, roi.tolerance[0]);
        const float tol1 = (std::max)(0.0f, roi.tolerance[1]);
        const float tol2 = (std::max)(0.0f, roi.tolerance[2]);
        float h1 = 0.0f, s1 = 0.0f, v1 = 0.0f;
        PixelTriggerEngine::RgbToHsv(pr, pg, pb, h1, s1, v1);
        const float dH = HueDiffWrapped(h1, vs.baseC0[0]);
        const float dS = std::fabsf(s1 - vs.baseC1[0]);
        const float dV = std::fabsf(v1 - vs.baseC2[0]);
        res.delta      = static_cast<uint32_t>(std::lround((std::max)(dH, (std::max)(dS, dV))));
        res.matched    = (dH > tol0) || (dS > tol1) || (dV > tol2);
        return res;
    }
    if (colorSpace == mask::rules::ColorSpaceMode::CieLab) {
        const float tol0     = (std::max)(0.0f, roi.tolerance[0]);
        const float labTolSq = tol0 * tol0;
        float l1 = 0.0f, a1 = 0.0f, b1f = 0.0f;
        PixelTriggerEngine::RgbToLab(pr, pg, pb, l1, a1, b1f);
        const float dL  = l1 - vs.baseC0[0];
        const float da  = a1 - vs.baseC1[0];
        const float db  = b1f - vs.baseC2[0];
        const float de2 = dL * dL + da * da + db * db;
        res.delta       = static_cast<uint32_t>(std::lround(std::sqrt((std::max)(0.0f, de2))));
        res.matched     = (de2 > labTolSq);
        return res;
    }

    const int32_t tolRInt = static_cast<int32_t>(std::floor((std::min)((std::max)(0.0f, roi.tolerance[0]), 255.0f)));
    const int32_t tolGInt = static_cast<int32_t>(std::floor((std::min)((std::max)(0.0f, roi.tolerance[1]), 255.0f)));
    const int32_t tolBInt = static_cast<int32_t>(std::floor((std::min)((std::max)(0.0f, roi.tolerance[2]), 255.0f)));
    const uint32_t base   = vs.baselinePixels[0];
    const int32_t br      = static_cast<int32_t>((base >> 16) & 0xFFU);
    const int32_t bg      = static_cast<int32_t>((base >> 8) & 0xFFU);
    const int32_t bb      = static_cast<int32_t>(base & 0xFFU);
    const int32_t dr      = std::abs(static_cast<int32_t>(pr) - br);
    const int32_t dg      = std::abs(static_cast<int32_t>(pg) - bg);
    const int32_t db      = std::abs(static_cast<int32_t>(pb) - bb);
    const int32_t maxRg   = (dr > dg) ? dr : dg;
    res.delta             = static_cast<uint32_t>((maxRg > db) ? maxRg : db);
    res.matched           = (dr > tolRInt) || (dg > tolGInt) || (db > tolBInt);
    return res;
}

VisionAnalyzer::VisionResult VisionAnalyzer::AnalyzeCompiledRoi(
    const mask::runtime::CompiledScreenRoi& roi,
    const mask::runtime::CompiledRuleSnapshot* snap,
    const uint8_t* explicitTemplatePtr,
    const PixelPatch& patch,
    int32_t centerScreenX,
    int32_t centerScreenY,
    bool armed,
    VisionState& vs,
    uint8_t* outLoupeMask15x15
) noexcept {
    VisionResult res{};
    if (outLoupeMask15x15 != nullptr) {
        std::memset(outLoupeMask15x15, 0, kGridCount);
    }
    if (!patch.valid) {
        vs.hasBaseline = false;
        return res;
    }

    if (roi.radiusPx == 0U &&
        roi.matchMode != mask::rules::RoiMatchMode::TemplateSad &&
        outLoupeMask15x15 == nullptr) {
        return EvaluateAtomicPixel1x1(roi, patch, centerScreenX, centerScreenY, armed, vs);
    }

    // ---- 1. Tiny Template / Icon Matching (16x16 or 32x32 grayscale SAD) --------
    if (roi.matchMode == mask::rules::RoiMatchMode::TemplateSad) {
        vs.hasBaseline = false;
        const uint8_t tplSize = (roi.templateSize == 32U) ? 32U : 16U;
        const int32_t span    = static_cast<int32_t>(tplSize);
        const int32_t half    = span / 2;

        const uint8_t* tplPtr = explicitTemplatePtr;
        if (tplPtr == nullptr && snap != nullptr) {
            tplPtr = (tplSize == 32U)
                ? snap->GetTemplate32x32Data(roi.template32Index)
                : snap->GetTemplate16x16Data(roi.template16Index);
        }

        alignas(32) std::array<uint8_t, 1024> crop{};
        const int32_t cropLeft = centerScreenX - half;
        const int32_t cropTop  = centerScreenY - half;
        uint32_t sumR = 0U, sumG = 0U, sumB = 0U;

        for (int32_t y = 0; y < span; ++y) {
            const int32_t sy = cropTop + y;
            uint8_t* dstRow  = crop.data() + static_cast<size_t>(y * span);
            for (int32_t x = 0; x < span; ++x) {
                const uint32_t rgb = patch.SampleClamped(cropLeft + x, sy);
                const uint8_t pr   = static_cast<uint8_t>((rgb >> 16) & 0xFFU);
                const uint8_t pg   = static_cast<uint8_t>((rgb >> 8) & 0xFFU);
                const uint8_t pb   = static_cast<uint8_t>(rgb & 0xFFU);
                sumR += pr;
                sumG += pg;
                sumB += pb;
                dstRow[x] = PixelTriggerEngine::RgbToGrayscale(pr, pg, pb);
            }
        }

        const uint32_t pixelCount = static_cast<uint32_t>(span * span);
        res.sampledR = static_cast<uint8_t>((sumR + pixelCount / 2U) / pixelCount);
        res.sampledG = static_cast<uint8_t>((sumG + pixelCount / 2U) / pixelCount);
        res.sampledB = static_cast<uint8_t>((sumB + pixelCount / 2U) / pixelCount);

        if (tplPtr != nullptr && (roi.templateByteCount > 0U || explicitTemplatePtr != nullptr)) {
            const uint32_t sad = (tplSize == 32U)
                ? mask::runtime::ComputeTemplateSad32x32(crop.data(), tplPtr)
                : mask::runtime::ComputeTemplateSad16x16(crop.data(), tplPtr);
            const float tol = (std::max)(0.0f, roi.tolerance[0]);
            if (tol <= 255.0f) {
                const float meanDiff = static_cast<float>(sad) / static_cast<float>(pixelCount);
                res.delta   = static_cast<uint32_t>(std::lround(meanDiff));
                res.matched = armed && (meanDiff <= tol);
            } else {
                res.delta   = sad;
                res.matched = armed && (static_cast<float>(sad) <= tol);
            }
        } else {
            res.delta   = 255U;
            res.matched = false;
        }

        if (outLoupeMask15x15 != nullptr) {
            const uint8_t mVal = res.matched ? 3U : 1U;
            for (int32_t dy = -kMaxLoupeRadius; dy <= kMaxLoupeRadius; ++dy) {
                if (dy < -half || dy >= half) continue;
                for (int32_t dx = -kMaxLoupeRadius; dx <= kMaxLoupeRadius; ++dx) {
                    if (dx < -half || dx >= half) continue;
                    const size_t gIdx = static_cast<size_t>((dy + kMaxLoupeRadius) * kMaxSpan + (dx + kMaxLoupeRadius));
                    outLoupeMask15x15[gIdx] = mVal;
                }
            }
        }
        return res;
    }

    // ---- 2. ColorMatch / ColorChange across RGB / HSV / CIELAB -------------------
    const int32_t rad           = static_cast<int32_t>(std::min<uint8_t>(roi.radiusPx, static_cast<uint8_t>(kMaxZoneRadius)));
    const bool isColorChange    = (roi.matchMode == mask::rules::RoiMatchMode::ColorChange);
    const auto rule             = roi.matchRule;
    const auto colorSpace       = roi.colorSpace;

    if (!isColorChange || !armed) {
        vs.hasBaseline = false;
    } else if (vs.hasBaseline &&
               (vs.baseCenterX != centerScreenX ||
                vs.baseCenterY != centerScreenY ||
                vs.baseRad != static_cast<uint8_t>(rad) ||
                vs.baseColorSpace != colorSpace ||
                vs.baseMatchRule != rule)) {
        vs.hasBaseline = false;
    }

    const bool seedBaseline = isColorChange && armed && !vs.hasBaseline;

    const float tol0 = (std::max)(0.0f, roi.tolerance[0]);
    const float tol1 = (std::max)(0.0f, roi.tolerance[1]);
    const float tol2 = (std::max)(0.0f, roi.tolerance[2]);
    const float labTolSq = tol0 * tol0;

    const float target0 = (colorSpace == mask::rules::ColorSpaceMode::Hsv)
        ? WrapHue360(roi.targetColor[0])
        : roi.targetColor[0];
    const float target1 = roi.targetColor[1];
    const float target2 = roi.targetColor[2];

    const int32_t trInt   = static_cast<int32_t>(std::lround(std::clamp(target0, 0.0f, 255.0f)));
    const int32_t tgInt   = static_cast<int32_t>(std::lround(std::clamp(target1, 0.0f, 255.0f)));
    const int32_t tbInt   = static_cast<int32_t>(std::lround(std::clamp(target2, 0.0f, 255.0f)));
    const int32_t tolRInt = static_cast<int32_t>(std::floor((std::min)(tol0, 255.0f)));
    const int32_t tolGInt = static_cast<int32_t>(std::floor((std::min)(tol1, 255.0f)));
    const int32_t tolBInt = static_cast<int32_t>(std::floor((std::min)(tol2, 255.0f)));

    auto evalPairMatch = [&](
        uint8_t r1, uint8_t g1, uint8_t b1,
        float c2_0, float c2_1, float c2_2,
        float& outMetric
    ) noexcept -> bool {
        switch (colorSpace) {
            case mask::rules::ColorSpaceMode::Hsv: {
                float h = 0.0f, s = 0.0f, v = 0.0f;
                PixelTriggerEngine::RgbToHsv(r1, g1, b1, h, s, v);
                const float dH = HueDiffWrapped(h, c2_0);
                const float dS = std::fabsf(s - c2_1);
                const float dV = std::fabsf(v - c2_2);
                outMetric = (std::max)(dH, (std::max)(dS, dV));
                return (dH <= tol0) && (dS <= tol1) && (dV <= tol2);
            }
            case mask::rules::ColorSpaceMode::CieLab: {
                float l = 0.0f, a = 0.0f, bb = 0.0f;
                PixelTriggerEngine::RgbToLab(r1, g1, b1, l, a, bb);
                const float dL  = l - c2_0;
                const float da  = a - c2_1;
                const float db  = bb - c2_2;
                const float de2 = dL * dL + da * da + db * db;
                outMetric       = de2; // squared Delta-E inside inner loop
                return de2 <= labTolSq;
            }
            case mask::rules::ColorSpaceMode::Rgb:
            default: {
                const int32_t dr = std::abs(static_cast<int32_t>(r1) - trInt);
                const int32_t dg = std::abs(static_cast<int32_t>(g1) - tgInt);
                const int32_t db = std::abs(static_cast<int32_t>(b1) - tbInt);
                outMetric = static_cast<float>((std::max)(dr, (std::max)(dg, db)));
                return (dr <= tolRInt) && (dg <= tolGInt) && (db <= tolBInt);
            }
        }
    };

    auto evalPairChangedCached = [&](
        uint8_t r1, uint8_t g1, uint8_t b1,
        size_t baseIdx,
        float& outMetric
    ) noexcept -> bool {
        switch (colorSpace) {
            case mask::rules::ColorSpaceMode::Hsv: {
                float h1 = 0.0f, s1 = 0.0f, v1 = 0.0f;
                PixelTriggerEngine::RgbToHsv(r1, g1, b1, h1, s1, v1);
                const float dH = HueDiffWrapped(h1, vs.baseC0[baseIdx]);
                const float dS = std::fabsf(s1 - vs.baseC1[baseIdx]);
                const float dV = std::fabsf(v1 - vs.baseC2[baseIdx]);
                outMetric = (std::max)(dH, (std::max)(dS, dV));
                return (dH > tol0) || (dS > tol1) || (dV > tol2);
            }
            case mask::rules::ColorSpaceMode::CieLab: {
                float l1 = 0.0f, a1 = 0.0f, b1f = 0.0f;
                PixelTriggerEngine::RgbToLab(r1, g1, b1, l1, a1, b1f);
                const float dL  = l1 - vs.baseC0[baseIdx];
                const float da  = a1 - vs.baseC1[baseIdx];
                const float db  = b1f - vs.baseC2[baseIdx];
                const float de2 = dL * dL + da * da + db * db;
                outMetric       = de2;
                return de2 > labTolSq;
            }
            case mask::rules::ColorSpaceMode::Rgb:
            default: {
                const uint32_t base = vs.baselinePixels[baseIdx];
                const int32_t br    = static_cast<int32_t>((base >> 16) & 0xFFU);
                const int32_t bg    = static_cast<int32_t>((base >> 8) & 0xFFU);
                const int32_t bb    = static_cast<int32_t>(base & 0xFFU);
                const int32_t dr    = std::abs(static_cast<int32_t>(r1) - br);
                const int32_t dg    = std::abs(static_cast<int32_t>(g1) - bg);
                const int32_t db    = std::abs(static_cast<int32_t>(b1) - bb);
                outMetric = static_cast<float>((std::max)(dr, (std::max)(dg, db)));
                return (dr > tolRInt) || (dg > tolGInt) || (db > tolBInt);
            }
        }
    };

    auto evalAvgChangedCached = [&](
        uint8_t r1, uint8_t g1, uint8_t b1,
        float& outMetric
    ) noexcept -> bool {
        switch (colorSpace) {
            case mask::rules::ColorSpaceMode::Hsv: {
                float h1 = 0.0f, s1 = 0.0f, v1 = 0.0f;
                PixelTriggerEngine::RgbToHsv(r1, g1, b1, h1, s1, v1);
                const float dH = HueDiffWrapped(h1, vs.baseAvgC0);
                const float dS = std::fabsf(s1 - vs.baseAvgC1);
                const float dV = std::fabsf(v1 - vs.baseAvgC2);
                outMetric = (std::max)(dH, (std::max)(dS, dV));
                return (dH > tol0) || (dS > tol1) || (dV > tol2);
            }
            case mask::rules::ColorSpaceMode::CieLab: {
                float l1 = 0.0f, a1 = 0.0f, b1f = 0.0f;
                PixelTriggerEngine::RgbToLab(r1, g1, b1, l1, a1, b1f);
                const float dL  = l1 - vs.baseAvgC0;
                const float da  = a1 - vs.baseAvgC1;
                const float db  = b1f - vs.baseAvgC2;
                const float de2 = dL * dL + da * da + db * db;
                outMetric       = de2;
                return de2 > labTolSq;
            }
            case mask::rules::ColorSpaceMode::Rgb:
            default: {
                const int32_t dr = std::abs(static_cast<int32_t>(r1) - static_cast<int32_t>(vs.baseAvgR));
                const int32_t dg = std::abs(static_cast<int32_t>(g1) - static_cast<int32_t>(vs.baseAvgG));
                const int32_t db = std::abs(static_cast<int32_t>(b1) - static_cast<int32_t>(vs.baseAvgB));
                outMetric = static_cast<float>((std::max)(dr, (std::max)(dg, db)));
                return (dr > tolRInt) || (dg > tolGInt) || (db > tolBInt);
            }
        }
    };

    auto toDisplayDelta = [&](float rawMetric) noexcept -> uint32_t {
        if (colorSpace == mask::rules::ColorSpaceMode::CieLab) {
            return static_cast<uint32_t>(std::lround(std::sqrt((std::max)(0.0f, rawMetric))));
        }
        return static_cast<uint32_t>(std::lround((std::max)(0.0f, rawMetric)));
    };

    const int32_t zoneSpan = rad * 2 + 1;

    // Fast-path: headless AnyPixel evaluation (no loupe mask) tests center pixel first and early-exits
    if (outLoupeMask15x15 == nullptr &&
        rule == mask::core::ColorTriggerMatchRule::AnyPixel &&
        armed &&
        !seedBaseline) {
        const bool fullyInsidePatch =
            (centerScreenX - rad >= patch.originScreenX) &&
            (centerScreenX + rad < patch.originScreenX + patch.width) &&
            (centerScreenY - rad >= patch.originScreenY) &&
            (centerScreenY + rad < patch.originScreenY + patch.height);

        auto sampleFast = [&](int32_t sx, int32_t sy) noexcept -> uint32_t {
            if (fullyInsidePatch) {
                const int32_t lx = sx - patch.originScreenX;
                const int32_t ly = sy - patch.originScreenY;
                return patch.pixels[static_cast<size_t>(ly * kPatchSize + lx)];
            }
            return patch.SampleClamped(sx, sy);
        };

        uint32_t sumR = 0U, sumG = 0U, sumB = 0U;
        uint32_t totalPix = 0U;
        float minMetric   = 1.0e9f;
        float peakMetric  = 0.0f;

        auto evalFastPixel = [&](int32_t sx, int32_t sy, size_t baseIdx) noexcept -> bool {
            const uint32_t rgb = sampleFast(sx, sy);
            const uint8_t pr   = static_cast<uint8_t>((rgb >> 16) & 0xFFU);
            const uint8_t pg   = static_cast<uint8_t>((rgb >> 8) & 0xFFU);
            const uint8_t pb   = static_cast<uint8_t>(rgb & 0xFFU);
            float metric       = 0.0f;
            const bool hit     = isColorChange
                ? evalPairChangedCached(pr, pg, pb, baseIdx, metric)
                : evalPairMatch(pr, pg, pb, target0, target1, target2, metric);
            if (hit) {
                res.matched  = true;
                res.sampledR = pr;
                res.sampledG = pg;
                res.sampledB = pb;
                res.delta    = toDisplayDelta(metric);
                return true;
            }
            ++totalPix;
            sumR += pr;
            sumG += pg;
            sumB += pb;
            if (isColorChange) {
                if (metric > peakMetric) peakMetric = metric;
            } else {
                if (metric < minMetric) minMetric = metric;
            }
            return false;
        };

        // 1. Test center pixel first
        const size_t centerBaseIdx = static_cast<size_t>(rad * zoneSpan + rad);
        if (evalFastPixel(centerScreenX, centerScreenY, centerBaseIdx)) {
            return res;
        }

        // 2. Scan remaining pixels and early-exit on first match/change
        for (int32_t dy = -rad; dy <= rad; ++dy) {
            const int32_t sy = centerScreenY + dy;
            const int32_t zy = dy + rad;
            for (int32_t dx = -rad; dx <= rad; ++dx) {
                if (dy == 0 && dx == 0) {
                    continue;
                }
                const int32_t sx     = centerScreenX + dx;
                const size_t baseIdx = static_cast<size_t>(zy * zoneSpan + (dx + rad));
                if (evalFastPixel(sx, sy, baseIdx)) {
                    return res;
                }
            }
        }

        if (totalPix > 0U) {
            res.sampledR = static_cast<uint8_t>((sumR + totalPix / 2U) / totalPix);
            res.sampledG = static_cast<uint8_t>((sumG + totalPix / 2U) / totalPix);
            res.sampledB = static_cast<uint8_t>((sumB + totalPix / 2U) / totalPix);
            res.delta    = isColorChange
                ? toDisplayDelta(peakMetric)
                : toDisplayDelta(minMetric < 1.0e8f ? minMetric : 0.0f);
        }
        res.matched = false;
        return res;
    }

    uint32_t sumR = 0U, sumG = 0U, sumB = 0U;
    uint32_t totalPix   = 0U;
    uint32_t matchedPix = 0U;
    float minMetric     = 1.0e9f;
    float peakMetric    = 0.0f;

    for (int32_t dy = -rad; dy <= rad; ++dy) {
        const int32_t sy     = centerScreenY + dy;
        const int32_t zy     = dy + rad;
        const bool inLoupeY  = (dy >= -kMaxLoupeRadius && dy <= kMaxLoupeRadius);

        for (int32_t dx = -rad; dx <= rad; ++dx) {
            const int32_t sx   = centerScreenX + dx;
            const uint32_t rgb = patch.SampleClamped(sx, sy);
            const uint8_t pr   = static_cast<uint8_t>((rgb >> 16) & 0xFFU);
            const uint8_t pg   = static_cast<uint8_t>((rgb >> 8) & 0xFFU);
            const uint8_t pb   = static_cast<uint8_t>(rgb & 0xFFU);

            const size_t baseIdx = static_cast<size_t>(zy * zoneSpan + (dx + rad));
            ++totalPix;
            sumR += pr;
            sumG += pg;
            sumB += pb;

            uint8_t maskVal = 1U;
            if (isColorChange) {
                if (seedBaseline) {
                    vs.baselinePixels[baseIdx] = rgb;
                    if (colorSpace == mask::rules::ColorSpaceMode::Hsv) {
                        PixelTriggerEngine::RgbToHsv(
                            pr, pg, pb,
                            vs.baseC0[baseIdx], vs.baseC1[baseIdx], vs.baseC2[baseIdx]
                        );
                    } else if (colorSpace == mask::rules::ColorSpaceMode::CieLab) {
                        PixelTriggerEngine::RgbToLab(
                            pr, pg, pb,
                            vs.baseC0[baseIdx], vs.baseC1[baseIdx], vs.baseC2[baseIdx]
                        );
                    }
                } else if (armed && rule == mask::core::ColorTriggerMatchRule::AnyPixel) {
                    float metric = 0.0f;
                    const bool changed = evalPairChangedCached(pr, pg, pb, baseIdx, metric);
                    if (metric > peakMetric) {
                        peakMetric = metric;
                    }
                    if (changed) {
                        ++matchedPix;
                        maskVal = 3U;
                    }
                }
            } else if (rule == mask::core::ColorTriggerMatchRule::AnyPixel) {
                float metric = 0.0f;
                const bool hit = evalPairMatch(pr, pg, pb, target0, target1, target2, metric);
                if (metric < minMetric) {
                    minMetric = metric;
                }
                if (hit && armed) {
                    ++matchedPix;
                    maskVal = 3U;
                } else if (hit) {
                    maskVal = 3U;
                }
            }

            if (outLoupeMask15x15 != nullptr && inLoupeY &&
                dx >= -kMaxLoupeRadius && dx <= kMaxLoupeRadius) {
                const size_t gIdx = static_cast<size_t>((dy + kMaxLoupeRadius) * kMaxSpan + (dx + kMaxLoupeRadius));
                outLoupeMask15x15[gIdx] = maskVal;
            }
        }
    }

    if (totalPix == 0U) {
        return res;
    }

    const uint8_t avgR = static_cast<uint8_t>((sumR + totalPix / 2U) / totalPix);
    const uint8_t avgG = static_cast<uint8_t>((sumG + totalPix / 2U) / totalPix);
    const uint8_t avgB = static_cast<uint8_t>((sumB + totalPix / 2U) / totalPix);
    res.sampledR = avgR;
    res.sampledG = avgG;
    res.sampledB = avgB;

    if (isColorChange) {
        if (!armed) {
            res.delta   = 0U;
            res.matched = false;
        } else if (seedBaseline) {
            vs.baseAvgR       = avgR;
            vs.baseAvgG       = avgG;
            vs.baseAvgB       = avgB;
            if (colorSpace == mask::rules::ColorSpaceMode::Hsv) {
                PixelTriggerEngine::RgbToHsv(avgR, avgG, avgB, vs.baseAvgC0, vs.baseAvgC1, vs.baseAvgC2);
            } else if (colorSpace == mask::rules::ColorSpaceMode::CieLab) {
                PixelTriggerEngine::RgbToLab(avgR, avgG, avgB, vs.baseAvgC0, vs.baseAvgC1, vs.baseAvgC2);
            }
            vs.baseCenterX    = centerScreenX;
            vs.baseCenterY    = centerScreenY;
            vs.baseRad        = static_cast<uint8_t>(rad);
            vs.baseColorSpace = colorSpace;
            vs.baseMatchRule  = rule;
            vs.hasBaseline    = true;
            res.delta         = 0U;
            res.matched       = false;
        } else if (rule == mask::core::ColorTriggerMatchRule::ZoneAverage) {
            float metric = 0.0f;
            res.matched  = evalAvgChangedCached(avgR, avgG, avgB, metric);
            res.delta    = toDisplayDelta(metric);
        } else {
            res.delta   = toDisplayDelta(peakMetric);
            res.matched = (matchedPix > 0U);
        }
    } else {
        if (rule == mask::core::ColorTriggerMatchRule::ZoneAverage) {
            float metric = 0.0f;
            const bool hit = evalPairMatch(avgR, avgG, avgB, target0, target1, target2, metric);
            res.delta   = toDisplayDelta(metric);
            res.matched = armed && hit;
        } else {
            res.delta   = toDisplayDelta(minMetric < 1.0e8f ? minMetric : 0.0f);
            res.matched = armed && (matchedPix > 0U);
        }
    }

    if (outLoupeMask15x15 != nullptr &&
        rule == mask::core::ColorTriggerMatchRule::ZoneAverage &&
        res.matched) {
        for (int32_t dy = -rad; dy <= rad; ++dy) {
            if (dy < -kMaxLoupeRadius || dy > kMaxLoupeRadius) continue;
            for (int32_t dx = -rad; dx <= rad; ++dx) {
                if (dx < -kMaxLoupeRadius || dx > kMaxLoupeRadius) continue;
                const size_t gIdx = static_cast<size_t>((dy + kMaxLoupeRadius) * kMaxSpan + (dx + kMaxLoupeRadius));
                outLoupeMask15x15[gIdx] = 3U;
            }
        }
    }

    return res;
}

// ---- Compiled ScreenRoi persistence / reaction state machine ------------------------

void EvaluateCompiledRoiSlot(
    const mask::runtime::CompiledScreenRoi& roi,
    const mask::runtime::CompiledRuleSnapshot* snap,
    const uint8_t* explicitTemplatePtr,
    CompiledRoiRuntime& rts,
    const PixelPatch& patch,
    int32_t sx,
    int32_t sy,
    bool armed,
    bool suppressed,
    bool isContinuousHoldRule,
    uint64_t ruleCooldownUs,
    uint64_t evalUs,
    uint8_t* outLoupeMask15x15
) noexcept {
    if (roi.matchMode == mask::rules::RoiMatchMode::ColorChange &&
        rts.reanchorPending && armed && !suppressed && evalUs >= rts.reanchorAtUs) {
        rts.reanchorPending    = false;
        rts.reactionPending    = false;
        rts.consecutiveMatches = 0U;
        rts.publishedMatched   = false;
        rts.vision.Reset();
    }

    VisionAnalyzer::VisionResult vRes{};
    if (armed && !suppressed && patch.valid && patch.width > 0 && patch.height > 0 &&
        !outLoupeMask15x15 && roi.colorSpace == mask::rules::ColorSpaceMode::Rgb &&
        roi.matchMode == mask::rules::RoiMatchMode::ColorMatch &&
        roi.matchRule == mask::core::ColorTriggerMatchRule::AnyPixel) {
        // Runtime lifetime is tied to one immutable snapshot.
        if (!rts.rgb.ready) rts.rgb.Prepare(roi);
        if (rts.vision.hasBaseline) rts.vision.hasBaseline = false;
        const int radius = (std::min<int>)(roi.radiusPx, kMaxZoneRadius);
        const bool matched = radius == 0
            ? rts.rgb.MatchesPixel(patch.SampleClamped(sx, sy))
            : rts.rgb.Matches(patch, sx, sy, radius);
        vRes.matched = matched;
        rts.lastResult = VisionAnalyzer::VisionResult{matched, 0U, 0U, 0U, 0U};
    } else if (armed && !suppressed && patch.valid && !outLoupeMask15x15 &&
               TryMatchAvx2(roi, snap, explicitTemplatePtr, patch, sx, sy, rts.vision, vRes.matched)) {
        // Decided; without a preview nobody reads the average or the distance.
        rts.lastResult = VisionAnalyzer::VisionResult{vRes.matched, 0U, 0U, 0U, 0U};
    } else {
        vRes = VisionAnalyzer::AnalyzeCompiledRoi(roi, snap, explicitTemplatePtr, patch,
                                                  sx, sy, armed, rts.vision, outLoupeMask15x15);
        rts.lastResult = vRes;
    }

    if (!armed || suppressed || !patch.valid) {
        rts.consecutiveMatches = 0U;
        rts.publishedMatched   = false;
        rts.reanchorPending    = false;
        rts.reactionPending    = false;
        return;
    }

    const uint32_t reqFrames = (std::max<uint32_t>)(roi.persistenceFrames, 1U);
    if (vRes.matched) {
        if (rts.consecutiveMatches < reqFrames) {
            ++rts.consecutiveMatches;
        }
        if (rts.consecutiveMatches >= reqFrames && !rts.publishedMatched) {
            auto publishNow = [&]() noexcept {
                rts.reactionPending  = false;
                rts.publishedMatched = true;
                ++rts.triggersFired;
                if (roi.matchMode == mask::rules::RoiMatchMode::ColorChange &&
                    !isContinuousHoldRule &&
                    !rts.reanchorPending) {
                    uint64_t reanchorDelayUs = kMinColorChangedReanchorUs;
                    if (ruleCooldownUs > 0ULL && ruleCooldownUs < 80'000ULL) {
                        reanchorDelayUs = (std::max<uint64_t>)(15'000ULL, ruleCooldownUs / 2ULL);
                    }
                    rts.reanchorPending = true;
                    rts.reanchorAtUs    = evalUs + reanchorDelayUs;
                }
            };

            const uint64_t delayUs = roi.reactionDelayUs;
            const uint64_t jitUs   = roi.reactionJitterUs;
            if (delayUs == 0ULL && jitUs == 0ULL) {
                publishNow();
            } else if (!rts.reactionPending) {
                uint64_t chosenUs = delayUs;
                if (jitUs > 0ULL) {
                    const uint64_t lo   = (delayUs > jitUs) ? (delayUs - jitUs) : 0ULL;
                    const uint64_t hi   = delayUs + jitUs;
                    const uint64_t span = (hi >= lo) ? (hi - lo + 1ULL) : 1ULL;
                    chosenUs            = lo + (NextReactionPrng(rts.prngState) % span);
                }
                // The delay counts from when the frame was shown, not from when it had been read back.
                const uint64_t shownUs = (rts.frameUs != 0ULL && rts.frameUs <= evalUs && evalUs - rts.frameUs < 50'000ULL)
                    ? rts.frameUs : evalUs;
                if (shownUs + chosenUs <= evalUs) {
                    publishNow();
                } else {
                    rts.reactionPending  = true;
                    rts.reactionFireAtUs = shownUs + chosenUs;
                }
            } else if (evalUs >= rts.reactionFireAtUs) {
                publishNow();
            }
        }
    } else {
        rts.consecutiveMatches = 0U;
        rts.publishedMatched   = false;
        rts.reactionPending    = false;
    }
}

} // namespace mask::triggers::pixel_internal

namespace mask::triggers {

using namespace pixel_internal;

// =====================================================================================
//  Color Conversion, Multi-Zone Evaluator & Screen Template Helpers
// =====================================================================================

void PixelTriggerEngine::RgbToHsv(
    uint8_t r,
    uint8_t g,
    uint8_t b,
    float& outH,
    float& outS,
    float& outV
) noexcept {
    const HsvLut& lut = GetHsvLut();
    const uint8_t maxC = (std::max)(r, (std::max)(g, b));
    const uint8_t minC = (std::min)(r, (std::min)(g, b));
    const uint8_t delta = static_cast<uint8_t>(maxC - minC);

    outV = lut.valScale100[maxC];
    if (maxC == 0U) {
        outS = 0.0f;
        outH = 0.0f;
        return;
    }

    outS = static_cast<float>(delta) * lut.invMax100[maxC];
    if (delta == 0U) {
        outH = 0.0f;
        return;
    }

    float h = 0.0f;
    if (maxC == r) {
        h = static_cast<float>(static_cast<int32_t>(g) - static_cast<int32_t>(b)) * lut.hue60OverDelta[delta];
        if (h < 0.0f) {
            h += 360.0f;
        }
    } else if (maxC == g) {
        h = 120.0f + static_cast<float>(static_cast<int32_t>(b) - static_cast<int32_t>(r)) * lut.hue60OverDelta[delta];
    } else {
        h = 240.0f + static_cast<float>(static_cast<int32_t>(r) - static_cast<int32_t>(g)) * lut.hue60OverDelta[delta];
    }
    if (h >= 360.0f) {
        h -= 360.0f;
    } else if (h < 0.0f) {
        h += 360.0f;
    }
    outH = h;
}

void PixelTriggerEngine::RgbToLab(
    uint8_t r,
    uint8_t g,
    uint8_t b,
    float& outL,
    float& outA,
    float& outB
) noexcept {
    const LabLut& lut = GetLabLut();
    const float xr = lut.xR[r] + lut.xG[g] + lut.xB[b];
    const float yr = lut.yR[r] + lut.yG[g] + lut.yB[b];
    const float zr = lut.zR[r] + lut.zG[g] + lut.zB[b];

    const float fx = lut.EvalF(xr);
    const float fy = lut.EvalF(yr);
    const float fz = lut.EvalF(zr);

    outL = 116.0f * fy - 16.0f;
    outA = 500.0f * (fx - fy);
    outB = 200.0f * (fy - fz);
}

void PixelTriggerEngine::HsvToRgb(
    float hDeg,
    float sPct,
    float vPct,
    uint8_t& outR,
    uint8_t& outG,
    uint8_t& outB
) noexcept {
    const float h = std::isfinite(hDeg) ? WrapHue360(hDeg) : 0.0f;
    const float s = std::isfinite(sPct) ? (std::clamp(sPct, 0.0f, 100.0f) / 100.0f) : 0.0f;
    const float v = std::isfinite(vPct) ? (std::clamp(vPct, 0.0f, 100.0f) / 100.0f) : 0.0f;

    const float c  = v * s;
    const float hh = h / 60.0f;
    const float x  = c * (1.0f - std::fabsf(std::fmod(hh, 2.0f) - 1.0f));
    const float m  = v - c;

    float rf = 0.0f, gf = 0.0f, bf = 0.0f;
    if (hh < 1.0f) {
        rf = c; gf = x; bf = 0.0f;
    } else if (hh < 2.0f) {
        rf = x; gf = c; bf = 0.0f;
    } else if (hh < 3.0f) {
        rf = 0.0f; gf = c; bf = x;
    } else if (hh < 4.0f) {
        rf = 0.0f; gf = x; bf = c;
    } else if (hh < 5.0f) {
        rf = x; gf = 0.0f; bf = c;
    } else {
        rf = c; gf = 0.0f; bf = x;
    }

    outR = static_cast<uint8_t>(std::clamp<long>(std::lround((rf + m) * 255.0f), 0L, 255L));
    outG = static_cast<uint8_t>(std::clamp<long>(std::lround((gf + m) * 255.0f), 0L, 255L));
    outB = static_cast<uint8_t>(std::clamp<long>(std::lround((bf + m) * 255.0f), 0L, 255L));
}

void PixelTriggerEngine::LabToRgb(
    float l,
    float a,
    float b,
    uint8_t& outR,
    uint8_t& outG,
    uint8_t& outB
) noexcept {
    constexpr double kXn    = 0.95047;
    constexpr double kYn    = 1.00000;
    constexpr double kZn    = 1.08883;
    constexpr double kDelta = 6.0 / 29.0;
    constexpr double kKappa = 24389.0 / 27.0;

    const double ld = std::isfinite(l) ? static_cast<double>(l) : 0.0;
    const double ad = std::isfinite(a) ? static_cast<double>(a) : 0.0;
    const double bd = std::isfinite(b) ? static_cast<double>(b) : 0.0;

    const double fy = (ld + 16.0) / 116.0;
    const double fx = fy + ad / 500.0;
    const double fz = fy - bd / 200.0;

    const double xr = (fx > kDelta) ? (fx * fx * fx) : ((116.0 * fx - 16.0) / kKappa);
    const double yr = (ld > 8.0) ? (fy * fy * fy) : (ld / kKappa);
    const double zr = (fz > kDelta) ? (fz * fz * fz) : ((116.0 * fz - 16.0) / kKappa);

    const double x = xr * kXn;
    const double y = yr * kYn;
    const double z = zr * kZn;

    const double rLin =  3.2404542 * x - 1.5371385 * y - 0.4985314 * z;
    const double gLin = -0.9692660 * x + 1.8760108 * y + 0.0415560 * z;
    const double bLin =  0.0556434 * x - 0.2040259 * y + 1.0572252 * z;

    auto toSrgbByte = [](double lin) noexcept -> uint8_t {
        const double c = std::clamp(lin, 0.0, 1.0);
        const double s = (c <= 0.0031308)
            ? (12.92 * c)
            : (1.055 * std::pow(c, 1.0 / 2.4) - 0.055);
        return static_cast<uint8_t>(std::clamp<long>(std::lround(s * 255.0), 0L, 255L));
    };

    outR = toSrgbByte(rLin);
    outG = toSrgbByte(gLin);
    outB = toSrgbByte(bLin);
}

void PixelTriggerEngine::TargetColorToRgb(
    mask::rules::ColorSpaceMode space,
    const float targetColor[3],
    uint8_t& outR,
    uint8_t& outG,
    uint8_t& outB
) noexcept {
    if (targetColor == nullptr) {
        outR = 0U;
        outG = 0U;
        outB = 0U;
        return;
    }
    switch (space) {
        case mask::rules::ColorSpaceMode::Hsv:
            HsvToRgb(targetColor[0], targetColor[1], targetColor[2], outR, outG, outB);
            break;
        case mask::rules::ColorSpaceMode::CieLab:
            LabToRgb(targetColor[0], targetColor[1], targetColor[2], outR, outG, outB);
            break;
        case mask::rules::ColorSpaceMode::Rgb:
        default: {
            auto clampByte = [](float v) noexcept -> uint8_t {
                if (!std::isfinite(v)) {
                    return 0U;
                }
                return static_cast<uint8_t>(std::clamp<long>(std::lround(v), 0L, 255L));
            };
            outR = clampByte(targetColor[0]);
            outG = clampByte(targetColor[1]);
            outB = clampByte(targetColor[2]);
            break;
        }
    }
}

void PixelTriggerEngine::RgbToTargetColor(
    mask::rules::ColorSpaceMode space,
    uint8_t r,
    uint8_t g,
    uint8_t b,
    float outColor[3]
) noexcept {
    if (outColor == nullptr) {
        return;
    }
    switch (space) {
        case mask::rules::ColorSpaceMode::Hsv:
            RgbToHsv(r, g, b, outColor[0], outColor[1], outColor[2]);
            break;
        case mask::rules::ColorSpaceMode::CieLab:
            RgbToLab(r, g, b, outColor[0], outColor[1], outColor[2]);
            break;
        case mask::rules::ColorSpaceMode::Rgb:
        default:
            outColor[0] = static_cast<float>(r);
            outColor[1] = static_cast<float>(g);
            outColor[2] = static_cast<float>(b);
            break;
    }
}

void PixelTriggerEngine::ConvertTargetColorSpace(
    mask::rules::ColorSpaceMode fromSpace,
    mask::rules::ColorSpaceMode toSpace,
    float inOutColor[3],
    float inOutTolerance[3]
) noexcept {
    if (fromSpace == toSpace) {
        return;
    }
    if (inOutColor != nullptr) {
        uint8_t r = 0U, g = 0U, b = 0U;
        TargetColorToRgb(fromSpace, inOutColor, r, g, b);
        RgbToTargetColor(toSpace, r, g, b, inOutColor);
    }
    if (inOutTolerance != nullptr) {
        float frac = 0.0f;
        switch (fromSpace) {
            case mask::rules::ColorSpaceMode::Hsv: {
                const float f0 = std::clamp(inOutTolerance[0] / 180.0f, 0.0f, 1.0f);
                const float f1 = std::clamp(inOutTolerance[1] / 100.0f, 0.0f, 1.0f);
                const float f2 = std::clamp(inOutTolerance[2] / 100.0f, 0.0f, 1.0f);
                frac = (f0 + f1 + f2) / 3.0f;
                break;
            }
            case mask::rules::ColorSpaceMode::CieLab:
                frac = std::clamp(inOutTolerance[0] / 100.0f, 0.0f, 1.0f);
                break;
            case mask::rules::ColorSpaceMode::Rgb:
            default: {
                const float f0 = std::clamp(inOutTolerance[0] / 255.0f, 0.0f, 1.0f);
                const float f1 = std::clamp(inOutTolerance[1] / 255.0f, 0.0f, 1.0f);
                const float f2 = std::clamp(inOutTolerance[2] / 255.0f, 0.0f, 1.0f);
                frac = (f0 + f1 + f2) / 3.0f;
                break;
            }
        }
        switch (toSpace) {
            case mask::rules::ColorSpaceMode::Hsv:
                inOutTolerance[0] = std::clamp(frac * 180.0f, 0.0f, 180.0f);
                inOutTolerance[1] = std::clamp(frac * 100.0f, 0.0f, 100.0f);
                inOutTolerance[2] = std::clamp(frac * 100.0f, 0.0f, 100.0f);
                break;
            case mask::rules::ColorSpaceMode::CieLab: {
                const float de = std::clamp(frac * 100.0f, 0.0f, 100.0f);
                inOutTolerance[0] = de;
                inOutTolerance[1] = de;
                inOutTolerance[2] = de;
                break;
            }
            case mask::rules::ColorSpaceMode::Rgb:
            default: {
                const float rgbTol = std::clamp(frac * 255.0f, 0.0f, 255.0f);
                inOutTolerance[0] = rgbTol;
                inOutTolerance[1] = rgbTol;
                inOutTolerance[2] = rgbTol;
                break;
            }
        }
    }
}

float PixelTriggerEngine::ComputeHueCircularDeltaDeg(float h1Deg, float h2Deg) noexcept {
    const float a = WrapHue360(h1Deg);
    const float b = WrapHue360(h2Deg);
    return HueDiffWrapped(a, b);
}

float PixelTriggerEngine::ComputeLabDeltaE(
    float l1, float a1, float b1,
    float l2, float a2, float b2
) noexcept {
    const float dL = l1 - l2;
    const float da = a1 - a2;
    const float db = b1 - b2;
    return std::sqrt(dL * dL + da * da + db * db);
}

uint8_t PixelTriggerEngine::RgbToGrayscale(uint8_t r, uint8_t g, uint8_t b) noexcept {
    const uint32_t y = (77U * static_cast<uint32_t>(r) +
                        150U * static_cast<uint32_t>(g) +
                        29U * static_cast<uint32_t>(b) + 128U) >> 8U;
    return static_cast<uint8_t>(y > 255U ? 255U : y);
}

} // namespace mask::triggers
