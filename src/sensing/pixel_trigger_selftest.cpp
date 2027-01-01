// Offline self-tests and the --self-test vision benchmark for PixelTriggerEngine.
// Split from pixel_trigger_engine.cpp: test-only code, kept out of the runtime parts.

#include "pixel_trigger_internal.hpp"

namespace mask::triggers {

using namespace pixel_internal;

bool RunVisionBenchmark() noexcept {
    PixelPatch patch{};
    patch.valid = true;
    patch.width = patch.height = kPatchSize;
    mask::runtime::CompiledScreenRoi roi{};
    roi.matchMode = mask::rules::RoiMatchMode::ColorMatch;
    roi.colorSpace = mask::rules::ColorSpaceMode::Rgb;
    roi.matchRule = mask::core::ColorTriggerMatchRule::AnyPixel;
    roi.targetColor[0] = 240;
    roi.targetColor[1] = 64;
    roi.targetColor[2] = 32;
    for (auto& t : roi.tolerance) t = 3;
    LARGE_INTEGER freq{}, start{}, end{};
    QueryPerformanceFrequency(&freq);
    for (int r : {0, 3, 7, 15}) {
        CompiledRoiRuntime rt{};
        roi.radiusPx = static_cast<uint8_t>(r);
        const int n = r == 0 ? 500000 : (r == 15 ? 10000 : 50000);
        const auto last = (15 + r) * kPatchSize + 15 + r;
        uint32_t hits = 0;
        QueryPerformanceCounter(&start);
        for (int i = 0; i < n; ++i) {
            patch.pixels[last] = (i & 1) ? 0xffef4021U : 0xffe04020U;
            EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rt, patch, 15, 15, true,
                                    false, false, 0, i, nullptr);
            hits += rt.publishedMatched;
        }
        QueryPerformanceCounter(&end);
        patch.pixels[last] = 0;
        if (hits != static_cast<uint32_t>(n / 2)) return false;
        std::printf("  RGB %dx%d mixed hit/miss: %.2f ns/scan\n", 2*r+1, 2*r+1,
                    1e9 * (end.QuadPart - start.QuadPart) / freq.QuadPart / n);
    }
    // Time the real desktop readback separately. Discard the sample
    // immediately and never publish it to an action or write pixel data.
    std::array<MonitorInfoEntry,8> monitors{};
    if (PixelTriggerEngine::EnumerateMonitors(monitors) > 0) {
        const auto& monitor = monitors[0];
        const int x = monitor.left + monitor.width/2, y = monitor.top + monitor.height/2;
        DxgiDesktopCapture dxgi;
        GdiRoiCapture gdi;
        std::array<double, 32> samples{};
        size_t n = 0;
        for (unsigned i = 0; i < 48 && n < samples.size(); ++i) {
            size_t slot{};
            const auto status = dxgi.AcquireMonitorFrame(monitor, QueryMonotonicUs(), 4, slot);
            if (status == DxgiDesktopCapture::AcquireStatus::WaitTimeout) continue;
            if (status != DxgiDesktopCapture::AcquireStatus::FrameReady) break;
            QueryPerformanceCounter(&start);
            const bool ok = dxgi.CopyRoiFromAcquiredFrame(slot,x,y,1,1,patch);
            dxgi.ReleaseAcquiredFrame(slot);
            QueryPerformanceCounter(&end);
            if (ok) samples[n++] = 1e6 * (end.QuadPart-start.QuadPart) / freq.QuadPart;
        }
        const bool useDxgi = n != 0;
        if (!useDxgi) {
            for (size_t i = 0; i < samples.size(); ++i) {
                QueryPerformanceCounter(&start);
                if (!gdi.CaptureRect(x,y,1,1,patch.pixels)) break;
                QueryPerformanceCounter(&end);
                samples[n++] = 1e6 * (end.QuadPart-start.QuadPart) / freq.QuadPart;
            }
        }
        if (!useDxgi && n) {
            std::array<PixelPatch, 4> targets{};
            std::array<DxgiDesktopCapture::RoiCopyRequest,4> group{};
            for (int j = 0; j < 4; ++j)
                group[j] = {x+j*3, y+j*2, 1, 1, 0, &targets[j]};
            double elapsed[2]{};
            for (int rep = 0; rep < 6; ++rep) {
                for (int grouped = 0; grouped <= 1; ++grouped) {
                    QueryPerformanceCounter(&start);
                    if (grouped) {
                        if (!CaptureGdiBatch(gdi, group.data(), group.size())) return false;
                    } else {
                        for (const auto& job : group) if (!CaptureGdiBatch(gdi, &job, 1)) return false;
                    }
                    QueryPerformanceCounter(&end);
                    elapsed[grouped] += 1e6 * (end.QuadPart-start.QuadPart) / freq.QuadPart / 6;
                }
            }
            std::printf("  Four nearby GDI reads: %.2f us separate, %.2f us grouped\n",elapsed[0],elapsed[1]);
        }
        if (n) {
            std::sort(samples.begin(), samples.begin()+n);
            std::printf("  Desktop 1x1 %s readback: %.2f us median (%zu samples, excludes frame wait)\n",
                        useDxgi ? "DXGI" : "GDI", samples[n/2], n);
        } else std::printf("  Desktop readback unavailable.\n");
    }
    return true;
}

// =====================================================================================
//  Self-Tests (Legacy + Schema v3 HSV / CIELAB / TemplateSad / MultiZone / Anchors)
// =====================================================================================

bool PixelTriggerEngine::RunTriggerSelfTest(double& outAvgUs) noexcept {
    if (!RunAvx2ChecksSelfTest()) return false;
    // Overlap, negative virtual desktop coordinates, disjoint tiles and
    // independent monitors. Every output must retain its own pixel origin.
    {
        struct Gradient {
            int reads{};
            bool CaptureRect(int left, int top, int w, int h, uint32_t* pixels) noexcept {
                ++reads;
                if (w > kPatchSize || h > kPatchSize) return false;
                for (int y=0; y<h; ++y) for (int x=0; x<w; ++x)
                    pixels[y*kPatchSize+x] = static_cast<uint32_t>(left+x+1024*(top+y));
                return true;
            }
        } source;
        std::array<PixelPatch,4> targets{};
        DxgiDesktopCapture::RoiCopyRequest jobs[] = {
            {-8, 3, 4, 4, 0, &targets[0]}, {-16, -4, 32, 32, 0, &targets[1]},
            {16, 4, 1, 1, 0, &targets[2]}, {17, 4, 1, 1, 1, &targets[3]}
        };
        if (!CaptureGdiBatch(source, jobs, std::size(jobs)) || source.reads != 3) return false;
        for (const auto& job : jobs) {
            for (int y=job.screenTop; y<job.screenTop+job.reqHeight; ++y)
                for (int x=job.screenLeft; x<job.screenLeft+job.reqWidth; ++x)
                    if (job.outPatch->SampleClamped(x,y) != static_cast<uint32_t>(x+1024*y)) return false;
        }
    }
    // Differential coverage for packed bounds, alpha bytes, clipped rows,
    // fractional target/tolerance values and every SIMD tail width.
    {
        PixelPatch patch{};
        patch.valid = true;
        uint64_t seed = 773123;
        VisionAnalyzer::VisionState state{};
        for (auto& px : patch.pixels) px = static_cast<uint32_t>(NextReactionPrng(seed));
        for (int test = 0; test < 128; ++test) {
            mask::core::ColorTriggerConfig cfg{};
            cfg.r = static_cast<uint8_t>(NextReactionPrng(seed));
            cfg.g = static_cast<uint8_t>(NextReactionPrng(seed));
            cfg.b = static_cast<uint8_t>(NextReactionPrng(seed));
            cfg.tolerance = static_cast<uint8_t>(test*2);
            uint8_t mask[225]{};
            const auto result = VisionAnalyzer::AnalyzeRgbLoupe(cfg, patch.pixels, mask);
            uint32_t red = 0, green = 0, blue = 0, best = 255;
            for (int j = 0; j < 225; ++j) {
                const auto px = patch.pixels[(j/15)*kPatchSize + j%15];
                const auto r = static_cast<uint8_t>(px >> 16);
                const auto g = static_cast<uint8_t>(px >> 8);
                const auto b = static_cast<uint8_t>(px);
                red += r; green += g; blue += b;
                const auto d = VisionAnalyzer::ChebyshevDelta(r,g,b,cfg.r,cfg.g,cfg.b);
                best = (std::min)(best,d);
                if (mask[j] != (d <= cfg.tolerance ? 3 : 1)) return false;
            }
            if (result.delta != best || result.matched != (best <= cfg.tolerance) ||
                result.sampledR != (red+112)/225 || result.sampledG != (green+112)/225 ||
                result.sampledB != (blue+112)/225) return false;
        }
        for (int i = 0; i < 4096; ++i) {
            mask::runtime::CompiledScreenRoi roi{};
            roi.radiusPx = static_cast<uint8_t>(i % 16);
            patch.width = 1 + static_cast<int>(NextReactionPrng(seed) % 32);
            patch.height = 1 + static_cast<int>(NextReactionPrng(seed) % 32);
            const int x = static_cast<int>(NextReactionPrng(seed) % patch.width);
            const int y = static_cast<int>(NextReactionPrng(seed) % patch.height);
            for (int c = 0; c < 3; ++c) {
                roi.targetColor[c] = static_cast<float>(NextReactionPrng(seed) % 512) * .5f;
                roi.tolerance[c] = static_cast<float>(NextReactionPrng(seed) % 120) * .5f;
            }
            RgbWindow window{};
            window.Prepare(roi);
            const auto ref = VisionAnalyzer::AnalyzeCompiledRoi(roi, nullptr, nullptr, patch, x, y, true, state);
            if (window.Matches(patch, x, y, roi.radiusPx) != ref.matched) return false;
        }
    }

    outAvgUs = 0.0;
    auto rtPtr = std::make_unique<TriggerRuntime>();
    if (!rtPtr) {
        return false;
    }
    auto& rt = *rtPtr;

    PixelPatch patch{};
    patch.originScreenX = 0;
    patch.originScreenY = 0;
    patch.width         = kPatchSize;
    patch.height        = kPatchSize;
    patch.valid         = true;

    auto packRgb = [](uint8_t r, uint8_t g, uint8_t b) noexcept -> uint32_t {
        return (static_cast<uint32_t>(r) << 16) |
               (static_cast<uint32_t>(g) << 8)  |
               static_cast<uint32_t>(b);
    };
    auto fillPatch = [&](uint8_t r, uint8_t g, uint8_t b) noexcept {
        const uint32_t c = packRgb(r, g, b);
        for (auto& px : patch.pixels) {
            px = c;
        }
    };
    auto setPixel = [&](int32_t x, int32_t y, uint8_t r, uint8_t g, uint8_t b) noexcept {
        if (x >= 0 && x < kPatchSize && y >= 0 && y < kPatchSize) {
            patch.pixels[static_cast<size_t>(y * kPatchSize + x)] = packRgb(r, g, b);
        }
    };

    // ---- Case 1: Legacy RGB MatchColor 1px hit, Chebyshev boundary, ZoneAverage ----
    {
        rt = TriggerRuntime{};
        mask::core::ColorTriggerConfig cfg{};
        cfg.mode         = static_cast<uint8_t>(mask::core::ColorTriggerMode::MatchColor);
        cfg.r            = 240U;
        cfg.g            = 20U;
        cfg.b            = 20U;
        cfg.tolerance    = 20U;
        cfg.sampleRadius = 2U;
        mask::core::SetTriggerMatchRule(cfg, mask::core::ColorTriggerMatchRule::AnyPixel);

        fillPatch(10U, 10U, 10U);
        uint8_t loupeMask[VisionAnalyzer::kGridCount]{};
        if (VisionAnalyzer::AnalyzeRoi(cfg, patch, 16, 16, true, rt.vision, loupeMask).matched) {
            return false;
        }

        setPixel(14, 14, 220U, 40U, 20U);
        const auto hitRes = VisionAnalyzer::AnalyzeRoi(cfg, patch, 16, 16, true, rt.vision, loupeMask);
        if (!hitRes.matched || hitRes.delta != 20U) {
            return false;
        }
        if (loupeMask[5 * 15 + 5] != 3U || loupeMask[7 * 15 + 7] != 1U || loupeMask[0] != 0U) {
            return false;
        }

        setPixel(14, 14, 219U, 20U, 20U);
        const auto missRes = VisionAnalyzer::AnalyzeRoi(cfg, patch, 16, 16, true, rt.vision, loupeMask);
        if (missRes.matched || missRes.delta != 21U) {
            return false;
        }

        cfg.r            = 200U;
        cfg.g            = 100U;
        cfg.b            = 50U;
        cfg.tolerance    = 10U;
        cfg.sampleRadius = 1U;
        fillPatch(0U, 0U, 0U);
        setPixel(16, 16, 200U, 100U, 50U);

        mask::core::SetTriggerMatchRule(cfg, mask::core::ColorTriggerMatchRule::AnyPixel);
        if (!VisionAnalyzer::AnalyzeRoi(cfg, patch, 16, 16, true, rt.vision).matched) {
            return false;
        }

        mask::core::SetTriggerMatchRule(cfg, mask::core::ColorTriggerMatchRule::ZoneAverage);
        if (VisionAnalyzer::AnalyzeRoi(cfg, patch, 16, 16, true, rt.vision).matched) {
            return false;
        }

        fillPatch(210U, 90U, 60U);
        const auto avgHit = VisionAnalyzer::AnalyzeRoi(cfg, patch, 16, 16, true, rt.vision, loupeMask);
        if (!avgHit.matched || avgHit.delta != 10U || loupeMask[7 * 15 + 7] != 3U) {
            return false;
        }

        fillPatch(211U, 100U, 50U);
        if (VisionAnalyzer::AnalyzeRoi(cfg, patch, 16, 16, true, rt.vision).matched) {
            return false;
        }
    }

    // ---- Case 2: ColorChanged zero-spam + reanchor + HoldKey ----
    for (const uint32_t testCooldownMs : { 80U, 0U }) {
        rt = TriggerRuntime{};
        mask::core::ColorTriggerConfig cfg{};
        cfg.mode         = static_cast<uint8_t>(mask::core::ColorTriggerMode::ColorChanged);
        cfg.actionKind   = static_cast<uint8_t>(mask::core::ColorTriggerActionKind::ClickKey);
        cfg.actionVk     = mask::core::kVkLeftButton;
        cfg.tolerance    = 20U;
        cfg.sampleRadius = 2U;
        cfg.delayMs      = 0U;
        cfg.cooldownMs   = testCooldownMs;
        mask::core::SetTriggerMatchRule(cfg, mask::core::ColorTriggerMatchRule::AnyPixel);

        uint32_t fireEvents    = 0U;
        uint32_t releaseEvents = 0U;
        auto onFire = [&](const mask::core::ColorTriggerConfig&, TriggerRuntime&) noexcept -> bool {
            ++fireEvents;
            return true;
        };
        auto onRelease = [&](TriggerRuntime& r) noexcept {
            ++releaseEvents;
            r.isHoldingKey = false;
            r.heldVk       = 0U;
        };

        fillPatch(20U, 40U, 200U);
        const auto f0 = EvaluateTriggerSlot(
            cfg, rt, patch, 16, 16, true, false, 0ULL, nullptr, onFire, onRelease);
        if (f0.matched || fireEvents != 0U || !rt.vision.hasBaseline) {
            return false;
        }

        fillPatch(20U, 55U, 200U);
        const auto f1 = EvaluateTriggerSlot(
            cfg, rt, patch, 16, 16, true, false, 1'000ULL, nullptr, onFire, onRelease);
        if (f1.matched || fireEvents != 0U) {
            return false;
        }

        setPixel(15, 17, 240U, 40U, 40U);
        const auto f2 = EvaluateTriggerSlot(
            cfg, rt, patch, 16, 16, true, false, 2'000ULL, nullptr, onFire, onRelease);
        if (!f2.matched || fireEvents != 1U || rt.triggersFired != 1ULL) {
            return false;
        }

        uint64_t tUs = 3'000ULL;
        for (int f = 0; f < 50; ++f) {
            EvaluateTriggerSlot(
                cfg, rt, patch, 16, 16, true, false, tUs, nullptr, onFire, onRelease);
            if (fireEvents != 1U) {
                return false;
            }
            tUs += 900ULL;
        }

        const uint64_t reanchorUs = 2'000ULL + (std::max<uint64_t>)(
            static_cast<uint64_t>(testCooldownMs) * 1000ULL, kMinColorChangedReanchorUs);
        const auto fReanchor = EvaluateTriggerSlot(
            cfg, rt, patch, 16, 16, true, false, reanchorUs, nullptr, onFire, onRelease);
        if (fReanchor.matched || fireEvents != 1U) {
            return false;
        }

        for (int f = 0; f < 10; ++f) {
            const auto fSteady = EvaluateTriggerSlot(
                cfg, rt, patch, 16, 16, true, false, reanchorUs + static_cast<uint64_t>(f + 1) * 1'000ULL,
                nullptr, onFire, onRelease);
            if (fSteady.matched || fireEvents != 1U) {
                return false;
            }
        }

        fillPatch(40U, 230U, 40U);
        const auto fNext = EvaluateTriggerSlot(
            cfg, rt, patch, 16, 16, true, false, reanchorUs + 20'000ULL, nullptr, onFire, onRelease);
        if (!fNext.matched || fireEvents != 2U || releaseEvents != 0U) {
            return false;
        }
    }

    // ---- Case 3: HoldKey + ColorChanged zero-reanchor while held ----
    {
        rt = TriggerRuntime{};
        mask::core::ColorTriggerConfig cfg{};
        cfg.mode         = static_cast<uint8_t>(mask::core::ColorTriggerMode::ColorChanged);
        cfg.actionKind   = static_cast<uint8_t>(mask::core::ColorTriggerActionKind::HoldKey);
        cfg.actionVk     = 'F';
        cfg.tolerance    = 20U;
        cfg.sampleRadius = 1U;
        cfg.cooldownMs   = 50U;

        uint32_t downCount = 0U, upCount = 0U;
        auto onFire = [&](const mask::core::ColorTriggerConfig& c, TriggerRuntime& r) noexcept -> bool {
            r.isHoldingKey = true;
            r.heldVk       = static_cast<uint16_t>(c.actionVk & 0xFFU);
            ++downCount;
            return true;
        };
        auto onRelease = [&](TriggerRuntime& r) noexcept {
            if (r.isHoldingKey) {
                r.isHoldingKey = false;
                r.heldVk       = 0U;
                ++upCount;
            }
        };

        fillPatch(20U, 40U, 200U);
        (void)EvaluateTriggerSlot(cfg, rt, patch, 16, 16, true, false, 0ULL, nullptr, onFire, onRelease);
        fillPatch(240U, 40U, 40U);
        (void)EvaluateTriggerSlot(cfg, rt, patch, 16, 16, true, false, 1'000ULL, nullptr, onFire, onRelease);
        if (downCount != 1U || upCount != 0U || !rt.isHoldingKey) {
            return false;
        }
        for (int f = 0; f < 60; ++f) {
            (void)EvaluateTriggerSlot(cfg, rt, patch, 16, 16, true, false,
                                      2'000ULL + static_cast<uint64_t>(f) * 2'000ULL, nullptr, onFire, onRelease);
            if (downCount != 1U || upCount != 0U || !rt.isHoldingKey) {
                return false;
            }
        }
        fillPatch(25U, 45U, 205U);
        (void)EvaluateTriggerSlot(cfg, rt, patch, 16, 16, true, false, 205'000ULL, nullptr, onFire, onRelease);
        if (downCount != 1U || upCount != 1U || rt.isHoldingKey) {
            return false;
        }
    }

    // ---- Case 4: HSV Circular Hue Wrap (355 deg vs 2 deg) & Independent H/S/V Tolerances ----
    {
        if (std::fabsf(ComputeHueCircularDeltaDeg(355.0f, 2.0f) - 7.0f) > 0.01f ||
            std::fabsf(ComputeHueCircularDeltaDeg(2.0f, 355.0f) - 7.0f) > 0.01f) {
            return false;
        }

        // RGB(255, 0, 21) -> Hue ~ 355.06 deg, S=100, V=100
        // RGB(255, 9, 0)  -> Hue ~ 2.12 deg,  S=100, V=100 (delta H ~ 7.06 deg across 360->0 boundary!)
        float h355 = 0.0f, s355 = 0.0f, v355 = 0.0f;
        RgbToHsv(255U, 0U, 21U, h355, s355, v355);
        if (h355 < 354.0f || h355 > 356.0f || s355 < 99.5f || v355 < 99.5f) {
            return false;
        }

        mask::runtime::CompiledScreenRoi roi{};
        roi.colorSpace     = mask::rules::ColorSpaceMode::Hsv;
        roi.matchMode      = mask::rules::RoiMatchMode::ColorMatch;
        roi.matchRule      = mask::core::ColorTriggerMatchRule::AnyPixel;
        roi.radiusPx       = 1U;
        roi.targetColor[0] = 355.0f;
        roi.targetColor[1] = 100.0f;
        roi.targetColor[2] = 100.0f;
        roi.tolerance[0]   = 10.0f; // H tol = 10 deg
        roi.tolerance[1]   = 15.0f; // S tol = 15%
        roi.tolerance[2]   = 15.0f; // V tol = 15%

        VisionAnalyzer::VisionState vs{};
        fillPatch(0U, 0U, 0U);
        setPixel(16, 16, 255U, 9U, 0U); // ~2.1 deg -> circular delta from 355 is ~7.1 deg <= 10 deg!
        const auto wrapHit = VisionAnalyzer::AnalyzeCompiledRoi(roi, nullptr, nullptr, patch, 16, 16, true, vs);
        if (!wrapHit.matched) {
            return false;
        }

        // Tight H tolerance = 5 deg -> 7.1 deg MUST NOT match
        roi.tolerance[0] = 5.0f;
        if (VisionAnalyzer::AnalyzeCompiledRoi(roi, nullptr, nullptr, patch, 16, 16, true, vs).matched) {
            return false;
        }

        // Independent S / V tolerance rejection even when Hue is identical (2 deg, but dimmed V=40% or washed S=50%)
        roi.tolerance[0] = 10.0f;
        setPixel(16, 16, 102U, 4U, 0U); // Hue ~ 2.3 deg, S ~ 96%, V ~ 40% -> dV=60 > tol2=15!
        if (VisionAnalyzer::AnalyzeCompiledRoi(roi, nullptr, nullptr, patch, 16, 16, true, vs).matched) {
            return false;
        }
        setPixel(16, 16, 255U, 130U, 128U); // Hue ~ 1 deg, S ~ 49.8%, V=100% -> dS=50 > tol1=15!
        if (VisionAnalyzer::AnalyzeCompiledRoi(roi, nullptr, nullptr, patch, 16, 16, true, vs).matched) {
            return false;
        }
    }

    // ---- Case 5: CIELAB LUT Delta-E Lighting Shift Robustness (Shadow & Bloom) ----
    {
        float tL = 0.0f, tA = 0.0f, tB = 0.0f;
        RgbToLab(220U, 40U, 40U, tL, tA, tB);

        mask::runtime::CompiledScreenRoi labRoi{};
        labRoi.colorSpace     = mask::rules::ColorSpaceMode::CieLab;
        labRoi.matchMode      = mask::rules::RoiMatchMode::ColorMatch;
        labRoi.matchRule      = mask::core::ColorTriggerMatchRule::ZoneAverage;
        labRoi.radiusPx       = 1U;
        labRoi.targetColor[0] = tL;
        labRoi.targetColor[1] = tA;
        labRoi.targetColor[2] = tB;
        labRoi.tolerance[0]   = 16.0f; // Delta-E <= 16

        mask::runtime::CompiledScreenRoi rgbRoi{};
        rgbRoi.colorSpace     = mask::rules::ColorSpaceMode::Rgb;
        rgbRoi.matchMode      = mask::rules::RoiMatchMode::ColorMatch;
        rgbRoi.matchRule      = mask::core::ColorTriggerMatchRule::ZoneAverage;
        rgbRoi.radiusPx       = 1U;
        rgbRoi.targetColor[0] = 220.0f;
        rgbRoi.targetColor[1] = 40.0f;
        rgbRoi.targetColor[2] = 40.0f;
        rgbRoi.tolerance[0]   = 25.0f;
        rgbRoi.tolerance[1]   = 25.0f;
        rgbRoi.tolerance[2]   = 25.0f;

        VisionAnalyzer::VisionState vsLab{};
        VisionAnalyzer::VisionState vsRgb{};

        // Shadow shift: (220,40,40) -> (185,34,34) (RGB delta = 35 > 25, while Lab dE ~ 12.6 <= 16!)
        fillPatch(185U, 34U, 34U);
        if (VisionAnalyzer::AnalyzeCompiledRoi(rgbRoi, nullptr, nullptr, patch, 16, 16, true, vsRgb).matched) {
            return false;
        }
        if (!VisionAnalyzer::AnalyzeCompiledRoi(labRoi, nullptr, nullptr, patch, 16, 16, true, vsLab).matched) {
            return false;
        }

        // Bloom shift: (220,40,40) -> (255,80,80) (RGB delta = 40 > 25, while Lab dE ~ 14.5 <= 16!)
        fillPatch(255U, 80U, 80U);
        if (VisionAnalyzer::AnalyzeCompiledRoi(rgbRoi, nullptr, nullptr, patch, 16, 16, true, vsRgb).matched) {
            return false;
        }
        if (!VisionAnalyzer::AnalyzeCompiledRoi(labRoi, nullptr, nullptr, patch, 16, 16, true, vsLab).matched) {
            return false;
        }

        // Distinct color: orange (220,120,40) & green (40,180,60) MUST NOT match
        fillPatch(220U, 120U, 40U);
        if (VisionAnalyzer::AnalyzeCompiledRoi(labRoi, nullptr, nullptr, patch, 16, 16, true, vsLab).matched) {
            return false;
        }
        fillPatch(40U, 180U, 60U);
        if (VisionAnalyzer::AnalyzeCompiledRoi(labRoi, nullptr, nullptr, patch, 16, 16, true, vsLab).matched) {
            return false;
        }
    }

    // ---- Case 6: Tiny Template / Icon Matching (16x16 & 32x32 TemplateSad) ----
    {
        auto fillIconPatch = [&](int32_t span, uint8_t shift) noexcept {
            for (int32_t y = 0; y < span; ++y) {
                for (int32_t x = 0; x < span; ++x) {
                    const uint8_t val = static_cast<uint8_t>(((x * 11 + y * 7) % 200) + shift);
                    setPixel(x, y, val, val, val); // R==G==B==val -> RgbToGrayscale == val exact
                }
            }
        };

        // 16x16 template centered at (16, 16) -> crop [8..23] x [8..23]
        fillIconPatch(32, 20U);
        alignas(32) std::array<uint8_t, 256> tpl16{};
        for (int32_t y = 0; y < 16; ++y) {
            for (int32_t x = 0; x < 16; ++x) {
                const uint32_t rgb = patch.SampleClamped(8 + x, 8 + y);
                tpl16[static_cast<size_t>(y * 16 + x)] = RgbToGrayscale(
                    static_cast<uint8_t>((rgb >> 16) & 0xFFU),
                    static_cast<uint8_t>((rgb >> 8) & 0xFFU),
                    static_cast<uint8_t>(rgb & 0xFFU));
            }
        }

        mask::runtime::CompiledScreenRoi roi16{};
        roi16.matchMode         = mask::rules::RoiMatchMode::TemplateSad;
        roi16.templateSize      = 16U;
        roi16.templateByteCount = 256U;
        roi16.tolerance[0]      = 4.0f; // <= 4 mean gray diff

        VisionAnalyzer::VisionState vs{};
        const auto exact16 = VisionAnalyzer::AnalyzeCompiledRoi(
            roi16, nullptr, tpl16.data(), patch, 16, 16, true, vs);
        if (!exact16.matched || exact16.delta != 0U) {
            return false;
        }

        // Small compression noise (+3 gray levels) -> within tolerance 4.0
        fillIconPatch(32, 23U);
        const auto noisy16 = VisionAnalyzer::AnalyzeCompiledRoi(
            roi16, nullptr, tpl16.data(), patch, 16, 16, true, vs);
        if (!noisy16.matched || noisy16.delta != 3U) {
            return false;
        }

        // Larger mismatch (+12 gray levels) -> outside tolerance 4.0
        fillIconPatch(32, 32U);
        const auto miss16 = VisionAnalyzer::AnalyzeCompiledRoi(
            roi16, nullptr, tpl16.data(), patch, 16, 16, true, vs);
        if (miss16.matched || miss16.delta != 12U) {
            return false;
        }

        // 32x32 template centered at (16, 16) -> crop [0..31] x [0..31]
        fillIconPatch(32, 10U);
        alignas(32) std::array<uint8_t, 1024> tpl32{};
        for (int32_t y = 0; y < 32; ++y) {
            for (int32_t x = 0; x < 32; ++x) {
                const uint32_t rgb = patch.SampleClamped(x, y);
                tpl32[static_cast<size_t>(y * 32 + x)] = RgbToGrayscale(
                    static_cast<uint8_t>((rgb >> 16) & 0xFFU),
                    static_cast<uint8_t>((rgb >> 8) & 0xFFU),
                    static_cast<uint8_t>(rgb & 0xFFU));
            }
        }

        mask::runtime::CompiledScreenRoi roi32{};
        roi32.matchMode         = mask::rules::RoiMatchMode::TemplateSad;
        roi32.templateSize      = 32U;
        roi32.templateByteCount = 1024U;
        roi32.tolerance[0]      = 5.0f;

        if (!VisionAnalyzer::AnalyzeCompiledRoi(roi32, nullptr, tpl32.data(), patch, 16, 16, true, vs).matched) {
            return false;
        }
        // Raw total SAD threshold (> 255): 1024 * 4 = 4096
        fillIconPatch(32, 13U); // SAD = 3 * 1024 = 3072
        roi32.tolerance[0] = 4096.0f;
        const auto rawHit32 = VisionAnalyzer::AnalyzeCompiledRoi(
            roi32, nullptr, tpl32.data(), patch, 16, 16, true, vs);
        if (!rawHit32.matched || rawHit32.delta != 3072U) {
            return false;
        }
        roi32.tolerance[0] = 2000.0f;
        if (VisionAnalyzer::AnalyzeCompiledRoi(roi32, nullptr, tpl32.data(), patch, 16, 16, true, vs).matched) {
            return false;
        }
    }

    // ---- Case 7: Frame Persistence Debounce (N consecutive frames) & Compiled ColorChange zero-spam ----
    {
        mask::runtime::CompiledScreenRoi roi{};
        roi.colorSpace        = mask::rules::ColorSpaceMode::Rgb;
        roi.matchMode         = mask::rules::RoiMatchMode::ColorMatch;
        roi.matchRule         = mask::core::ColorTriggerMatchRule::AnyPixel;
        roi.radiusPx          = 1U;
        roi.targetColor[0]    = 250.0f;
        roi.targetColor[1]    = 30.0f;
        roi.targetColor[2]    = 30.0f;
        roi.tolerance[0]      = 10.0f;
        roi.tolerance[1]      = 10.0f;
        roi.tolerance[2]      = 10.0f;
        roi.persistenceFrames = 3U;

        CompiledRoiRuntime rts{};
        fillPatch(250U, 30U, 30U);
        EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rts, patch, 16, 16, true, false, false, 0ULL, 1000ULL, nullptr);
        if (rts.publishedMatched || rts.consecutiveMatches != 1U) return false;
        EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rts, patch, 16, 16, true, false, false, 0ULL, 2000ULL, nullptr);
        if (rts.publishedMatched || rts.consecutiveMatches != 2U) return false;
        // Drop before reaching 3 -> resets streak
        fillPatch(0U, 0U, 0U);
        EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rts, patch, 16, 16, true, false, false, 0ULL, 3000ULL, nullptr);
        if (rts.publishedMatched || rts.consecutiveMatches != 0U) return false;

        fillPatch(250U, 30U, 30U);
        EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rts, patch, 16, 16, true, false, false, 0ULL, 4000ULL, nullptr);
        EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rts, patch, 16, 16, true, false, false, 0ULL, 5000ULL, nullptr);
        if (rts.publishedMatched) return false;
        EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rts, patch, 16, 16, true, false, false, 0ULL, 6000ULL, nullptr);
        if (!rts.publishedMatched || rts.triggersFired != 1ULL) return false;

        // Compiled ColorChange zero-spam: 1 trigger per change, re-anchors after 50ms
        roi.matchMode         = mask::rules::RoiMatchMode::ColorChange;
        roi.persistenceFrames = 1U;
        roi.tolerance[0] = roi.tolerance[1] = roi.tolerance[2] = 20.0f;
        rts = CompiledRoiRuntime{};
        fillPatch(30U, 40U, 200U);
        EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rts, patch, 16, 16, true, false, false, 80'000ULL, 0ULL, nullptr);
        if (rts.publishedMatched || !rts.vision.hasBaseline) return false;
        fillPatch(240U, 40U, 40U);
        for (int f = 0; f < 30; ++f) {
            EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rts, patch, 16, 16, true, false, false, 80'000ULL,
                                    1'000ULL + static_cast<uint64_t>(f) * 1'000ULL, nullptr);
            if (rts.triggersFired != 1ULL) return false;
        }
        // After 50ms reanchor, resets matched so cooldown expiry won't re-trigger
        EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rts, patch, 16, 16, true, false, false, 80'000ULL, 52'000ULL, nullptr);
        if (rts.publishedMatched || rts.triggersFired != 1ULL) return false;
    }

    // ---- Case 8: Multi-Zone Boolean Logic (AND / OR / NOT across 3 stacked zones) + CompiledSnapshotHolder ----
    {
        using namespace mask::rules;
        using namespace mask::runtime;

        auto makeZoneNode = [](uint8_t r, uint8_t g, uint8_t b, bool invert = false) {
            ConditionNode c{};
            c.kind = ConditionKind::ScreenRoi;
            c.invert = invert;
            c.screenRoi.colorSpace = ColorSpaceMode::Rgb;
            c.screenRoi.matchMode = RoiMatchMode::ColorMatch;
            c.screenRoi.targetColor[0] = static_cast<float>(r);
            c.screenRoi.targetColor[1] = static_cast<float>(g);
            c.screenRoi.targetColor[2] = static_cast<float>(b);
            c.screenRoi.tolerance[0] = c.screenRoi.tolerance[1] = c.screenRoi.tolerance[2] = 5.0f;
            return c;
        };

        RuleProfile prof{};
        prof.EnsureBaseLayer();

        // Rule 0: AND across 3 stacked zones (zone0 && zone1 && !zone2)
        RuleChain rAnd = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
        rAnd.enabled = true;
        rAnd.conditions.op = ConditionGroupOp::And;
        rAnd.conditions.nodes = {
            makeZoneNode(255U, 0U, 0U, false),
            makeZoneNode(0U, 255U, 0U, false),
            makeZoneNode(0U, 0U, 255U, true) // NOT blue
        };

        // Rule 1: OR across 2 stacked zones (zone3 || !zone4)
        RuleChain rOr = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
        rOr.enabled = true;
        rOr.conditions.op = ConditionGroupOp::Or;
        rOr.conditions.nodes = {
            makeZoneNode(255U, 255U, 0U, false),
            makeZoneNode(255U, 0U, 255U, true)
        };
        prof.rules = {rAnd, rOr};

        const auto snap = RuleCompiler::Compile(prof, 42ULL);
        if (!snap || snap->ScreenRoiCount() != 5U || snap->rules.size() != 2U) {
            return false;
        }

        CompiledSnapshotHolder holder{};
        holder.PublishSnapshot(snap);

        // zone0=true, zone1=true, zone2=false (NOT -> true), zone3=false, zone4=true (NOT -> false)
        uint64_t bits[4]{ (1ULL << 0U) | (1ULL << 1U) | (1ULL << 4U), 0ULL, 0ULL, 0ULL };
        holder.PublishScreenRoiStates(snap->generation, bits, 4U);

        if (!EvaluateRuleScreenRoiGroup(*snap, snap->rules[0], holder) ||
            EvaluateRuleScreenRoiGroup(*snap, snap->rules[1], holder)) {
            return false;
        }

        // Set zone2=true -> NOT(zone2)=false -> AND fails; clear zone4 -> NOT(zone4)=true -> OR passes
        holder.SetScreenRoiMatched(snap->generation, 2U, true);
        holder.SetScreenRoiMatched(snap->generation, 4U, false);
        if (EvaluateRuleScreenRoiGroup(*snap, snap->rules[0], holder) ||
            !EvaluateRuleScreenRoiGroup(*snap, snap->rules[1], holder)) {
            return false;
        }
    }

    // ---- Case 9: CursorRelative, ScreenCenter & Fixed Anchoring with Multi-Monitor Clamping ----
    {
        std::array<MonitorInfoEntry, kMaxMonitors> mons{};
        mons[0] = MonitorInfoEntry{0, 0, 1920, 1080, 96, true};
        mons[1] = MonitorInfoEntry{1920, 0, 1920, 1080, 96, false};

        mask::runtime::CompiledScreenRoi roi{};
        roi.anchor  = mask::rules::RoiAnchor::CursorRelative;
        roi.offsetX = -50;
        roi.offsetY = 25;

        int32_t sx = 0, sy = 0;
        uint8_t monIdx = 99U;

        // Cursor at (10, 1060) + (-50, +25) -> (-40, 1085) clamped to monitor 0 -> (0, 1079)
        ResolveCompiledRoiCoords(roi, mons.data(), 2, 10, 1060, true, sx, sy, monIdx);
        if (monIdx != 0U || sx != 0 || sy != 1079) {
            return false;
        }

        // Cursor at (1930, 500) + (+50, -10) -> (1980, 490) on monitor 1
        roi.offsetX = 50;
        roi.offsetY = -10;
        ResolveCompiledRoiCoords(roi, mons.data(), 2, 1930, 500, true, sx, sy, monIdx);
        if (monIdx != 1U || sx != 1980 || sy != 490) {
            return false;
        }

        // Cursor way past right edge of monitor 1 -> clamped to (3839, 1079)
        roi.offsetX = 5000;
        roi.offsetY = 2000;
        ResolveCompiledRoiCoords(roi, mons.data(), 2, 3000, 500, true, sx, sy, monIdx);
        if (monIdx != 1U || sx != 3839 || sy != 1079) {
            return false;
        }

        // ScreenCenter on monitor 1 + offset (-100, +40) -> (2780, 580)
        roi.anchor       = mask::rules::RoiAnchor::ScreenCenter;
        roi.monitorIndex = 1U;
        roi.offsetX      = -100;
        roi.offsetY      = 40;
        ResolveCompiledRoiCoords(roi, mons.data(), 2, 0, 0, false, sx, sy, monIdx);
        if (monIdx != 1U || sx != 2780 || sy != 580) {
            return false;
        }
    }

    // ---- Case 10: AnalyzeRoi 15x15 Speed Benchmark (< 50 us/frame) ----
    {
        rt = TriggerRuntime{};
        mask::core::ColorTriggerConfig cfg{};
        cfg.mode         = static_cast<uint8_t>(mask::core::ColorTriggerMode::MatchColor);
        cfg.r            = 255U;
        cfg.g            = 45U;
        cfg.b            = 45U;
        cfg.tolerance    = 28U;
        cfg.sampleRadius = 7U; // 15x15
        mask::core::SetTriggerMatchRule(cfg, mask::core::ColorTriggerMatchRule::AnyPixel);

        fillPatch(50U, 60U, 70U);
        setPixel(16, 16, 240U, 40U, 40U);

        uint8_t loupeMask[VisionAnalyzer::kGridCount]{};
        LARGE_INTEGER freq{}, t0{}, t1{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);
        uint32_t sink = 0U;
        for (int it = 0; it < 10'000; ++it) {
            const auto r = VisionAnalyzer::AnalyzeRoi(cfg, patch, 16, 16, true, rt.vision, loupeMask);
            sink += r.delta + (r.matched ? 1U : 0U);
        }
        QueryPerformanceCounter(&t1);
        if (sink == 0U) {
            return false;
        }

        const double sec = static_cast<double>(t1.QuadPart - t0.QuadPart) /
                           static_cast<double>(freq.QuadPart > 0 ? freq.QuadPart : 10'000'000LL);
        outAvgUs = (sec * 1'000'000.0) / 10'000.0;
        if (outAvgUs >= 50.0) {
            return false;
        }
    }

    // ---- Case 11: HsvToRgb / LabToRgb / TargetColorToRgb / ConvertTargetColorSpace ----
    {
        struct TestRgb { uint8_t r, g, b; };
        const TestRgb samples[] = {
            {255U, 0U, 0U}, {0U, 255U, 0U}, {0U, 0U, 255U},
            {220U, 110U, 45U}, {128U, 128U, 128U}, {0U, 0U, 0U}, {255U, 255U, 255U}
        };
        for (const auto& s : samples) {
            float h = 0.0f, sat = 0.0f, val = 0.0f;
            RgbToHsv(s.r, s.g, s.b, h, sat, val);
            uint8_t hr = 0U, hg = 0U, hb = 0U;
            HsvToRgb(h, sat, val, hr, hg, hb);
            if (std::abs(static_cast<int>(hr) - static_cast<int>(s.r)) > 2 ||
                std::abs(static_cast<int>(hg) - static_cast<int>(s.g)) > 2 ||
                std::abs(static_cast<int>(hb) - static_cast<int>(s.b)) > 2) {
                return false;
            }

            float l = 0.0f, a = 0.0f, bb = 0.0f;
            RgbToLab(s.r, s.g, s.b, l, a, bb);
            uint8_t lr = 0U, lg = 0U, lb = 0U;
            LabToRgb(l, a, bb, lr, lg, lb);
            if (std::abs(static_cast<int>(lr) - static_cast<int>(s.r)) > 2 ||
                std::abs(static_cast<int>(lg) - static_cast<int>(s.g)) > 2 ||
                std::abs(static_cast<int>(lb) - static_cast<int>(s.b)) > 2) {
                return false;
            }

            for (const auto sp : { mask::rules::ColorSpaceMode::Rgb,
                                   mask::rules::ColorSpaceMode::Hsv,
                                   mask::rules::ColorSpaceMode::CieLab }) {
                float encoded[3]{};
                RgbToTargetColor(sp, s.r, s.g, s.b, encoded);
                uint8_t dr = 0U, dg = 0U, db = 0U;
                TargetColorToRgb(sp, encoded, dr, dg, db);
                if (std::abs(static_cast<int>(dr) - static_cast<int>(s.r)) > 2 ||
                    std::abs(static_cast<int>(dg) - static_cast<int>(s.g)) > 2 ||
                    std::abs(static_cast<int>(db) - static_cast<int>(s.b)) > 2) {
                    return false;
                }
            }
        }

        float col[3]{220.0f, 110.0f, 45.0f};
        float tol[3]{25.0f, 25.0f, 25.0f};
        ConvertTargetColorSpace(mask::rules::ColorSpaceMode::Rgb, mask::rules::ColorSpaceMode::Rgb, col, tol);
        if (col[0] != 220.0f || tol[0] != 25.0f) {
            return false;
        }
        ConvertTargetColorSpace(mask::rules::ColorSpaceMode::Rgb, mask::rules::ColorSpaceMode::Hsv, col, tol);
        if (tol[0] <= 0.0f || tol[0] > 180.0f || tol[1] <= 0.0f || tol[1] > 100.0f) {
            return false;
        }
        ConvertTargetColorSpace(mask::rules::ColorSpaceMode::Hsv, mask::rules::ColorSpaceMode::CieLab, col, tol);
        if (tol[0] <= 0.0f || tol[0] > 100.0f) {
            return false;
        }
        ConvertTargetColorSpace(mask::rules::ColorSpaceMode::CieLab, mask::rules::ColorSpaceMode::Rgb, col, tol);
        if (std::fabsf(col[0] - 220.0f) > 3.0f ||
            std::fabsf(col[1] - 110.0f) > 3.0f ||
            std::fabsf(col[2] - 45.0f)  > 3.0f ||
            std::fabsf(tol[0] - 25.0f)  > 1.0f) {
            return false;
        }
    }

    // ---- Case 12: Multi-Monitor Fixed Anchor Auto-Monitor Selection ----
    {
        std::array<MonitorInfoEntry, kMaxMonitors> mons{};
        mons[0] = MonitorInfoEntry{0, 0, 1920, 1080, 96, true};
        mons[1] = MonitorInfoEntry{1920, 0, 1920, 1080, 96, false};
        mons[2] = MonitorInfoEntry{-1920, 0, 1920, 1080, 96, false};

        mask::runtime::CompiledScreenRoi roi{};
        roi.anchor       = mask::rules::RoiAnchor::Fixed;
        roi.monitorIndex = 0U;
        roi.offsetX      = 2500;
        roi.offsetY      = 500;

        int32_t sx = 0, sy = 0;
        uint8_t monIdx = 99U;
        ResolveCompiledRoiCoords(roi, mons.data(), 3, 0, 0, false, sx, sy, monIdx);
        if (monIdx != 1U || sx != 2500 || sy != 500) {
            return false;
        }

        roi.offsetX = -500;
        roi.offsetY = 300;
        ResolveCompiledRoiCoords(roi, mons.data(), 3, 0, 0, false, sx, sy, monIdx);
        if (monIdx != 2U || sx != -500 || sy != 300) {
            return false;
        }

        roi.monitorIndex = 1U;
        roi.offsetX      = 100;
        roi.offsetY      = 200;
        ResolveCompiledRoiCoords(roi, mons.data(), 3, 0, 0, false, sx, sy, monIdx);
        if (monIdx != 1U || sx != 2020 || sy != 200) {
            return false;
        }
    }

    // ---- Case 13: ColorChange Reanchoring (isContinuousHold = false) + HSV/CIELAB Baseline Cache ----
    {
        for (const auto sp : { mask::rules::ColorSpaceMode::Hsv, mask::rules::ColorSpaceMode::CieLab }) {
            mask::runtime::CompiledScreenRoi roi{};
            roi.colorSpace        = sp;
            roi.matchMode         = mask::rules::RoiMatchMode::ColorChange;
            roi.matchRule         = mask::core::ColorTriggerMatchRule::AnyPixel;
            roi.radiusPx          = 1U;
            roi.persistenceFrames = 1U;
            roi.tolerance[0]      = 15.0f;
            roi.tolerance[1]      = 15.0f;
            roi.tolerance[2]      = 15.0f;

            CompiledRoiRuntime rts{};
            fillPatch(220U, 40U, 40U);
            EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rts, patch, 16, 16, true, false, false, 0ULL, 0ULL, nullptr);
            if (rts.publishedMatched || !rts.vision.hasBaseline) {
                return false;
            }
            float exp0 = 0.0f, exp1 = 0.0f, exp2 = 0.0f;
            if (sp == mask::rules::ColorSpaceMode::Hsv) {
                RgbToHsv(220U, 40U, 40U, exp0, exp1, exp2);
            } else {
                RgbToLab(220U, 40U, 40U, exp0, exp1, exp2);
            }
            if (std::fabsf(rts.vision.baseC0[0] - exp0) > 0.01f ||
                std::fabsf(rts.vision.baseC1[0] - exp1) > 0.01f ||
                std::fabsf(rts.vision.baseC2[0] - exp2) > 0.01f) {
                return false;
            }

            fillPatch(40U, 220U, 40U);
            EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rts, patch, 16, 16, true, false, false, 0ULL, 1'000ULL, nullptr);
            if (!rts.publishedMatched || rts.triggersFired != 1ULL || !rts.reanchorPending) {
                return false;
            }

            // Reanchor after kMinColorChangedReanchorUs (50 ms)
            EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rts, patch, 16, 16, true, false, false, 0ULL, 52'000ULL, nullptr);
            if (rts.publishedMatched || rts.triggersFired != 1ULL || !rts.vision.hasBaseline) {
                return false;
            }

            // Subsequent change fires a second time
            fillPatch(40U, 40U, 220U);
            EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rts, patch, 16, 16, true, false, false, 0ULL, 53'000ULL, nullptr);
            if (!rts.publishedMatched || rts.triggersFired != 2ULL) {
                return false;
            }
        }
    }

    // ---- Case 14: Fast-Path AnalyzeCompiledRoi (outLoupeMask15x15 == nullptr) < 10 us/frame ----
    {
        mask::runtime::CompiledScreenRoi roi{};
        roi.colorSpace     = mask::rules::ColorSpaceMode::Rgb;
        roi.matchMode      = mask::rules::RoiMatchMode::ColorMatch;
        roi.matchRule      = mask::core::ColorTriggerMatchRule::AnyPixel;
        roi.radiusPx       = 7U; // 15x15
        roi.targetColor[0] = 240.0f;
        roi.targetColor[1] = 40.0f;
        roi.targetColor[2] = 40.0f;
        roi.tolerance[0]   = 15.0f;
        roi.tolerance[1]   = 15.0f;
        roi.tolerance[2]   = 15.0f;

        VisionAnalyzer::VisionState vs{};
        fillPatch(50U, 60U, 70U);
        setPixel(16, 16, 240U, 40U, 40U); // Center pixel hit
        if (!VisionAnalyzer::AnalyzeCompiledRoi(roi, nullptr, nullptr, patch, 16, 16, true, vs, nullptr).matched) {
            return false;
        }
        fillPatch(50U, 60U, 70U);
        setPixel(9, 9, 240U, 40U, 40U); // Corner pixel hit
        if (!VisionAnalyzer::AnalyzeCompiledRoi(roi, nullptr, nullptr, patch, 16, 16, true, vs, nullptr).matched) {
            return false;
        }
        fillPatch(50U, 60U, 70U); // Full miss
        if (VisionAnalyzer::AnalyzeCompiledRoi(roi, nullptr, nullptr, patch, 16, 16, true, vs, nullptr).matched) {
            return false;
        }

        setPixel(16, 16, 240U, 40U, 40U);
        LARGE_INTEGER freq{}, t0{}, t1{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);
        uint32_t sink = 0U;
        for (int it = 0; it < 10'000; ++it) {
            const auto r = VisionAnalyzer::AnalyzeCompiledRoi(roi, nullptr, nullptr, patch, 16, 16, true, vs, nullptr);
            sink += r.delta + (r.matched ? 1U : 0U);
        }
        QueryPerformanceCounter(&t1);
        if (sink == 0U) {
            return false;
        }
        const double sec = static_cast<double>(t1.QuadPart - t0.QuadPart) /
                           static_cast<double>(freq.QuadPart > 0 ? freq.QuadPart : 10'000'000LL);
        const double fastAvgUs = (sec * 1'000'000.0) / 10'000.0;
        if (fastAvgUs >= 10.0) {
            return false;
        }
    }

    // ---- Case 15: Atomic 1x1 (radiusPx == 0) + Reaction Delay + 50k Benchmark (< 2.0 us) ----
    {
        // 15a: RGB 1x1 ColorMatch (only exact center pixel tested, adjacent pixel ignored)
        {
            mask::runtime::CompiledScreenRoi roi{};
            roi.colorSpace     = mask::rules::ColorSpaceMode::Rgb;
            roi.matchMode      = mask::rules::RoiMatchMode::ColorMatch;
            roi.matchRule      = mask::core::ColorTriggerMatchRule::AnyPixel;
            roi.radiusPx       = 0U;
            roi.targetColor[0] = 240.0f;
            roi.targetColor[1] = 40.0f;
            roi.targetColor[2] = 40.0f;
            roi.tolerance[0]   = 15.0f;
            roi.tolerance[1]   = 15.0f;
            roi.tolerance[2]   = 15.0f;

            VisionAnalyzer::VisionState vs{};
            fillPatch(50U, 60U, 70U);
            setPixel(17, 16, 240U, 40U, 40U); // Neighbor hits target, center misses
            if (VisionAnalyzer::AnalyzeCompiledRoi(roi, nullptr, nullptr, patch, 16, 16, true, vs, nullptr).matched) {
                return false;
            }
            setPixel(16, 16, 240U, 40U, 40U);
            if (!VisionAnalyzer::AnalyzeCompiledRoi(roi, nullptr, nullptr, patch, 16, 16, true, vs, nullptr).matched) {
                return false;
            }
            if (VisionAnalyzer::AnalyzeCompiledRoi(roi, nullptr, nullptr, patch, 16, 16, false, vs, nullptr).matched) {
                return false;
            }
        }

        // 15b: HSV & CIELAB 1x1 ColorMatch
        {
            mask::runtime::CompiledScreenRoi hsvRoi{};
            hsvRoi.colorSpace     = mask::rules::ColorSpaceMode::Hsv;
            hsvRoi.matchMode      = mask::rules::RoiMatchMode::ColorMatch;
            hsvRoi.radiusPx       = 0U;
            hsvRoi.targetColor[0] = 358.0f;
            hsvRoi.targetColor[1] = 90.0f;
            hsvRoi.targetColor[2] = 90.0f;
            hsvRoi.tolerance[0]   = 10.0f;
            hsvRoi.tolerance[1]   = 25.0f;
            hsvRoi.tolerance[2]   = 25.0f;

            uint8_t rHit = 0U, gHit = 0U, bHit = 0U;
            HsvToRgb(2.0f, 90.0f, 90.0f, rHit, gHit, bHit); // Circular hue wrap: 358 vs 2 -> dH=4 <= 10
            fillPatch(20U, 20U, 20U);
            setPixel(16, 16, rHit, gHit, bHit);
            VisionAnalyzer::VisionState vsHsv{};
            if (!VisionAnalyzer::AnalyzeCompiledRoi(hsvRoi, nullptr, nullptr, patch, 16, 16, true, vsHsv, nullptr).matched) {
                return false;
            }
            setPixel(16, 16, 0U, 200U, 200U);
            if (VisionAnalyzer::AnalyzeCompiledRoi(hsvRoi, nullptr, nullptr, patch, 16, 16, true, vsHsv, nullptr).matched) {
                return false;
            }

            mask::runtime::CompiledScreenRoi labRoi{};
            labRoi.colorSpace = mask::rules::ColorSpaceMode::CieLab;
            labRoi.matchMode  = mask::rules::RoiMatchMode::ColorMatch;
            labRoi.radiusPx   = 0U;
            RgbToLab(220U, 60U, 60U, labRoi.targetColor[0], labRoi.targetColor[1], labRoi.targetColor[2]);
            labRoi.tolerance[0] = labRoi.tolerance[1] = labRoi.tolerance[2] = 12.0f;

            VisionAnalyzer::VisionState vsLab{};
            setPixel(16, 16, 222U, 62U, 58U);
            if (!VisionAnalyzer::AnalyzeCompiledRoi(labRoi, nullptr, nullptr, patch, 16, 16, true, vsLab, nullptr).matched) {
                return false;
            }
            setPixel(16, 16, 20U, 200U, 220U);
            if (VisionAnalyzer::AnalyzeCompiledRoi(labRoi, nullptr, nullptr, patch, 16, 16, true, vsLab, nullptr).matched) {
                return false;
            }
        }

        // 15c: Atomic 1x1 ColorChange (RGB / HSV / CIELAB)
        for (const auto sp : { mask::rules::ColorSpaceMode::Rgb,
                               mask::rules::ColorSpaceMode::Hsv,
                               mask::rules::ColorSpaceMode::CieLab }) {
            mask::runtime::CompiledScreenRoi roi{};
            roi.colorSpace   = sp;
            roi.matchMode    = mask::rules::RoiMatchMode::ColorChange;
            roi.radiusPx     = 0U;
            roi.tolerance[0] = roi.tolerance[1] = roi.tolerance[2] = 12.0f;

            VisionAnalyzer::VisionState vs{};
            fillPatch(40U, 40U, 40U);
            setPixel(16, 16, 100U, 110U, 120U);
            if (VisionAnalyzer::AnalyzeCompiledRoi(roi, nullptr, nullptr, patch, 16, 16, true, vs, nullptr).matched ||
                !vs.hasBaseline || vs.baseRad != 0U) {
                return false;
            }
            if (VisionAnalyzer::AnalyzeCompiledRoi(roi, nullptr, nullptr, patch, 16, 16, true, vs, nullptr).matched) {
                return false;
            }
            setPixel(16, 16, 240U, 30U, 30U);
            if (!VisionAnalyzer::AnalyzeCompiledRoi(roi, nullptr, nullptr, patch, 16, 16, true, vs, nullptr).matched) {
                return false;
            }
        }

        // 15d: reactionDelayUs (500 us pending at 100 us, fires at 650 us)
        {
            mask::runtime::CompiledScreenRoi roi{};
            roi.colorSpace        = mask::rules::ColorSpaceMode::Rgb;
            roi.matchMode         = mask::rules::RoiMatchMode::ColorMatch;
            roi.radiusPx          = 0U;
            roi.persistenceFrames = 1U;
            roi.reactionDelayUs   = 500ULL;
            roi.reactionJitterUs  = 0ULL;
            roi.targetColor[0]    = 240.0f;
            roi.targetColor[1]    = 40.0f;
            roi.targetColor[2]    = 40.0f;
            roi.tolerance[0]      = roi.tolerance[1] = roi.tolerance[2] = 15.0f;

            CompiledRoiRuntime rts{};
            fillPatch(240U, 40U, 40U);
            EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rts, patch, 16, 16, true, false, false, 0ULL, 100ULL, nullptr);
            if (!rts.reactionPending || rts.publishedMatched || rts.triggersFired != 0ULL || rts.reactionFireAtUs != 600ULL) {
                return false;
            }
            EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rts, patch, 16, 16, true, false, false, 0ULL, 400ULL, nullptr);
            if (!rts.reactionPending || rts.publishedMatched || rts.triggersFired != 0ULL) {
                return false;
            }
            EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rts, patch, 16, 16, true, false, false, 0ULL, 650ULL, nullptr);
            if (rts.reactionPending || !rts.publishedMatched || rts.triggersFired != 1ULL) {
                return false;
            }
            // Loss of match clears reactionPending cleanly
            roi.reactionJitterUs = 200ULL;
            rts = CompiledRoiRuntime{};
            EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rts, patch, 16, 16, true, false, false, 0ULL, 100ULL, nullptr);
            if (!rts.reactionPending || rts.reactionFireAtUs < 400ULL || rts.reactionFireAtUs > 800ULL) {
                return false;
            }
            fillPatch(10U, 10U, 10U);
            EvaluateCompiledRoiSlot(roi, nullptr, nullptr, rts, patch, 16, 16, true, false, false, 0ULL, 200ULL, nullptr);
            if (rts.reactionPending || rts.publishedMatched) {
                return false;
            }
        }

        // 15e: 50,000-iteration 1x1 benchmark (< 2.0 us/sample)
        {
            mask::runtime::CompiledScreenRoi roi{};
            roi.colorSpace     = mask::rules::ColorSpaceMode::Rgb;
            roi.matchMode      = mask::rules::RoiMatchMode::ColorMatch;
            roi.radiusPx       = 0U;
            roi.targetColor[0] = 240.0f;
            roi.targetColor[1] = 40.0f;
            roi.targetColor[2] = 40.0f;
            roi.tolerance[0]   = roi.tolerance[1] = roi.tolerance[2] = 15.0f;

            fillPatch(240U, 40U, 40U);
            VisionAnalyzer::VisionState vsBench{};
            LARGE_INTEGER freq{}, t0{}, t1{};
            QueryPerformanceFrequency(&freq);
            QueryPerformanceCounter(&t0);
            uint32_t sink = 0U;
            for (int it = 0; it < 50'000; ++it) {
                const auto r = VisionAnalyzer::AnalyzeCompiledRoi(roi, nullptr, nullptr, patch, 16, 16, true, vsBench, nullptr);
                sink += r.delta + (r.matched ? 1U : 0U);
            }
            QueryPerformanceCounter(&t1);
            if (sink == 0U) {
                return false;
            }
            const double sec = static_cast<double>(t1.QuadPart - t0.QuadPart) /
                               static_cast<double>(freq.QuadPart > 0 ? freq.QuadPart : 10'000'000LL);
            const double atomicAvgUs = (sec * 1'000'000.0) / 50'000.0;
            if (atomicAvgUs >= 2.0) {
                return false;
            }
        }
    }

    return true;
}

bool PixelTriggerEngine::RunSaveMigrationSelfTest() noexcept {
    wchar_t path[1040]{};
    if (!BuildUniqueTempFilePath(L"mask_trig_v1", path, std::size(path))) {
        return false;
    }

    struct CleanupGuard {
        const wchar_t* p;
        ~CleanupGuard() noexcept { CleanupTempFileTriplet(p); }
    } cleanup{path};

    TriggersFileImageV1 v1{};
    v1.magic    = kTriggersFileMagic;
    v1.version  = kTriggersFileVersionV1;
    v1.count    = static_cast<uint32_t>(mask::core::kMaxColorTriggers);
    v1.reserved = 0U;

    {
        auto& c        = v1.triggers[0];
        c.slotIndex    = 0U;
        c.inUse        = true;
        c.enabled      = true;
        c.mode         = 2U;
        c.actionKind   = 4U;
        c.armMode      = 1U;
        c.armVk        = VK_RBUTTON;
        c.actionVk     = 'Q';
        c.r            = 12U;
        c.g            = 220U;
        c.b            = 44U;
        c.tolerance    = 18U;
        c.delayMs      = 0U;
        c.holdMs       = 25'000U;
        c.cooldownMs   = 120'000U;
        c.reserved[0]  = 50U;
        c.reserved[1]  = 3U;
        c.reserved[2]  = 0x0FU;
        wcscpy_s(c.name, L"Legacy SmartHue");
    }

    {
        auto& c        = v1.triggers[1];
        c.slotIndex    = 1U;
        c.inUse        = true;
        c.enabled      = false;
        c.mode         = 3U;
        c.actionKind   = 1U;
        c.reserved[0]  = static_cast<uint8_t>(mask::core::ColorTriggerMatchRule::ZoneAverage);
        c.reserved[1]  = 2U;
        c.reserved[2]  = 0xAAU;
        wcscpy_s(c.name, L"Legacy Motion");
    }

    {
        auto& c        = v1.triggers[2];
        c.slotIndex    = 2U;
        c.inUse        = true;
        c.enabled      = true;
        c.mode         = 4U;
        c.actionKind   = 2U;
        c.linkedIndex  = 5U;
        c.reserved[0]  = 100U;
        c.reserved[1]  = 1U;
        c.reserved[2]  = 1U;
        wcscpy_s(c.name, L"Legacy Hybrid");
    }

    {
        auto& c        = v1.triggers[3];
        c.slotIndex    = 3U;
        c.inUse        = true;
        c.enabled      = true;
        c.mode         = static_cast<uint8_t>(mask::core::ColorTriggerMode::ColorChanged);
        c.actionKind   = static_cast<uint8_t>(mask::core::ColorTriggerActionKind::RunComplexSeq);
        c.linkedIndex  = 4U;
        c.reserved[0]  = static_cast<uint8_t>(mask::core::ColorTriggerMatchRule::ZoneAverage);
        wcscpy_s(c.name, L"Color Change Seq");
    }

    if (!WriteFileAtomic(path, &v1, sizeof(TriggersFileImageV1))) {
        return false;
    }

    std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers> loaded{};
    if (!LoadTriggers(path, loaded)) {
        return false;
    }

    if (loaded[0].mode != static_cast<uint8_t>(mask::core::ColorTriggerMode::MatchColor) ||
        loaded[0].actionKind != static_cast<uint8_t>(mask::core::ColorTriggerActionKind::ClickKey) ||
        mask::core::GetTriggerMatchRule(loaded[0]) != mask::core::ColorTriggerMatchRule::AnyPixel ||
        loaded[0].reserved[0] != 0U || loaded[0].reserved[1] != 0U || loaded[0].reserved[2] != 0U ||
        loaded[0].delayMs != 0U || loaded[0].holdMs != 25'000U || loaded[0].cooldownMs != 120'000U ||
        std::wcscmp(loaded[0].name, L"Legacy SmartHue") != 0) {
        return false;
    }

    if (loaded[1].mode != static_cast<uint8_t>(mask::core::ColorTriggerMode::MatchColor) ||
        loaded[1].actionKind != static_cast<uint8_t>(mask::core::ColorTriggerActionKind::HoldKey) ||
        mask::core::GetTriggerMatchRule(loaded[1]) != mask::core::ColorTriggerMatchRule::ZoneAverage ||
        loaded[1].reserved[0] != 1U || loaded[1].reserved[1] != 0U || loaded[1].reserved[2] != 0U) {
        return false;
    }

    if (loaded[2].mode != static_cast<uint8_t>(mask::core::ColorTriggerMode::MatchColor) ||
        loaded[2].actionKind != static_cast<uint8_t>(mask::core::ColorTriggerActionKind::RunMacroSlot) ||
        loaded[2].linkedIndex != 5U ||
        mask::core::GetTriggerMatchRule(loaded[2]) != mask::core::ColorTriggerMatchRule::AnyPixel ||
        loaded[2].reserved[1] != 0U || loaded[2].reserved[2] != 0U) {
        return false;
    }

    if (loaded[3].mode != static_cast<uint8_t>(mask::core::ColorTriggerMode::ColorChanged) ||
        loaded[3].actionKind != static_cast<uint8_t>(mask::core::ColorTriggerActionKind::RunComplexSeq) ||
        loaded[3].linkedIndex != 4U ||
        mask::core::GetTriggerMatchRule(loaded[3]) != mask::core::ColorTriggerMatchRule::ZoneAverage) {
        return false;
    }

    if (!SaveTriggers(path, loaded)) {
        return false;
    }
    std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers> v2Reloaded{};
    if (!LoadTriggers(path, v2Reloaded) ||
        v2Reloaded[0].cooldownMs != 120'000U ||
        mask::core::GetTriggerMatchRule(v2Reloaded[1]) != mask::core::ColorTriggerMatchRule::ZoneAverage ||
        v2Reloaded[3].linkedIndex != 4U) {
        return false;
    }

    return true;
}

} // namespace mask::triggers
