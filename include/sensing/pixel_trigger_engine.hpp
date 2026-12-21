#pragma once

// Pure Ring-3 user-mode Screen / Pixel Color & Grayscale Template Trigger engine.
// ZERO process memory reading, ZERO DLL injection.
// Uses standard Windows DXGI Desktop Duplication (ID3D11Device + IDXGIOutputDuplication)
// into a reusable 32x32 D3D11_USAGE_STAGING texture with zero per-frame heap allocations,
// gracefully falling back to a persistent cached 32x32 GDI DIBSection + BitBlt ROI capture.
//
// Schema v3 integration:
//  - Connects directly to `mask::runtime::CompiledSnapshotHolder` to evaluate active
//    `CompiledScreenRoi` conditions across RGB, HSV (circular hue wrap + independent H/S/V tolerances),
//    and CIELAB (precomputed sRGB->Linear->XYZ->Lab LUT Delta-E matching), as well as
//    16x16 / 32x32 grayscale `TemplateSad` via hardware-dispatched `ComputeTemplateSad16x16/32x32`.
//  - Supports `Fixed`, `ScreenCenter`, and `CursorRelative` anchors, `persistenceFrames` debounce,
//    multi-zone boolean evaluation (`AND` / `OR` / `NOT`), and live `15x15` seqlock preview.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "core/core_contracts.hpp"
#include "engine/rule_compiler.hpp"

#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace mask::triggers {

inline constexpr uint32_t kTriggersFileMagic     = 0x4D545247U; // 'MTRG'
inline constexpr uint32_t kTriggersFileVersionV1 = 1U;
inline constexpr uint32_t kTriggersFileVersion   = 2U;
inline constexpr size_t   kMaxMonitors           = 8;

struct MonitorInfoEntry {
    int32_t  left{0}, top{0}, width{1920}, height{1080};
    uint32_t dpi{96};
    bool     isPrimary{true};
    wchar_t  name[32]{L"Monitor 1"};
};

struct ColorTriggerPreviewSnapshot {
    static constexpr int kLoupeSize = 15; // 15x15 pixels (0x00RRGGBB)
    uint32_t loupePixels[kLoupeSize * kLoupeSize]{};
    uint8_t  loupeMatchMask[kLoupeSize * kLoupeSize]{}; // 0=outside zone, 1=inside zone, 3=inside zone + matched
    uint8_t  sampledR{0}, sampledG{0}, sampledB{0};
    uint32_t colorDelta{0};
    int32_t  sampleX{0}, sampleY{0};
    uint32_t lastPipelineUs{0};
    uint32_t avgPipelineUs{0};
    bool     isMatched{false};
    bool     isArmed{false};
    bool     usingDxgi{false};
    bool     isAtomic1x1{false};
    uint64_t triggersFired{0};
};

static_assert(std::is_trivially_copyable_v<ColorTriggerPreviewSnapshot>,
              "ColorTriggerPreviewSnapshot must remain trivially copyable for seqlock transfer.");

class PixelTriggerEngine {
public:
    explicit PixelTriggerEngine(mask::core::EngineSharedState& sharedState) noexcept;
    ~PixelTriggerEngine() noexcept;

    PixelTriggerEngine(const PixelTriggerEngine&) = delete;
    PixelTriggerEngine& operator=(const PixelTriggerEngine&) = delete;

    void Start();
    void Stop() noexcept;

    // ---- Schema v3 Compiled Snapshot & Preview Controls -------------------------------
    void SetSnapshotHolder(mask::runtime::CompiledSnapshotHolder* holder) noexcept;
    void NotifySnapshotUpdated() noexcept;
    void SetPreviewCondition(bool active, uint32_t condIdx) noexcept;
    void SetPreviewRoiTarget(bool active, const mask::runtime::CompiledScreenRoi& roi) noexcept;

    // ---- Legacy Slot Preview & Config API --------------------------------------------
    void SetPreviewActive(bool active, uint8_t previewSlotIndex) noexcept;
    void UpdateConfig(size_t index, const mask::core::ColorTriggerConfig& cfg) noexcept;
    void UpdateAllConfigs(
        const std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers>& cfgs
    ) noexcept;

    [[nodiscard]] ColorTriggerPreviewSnapshot GetPreviewSnapshot() const noexcept;
    void ResetArmedStates() noexcept;

    // ---- Screen / Monitor / Template / Color Helpers ---------------------------------
    [[nodiscard]] static int EnumerateMonitors(std::array<MonitorInfoEntry, 8>& outMonitors) noexcept;
    [[nodiscard]] static bool SamplePixelAt(
        int32_t screenX,
        int32_t screenY,
        uint8_t& outR,
        uint8_t& outG,
        uint8_t& outB
    ) noexcept;

    /**
     * @brief Captures a 16x16 or 32x32 8-bit grayscale template centered on `(centerScreenX, centerScreenY)`
     *        directly from the screen for `RoiMatchMode::TemplateSad` eyedropper snapshots.
     */
    [[nodiscard]] static bool CaptureGrayscaleTemplateFromScreen(
        int32_t centerScreenX,
        int32_t centerScreenY,
        uint8_t templateSize, // 16 or 32
        uint8_t* outGrayscalePixels,
        size_t outCapacity
    ) noexcept;

    [[nodiscard]] static bool CaptureGrayscaleTemplateFromScreen(
        int32_t centerScreenX,
        int32_t centerScreenY,
        uint8_t templateSize, // 16 or 32
        std::vector<uint8_t>& outGrayscalePixels
    );

    /**
     * @brief Evaluates all ScreenRoi conditions in `rule` (`AND`/`OR`/`NOT` + `SkipNextNode`)
     *        directly against the debounced bitmask in `holder`.
     */
    [[nodiscard]] static bool EvaluateRuleScreenRoiGroup(
        const mask::runtime::CompiledRuleSnapshot& snap,
        const mask::runtime::CompiledRule& rule,
        const mask::runtime::CompiledSnapshotHolder& holder,
        bool* outSkipFirstAction = nullptr
    ) noexcept;

    static void RgbToHsv(
        uint8_t r,
        uint8_t g,
        uint8_t b,
        float& outH,
        float& outS,
        float& outV
    ) noexcept;

    static void HsvToRgb(
        float hDeg,
        float sPct,
        float vPct,
        uint8_t& outR,
        uint8_t& outG,
        uint8_t& outB
    ) noexcept;

    static void RgbToLab(
        uint8_t r,
        uint8_t g,
        uint8_t b,
        float& outL,
        float& outA,
        float& outB
    ) noexcept;

    static void LabToRgb(
        float l,
        float a,
        float b,
        uint8_t& outR,
        uint8_t& outG,
        uint8_t& outB
    ) noexcept;

    static void TargetColorToRgb(
        mask::rules::ColorSpaceMode space,
        const float targetColor[3],
        uint8_t& outR,
        uint8_t& outG,
        uint8_t& outB
    ) noexcept;

    static void RgbToTargetColor(
        mask::rules::ColorSpaceMode space,
        uint8_t r,
        uint8_t g,
        uint8_t b,
        float outColor[3]
    ) noexcept;

    static void ConvertTargetColorSpace(
        mask::rules::ColorSpaceMode fromSpace,
        mask::rules::ColorSpaceMode toSpace,
        float inOutColor[3],
        float inOutTolerance[3]
    ) noexcept;

    [[nodiscard]] static float ComputeHueCircularDeltaDeg(float h1Deg, float h2Deg) noexcept;
    [[nodiscard]] static float ComputeLabDeltaE(
        float l1, float a1, float b1,
        float l2, float a2, float b2
    ) noexcept;
    [[nodiscard]] static uint8_t RgbToGrayscale(uint8_t r, uint8_t g, uint8_t b) noexcept;

    // ---- Legacy Binary Persistence ---------------------------------------------------
    [[nodiscard]] static bool SaveTriggers(
        const wchar_t* path,
        const std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers>& cfgs
    ) noexcept;
    [[nodiscard]] static bool LoadTriggers(
        const wchar_t* path,
        std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers>& outCfgs
    ) noexcept;

    /**
     * @brief Deterministic offline verification for RGB/HSV circular hue wrap/CIELAB Delta-E,
     *        TemplateSad 16x16/32x32, CursorRelative anchoring, persistence debounce,
     *        multi-zone AND/OR/NOT logic, ColorChanged zero-spam, and <50 us/frame throughput.
     */
    [[nodiscard]] static bool RunTriggerSelfTest(double& outAvgUs) noexcept;

    /**
     * @brief Verifies v1 -> v2 triggers.bin binary migration using %TEMP%.
     */
    [[nodiscard]] static bool RunSaveMigrationSelfTest() noexcept;

private:
    enum class PreviewMode : uint8_t {
        None              = 0,
        LegacySlot        = 1,
        CompiledCondition = 2,
        DirectRoi         = 3
    };

    void SignalWake() noexcept;
    void PublishPreview(const ColorTriggerPreviewSnapshot& snap) noexcept;
    void PushAuxCommand(const mask::core::AuxOutputCommand& cmd) noexcept;

    static DWORD WINAPI WorkerThreadProc(LPVOID param) noexcept;
    void WaitForNextTick(HANDLE waitTimer, uint32_t intervalUs) noexcept;
    void WorkerLoop() noexcept;

    mask::core::EngineSharedState& sharedState_;

    SRWLOCK lifecycleLock_ = SRWLOCK_INIT;
    HANDLE  workerThread_{nullptr};
    HANDLE  wakeEvent_{nullptr};

    mutable SRWLOCK configLock_ = SRWLOCK_INIT;
    std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers> configs_{};
    std::atomic<uint64_t> configVersion_{0};

    std::atomic<mask::runtime::CompiledSnapshotHolder*> snapshotHolder_{nullptr};

    std::atomic<bool>     stopRequested_{false};
    std::atomic<bool>     resetRequested_{false};
    std::atomic<bool>     previewActive_{false};
    std::atomic<uint8_t>  previewMode_{static_cast<uint8_t>(PreviewMode::None)};
    std::atomic<uint8_t>  previewSlotIndex_{0};
    std::atomic<uint32_t> previewCondIndex_{0};

    mutable SRWLOCK                    previewDirectLock_ = SRWLOCK_INIT;
    mask::runtime::CompiledScreenRoi   previewDirectRoi_{};
    std::atomic<uint64_t>              previewDirectVersion_{0};

    std::atomic<uint64_t>       previewSeq_{0};
    ColorTriggerPreviewSnapshot previewSnapshot_{};
};

} // namespace mask::triggers
