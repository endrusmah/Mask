#pragma once

// Private to src/sensing/pixel_trigger_*.cpp (not part of the public include/ API).
// Types shared by the pixel trigger parts: capture classes (bodies in pixel_trigger_capture.cpp),
// VisionAnalyzer (bodies in pixel_trigger_vision.cpp), per-slot runtime state machines used by
// the worker and the self-test, and the legacy triggers.bin file image.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "sensing/pixel_trigger_engine.hpp"
#include "input/input_pipeline.hpp"
#include "engine/macro_runtime.hpp"

#include <windows.h>
#include <avrt.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dxgi1_5.h>
#include <intrin.h>

#ifdef _MSC_VER
#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

namespace mask::triggers::pixel_internal {

inline constexpr int32_t  kPatchSize                = 32;
inline constexpr size_t   kMaxMetadataBytes         = 64U * 1024U; // longest list of changed areas looked at
inline constexpr int32_t  kMaxLoupeRadius           = 7;  // 15x15 preview loupe
inline constexpr int32_t  kMaxZoneRadius            = 15; // max 31x31 zone fits within 32x32 capture patch
inline constexpr uint64_t kMinColorChangedReanchorUs = 50'000ULL;

template <typename T>
inline void SafeRelease(T*& ptr) noexcept {
    if (ptr != nullptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

[[nodiscard]] inline bool SanitizeBool(const bool& value) noexcept {
    uint8_t raw = 0;
    std::memcpy(&raw, &value, 1);
    return raw != 0;
}

[[nodiscard]] inline uint64_t QpcToUs(uint64_t ticks) noexcept {
    static const int64_t kQpf = []() noexcept {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return (f.QuadPart > 0) ? f.QuadPart : 10'000'000LL;
    }();
    const uint64_t freq  = static_cast<uint64_t>(kQpf);
    const uint64_t sec   = ticks / freq;
    const uint64_t rem   = ticks % freq;
    return sec * 1'000'000ULL + (rem * 1'000'000ULL) / freq;
}

[[nodiscard]] inline uint64_t QueryMonotonicUs() noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return QpcToUs(static_cast<uint64_t>(now.QuadPart));
}

// =====================================================================================
//  Legacy Binary Persistence & Atomic I/O
// =====================================================================================

struct TriggersFileImageV1 {
    uint32_t magic{kTriggersFileMagic};
    uint32_t version{kTriggersFileVersionV1};
    uint32_t count{static_cast<uint32_t>(mask::core::kMaxColorTriggers)};
    uint32_t reserved{0};
    std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers> triggers{};
};

struct TriggersFileImage {
    uint32_t magic{kTriggersFileMagic};
    uint32_t version{kTriggersFileVersion};
    uint32_t count{static_cast<uint32_t>(mask::core::kMaxColorTriggers)};
    uint32_t reserved{0};
    std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers> triggers{};
};

static_assert(std::is_trivially_copyable_v<TriggersFileImageV1>,
              "TriggersFileImageV1 must remain trivially copyable.");
static_assert(std::is_trivially_copyable_v<TriggersFileImage>,
              "TriggersFileImage must remain trivially copyable.");
static_assert(sizeof(TriggersFileImageV1) == sizeof(TriggersFileImage),
              "TriggersFileImageV1 layout must match TriggersFileImage.");

void SanitizeTriggerConfig(mask::core::ColorTriggerConfig& c, size_t slotIndex) noexcept;
[[nodiscard]] bool WriteFileAtomic(const wchar_t* path, const void* data, size_t size) noexcept;
void CleanupTempFileTriplet(const wchar_t* path) noexcept;
[[nodiscard]] bool BuildUniqueTempFilePath(const wchar_t* tag, wchar_t* outPath, size_t outCap) noexcept;

// =====================================================================================
//  Ring-3 Capture Engines (32x32 GDI DIBSection + DXGI Desktop Duplication)
// =====================================================================================

class GdiRoiCapture {
public:
    GdiRoiCapture() noexcept = default;
    ~GdiRoiCapture() noexcept { Shutdown(); }

    GdiRoiCapture(const GdiRoiCapture&) = delete;
    GdiRoiCapture& operator=(const GdiRoiCapture&) = delete;

    [[nodiscard]] bool EnsureInitialized() noexcept;

    void Shutdown() noexcept;

    [[nodiscard]] bool CaptureRect(
        int32_t screenLeft,
        int32_t screenTop,
        int32_t width,
        int32_t height,
        uint32_t outPatch[kPatchSize * kPatchSize]
    ) noexcept;

private:
    HDC       memDc_{nullptr};
    HBITMAP   dib_{nullptr};
    HGDIOBJ   oldBmp_{nullptr};
    uint32_t* bits_{nullptr};
};

struct PixelPatch {
    uint32_t pixels[kPatchSize * kPatchSize]{};
    int32_t  originScreenX{0};
    int32_t  originScreenY{0};
    int32_t  width{0};
    int32_t  height{0};
    uint8_t  monitorIndex{0};
    bool     valid{false};
    bool     fromDxgi{false};

    [[nodiscard]] static constexpr int32_t ClampInt(int32_t v, int32_t hi) noexcept {
        return v < 0 ? 0 : (v > hi ? hi : v);
    }

    [[nodiscard]] __forceinline uint32_t SampleClamped(int32_t screenX, int32_t screenY) const noexcept {
        if (!valid || width <= 0 || height <= 0) {
            return 0U;
        }
        const int32_t lx = ClampInt(screenX - originScreenX, width - 1);
        const int32_t ly = ClampInt(screenY - originScreenY, height - 1);
        return pixels[static_cast<size_t>(ly * kPatchSize + lx)];
    }
};

class DxgiDesktopCapture {
public:
    static constexpr size_t kMaxBatchRois   = 32U;
    static constexpr size_t kMaxAtomicBatch = 64U;

    enum class AcquireStatus : uint8_t {
        FrameReady  = 0,
        WaitTimeout = 1,
        AccessLost  = 2,
        Unavailable = 3
    };

    struct RoiCopyRequest {
        int32_t     screenLeft{0};
        int32_t     screenTop{0};
        int32_t     reqWidth{1};
        int32_t     reqHeight{1};
        uint8_t     monitorIndex{0};
        PixelPatch* outPatch{nullptr};
    };

    DxgiDesktopCapture() noexcept;
    ~DxgiDesktopCapture() noexcept { Shutdown(); }

    DxgiDesktopCapture(const DxgiDesktopCapture&) = delete;
    DxgiDesktopCapture& operator=(const DxgiDesktopCapture&) = delete;

    void Shutdown() noexcept;

    [[nodiscard]] bool IsReady() const noexcept {
        return initialized_ && device_ != nullptr && context_ != nullptr && stagingTex_ != nullptr;
    }

    [[nodiscard]] bool EnsureInitialized(uint64_t nowUs, const MonitorInfoEntry& mon) noexcept;

    [[nodiscard]] AcquireStatus AcquireMonitorFrame(
        const MonitorInfoEntry& mon,
        uint64_t nowUs,
        uint32_t timeoutMs,
        size_t& outSlotIdx
    ) noexcept;

    [[nodiscard]] bool TryCopyRoiBatchViaMapDesktopSurface(
        size_t slotIdx,
        const RoiCopyRequest* requests,
        size_t count
    ) noexcept;

    [[nodiscard]] bool CopyRoiBatchFromAcquiredFrame(
        size_t slotIdx,
        const RoiCopyRequest* requests,
        size_t count
    ) noexcept;

    [[nodiscard]] bool CopyRoiFromAcquiredFrame(
        size_t slotIdx,
        int32_t screenLeft,
        int32_t screenTop,
        int32_t reqWidth,
        int32_t reqHeight,
        PixelPatch& outPatch
    ) noexcept;

    void ReleaseAcquiredFrame(size_t slotIdx) noexcept;

    [[nodiscard]] bool HasEverReceivedFrame(size_t slotIdx) const noexcept {
        return (slotIdx < outputCount_) && outputs_[slotIdx].everGotFrame;
    }

    [[nodiscard]] bool IsSlotAlive(size_t slotIdx) const noexcept {
        return IsReady() && (slotIdx < outputCount_) && outputs_[slotIdx].valid && (outputs_[slotIdx].dup != nullptr);
    }

    // When the frame being held was shown, on the QueryMonotonicUs clock; 0 if Windows did not say.
    [[nodiscard]] uint64_t FrameShownUs(size_t slotIdx) const noexcept {
        return slotIdx < outputCount_ && outputs_[slotIdx].presentQpc > 0
            ? QpcToUs(static_cast<uint64_t>(outputs_[slotIdx].presentQpc)) : 0ULL;
    }

    [[nodiscard]] bool LastFrameHadPixelChange(size_t slotIdx) const noexcept {
        return (slotIdx < outputCount_) && outputs_[slotIdx].lastFrameHadPixelChange;
    }

    // Reading the list of changed areas takes time. If a watched area changed in one frame it most likely changes in
    // the next too: that frame is copied at once, and the list, which then only decides this again, is read
    // while the graphics card works. Call with the frame still held.
    void ExpectChange(size_t slotIdx, const RoiCopyRequest* areas, size_t count) noexcept {
        if (slotIdx >= outputCount_ || !outputs_[slotIdx].lastFrameHadPixelChange) return;
        auto& slot = outputs_[slotIdx];
        if (slot.pendingListBytes != 0U) ReadChangedAreas(slotIdx, std::exchange(slot.pendingListBytes, 0U));
        slot.changeExpected = false;
        for (size_t i = 0U; i < count && !slot.changeExpected; ++i)
            slot.changeExpected = DoesRectIntersectDirty(slotIdx, areas[i].screenLeft, areas[i].screenTop,
                                                         areas[i].reqWidth, areas[i].reqHeight);
    }

    [[nodiscard]] bool DoesRectIntersectDirty(
        size_t slotIdx,
        int32_t screenLeft,
        int32_t screenTop,
        int32_t w,
        int32_t h
    ) const noexcept {
        if (slotIdx >= outputCount_ ||
            !outputs_[slotIdx].hasValidDirtyRects ||
            dirtyRectsSlotIdx_ != slotIdx) {
            return true;
        }
        const auto& slot      = outputs_[slotIdx];
        const int32_t monLeft = static_cast<int32_t>(slot.desktopRect.left);
        const int32_t monTop  = static_cast<int32_t>(slot.desktopRect.top);
        const int32_t reqR    = screenLeft + w;
        const int32_t reqB    = screenTop + h;
        for (size_t i = 0U; i < dirtyRectCount_; ++i) {
            const RECT& r    = dirtyRects_[i];
            const int32_t dL = monLeft + static_cast<int32_t>(r.left);
            const int32_t dT = monTop  + static_cast<int32_t>(r.top);
            const int32_t dR = monLeft + static_cast<int32_t>(r.right);
            const int32_t dB = monTop  + static_cast<int32_t>(r.bottom);
            if (screenLeft < dR && reqR > dL && screenTop < dB && reqB > dT) {
                return true;
            }
        }
        for (size_t i = 0U; i < moveRectCount_; ++i) {
            const RECT& r    = moveRects_[i].DestinationRect;
            const int32_t dL = monLeft + static_cast<int32_t>(r.left);
            const int32_t dT = monTop  + static_cast<int32_t>(r.top);
            const int32_t dR = monLeft + static_cast<int32_t>(r.right);
            const int32_t dB = monTop  + static_cast<int32_t>(r.bottom);
            if (screenLeft < dR && reqR > dL && screenTop < dB && reqB > dT) {
                return true;
            }
        }
        return false;
    }

private:
    static constexpr uint64_t kRetryBackoffUs = 1'000'000ULL;
    static constexpr uint64_t kReadbackSpinUs = 1'500ULL;

    struct OutputSlot {
        IDXGIOutputDuplication* dup{nullptr};
        ID3D11Texture2D*        acquiredTex{nullptr};
        DXGI_OUTDUPL_DESC       duplDesc{};
        RECT                    desktopRect{};
        UINT                    outputIndex{0};
        uint64_t                dupRetryAfterUs{0};
        bool                    valid{false};
        bool                    frameAcquired{false};
        bool                    everGotFrame{false};
        bool                    lastFrameHadPixelChange{false};
        bool                    inSystemMemory{false};
        bool                    hasValidDirtyRects{false};
        bool                    changeExpected{false}; // the last frame changed a watched area
        UINT                    pendingListBytes{0};   // size of a list of changed areas not read yet
        int64_t                 presentQpc{0};
    };

    void ReadChangedAreas(size_t slotIdx, UINT listBytes) noexcept;

    [[nodiscard]] HRESULT MapStagingWithSpin(
        size_t slotIdx,
        ID3D11Texture2D* tex,
        uint64_t spinBudgetUs,
        D3D11_MAPPED_SUBRESOURCE& outMapped
    ) noexcept;

    [[nodiscard]] static bool IsSupportedFormat(DXGI_FORMAT fmt) noexcept;

    [[nodiscard]] static size_t BytesPerPixelForFormat(DXGI_FORMAT fmt) noexcept;

    [[nodiscard]] static float HalfToFloat(uint16_t h) noexcept;

    [[nodiscard]] static uint8_t LinearToSrgbByte(float lin) noexcept;

    static void CopyRowTo00RRGGBB(
        DXGI_FORMAT fmt,
        const uint8_t* srcRow,
        uint32_t* dstRow,
        int32_t width
    ) noexcept;

    [[nodiscard]] bool EnsureStagingTextureFormat(DXGI_FORMAT fmt) noexcept;

    [[nodiscard]] size_t FindOutputForMonitor(const MonitorInfoEntry& mon) const noexcept;

    [[nodiscard]] bool OpenDuplicationForSlot(OutputSlot& slot) noexcept;

    ID3D11Device*                       device_{nullptr};
    ID3D11DeviceContext*                context_{nullptr};
    ID3D11Texture2D*                    stagingTex_{nullptr};
    ID3D11Texture2D*                    atomicStagingTex_{nullptr};
    DXGI_FORMAT                         stagingFormat_{DXGI_FORMAT_B8G8R8A8_UNORM};
    std::array<OutputSlot, kMaxMonitors> outputs_{};
    size_t                              outputCount_{0};
    std::vector<RECT>                   dirtyRects_{};
    std::vector<DXGI_OUTDUPL_MOVE_RECT> moveRects_{};
    size_t                              dirtyRectCount_{0U};
    size_t                              moveRectCount_{0U};
    size_t                              dirtyRectsSlotIdx_{kMaxMonitors};
    uint64_t                            retryAfterUs_{0};
    bool                                initialized_{false};
};

// =====================================================================================
//  GDI batch capture + VisionAnalyzer: Legacy RGB + Schema v3 RGB / HSV / CIELAB / TemplateSad
// =====================================================================================

// One synchronous desktop read can serve multiple independently anchored
// conditions. Only combine rectangles on the same monitor within a 32x32 DIB.
template <class Capture>
inline bool CaptureGdiBatch(Capture& gdi, const DxgiDesktopCapture::RoiCopyRequest* jobs,
                            size_t count) noexcept {
    uint32_t tile[kPatchSize*kPatchSize];
    bool allValid = true;
    for (size_t i = 0; i < count;) {
        int left = jobs[i].screenLeft, top = jobs[i].screenTop;
        int right = left + jobs[i].reqWidth, bottom = top + jobs[i].reqHeight;
        size_t end = i+1;
        for (; end < count; ++end) {
            const auto& next = jobs[end];
            const int l = (std::min)(left, next.screenLeft), t = (std::min)(top, next.screenTop);
            const int r = (std::max)(right, next.screenLeft + next.reqWidth);
            const int b = (std::max)(bottom, next.screenTop + next.reqHeight);
            if (next.monitorIndex != jobs[i].monitorIndex || r-l > kPatchSize || b-t > kPatchSize) break;
            left = l; top = t; right = r; bottom = b;
        }
        const bool single = end == i+1;
        const bool ok = gdi.CaptureRect(left, top, right-left, bottom-top,
                                        single ? jobs[i].outPatch->pixels : tile);
        allValid &= ok;
        for (; i < end; ++i) {
            const auto& job = jobs[i];
            auto& dst = *job.outPatch;
            dst.valid = ok;
            dst.fromDxgi = false;
            if (!ok) continue;
            dst.originScreenX = job.screenLeft;
            dst.originScreenY = job.screenTop;
            dst.width = job.reqWidth;
            dst.height = job.reqHeight;
            dst.monitorIndex = job.monitorIndex;
            if (!single) {
                const auto* src = tile + (job.screenTop-top)*kPatchSize + (job.screenLeft-left);
                for (int y = 0; y < dst.height; ++y)
                    std::memcpy(dst.pixels+y*kPatchSize, src+y*kPatchSize, dst.width*sizeof(uint32_t));
            }
        }
    }
    return allValid;
}

class VisionAnalyzer {
public:
    static constexpr int32_t kMaxSpan       = ColorTriggerPreviewSnapshot::kLoupeSize; // 15
    static constexpr size_t  kGridCount     = static_cast<size_t>(kMaxSpan * kMaxSpan);
    static constexpr size_t  kMaxBasePixels = static_cast<size_t>(kPatchSize * kPatchSize); // 1024

    struct VisionState {
        std::array<uint32_t, kMaxBasePixels> baselinePixels{};
        std::array<float, kMaxBasePixels>    baseC0{};
        std::array<float, kMaxBasePixels>    baseC1{};
        std::array<float, kMaxBasePixels>    baseC2{};
        uint8_t                       baseAvgR{0};
        uint8_t                       baseAvgG{0};
        uint8_t                       baseAvgB{0};
        float                         baseAvgC0{0.0f};
        float                         baseAvgC1{0.0f};
        float                         baseAvgC2{0.0f};
        int32_t                       baseCenterX{0};
        int32_t                       baseCenterY{0};
        uint8_t                       baseRad{0};
        mask::rules::ColorSpaceMode   baseColorSpace{mask::rules::ColorSpaceMode::Rgb};
        mask::core::ColorTriggerMatchRule baseMatchRule{mask::core::ColorTriggerMatchRule::AnyPixel};
        bool                          hasBaseline{false};

        void Reset() noexcept {
            hasBaseline = false;
        }
    };

    struct VisionResult {
        bool     matched{false};
        uint8_t  sampledR{0};
        uint8_t  sampledG{0};
        uint8_t  sampledB{0};
        uint32_t delta{0};
    };

    [[nodiscard]] static constexpr uint32_t ChebyshevDelta(
        uint8_t r1, uint8_t g1, uint8_t b1,
        uint8_t r2, uint8_t g2, uint8_t b2
    ) noexcept {
        const int32_t dr  = static_cast<int32_t>(r1) - static_cast<int32_t>(r2);
        const int32_t dg  = static_cast<int32_t>(g1) - static_cast<int32_t>(g2);
        const int32_t db  = static_cast<int32_t>(b1) - static_cast<int32_t>(b2);
        const uint32_t ar = static_cast<uint32_t>(dr < 0 ? -dr : dr);
        const uint32_t ag = static_cast<uint32_t>(dg < 0 ? -dg : dg);
        const uint32_t ab = static_cast<uint32_t>(db < 0 ? -db : db);
        const uint32_t mrg = (ar > ag) ? ar : ag;
        return (mrg > ab) ? mrg : ab;
    }

    // Legacy 8-slot ColorTriggerConfig ROI analyzer (100% backward compatible)
    // Full loupe: 15 pixels per row. The last four-wide load overlaps
    // one pixel, which is counted only once in the channel sums.
    static VisionResult AnalyzeRgbLoupe(const mask::core::ColorTriggerConfig& cfg,
                                        const uint32_t* first, uint8_t* mask) noexcept;

    static VisionResult AnalyzeRoi(
        const mask::core::ColorTriggerConfig& cfg,
        const PixelPatch& patch,
        int32_t centerScreenX,
        int32_t centerScreenY,
        bool armed,
        VisionState& vs,
        uint8_t* outLoupeMask15x15 = nullptr
    ) noexcept;

    [[nodiscard]] static inline VisionResult EvaluateAtomicPixel1x1(
        const mask::runtime::CompiledScreenRoi& roi,
        const PixelPatch& patch,
        int32_t centerScreenX,
        int32_t centerScreenY,
        bool armed,
        VisionState& vs
    ) noexcept;

    // Schema v3 CompiledScreenRoi analyzer: RGB / HSV / CIELAB + ColorMatch / ColorChange / TemplateSad
    static VisionResult AnalyzeCompiledRoi(
        const mask::runtime::CompiledScreenRoi& roi,
        const mask::runtime::CompiledRuleSnapshot* snap,
        const uint8_t* explicitTemplatePtr,
        const PixelPatch& patch,
        int32_t centerScreenX,
        int32_t centerScreenY,
        bool armed,
        VisionState& vs,
        uint8_t* outLoupeMask15x15 = nullptr
    ) noexcept;
};

// =====================================================================================
//  Slot State Machines (Legacy Slots & Compiled ScreenRoi Persistence)
// =====================================================================================

struct TriggerRuntime {
    bool     toggleArmed{false};
    bool     prevArmKeyDown{false};
    bool     wasArmed{false};

    bool     delayPending{false};
    uint64_t delayFireAtUs{0};
    uint64_t cooldownUntilUs{0};
    bool     firedWhileMatched{false};
    bool     reanchorPending{false};
    uint64_t reanchorAtUs{0};

    bool     isHoldingKey{false};
    uint16_t heldVk{0};

    uint64_t triggersFired{0};
    uint32_t lastPipelineUs{0};
    uint32_t avgPipelineUs{0};
    uint64_t lastGdiSeedUs{0};
    PixelPatch cachedPatch{};
    VisionAnalyzer::VisionState vision{};
    VisionAnalyzer::VisionResult lastResult{};
    uint8_t  lastLoupeMask[VisionAnalyzer::kGridCount]{};
};

// Tables behind RgbToLab, for the AVX2 version of it.
struct LabTables {
    const float* x[3];
    const float* y[3];
    const float* z[3];
    const float* f;
};
[[nodiscard]] LabTables GetLabTables() noexcept;

// AVX2 checks (pixel_trigger_avx2.cpp). TryMatchAvx2 is false when it cannot decide: ask AnalyzeCompiledRoi then.
[[nodiscard]] bool HasAvx2Checks() noexcept;
[[nodiscard]] bool TryMatchAvx2(const mask::runtime::CompiledScreenRoi& roi,
                                const mask::runtime::CompiledRuleSnapshot* snap, const uint8_t* explicitTemplate,
                                const PixelPatch& patch, int32_t centerX, int32_t centerY,
                                VisionAnalyzer::VisionState& vs, bool& matched) noexcept;
[[nodiscard]] bool AnyInRgbWindowAvx2(const uint32_t* first, int width, int height, uint32_t lower, uint32_t upper) noexcept;
[[nodiscard]] bool RunAvx2ChecksSelfTest() noexcept;

// Compiled headless rules only need the match bit. Keep the diagnostic
// analyzer for preview, averages, baselines, and perceptual color spaces.
struct RgbWindow {
    uint32_t lower{}, upper{};
    uint8_t loR{}, loG{}, loB{}, spanR{}, spanG{}, spanB{};
    bool ready{};

    void Prepare(const mask::runtime::CompiledScreenRoi& roi) noexcept {
        lower = 0;
        upper = 0xff000000U;
        uint8_t loC[3]{}, spanC[3]{};
        for (unsigned c = 0; c < 3; ++c) {
            const int t = static_cast<int>(std::lround(std::clamp(roi.targetColor[c], 0.f, 255.f)));
            const int d = static_cast<int>(std::clamp(roi.tolerance[c], 0.f, 255.f));
            const int lo = (std::max)(0, t-d);
            const int hi = (std::min)(255, t+d);
            const auto shift = 16 - 8*c;
            lower |= static_cast<uint32_t>(lo) << shift;
            upper |= static_cast<uint32_t>(hi) << shift;
            loC[c] = static_cast<uint8_t>(lo);
            spanC[c] = static_cast<uint8_t>(hi - lo);
        }
        loR = loC[0]; loG = loC[1]; loB = loC[2];
        spanR = spanC[0]; spanG = spanC[1]; spanB = spanC[2];
        ready = true;
    }

    [[nodiscard]] __forceinline bool MatchesPixel(uint32_t px) const noexcept {
        const bool okR = (((px >> 16U) & 0xFFU) - static_cast<uint32_t>(loR)) <= static_cast<uint32_t>(spanR);
        const bool okG = (((px >> 8U)  & 0xFFU) - static_cast<uint32_t>(loG)) <= static_cast<uint32_t>(spanG);
        const bool okB = ((px          & 0xFFU) - static_cast<uint32_t>(loB)) <= static_cast<uint32_t>(spanB);
        return okR & okG & okB;
    }

    bool Matches(const PixelPatch& patch, int x, int y, int radius) const noexcept {
        if (MatchesPixel(patch.SampleClamped(x, y))) return true;
        if (!radius) return false;

        // Clamped edge pixels can be repeated in the scalar reference. A
        // duplicate cannot change an AnyPixel result, so visit each once.
        const int cx = x - patch.originScreenX, cy = y - patch.originScreenY;
        const int maxX = patch.width - 1, maxY = patch.height - 1;
        const int x0 = PixelPatch::ClampInt(cx-radius, maxX);
        const int x1 = PixelPatch::ClampInt(cx+radius, maxX);
        const int y0 = PixelPatch::ClampInt(cy-radius, maxY);
        const int y1 = PixelPatch::ClampInt(cy+radius, maxY);
        if (radius >= 7 && HasAvx2Checks()) // no quicker for the small areas most flows use
            return AnyInRgbWindowAvx2(patch.pixels + y0*kPatchSize + x0, x1-x0+1, y1-y0+1, lower, upper);
        const auto lo = _mm_set1_epi32(static_cast<int>(lower));
        const auto hi = _mm_set1_epi32(static_cast<int>(upper));
        const auto zero = _mm_setzero_si128();
        auto test = [&](const __m128i px) {
            const auto outside = _mm_or_si128(_mm_subs_epu8(lo, px), _mm_subs_epu8(px, hi));
            return _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(outside, zero)));
        };
        for (int row = y0; row <= y1; ++row) {
            const auto* pixels = patch.pixels + row*kPatchSize;
            int col = x0;
            for (; col+3 <= x1; col += 4) {
                if (test(_mm_loadu_si128(reinterpret_cast<const __m128i*>(pixels+col)))) return true;
            }
            if (col <= x1) {
                // Overlap the last block when needed. Mask lanes outside
                // the region and keep every load within the 32-pixel row.
                const int start = (std::max)(0, x1-3);
                const int lanes = ((1 << (x1-start+1))-1) & (15 << (col-start));
                if (test(_mm_loadu_si128(reinterpret_cast<const __m128i*>(pixels+start))) & lanes) return true;
            }
        }
        return false;
    }
};

struct CompiledRoiRuntime {
    RgbWindow rgb{};
    bool cachedDecision{false};
    int32_t decisionX{}, decisionY{};
    uint32_t consecutiveMatches{0};
    bool     publishedMatched{false};
    bool     reanchorPending{false};
    bool     reactionPending{false};
    uint64_t reanchorAtUs{0};
    uint64_t reactionFireAtUs{0};
    uint64_t frameUs{0}; // when the frame being checked was shown; 0 if unknown
    uint64_t prngState{0xD1B54A32D192ED03ULL};
    uint64_t triggersFired{0};
    uint32_t lastPipelineUs{0};
    uint32_t avgPipelineUs{0};
    uint64_t lastGdiSeedUs{0};
    PixelPatch cachedPatch{};
    VisionAnalyzer::VisionState vision{};
    VisionAnalyzer::VisionResult lastResult{};
    uint8_t  lastLoupeMask[VisionAnalyzer::kGridCount]{};
};

[[nodiscard]] inline uint64_t NextReactionPrng(uint64_t& state) noexcept {
    uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
    z          = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z          = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
}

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
) noexcept;

template <typename FireFn, typename ReleaseFn>
VisionAnalyzer::VisionResult EvaluateTriggerSlot(
    const mask::core::ColorTriggerConfig& cfg,
    TriggerRuntime& rt,
    const PixelPatch& patch,
    int32_t sx,
    int32_t sy,
    bool armed,
    bool suppressed,
    uint64_t evalUs,
    uint8_t* outLoupeMask15x15,
    FireFn&& onFire,
    ReleaseFn&& onRelease
) noexcept {
    if (rt.reanchorPending && armed && !suppressed && evalUs >= rt.reanchorAtUs) {
        rt.reanchorPending   = false;
        rt.firedWhileMatched = false;
        rt.delayPending      = false;
        rt.vision.Reset();
    }

    const auto vRes = VisionAnalyzer::AnalyzeRoi(
        cfg,
        patch,
        sx,
        sy,
        armed,
        rt.vision,
        outLoupeMask15x15
    );
    rt.lastResult = vRes;

    if (!armed || suppressed || !patch.valid) {
        rt.delayPending = false;
        if (rt.isHoldingKey) {
            onRelease(rt);
        }
        if (!armed) {
            rt.firedWhileMatched = false;
            rt.reanchorPending   = false;
            rt.wasArmed          = false;
        }
        return vRes;
    }

    rt.wasArmed = true;

    const uint64_t delayUs    = static_cast<uint64_t>(cfg.delayMs) * 1000ULL;
    const uint64_t cooldownUs = static_cast<uint64_t>(cfg.cooldownMs) * 1000ULL;
    const auto mode           = static_cast<mask::core::ColorTriggerMode>(cfg.mode);
    const auto actKind        = static_cast<mask::core::ColorTriggerActionKind>(cfg.actionKind);
    const bool isHoldAction   = (actKind == mask::core::ColorTriggerActionKind::HoldKey);
    const bool isColorChanged = (mode == mask::core::ColorTriggerMode::ColorChanged);

    if (isHoldAction) {
        if (vRes.matched) {
            if (!rt.isHoldingKey && evalUs >= rt.cooldownUntilUs) {
                if (delayUs == 0ULL) {
                    if (onFire(cfg, rt)) {
                        ++rt.triggersFired;
                    }
                } else if (!rt.delayPending) {
                    rt.delayPending  = true;
                    rt.delayFireAtUs = evalUs + delayUs;
                } else if (evalUs >= rt.delayFireAtUs) {
                    rt.delayPending = false;
                    if (onFire(cfg, rt)) {
                        ++rt.triggersFired;
                    }
                }
            }
        } else {
            rt.delayPending = false;
            if (rt.isHoldingKey) {
                onRelease(rt);
                rt.cooldownUntilUs = evalUs + cooldownUs;
            }
        }
        return vRes;
    }

    if (isColorChanged) {
        if (vRes.matched) {
            if (!rt.firedWhileMatched && !rt.reanchorPending && evalUs >= rt.cooldownUntilUs) {
                if (delayUs == 0ULL) {
                    if (onFire(cfg, rt)) {
                        ++rt.triggersFired;
                    }
                    rt.firedWhileMatched = true;
                    rt.cooldownUntilUs   = evalUs + cooldownUs;
                    rt.reanchorPending   = true;
                    rt.reanchorAtUs      = evalUs + (std::max<uint64_t>)(cooldownUs, kMinColorChangedReanchorUs);
                } else if (!rt.delayPending) {
                    rt.delayPending  = true;
                    rt.delayFireAtUs = evalUs + delayUs;
                } else if (evalUs >= rt.delayFireAtUs) {
                    rt.delayPending = false;
                    if (onFire(cfg, rt)) {
                        ++rt.triggersFired;
                    }
                    rt.firedWhileMatched = true;
                    rt.cooldownUntilUs   = evalUs + cooldownUs;
                    rt.reanchorPending   = true;
                    rt.reanchorAtUs      = evalUs + (std::max<uint64_t>)(cooldownUs, kMinColorChangedReanchorUs);
                }
            }
        } else {
            rt.delayPending = false;
            if (!rt.reanchorPending) {
                rt.firedWhileMatched = false;
            }
        }
    } else {
        if (vRes.matched) {
            const bool canRefire = (cooldownUs > 0ULL) ? (evalUs >= rt.cooldownUntilUs) : !rt.firedWhileMatched;
            if (canRefire) {
                if (delayUs == 0ULL) {
                    if (onFire(cfg, rt)) {
                        ++rt.triggersFired;
                    }
                    rt.cooldownUntilUs   = evalUs + cooldownUs;
                    rt.firedWhileMatched = true;
                } else if (!rt.delayPending) {
                    rt.delayPending  = true;
                    rt.delayFireAtUs = evalUs + delayUs;
                } else if (evalUs >= rt.delayFireAtUs) {
                    rt.delayPending = false;
                    if (onFire(cfg, rt)) {
                        ++rt.triggersFired;
                    }
                    rt.cooldownUntilUs   = evalUs + cooldownUs;
                    rt.firedWhileMatched = true;
                }
            }
        } else {
            rt.delayPending      = false;
            rt.firedWhileMatched = false;
        }
    }

    return vRes;
}

// Coordinate & anchor resolution (Fixed, ScreenCenter, CursorRelative); defined in pixel_trigger_engine.cpp.
void ResolveSampleCoords(
    const mask::core::ColorTriggerConfig& cfg,
    const MonitorInfoEntry& mon,
    int32_t& outScreenX,
    int32_t& outScreenY
) noexcept;

void ResolveCompiledRoiCoords(
    const mask::runtime::CompiledScreenRoi& roi,
    const MonitorInfoEntry* monitors,
    int monitorCount,
    int32_t cursorX,
    int32_t cursorY,
    bool hasCursorPos,
    int32_t& outScreenX,
    int32_t& outScreenY,
    uint8_t& outMonIdx
) noexcept;

void FillLoupeFromPatch(
    const PixelPatch& patch,
    int32_t centerScreenX,
    int32_t centerScreenY,
    uint32_t outLoupe[ColorTriggerPreviewSnapshot::kLoupeSize * ColorTriggerPreviewSnapshot::kLoupeSize]
) noexcept;

} // namespace mask::triggers::pixel_internal
