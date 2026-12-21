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

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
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
#include <vector>

namespace mask::triggers {

namespace {

inline constexpr int32_t  kPatchSize                = 32;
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

[[nodiscard]] bool SanitizeBool(const bool& value) noexcept {
    uint8_t raw = 0;
    std::memcpy(&raw, &value, 1);
    return raw != 0;
}

[[nodiscard]] uint64_t QueryMonotonicUs() noexcept {
    static const int64_t kQpf = []() noexcept {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return (f.QuadPart > 0) ? f.QuadPart : 10'000'000LL;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const uint64_t ticks = static_cast<uint64_t>(now.QuadPart);
    const uint64_t freq  = static_cast<uint64_t>(kQpf);
    const uint64_t sec   = ticks / freq;
    const uint64_t rem   = ticks % freq;
    return sec * 1'000'000ULL + (rem * 1'000'000ULL) / freq;
}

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

// =====================================================================================
//  Monitor & DPI Helpers
// =====================================================================================

[[nodiscard]] uint32_t QueryMonitorEffectiveDpi(HMONITOR hMonitor) noexcept {
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static const GetDpiForMonitorFn fn = []() noexcept -> GetDpiForMonitorFn {
        HMODULE mod = GetModuleHandleW(L"shcore.dll");
        if (mod == nullptr) {
            mod = LoadLibraryW(L"shcore.dll");
        }
        if (mod == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(mod, "GetDpiForMonitor"));
    }();

    if (fn != nullptr && hMonitor != nullptr) {
        UINT dpiX = 96U;
        UINT dpiY = 96U;
        if (SUCCEEDED(fn(hMonitor, 0 /* MDT_EFFECTIVE_DPI */, &dpiX, &dpiY)) && dpiX >= 48U && dpiX <= 960U) {
            return static_cast<uint32_t>(dpiX);
        }
    }

    const HDC screenDc = GetDC(nullptr);
    uint32_t dpi = 96U;
    if (screenDc != nullptr) {
        const int logPixels = GetDeviceCaps(screenDc, LOGPIXELSX);
        ReleaseDC(nullptr, screenDc);
        if (logPixels >= 48 && logPixels <= 960) {
            dpi = static_cast<uint32_t>(logPixels);
        }
    }
    return dpi;
}

struct MonitorEnumContext {
    std::array<MonitorInfoEntry, kMaxMonitors>* out{nullptr};
    int count{0};
};

BOOL CALLBACK EnumMonitorsProc(
    HMONITOR hMonitor,
    HDC /*hdcMonitor*/,
    LPRECT /*lprcMonitor*/,
    LPARAM dwData
) noexcept {
    auto* ctx = reinterpret_cast<MonitorEnumContext*>(dwData);
    if (ctx == nullptr || ctx->out == nullptr || ctx->count >= static_cast<int>(kMaxMonitors)) {
        return FALSE;
    }

    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hMonitor, &mi) == FALSE) {
        return TRUE;
    }

    MonitorInfoEntry entry{};
    entry.left      = static_cast<int32_t>(mi.rcMonitor.left);
    entry.top       = static_cast<int32_t>(mi.rcMonitor.top);
    entry.width     = (std::max<int32_t>)(1, static_cast<int32_t>(mi.rcMonitor.right - mi.rcMonitor.left));
    entry.height    = (std::max<int32_t>)(1, static_cast<int32_t>(mi.rcMonitor.bottom - mi.rcMonitor.top));
    entry.dpi       = QueryMonitorEffectiveDpi(hMonitor);
    entry.isPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0U;

    (*ctx->out)[static_cast<size_t>(ctx->count)] = entry;
    ++ctx->count;
    return (ctx->count < static_cast<int>(kMaxMonitors)) ? TRUE : FALSE;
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

void SanitizeTriggerConfig(mask::core::ColorTriggerConfig& c, size_t slotIndex) noexcept {
    c.slotIndex = static_cast<uint8_t>(slotIndex);
    c.inUse     = SanitizeBool(c.inUse);
    c.enabled   = c.inUse ? SanitizeBool(c.enabled) : false;

    if (c.mode > static_cast<uint8_t>(mask::core::ColorTriggerMode::ColorChanged)) {
        c.mode = static_cast<uint8_t>(mask::core::ColorTriggerMode::MatchColor);
    }
    if (c.actionKind > static_cast<uint8_t>(mask::core::ColorTriggerActionKind::RunComplexSeq)) {
        c.actionKind = static_cast<uint8_t>(mask::core::ColorTriggerActionKind::ClickKey);
    }
    if (c.armMode > 2U) {
        c.armMode = 0U;
    }
    if (c.monitorIndex >= static_cast<uint8_t>(kMaxMonitors)) {
        c.monitorIndex = 0U;
    }
    if (c.sampleRadius > static_cast<uint8_t>(kMaxLoupeRadius)) {
        c.sampleRadius = static_cast<uint8_t>(kMaxLoupeRadius);
    }

    c.reserved[0] = (c.reserved[0] == static_cast<uint8_t>(mask::core::ColorTriggerMatchRule::ZoneAverage))
        ? static_cast<uint8_t>(mask::core::ColorTriggerMatchRule::ZoneAverage)
        : static_cast<uint8_t>(mask::core::ColorTriggerMatchRule::AnyPixel);
    c.reserved[1] = 0U;
    c.reserved[2] = 0U;

    c.armVk    = static_cast<uint16_t>(c.armVk & 0xFFU);
    c.actionVk = static_cast<uint16_t>(c.actionVk & 0xFFU);

    if (c.actionKind == static_cast<uint8_t>(mask::core::ColorTriggerActionKind::RunMacroSlot) &&
        c.linkedIndex >= static_cast<uint8_t>(mask::core::kMaxMacroSlots)) {
        c.linkedIndex = 0U;
    } else if (c.actionKind == static_cast<uint8_t>(mask::core::ColorTriggerActionKind::RunComplexSeq) &&
               c.linkedIndex >= static_cast<uint8_t>(mask::core::kMaxComplexSequences)) {
        c.linkedIndex = 0U;
    }

    c.name[std::size(c.name) - 1U] = L'\0';
    if (c.name[0] == L'\0') {
        wcscpy_s(c.name, L"Color trigger");
    }
}

void MigrateTriggerV1ToV2(mask::core::ColorTriggerConfig& c, size_t slotIndex) noexcept {
    if (c.mode > static_cast<uint8_t>(mask::core::ColorTriggerMode::ColorChanged)) {
        c.mode = static_cast<uint8_t>(mask::core::ColorTriggerMode::MatchColor);
    }
    if (c.actionKind > static_cast<uint8_t>(mask::core::ColorTriggerActionKind::RunComplexSeq)) {
        c.actionKind = static_cast<uint8_t>(mask::core::ColorTriggerActionKind::ClickKey);
    }
    SanitizeTriggerConfig(c, slotIndex);
}

[[nodiscard]] bool ReadTriggersFileRaw(const wchar_t* path, TriggersFileImage& out) noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return false;
    }
    const HANDLE h = CreateFileW(
        path,
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER fileSize{};
    const bool sizeOk = GetFileSizeEx(h, &fileSize) != FALSE;

    bool ok = false;
    if (sizeOk && fileSize.QuadPart == static_cast<LONGLONG>(sizeof(TriggersFileImage))) {
        TriggersFileImage loaded{};
        DWORD bytesRead = 0;
        if (ReadFile(h, &loaded, static_cast<DWORD>(sizeof(TriggersFileImage)), &bytesRead, nullptr) != FALSE &&
            bytesRead == static_cast<DWORD>(sizeof(TriggersFileImage)) &&
            loaded.magic == kTriggersFileMagic &&
            loaded.count == static_cast<uint32_t>(mask::core::kMaxColorTriggers)) {
            if (loaded.version == kTriggersFileVersion) {
                out = loaded;
                ok  = true;
            } else if (loaded.version == kTriggersFileVersionV1) {
                TriggersFileImageV1 v1{};
                std::memcpy(&v1, &loaded, sizeof(TriggersFileImageV1));
                out.magic    = kTriggersFileMagic;
                out.version  = kTriggersFileVersion;
                out.count    = static_cast<uint32_t>(mask::core::kMaxColorTriggers);
                out.reserved = 0U;
                for (size_t i = 0; i < mask::core::kMaxColorTriggers; ++i) {
                    out.triggers[i] = v1.triggers[i];
                    MigrateTriggerV1ToV2(out.triggers[i], i);
                }
                ok = true;
            }
        }
    }

    CloseHandle(h);
    return ok;
}

[[nodiscard]] bool WriteFileAtomic(const wchar_t* path, const void* data, size_t size) noexcept {
    if (path == nullptr || path[0] == L'\0' || data == nullptr || size == 0U) {
        return false;
    }

    wchar_t tmp[1040]{};
    wchar_t bak[1040]{};
    if (std::swprintf(tmp, std::size(tmp), L"%ls.tmp", path) < 0 ||
        std::swprintf(bak, std::size(bak), L"%ls.bak", path) < 0) {
        return false;
    }

    wchar_t dir[1040]{};
    if (wcscpy_s(dir, path) == 0) {
        if (wchar_t* slash = std::wcsrchr(dir, L'\\')) {
            *slash = L'\0';
            if (dir[0] != L'\0') {
                CreateDirectoryW(dir, nullptr);
            }
        }
    }

    const HANDLE h = CreateFileW(
        tmp,
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    DWORD written = 0;
    const bool ok = WriteFile(h, data, static_cast<DWORD>(size), &written, nullptr) != FALSE &&
                    written == static_cast<DWORD>(size) &&
                    FlushFileBuffers(h) != FALSE;
    CloseHandle(h);

    if (!ok) {
        DeleteFileW(tmp);
        return false;
    }

    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES &&
        ReplaceFileW(path, tmp, bak, REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr) != FALSE) {
        return true;
    }
    if (MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE) {
        return true;
    }

    DeleteFileW(tmp);
    return false;
}

void CleanupTempFileTriplet(const wchar_t* path) noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return;
    }
    DeleteFileW(path);
    wchar_t aux[1040]{};
    if (std::swprintf(aux, std::size(aux), L"%ls.bak", path) >= 0) {
        DeleteFileW(aux);
    }
    if (std::swprintf(aux, std::size(aux), L"%ls.tmp", path) >= 0) {
        DeleteFileW(aux);
    }
}

[[nodiscard]] bool BuildUniqueTempFilePath(const wchar_t* tag, wchar_t* outPath, size_t outCap) noexcept {
    static std::atomic<uint32_t> s_seq{0};
    wchar_t tempDir[MAX_PATH]{};
    const DWORD len = GetTempPathW(static_cast<DWORD>(std::size(tempDir)), tempDir);
    if (len == 0U || len >= static_cast<DWORD>(std::size(tempDir))) {
        return false;
    }
    const uint32_t seq = s_seq.fetch_add(1U, std::memory_order_relaxed);
    return std::swprintf(
        outPath,
        outCap,
        L"%ls%ls_%lu_%u.bin",
        tempDir,
        tag,
        static_cast<unsigned long>(GetCurrentProcessId()),
        static_cast<unsigned>(seq)) > 0;
}

// =====================================================================================
//  Ring-3 Capture Engines (32x32 GDI DIBSection + DXGI Desktop Duplication)
// =====================================================================================

class GdiRoiCapture {
public:
    GdiRoiCapture() noexcept = default;
    ~GdiRoiCapture() noexcept { Shutdown(); }

    GdiRoiCapture(const GdiRoiCapture&) = delete;
    GdiRoiCapture& operator=(const GdiRoiCapture&) = delete;

    [[nodiscard]] bool EnsureInitialized() noexcept {
        if (memDc_ != nullptr && dib_ != nullptr && bits_ != nullptr) {
            return true;
        }
        Shutdown();

        const HDC screenDc = GetDC(nullptr);
        if (screenDc == nullptr) {
            return false;
        }

        memDc_ = CreateCompatibleDC(screenDc);
        ReleaseDC(nullptr, screenDc);
        if (memDc_ == nullptr) {
            return false;
        }

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = kPatchSize;
        bmi.bmiHeader.biHeight      = -kPatchSize; // Top-down DIB
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* rawBits = nullptr;
        dib_ = CreateDIBSection(memDc_, &bmi, DIB_RGB_COLORS, &rawBits, nullptr, 0);
        if (dib_ == nullptr || rawBits == nullptr) {
            Shutdown();
            return false;
        }

        oldBmp_ = SelectObject(memDc_, dib_);
        bits_   = static_cast<uint32_t*>(rawBits);
        return true;
    }

    void Shutdown() noexcept {
        if (memDc_ != nullptr) {
            if (oldBmp_ != nullptr) {
                SelectObject(memDc_, oldBmp_);
                oldBmp_ = nullptr;
            }
            if (dib_ != nullptr) {
                DeleteObject(dib_);
                dib_ = nullptr;
            }
            DeleteDC(memDc_);
            memDc_ = nullptr;
        } else if (dib_ != nullptr) {
            DeleteObject(dib_);
            dib_ = nullptr;
        }
        bits_ = nullptr;
    }

    [[nodiscard]] bool CaptureRect(
        int32_t screenLeft,
        int32_t screenTop,
        int32_t width,
        int32_t height,
        uint32_t outPatch[kPatchSize * kPatchSize]
    ) noexcept {
        if (width <= 0 || height <= 0 || width > kPatchSize || height > kPatchSize) {
            return false;
        }
        if (!EnsureInitialized()) {
            return false;
        }

        const HDC screenDc = GetDC(nullptr);
        if (screenDc == nullptr) {
            return false;
        }

        const BOOL ok = BitBlt(memDc_, 0, 0, width, height, screenDc, screenLeft, screenTop, SRCCOPY);
        const BOOL flushed = GdiFlush();
        ReleaseDC(nullptr, screenDc);
        if (ok == FALSE || !flushed) {
            return false;
        }

        for (int32_t y = 0; y < height; ++y) {
            const uint32_t* srcRow = bits_ + static_cast<size_t>(y * kPatchSize);
            uint32_t*       dstRow = outPatch + static_cast<size_t>(y * kPatchSize);
            for (int32_t x = 0; x < width; ++x) {
                dstRow[x] = srcRow[x] & 0x00FFFFFFU; // BGRA little-endian -> 0x00RRGGBB
            }
        }
        return true;
    }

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

    [[nodiscard]] uint32_t SampleClamped(int32_t screenX, int32_t screenY) const noexcept {
        if (!valid || width <= 0 || height <= 0) {
            return 0U;
        }
        const int32_t lx = std::clamp(screenX - originScreenX, 0, width - 1);
        const int32_t ly = std::clamp(screenY - originScreenY, 0, height - 1);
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

    DxgiDesktopCapture() noexcept {
        dirtyRects_.reserve(64U);
        moveRectScratch_.reserve(64U * sizeof(DXGI_OUTDUPL_MOVE_RECT));
    }
    ~DxgiDesktopCapture() noexcept { Shutdown(); }

    DxgiDesktopCapture(const DxgiDesktopCapture&) = delete;
    DxgiDesktopCapture& operator=(const DxgiDesktopCapture&) = delete;

    void Shutdown() noexcept {
        for (auto& out : outputs_) {
            if (out.frameAcquired && out.dup != nullptr) {
                out.dup->ReleaseFrame();
            }
            SafeRelease(out.acquiredTex);
            SafeRelease(out.dup);
            out = OutputSlot{};
        }
        outputCount_ = 0;
        dirtyRects_.clear();
        dirtyRectsSlotIdx_ = kMaxMonitors;
        SafeRelease(atomicStagingTex_);
        SafeRelease(stagingTex_);
        stagingFormat_ = DXGI_FORMAT_B8G8R8A8_UNORM;
        SafeRelease(context_);
        SafeRelease(device_);
        initialized_ = false;
    }

    [[nodiscard]] bool IsReady() const noexcept {
        return initialized_ && device_ != nullptr && context_ != nullptr && stagingTex_ != nullptr;
    }

    [[nodiscard]] bool EnsureInitialized(uint64_t nowUs, const MonitorInfoEntry& mon) noexcept {
        if (IsReady()) {
            return true;
        }
        if (nowUs < retryAfterUs_) {
            return false;
        }

        Shutdown();
        if (dirtyRects_.capacity() < 64U) {
            dirtyRects_.reserve(64U);
        }
        if (moveRectScratch_.capacity() < 64U * sizeof(DXGI_OUTDUPL_MOVE_RECT)) {
            moveRectScratch_.reserve(64U * sizeof(DXGI_OUTDUPL_MOVE_RECT));
        }

        IDXGIFactory1* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) ||
            factory == nullptr) {
            retryAfterUs_ = nowUs + kRetryBackoffUs;
            return false;
        }

        IDXGIAdapter1* chosenAdapter   = nullptr;
        IDXGIAdapter1* fallbackAdapter = nullptr;
        for (UINT ai = 0; ; ++ai) {
            IDXGIAdapter1* adapter = nullptr;
            if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (adapter == nullptr) {
                continue;
            }

            DXGI_ADAPTER_DESC1 desc{};
            adapter->GetDesc1(&desc);
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0U) {
                adapter->Release();
                continue;
            }

            bool hasTarget   = false;
            bool hasAnyOutput = false;
            for (UINT oi = 0; ; ++oi) {
                IDXGIOutput* output = nullptr;
                if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND) {
                    break;
                }
                if (output != nullptr) {
                    DXGI_OUTPUT_DESC od{};
                    if (SUCCEEDED(output->GetDesc(&od)) && od.AttachedToDesktop != FALSE) {
                        hasAnyOutput = true;
                        if (od.DesktopCoordinates.left == mon.left && od.DesktopCoordinates.top == mon.top) {
                            hasTarget = true;
                        }
                    }
                    output->Release();
                }
            }

            if (hasTarget) {
                chosenAdapter = adapter;
                break;
            }
            if (hasAnyOutput && fallbackAdapter == nullptr) {
                fallbackAdapter = adapter;
            } else {
                adapter->Release();
            }
        }

        if (chosenAdapter == nullptr) {
            chosenAdapter   = fallbackAdapter;
            fallbackAdapter = nullptr;
        } else {
            SafeRelease(fallbackAdapter);
        }

        const D3D_FEATURE_LEVEL featureLevels[3] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1
        };
        D3D_FEATURE_LEVEL actualLevel = D3D_FEATURE_LEVEL_11_0;
        const UINT createFlags        = D3D11_CREATE_DEVICE_SINGLETHREADED;

        HRESULT hr = E_FAIL;
        if (chosenAdapter != nullptr) {
            hr = D3D11CreateDevice(
                chosenAdapter,
                D3D_DRIVER_TYPE_UNKNOWN,
                nullptr,
                createFlags,
                featureLevels,
                static_cast<UINT>(std::size(featureLevels)),
                D3D11_SDK_VERSION,
                &device_,
                &actualLevel,
                &context_
            );
        } else {
            hr = D3D11CreateDevice(
                nullptr,
                D3D_DRIVER_TYPE_HARDWARE,
                nullptr,
                createFlags,
                featureLevels,
                static_cast<UINT>(std::size(featureLevels)),
                D3D11_SDK_VERSION,
                &device_,
                &actualLevel,
                &context_
            );
        }

        SafeRelease(factory);

        if (FAILED(hr) || device_ == nullptr || context_ == nullptr) {
            SafeRelease(chosenAdapter);
            Shutdown();
            retryAfterUs_ = nowUs + kRetryBackoffUs;
            return false;
        }

        {
            IDXGIDevice1* dxgiDev1 = nullptr;
            if (SUCCEEDED(device_->QueryInterface(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(&dxgiDev1))) &&
                dxgiDev1 != nullptr) {
                dxgiDev1->SetMaximumFrameLatency(1U);
                dxgiDev1->Release();
            }
        }

        if (!EnsureStagingTextureFormat(DXGI_FORMAT_B8G8R8A8_UNORM)) {
            SafeRelease(chosenAdapter);
            Shutdown();
            retryAfterUs_ = nowUs + kRetryBackoffUs;
            return false;
        }

        IDXGIAdapter* activeAdapter = nullptr;
        if (chosenAdapter != nullptr) {
            activeAdapter = chosenAdapter;
        } else {
            IDXGIDevice* dxgiDevice = nullptr;
            if (SUCCEEDED(device_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice))) &&
                dxgiDevice != nullptr) {
                dxgiDevice->GetAdapter(&activeAdapter);
                dxgiDevice->Release();
            }
        }

        if (activeAdapter != nullptr) {
            for (UINT oi = 0; outputCount_ < kMaxMonitors; ++oi) {
                IDXGIOutput* output = nullptr;
                if (activeAdapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND) {
                    break;
                }
                if (output == nullptr) {
                    continue;
                }
                DXGI_OUTPUT_DESC od{};
                if (SUCCEEDED(output->GetDesc(&od)) && od.AttachedToDesktop != FALSE) {
                    auto& slot       = outputs_[outputCount_];
                    slot.outputIndex = oi;
                    slot.desktopRect = od.DesktopCoordinates;
                    slot.valid       = true;
                    ++outputCount_;
                }
                output->Release();
            }
            activeAdapter->Release();
        }

        if (outputCount_ == 0U) {
            Shutdown();
            retryAfterUs_ = nowUs + kRetryBackoffUs;
            return false;
        }

        initialized_ = true;
        return true;
    }

    [[nodiscard]] AcquireStatus AcquireMonitorFrame(
        const MonitorInfoEntry& mon,
        uint64_t nowUs,
        uint32_t timeoutMs,
        size_t& outSlotIdx
    ) noexcept {
        outSlotIdx = kMaxMonitors;

        if (!EnsureInitialized(nowUs, mon)) {
            return AcquireStatus::Unavailable;
        }

        const size_t idx = FindOutputForMonitor(mon);
        if (idx >= outputCount_) {
            return AcquireStatus::Unavailable;
        }
        auto& slot = outputs_[idx];

        if (slot.dup == nullptr) {
            if (nowUs < slot.dupRetryAfterUs) {
                return AcquireStatus::Unavailable;
            }
            if (!OpenDuplicationForSlot(slot)) {
                slot.dupRetryAfterUs = nowUs + kRetryBackoffUs;
                return AcquireStatus::Unavailable;
            }
        }

        if (slot.frameAcquired) {
            ReleaseAcquiredFrame(idx);
        }

        DXGI_OUTDUPL_FRAME_INFO frameInfo{};
        IDXGIResource* desktopRes = nullptr;
        const HRESULT hr = slot.dup->AcquireNextFrame(timeoutMs, &frameInfo, &desktopRes);

        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            SafeRelease(desktopRes);
            outSlotIdx = idx;
            return AcquireStatus::WaitTimeout;
        }

        if (hr == DXGI_ERROR_ACCESS_LOST ||
            hr == DXGI_ERROR_DEVICE_REMOVED ||
            hr == DXGI_ERROR_DEVICE_RESET ||
            hr == E_ACCESSDENIED) {
            SafeRelease(desktopRes);
            Shutdown();
            retryAfterUs_ = nowUs + kRetryBackoffUs;
            return AcquireStatus::AccessLost;
        }

        if (FAILED(hr) || desktopRes == nullptr) {
            SafeRelease(desktopRes);
            return AcquireStatus::Unavailable;
        }

        // If the very first frame has LastPresentTime == 0, release and drain up to 4 times
        // in case a presented frame is already queued behind it.
        if (frameInfo.LastPresentTime.QuadPart == 0 && !slot.everGotFrame) {
            desktopRes->Release();
            desktopRes = nullptr;
            slot.dup->ReleaseFrame();

            for (int drain = 0; drain < 4; ++drain) {
                DXGI_OUTDUPL_FRAME_INFO nextInfo{};
                IDXGIResource* nextRes = nullptr;
                const HRESULT nextHr = slot.dup->AcquireNextFrame(0U, &nextInfo, &nextRes);
                if (nextHr == DXGI_ERROR_WAIT_TIMEOUT) {
                    SafeRelease(nextRes);
                    break;
                }
                if (nextHr == DXGI_ERROR_ACCESS_LOST ||
                    nextHr == DXGI_ERROR_DEVICE_REMOVED ||
                    nextHr == DXGI_ERROR_DEVICE_RESET ||
                    nextHr == E_ACCESSDENIED) {
                    SafeRelease(nextRes);
                    Shutdown();
                    retryAfterUs_ = nowUs + kRetryBackoffUs;
                    return AcquireStatus::AccessLost;
                }
                if (FAILED(nextHr) || nextRes == nullptr) {
                    SafeRelease(nextRes);
                    break;
                }
                if (nextInfo.LastPresentTime.QuadPart != 0) {
                    frameInfo  = nextInfo;
                    desktopRes = nextRes;
                    break;
                }
                nextRes->Release();
                slot.dup->ReleaseFrame();
            }

            if (desktopRes == nullptr) {
                outSlotIdx = idx;
                return AcquireStatus::WaitTimeout;
            }
        }

        const bool hadEverGotFrame = slot.everGotFrame;
        const bool hadPixelChange  = (frameInfo.LastPresentTime.QuadPart != 0 || !hadEverGotFrame);

        slot.hasValidDirtyRects = false;
        dirtyRects_.clear();
        if (hadEverGotFrame && frameInfo.TotalMetadataBufferSize > 0U) {
            if (moveRectScratch_.size() < frameInfo.TotalMetadataBufferSize) {
                moveRectScratch_.resize(frameInfo.TotalMetadataBufferSize);
            }
            UINT moveRectsSize = 0U;
            const HRESULT moveHr = slot.dup->GetFrameMoveRects(
                static_cast<UINT>(moveRectScratch_.size()),
                reinterpret_cast<DXGI_OUTDUPL_MOVE_RECT*>(moveRectScratch_.data()),
                &moveRectsSize
            );
            if (SUCCEEDED(moveHr) && moveRectsSize == 0U) {
                const size_t maxDirtyCount = (std::max<size_t>)(
                    64U,
                    (static_cast<size_t>(frameInfo.TotalMetadataBufferSize) + sizeof(RECT) - 1U) / sizeof(RECT)
                );
                dirtyRects_.resize(maxDirtyCount);
                UINT dirtyRectsSize = 0U;
                const HRESULT dirtyHr = slot.dup->GetFrameDirtyRects(
                    static_cast<UINT>(dirtyRects_.size() * sizeof(RECT)),
                    dirtyRects_.data(),
                    &dirtyRectsSize
                );
                if (SUCCEEDED(dirtyHr)) {
                    dirtyRects_.resize(static_cast<size_t>(dirtyRectsSize) / sizeof(RECT));
                    slot.hasValidDirtyRects = true;
                    dirtyRectsSlotIdx_      = idx;
                } else {
                    dirtyRects_.clear();
                }
            }
        }

        ID3D11Texture2D* desktopTex = nullptr;
        const HRESULT qiHr = desktopRes->QueryInterface(
            __uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&desktopTex)
        );
        desktopRes->Release();

        if (FAILED(qiHr) || desktopTex == nullptr) {
            slot.dup->ReleaseFrame();
            return AcquireStatus::Unavailable;
        }

        slot.acquiredTex             = desktopTex;
        slot.frameAcquired           = true;
        slot.everGotFrame            = true;
        slot.lastFrameHadPixelChange = hadPixelChange;
        outSlotIdx                   = idx;
        return AcquireStatus::FrameReady;
    }

    [[nodiscard]] bool TryCopyRoiBatchViaMapDesktopSurface(
        size_t slotIdx,
        const RoiCopyRequest* requests,
        size_t count
    ) noexcept {
        if (count == 0U || requests == nullptr) {
            return true;
        }
        if (slotIdx >= outputCount_) {
            return false;
        }
        auto& slot = outputs_[slotIdx];
        if (!slot.frameAcquired || slot.dup == nullptr || !slot.inSystemMemory) {
            return false;
        }
        const DXGI_FORMAT fmt = slot.duplDesc.ModeDesc.Format;
        if (fmt != DXGI_FORMAT_B8G8R8A8_UNORM && fmt != DXGI_FORMAT_B8G8R8X8_UNORM) {
            return false;
        }
        if (slot.duplDesc.Rotation != DXGI_MODE_ROTATION_IDENTITY &&
            slot.duplDesc.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED) {
            return false;
        }

        const int32_t monLeft = static_cast<int32_t>(slot.desktopRect.left);
        const int32_t monTop  = static_cast<int32_t>(slot.desktopRect.top);
        const int32_t surfW   = (slot.duplDesc.ModeDesc.Width > 0U)
            ? static_cast<int32_t>(slot.duplDesc.ModeDesc.Width)
            : static_cast<int32_t>(slot.desktopRect.right - slot.desktopRect.left);
        const int32_t surfH   = (slot.duplDesc.ModeDesc.Height > 0U)
            ? static_cast<int32_t>(slot.duplDesc.ModeDesc.Height)
            : static_cast<int32_t>(slot.desktopRect.bottom - slot.desktopRect.top);
        if (surfW <= 0 || surfH <= 0) {
            return false;
        }

        DXGI_MAPPED_RECT mappedRect{};
        const HRESULT hr = slot.dup->MapDesktopSurface(&mappedRect);
        if (FAILED(hr) || mappedRect.pBits == nullptr || mappedRect.Pitch <= 0) {
            return false;
        }

        const size_t pitch = static_cast<size_t>(mappedRect.Pitch);
        for (size_t i = 0U; i < count; ++i) {
            const auto& req = requests[i];
            if (req.outPatch == nullptr) {
                continue;
            }
            const int32_t localLeft   = std::clamp(req.screenLeft - monLeft, 0, surfW - 1);
            const int32_t localTop    = std::clamp(req.screenTop - monTop, 0, surfH - 1);
            const int32_t localRight  = std::clamp(localLeft + std::clamp(req.reqWidth, 1, kPatchSize), localLeft + 1, surfW);
            const int32_t localBottom = std::clamp(localTop + std::clamp(req.reqHeight, 1, kPatchSize), localTop + 1, surfH);
            const int32_t copyW       = localRight - localLeft;
            const int32_t copyH       = localBottom - localTop;

            if (copyW == 1 && copyH == 1) {
                const uint8_t* srcPx = mappedRect.pBits +
                    static_cast<size_t>(localTop) * pitch +
                    static_cast<size_t>(localLeft) * 4U;
                uint32_t rawPx = 0U;
                std::memcpy(&rawPx, srcPx, sizeof(rawPx));
                req.outPatch->pixels[0] = rawPx & 0x00FFFFFFU;
            } else {
                for (int32_t y = 0; y < copyH; ++y) {
                    const uint8_t* srcRow = mappedRect.pBits +
                        static_cast<size_t>(localTop + y) * pitch +
                        static_cast<size_t>(localLeft) * 4U;
                    uint32_t* dstRow = req.outPatch->pixels + static_cast<size_t>(y * kPatchSize);
                    CopyRowTo00RRGGBB(fmt, srcRow, dstRow, copyW);
                }
            }

            req.outPatch->originScreenX = monLeft + localLeft;
            req.outPatch->originScreenY = monTop + localTop;
            req.outPatch->width         = copyW;
            req.outPatch->height        = copyH;
            req.outPatch->monitorIndex  = req.monitorIndex;
            req.outPatch->valid         = true;
            req.outPatch->fromDxgi      = true;
        }

        slot.dup->UnMapDesktopSurface();
        return true;
    }

    [[nodiscard]] bool CopyRoiBatchFromAcquiredFrame(
        size_t slotIdx,
        const RoiCopyRequest* requests,
        size_t count
    ) noexcept {
        if (count == 0U || requests == nullptr) {
            return true;
        }
        if (!IsReady() || slotIdx >= outputCount_) {
            return false;
        }
        auto& slot = outputs_[slotIdx];
        if (!slot.frameAcquired || slot.acquiredTex == nullptr) {
            return false;
        }

        if (TryCopyRoiBatchViaMapDesktopSurface(slotIdx, requests, count)) {
            return true;
        }

        D3D11_TEXTURE2D_DESC texDesc{};
        slot.acquiredTex->GetDesc(&texDesc);
        if (texDesc.Width == 0U || texDesc.Height == 0U || !IsSupportedFormat(texDesc.Format)) {
            return false;
        }
        if (!EnsureStagingTextureFormat(texDesc.Format)) {
            return false;
        }

        const int32_t monLeft = static_cast<int32_t>(slot.desktopRect.left);
        const int32_t monTop  = static_cast<int32_t>(slot.desktopRect.top);
        const int32_t texW    = static_cast<int32_t>(texDesc.Width);
        const int32_t texH    = static_cast<int32_t>(texDesc.Height);
        const size_t  bpp     = BytesPerPixelForFormat(texDesc.Format);

        struct BatchSlotInfo {
            int32_t     localLeft{0};
            int32_t     localTop{0};
            int32_t     copyW{0};
            int32_t     copyH{0};
            uint8_t     monitorIndex{0};
            PixelPatch* outPatch{nullptr};
        };

        size_t base = 0U;
        while (base < count) {
            bool all1x1 = (atomicStagingTex_ != nullptr);
            if (all1x1) {
                const size_t probeCount = (std::min)(kMaxAtomicBatch, count - base);
                for (size_t k = 0U; k < probeCount; ++k) {
                    const auto& req = requests[base + k];
                    if (req.reqWidth != 1 || req.reqHeight != 1) {
                        all1x1 = false;
                        break;
                    }
                }
            }

            if (all1x1) {
                const size_t chunkCount = (std::min)(kMaxAtomicBatch, count - base);


                for (size_t k = 0U; k < chunkCount; ++k) {
                    const auto& req = requests[base + k];
                    if (req.outPatch == nullptr) {
                        continue;
                    }
                    const int32_t localLeft = std::clamp(req.screenLeft - monLeft, 0, texW - 1);
                    const int32_t localTop  = std::clamp(req.screenTop - monTop, 0, texH - 1);

                    D3D11_BOX srcBox{};
                    srcBox.left   = static_cast<UINT>(localLeft);
                    srcBox.top    = static_cast<UINT>(localTop);
                    srcBox.front  = 0U;
                    srcBox.right  = static_cast<UINT>(localLeft + 1);
                    srcBox.bottom = static_cast<UINT>(localTop + 1);
                    srcBox.back   = 1U;

                    context_->CopySubresourceRegion(
                        atomicStagingTex_,
                        0U,
                        static_cast<UINT>(k),
                        0U,
                        0U,
                        slot.acquiredTex,
                        0U,
                        &srcBox
                    );

                    // Carry the clipped origin on the destination patch.
                    if (req.outPatch) {
                        req.outPatch->originScreenX = monLeft + localLeft;
                        req.outPatch->originScreenY = monTop + localTop;
                    }
                }

                D3D11_MAPPED_SUBRESOURCE mapped{};
                const HRESULT mapHr = MapStagingWithSpin(atomicStagingTex_, 150ULL, mapped);
                if (FAILED(mapHr) || mapped.pData == nullptr) {
                    return false;
                }

                const auto* baseBytes = static_cast<const uint8_t*>(mapped.pData);
                for (size_t k = 0U; k < chunkCount; ++k) {
                    const auto& info = requests[base + k];
                    if (info.outPatch == nullptr) {
                        continue;
                    }
                    const uint8_t* srcPx = baseBytes + k * bpp;
                    if (texDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                        texDesc.Format == DXGI_FORMAT_B8G8R8X8_UNORM ||
                        texDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
                        uint32_t rawPx = 0U;
                        std::memcpy(&rawPx, srcPx, sizeof(rawPx));
                        info.outPatch->pixels[0] = rawPx & 0x00FFFFFFU;
                    } else {
                        CopyRowTo00RRGGBB(texDesc.Format, srcPx, info.outPatch->pixels, 1);
                    }

                    info.outPatch->width         = 1;
                    info.outPatch->height        = 1;
                    info.outPatch->monitorIndex  = info.monitorIndex;
                    info.outPatch->valid         = true;
                    info.outPatch->fromDxgi      = true;
                }

                context_->Unmap(atomicStagingTex_, 0U);
                base += chunkCount;
                continue;
            }

            const size_t chunkCount = (std::min)(kMaxBatchRois, count - base);
            std::array<BatchSlotInfo, kMaxBatchRois> batchInfo{};

            for (size_t k = 0U; k < chunkCount; ++k) {
                const auto& req = requests[base + k];
                if (req.outPatch == nullptr) {
                    continue;
                }
                const int32_t localLeft   = std::clamp(req.screenLeft - monLeft, 0, texW - 1);
                const int32_t localTop    = std::clamp(req.screenTop - monTop, 0, texH - 1);
                const int32_t localRight  = std::clamp(localLeft + std::clamp(req.reqWidth, 1, kPatchSize), localLeft + 1, texW);
                const int32_t localBottom = std::clamp(localTop + std::clamp(req.reqHeight, 1, kPatchSize), localTop + 1, texH);
                const int32_t copyW       = localRight - localLeft;
                const int32_t copyH       = localBottom - localTop;

                D3D11_BOX srcBox{};
                srcBox.left   = static_cast<UINT>(localLeft);
                srcBox.top    = static_cast<UINT>(localTop);
                srcBox.front  = 0U;
                srcBox.right  = static_cast<UINT>(localRight);
                srcBox.bottom = static_cast<UINT>(localBottom);
                srcBox.back   = 1U;

                context_->CopySubresourceRegion(
                    stagingTex_,
                    0U,
                    static_cast<UINT>(k * static_cast<size_t>(kPatchSize)),
                    0U,
                    0U,
                    slot.acquiredTex,
                    0U,
                    &srcBox
                );

                batchInfo[k] = BatchSlotInfo{
                    localLeft,
                    localTop,
                    copyW,
                    copyH,
                    req.monitorIndex,
                    req.outPatch
                };
            }

            D3D11_MAPPED_SUBRESOURCE mapped{};
            const HRESULT mapHr = MapStagingWithSpin(stagingTex_, 120ULL, mapped);
            if (FAILED(mapHr) || mapped.pData == nullptr) {
                return false;
            }

            const auto* baseBytes = static_cast<const uint8_t*>(mapped.pData);
            for (size_t k = 0U; k < chunkCount; ++k) {
                const auto& info = batchInfo[k];
                if (info.outPatch == nullptr) {
                    continue;
                }
                const size_t atlasByteOffset = k * static_cast<size_t>(kPatchSize) * bpp;
                for (int32_t y = 0; y < info.copyH; ++y) {
                    const uint8_t* srcRow = baseBytes + static_cast<size_t>(y) * mapped.RowPitch + atlasByteOffset;
                    uint32_t*      dstRow = info.outPatch->pixels + static_cast<size_t>(y * kPatchSize);
                    CopyRowTo00RRGGBB(texDesc.Format, srcRow, dstRow, info.copyW);
                }

                info.outPatch->originScreenX = monLeft + info.localLeft;
                info.outPatch->originScreenY = monTop + info.localTop;
                info.outPatch->width         = info.copyW;
                info.outPatch->height        = info.copyH;
                info.outPatch->monitorIndex  = info.monitorIndex;
                info.outPatch->valid         = true;
                info.outPatch->fromDxgi      = true;
            }

            context_->Unmap(stagingTex_, 0U);
            base += chunkCount;
        }

        return true;
    }

    [[nodiscard]] bool CopyRoiFromAcquiredFrame(
        size_t slotIdx,
        int32_t screenLeft,
        int32_t screenTop,
        int32_t reqWidth,
        int32_t reqHeight,
        PixelPatch& outPatch
    ) noexcept {
        RoiCopyRequest req{};
        req.screenLeft   = screenLeft;
        req.screenTop    = screenTop;
        req.reqWidth     = reqWidth;
        req.reqHeight    = reqHeight;
        req.monitorIndex = outPatch.monitorIndex;
        req.outPatch     = &outPatch;
        return CopyRoiBatchFromAcquiredFrame(slotIdx, &req, 1U);
    }

    void ReleaseAcquiredFrame(size_t slotIdx) noexcept {
        if (slotIdx >= outputCount_) {
            return;
        }
        auto& slot = outputs_[slotIdx];
        SafeRelease(slot.acquiredTex);
        if (slot.frameAcquired && slot.dup != nullptr) {
            slot.dup->ReleaseFrame();
            slot.frameAcquired = false;
        }
    }

    [[nodiscard]] bool HasEverReceivedFrame(size_t slotIdx) const noexcept {
        return (slotIdx < outputCount_) && outputs_[slotIdx].everGotFrame;
    }

    [[nodiscard]] bool IsSlotAlive(size_t slotIdx) const noexcept {
        return IsReady() && (slotIdx < outputCount_) && outputs_[slotIdx].valid && (outputs_[slotIdx].dup != nullptr);
    }

    [[nodiscard]] bool LastFrameHadPixelChange(size_t slotIdx) const noexcept {
        return (slotIdx < outputCount_) && outputs_[slotIdx].lastFrameHadPixelChange;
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
        for (const RECT& r : dirtyRects_) {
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
    };

    [[nodiscard]] HRESULT MapStagingWithSpin(
        ID3D11Texture2D* tex,
        uint64_t spinBudgetUs,
        D3D11_MAPPED_SUBRESOURCE& outMapped
    ) noexcept {
        context_->Flush();
        HRESULT mapHr = context_->Map(tex, 0U, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &outMapped);
        if (mapHr == DXGI_ERROR_WAS_STILL_DRAWING) {
            const uint64_t spinStartUs = QueryMonotonicUs();
            uint32_t iter = 0U;
            while (mapHr == DXGI_ERROR_WAS_STILL_DRAWING) {
                _mm_pause();
                ++iter;
                if ((iter & 15U) == 0U && (QueryMonotonicUs() - spinStartUs) >= spinBudgetUs) {
                    break;
                }
                mapHr = context_->Map(tex, 0U, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &outMapped);
            }
            if (mapHr == DXGI_ERROR_WAS_STILL_DRAWING) {
                mapHr = context_->Map(tex, 0U, D3D11_MAP_READ, 0U, &outMapped);
            }
        }
        return mapHr;
    }

    [[nodiscard]] static bool IsSupportedFormat(DXGI_FORMAT fmt) noexcept {
        switch (fmt) {
            case DXGI_FORMAT_B8G8R8A8_UNORM:
            case DXGI_FORMAT_B8G8R8X8_UNORM:
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            case DXGI_FORMAT_R8G8B8A8_UNORM:
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            case DXGI_FORMAT_R10G10B10A2_UNORM:
            case DXGI_FORMAT_R16G16B16A16_FLOAT:
                return true;
            default:
                return false;
        }
    }

    [[nodiscard]] static size_t BytesPerPixelForFormat(DXGI_FORMAT fmt) noexcept {
        return (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8U : 4U;
    }

    [[nodiscard]] static float HalfToFloat(uint16_t h) noexcept {
        const uint32_t sign = static_cast<uint32_t>(h & 0x8000U) << 16U;
        const uint32_t exp  = (h >> 10U) & 0x1FU;
        const uint32_t mant = h & 0x03FFU;
        uint32_t bits = 0U;
        if (exp == 0U) {
            if (mant == 0U) {
                bits = sign;
            } else {
                uint32_t m = mant;
                uint32_t e = 127U - 15U + 1U;
                while ((m & 0x0400U) == 0U) {
                    m <<= 1U;
                    --e;
                }
                m &= 0x03FFU;
                bits = sign | (e << 23U) | (m << 13U);
            }
        } else if (exp == 31U) {
            bits = sign | 0x7F800000U | (mant << 13U);
        } else {
            bits = sign | ((exp + (127U - 15U)) << 23U) | (mant << 13U);
        }
        float out = 0.0f;
        std::memcpy(&out, &bits, sizeof(out));
        return out;
    }

    [[nodiscard]] static uint8_t LinearToSrgbByte(float lin) noexcept {
        if (!(lin > 0.0f)) {
            return 0U;
        }
        const float c = (lin >= 1.0f) ? 1.0f : lin;
        const float s = (c <= 0.0031308f)
            ? (12.92f * c)
            : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
        return static_cast<uint8_t>(std::clamp<long>(std::lround(s * 255.0f), 0L, 255L));
    }

    static void CopyRowTo00RRGGBB(
        DXGI_FORMAT fmt,
        const uint8_t* srcRow,
        uint32_t* dstRow,
        int32_t width
    ) noexcept {
        switch (fmt) {
            case DXGI_FORMAT_B8G8R8A8_UNORM:
            case DXGI_FORMAT_B8G8R8X8_UNORM:
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: {
                const auto* px = reinterpret_cast<const uint32_t*>(srcRow);
                for (int32_t x = 0; x < width; ++x) {
                    dstRow[x] = px[x] & 0x00FFFFFFU;
                }
                break;
            }
            case DXGI_FORMAT_R8G8B8A8_UNORM:
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: {
                const auto* px = reinterpret_cast<const uint32_t*>(srcRow);
                for (int32_t x = 0; x < width; ++x) {
                    const uint32_t v = px[x];
                    const uint32_t r = v & 0xFFU;
                    const uint32_t g = (v >> 8U) & 0xFFU;
                    const uint32_t b = (v >> 16U) & 0xFFU;
                    dstRow[x] = (r << 16U) | (g << 8U) | b;
                }
                break;
            }
            case DXGI_FORMAT_R10G10B10A2_UNORM: {
                const auto* px = reinterpret_cast<const uint32_t*>(srcRow);
                for (int32_t x = 0; x < width; ++x) {
                    const uint32_t v  = px[x];
                    const uint32_t r  = ((v & 0x3FFU) * 255U + 511U) / 1023U;
                    const uint32_t g  = (((v >> 10U) & 0x3FFU) * 255U + 511U) / 1023U;
                    const uint32_t b  = (((v >> 20U) & 0x3FFU) * 255U + 511U) / 1023U;
                    dstRow[x] = (r << 16U) | (g << 8U) | b;
                }
                break;
            }
            case DXGI_FORMAT_R16G16B16A16_FLOAT: {
                const auto* px = reinterpret_cast<const uint16_t*>(srcRow);
                for (int32_t x = 0; x < width; ++x) {
                    const uint8_t r = LinearToSrgbByte(HalfToFloat(px[x * 4 + 0]));
                    const uint8_t g = LinearToSrgbByte(HalfToFloat(px[x * 4 + 1]));
                    const uint8_t b = LinearToSrgbByte(HalfToFloat(px[x * 4 + 2]));
                    dstRow[x] = (static_cast<uint32_t>(r) << 16U) |
                                (static_cast<uint32_t>(g) << 8U) |
                                static_cast<uint32_t>(b);
                }
                break;
            }
            default:
                break;
        }
    }

    [[nodiscard]] bool EnsureStagingTextureFormat(DXGI_FORMAT fmt) noexcept {
        if (stagingTex_ != nullptr && atomicStagingTex_ != nullptr && stagingFormat_ == fmt) {
            return true;
        }
        if (device_ == nullptr || !IsSupportedFormat(fmt)) {
            return false;
        }
        SafeRelease(atomicStagingTex_);
        SafeRelease(stagingTex_);

        D3D11_TEXTURE2D_DESC stDesc{};
        stDesc.Width              = static_cast<UINT>(kPatchSize * static_cast<int32_t>(kMaxBatchRois));
        stDesc.Height             = static_cast<UINT>(kPatchSize);
        stDesc.MipLevels          = 1U;
        stDesc.ArraySize          = 1U;
        stDesc.Format             = fmt;
        stDesc.SampleDesc.Count   = 1U;
        stDesc.SampleDesc.Quality = 0U;
        stDesc.Usage              = D3D11_USAGE_STAGING;
        stDesc.BindFlags          = 0U;
        stDesc.CPUAccessFlags     = D3D11_CPU_ACCESS_READ;
        stDesc.MiscFlags          = 0U;

        const HRESULT hr = device_->CreateTexture2D(&stDesc, nullptr, &stagingTex_);
        if (FAILED(hr) || stagingTex_ == nullptr) {
            SafeRelease(stagingTex_);
            return false;
        }

        D3D11_TEXTURE2D_DESC atomDesc = stDesc;
        atomDesc.Width                = static_cast<UINT>(kMaxAtomicBatch);
        atomDesc.Height               = 1U;
        const HRESULT atomHr          = device_->CreateTexture2D(&atomDesc, nullptr, &atomicStagingTex_);
        if (FAILED(atomHr) || atomicStagingTex_ == nullptr) {
            SafeRelease(atomicStagingTex_);
        }

        stagingFormat_ = fmt;
        return true;
    }

    [[nodiscard]] size_t FindOutputForMonitor(const MonitorInfoEntry& mon) const noexcept {
        for (size_t i = 0; i < outputCount_; ++i) {
            if (!outputs_[i].valid) {
                continue;
            }
            const RECT& r = outputs_[i].desktopRect;
            if (r.left == mon.left && r.top == mon.top) {
                return i;
            }
        }
        const int32_t cx = mon.left + mon.width / 2;
        const int32_t cy = mon.top + mon.height / 2;
        for (size_t i = 0; i < outputCount_; ++i) {
            if (!outputs_[i].valid) {
                continue;
            }
            const RECT& r = outputs_[i].desktopRect;
            if (cx >= r.left && cx < r.right && cy >= r.top && cy < r.bottom) {
                return i;
            }
        }
        return kMaxMonitors;
    }

    [[nodiscard]] bool OpenDuplicationForSlot(OutputSlot& slot) noexcept {
        if (device_ == nullptr) {
            return false;
        }
        IDXGIDevice* dxgiDevice = nullptr;
        if (FAILED(device_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice))) ||
            dxgiDevice == nullptr) {
            return false;
        }

        IDXGIAdapter* adapter = nullptr;
        const HRESULT adHr    = dxgiDevice->GetAdapter(&adapter);
        dxgiDevice->Release();
        if (FAILED(adHr) || adapter == nullptr) {
            return false;
        }

        IDXGIOutput* output = nullptr;
        const HRESULT outHr = adapter->EnumOutputs(slot.outputIndex, &output);
        adapter->Release();
        if (FAILED(outHr) || output == nullptr) {
            return false;
        }

        HRESULT dupHr = E_FAIL;
#ifdef __IDXGIOutput5_INTERFACE_DEFINED__
        {
            IDXGIOutput5* output5 = nullptr;
            if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput5), reinterpret_cast<void**>(&output5))) &&
                output5 != nullptr) {
                const DXGI_FORMAT preferredFormats[1] = { DXGI_FORMAT_B8G8R8A8_UNORM };
                dupHr = output5->DuplicateOutput1(
                    device_,
                    0U,
                    1U,
                    preferredFormats,
                    &slot.dup
                );
                output5->Release();
            }
        }
#endif
        if (FAILED(dupHr) || slot.dup == nullptr) {
            SafeRelease(slot.dup);
            IDXGIOutput1* output1 = nullptr;
            if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput1), reinterpret_cast<void**>(&output1))) &&
                output1 != nullptr) {
                dupHr = output1->DuplicateOutput(device_, &slot.dup);
                output1->Release();
            }
        }
        output->Release();

        if (FAILED(dupHr) || slot.dup == nullptr) {
            SafeRelease(slot.dup);
            return false;
        }
        slot.duplDesc = DXGI_OUTDUPL_DESC{};
        slot.dup->GetDesc(&slot.duplDesc);
        slot.inSystemMemory          = (slot.duplDesc.DesktopImageInSystemMemory != FALSE);
        slot.hasValidDirtyRects      = false;
        slot.everGotFrame            = false;
        slot.lastFrameHadPixelChange = false;
        return true;
    }

    ID3D11Device*                       device_{nullptr};
    ID3D11DeviceContext*                context_{nullptr};
    ID3D11Texture2D*                    stagingTex_{nullptr};
    ID3D11Texture2D*                    atomicStagingTex_{nullptr};
    DXGI_FORMAT                         stagingFormat_{DXGI_FORMAT_B8G8R8A8_UNORM};
    std::array<OutputSlot, kMaxMonitors> outputs_{};
    size_t                              outputCount_{0};
    std::vector<RECT>                   dirtyRects_{};
    std::vector<uint8_t>                moveRectScratch_{};
    size_t                              dirtyRectsSlotIdx_{kMaxMonitors};
    uint64_t                            retryAfterUs_{0};
    bool                                initialized_{false};
};

// =====================================================================================
//  VisionAnalyzer: Legacy RGB + Schema v3 RGB / HSV / CIELAB / TemplateSad
// =====================================================================================

// One synchronous desktop read can serve multiple independently anchored
// conditions. Only combine rectangles on the same monitor within a 32x32 DIB.
template<class Capture>
static bool CaptureGdiBatch(Capture& gdi, const DxgiDesktopCapture::RoiCopyRequest* jobs,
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

    static VisionResult AnalyzeRoi(
        const mask::core::ColorTriggerConfig& cfg,
        const PixelPatch& patch,
        int32_t centerScreenX,
        int32_t centerScreenY,
        bool armed,
        VisionState& vs,
        uint8_t* outLoupeMask15x15 = nullptr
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

    [[nodiscard]] static inline VisionResult EvaluateAtomicPixel1x1(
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

// Compiled headless rules only need the match bit. Keep the diagnostic
// analyzer for preview, averages, baselines, and perceptual color spaces.
struct RgbWindow {
    uint32_t lower{}, upper{};
    bool ready{};

    void Prepare(const mask::runtime::CompiledScreenRoi& roi) noexcept {
        lower = 0;
        upper = 0xff000000U;
        for (unsigned c = 0; c < 3; ++c) {
            const int t = static_cast<int>(std::lround(std::clamp(roi.targetColor[c], 0.f, 255.f)));
            const int d = static_cast<int>(std::clamp(roi.tolerance[c], 0.f, 255.f));
            const auto shift = 16 - 8*c;
            lower |= static_cast<uint32_t>((std::max)(0, t-d)) << shift;
            upper |= static_cast<uint32_t>((std::min)(255, t+d)) << shift;
        }
        ready = true;
    }

    bool Matches(const PixelPatch& patch, int x, int y, int radius) const noexcept {
        const auto lo = _mm_set1_epi32(static_cast<int>(lower));
        const auto hi = _mm_set1_epi32(static_cast<int>(upper));
        auto test = [&](const __m128i px) {
            const auto outside = _mm_or_si128(_mm_subs_epu8(lo, px), _mm_subs_epu8(px, hi));
            return _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(outside, _mm_setzero_si128())));
        };
        const auto center = patch.SampleClamped(x, y);
        if ((test(_mm_cvtsi32_si128(static_cast<int>(center))) & 1) != 0) return true;
        if (!radius) return false;

        // Clamped edge pixels can be repeated in the scalar reference. A
        // duplicate cannot change an AnyPixel result, so visit each once.
        const int cx = x - patch.originScreenX, cy = y - patch.originScreenY;
        const int x0 = std::clamp(cx-radius, 0, patch.width-1);
        const int x1 = std::clamp(cx+radius, 0, patch.width-1);
        const int y0 = std::clamp(cy-radius, 0, patch.height-1);
        const int y1 = std::clamp(cy+radius, 0, patch.height-1);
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
        rts.vision.hasBaseline = false;
        vRes.matched = rts.rgb.Matches(patch, sx, sy, (std::min<int>)(roi.radiusPx, kMaxZoneRadius));
    } else {
        vRes = VisionAnalyzer::AnalyzeCompiledRoi(roi, snap, explicitTemplatePtr, patch,
                                                  sx, sy, armed, rts.vision, outLoupeMask15x15);
    }
    rts.lastResult = vRes;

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
                if (chosenUs == 0ULL) {
                    publishNow();
                } else {
                    rts.reactionPending  = true;
                    rts.reactionFireAtUs = evalUs + chosenUs;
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

// =====================================================================================
//  Coordinate & Anchor Resolution (Fixed, ScreenCenter, CursorRelative)
// =====================================================================================

void ResolveSampleCoords(
    const mask::core::ColorTriggerConfig& cfg,
    const MonitorInfoEntry& mon,
    int32_t& outScreenX,
    int32_t& outScreenY
) noexcept {
    if (cfg.sampleX < 0 || cfg.sampleY < 0) {
        outScreenX = mon.left + mon.width / 2;
        outScreenY = mon.top + mon.height / 2;
        return;
    }

    if ((cfg.sampleX >= mon.width || cfg.sampleY >= mon.height) &&
        cfg.sampleX >= mon.left && cfg.sampleX < (mon.left + mon.width) &&
        cfg.sampleY >= mon.top && cfg.sampleY < (mon.top + mon.height)) {
        outScreenX = cfg.sampleX;
        outScreenY = cfg.sampleY;
        return;
    }

    const int32_t localX = std::clamp(cfg.sampleX, 0, (std::max<int32_t>)(0, mon.width - 1));
    const int32_t localY = std::clamp(cfg.sampleY, 0, (std::max<int32_t>)(0, mon.height - 1));
    outScreenX = mon.left + localX;
    outScreenY = mon.top + localY;
}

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
) noexcept {
    const int count = (monitorCount > 0) ? monitorCount : 1;
    const uint8_t defaultMonIdx = (roi.monitorIndex < static_cast<uint8_t>(count))
        ? roi.monitorIndex : 0U;
    const MonitorInfoEntry& defMon = monitors[defaultMonIdx];

    if (roi.anchor == mask::rules::RoiAnchor::CursorRelative) {
        const int32_t baseX = hasCursorPos ? cursorX : (defMon.left + defMon.width / 2);
        const int32_t baseY = hasCursorPos ? cursorY : (defMon.top + defMon.height / 2);
        const int64_t rawX64 = static_cast<int64_t>(baseX) + static_cast<int64_t>(roi.offsetX);
        const int64_t rawY64 = static_cast<int64_t>(baseY) + static_cast<int64_t>(roi.offsetY);
        const int32_t rawX = static_cast<int32_t>(std::clamp<int64_t>(rawX64, -1'000'000LL, 1'000'000LL));
        const int32_t rawY = static_cast<int32_t>(std::clamp<int64_t>(rawY64, -1'000'000LL, 1'000'000LL));

        // Find containing monitor or nearest monitor across virtual desktop
        int bestIdx = static_cast<int>(defaultMonIdx);
        uint64_t bestDistSq = ~0ULL;
        for (int m = 0; m < count; ++m) {
            const auto& mon = monitors[m];
            const int32_t maxX = mon.left + (std::max<int32_t>)(1, mon.width) - 1;
            const int32_t maxY = mon.top  + (std::max<int32_t>)(1, mon.height) - 1;
            const int32_t cx   = std::clamp(rawX, mon.left, maxX);
            const int32_t cy   = std::clamp(rawY, mon.top,  maxY);
            const int64_t dx   = static_cast<int64_t>(rawX) - static_cast<int64_t>(cx);
            const int64_t dy   = static_cast<int64_t>(rawY) - static_cast<int64_t>(cy);
            const uint64_t d2  = static_cast<uint64_t>(dx * dx + dy * dy);
            if (d2 < bestDistSq) {
                bestDistSq = d2;
                bestIdx    = m;
                if (d2 == 0ULL) {
                    break;
                }
            }
        }

        const auto& chosen = monitors[bestIdx];
        const int32_t maxX = chosen.left + (std::max<int32_t>)(1, chosen.width) - 1;
        const int32_t maxY = chosen.top  + (std::max<int32_t>)(1, chosen.height) - 1;
        outMonIdx  = static_cast<uint8_t>(bestIdx);
        outScreenX = std::clamp(rawX, chosen.left, maxX);
        outScreenY = std::clamp(rawY, chosen.top,  maxY);
        return;
    }

    outMonIdx = defaultMonIdx;
    const int32_t maxX = defMon.left + (std::max<int32_t>)(1, defMon.width) - 1;
    const int32_t maxY = defMon.top  + (std::max<int32_t>)(1, defMon.height) - 1;

    if (roi.anchor == mask::rules::RoiAnchor::ScreenCenter) {
        const int64_t cx = static_cast<int64_t>(defMon.left) + defMon.width / 2 + roi.offsetX;
        const int64_t cy = static_cast<int64_t>(defMon.top)  + defMon.height / 2 + roi.offsetY;
        outScreenX = static_cast<int32_t>(std::clamp<int64_t>(cx, defMon.left, maxX));
        outScreenY = static_cast<int32_t>(std::clamp<int64_t>(cy, defMon.top,  maxY));
        return;
    }

    // RoiAnchor::Fixed
    if (roi.offsetX < 0 || roi.offsetY < 0 || roi.offsetX >= defMon.width || roi.offsetY >= defMon.height) {
        for (int m = 0; m < count; ++m) {
            const auto& mon     = monitors[m];
            const int32_t mMaxX = mon.left + (std::max<int32_t>)(1, mon.width) - 1;
            const int32_t mMaxY = mon.top  + (std::max<int32_t>)(1, mon.height) - 1;
            if (roi.offsetX >= mon.left && roi.offsetX <= mMaxX &&
                roi.offsetY >= mon.top  && roi.offsetY <= mMaxY) {
                outMonIdx  = static_cast<uint8_t>(m);
                outScreenX = roi.offsetX;
                outScreenY = roi.offsetY;
                return;
            }
        }
    }

    const int32_t localX = std::clamp(roi.offsetX, 0, (std::max<int32_t>)(0, defMon.width - 1));
    const int32_t localY = std::clamp(roi.offsetY, 0, (std::max<int32_t>)(0, defMon.height - 1));
    outScreenX = defMon.left + localX;
    outScreenY = defMon.top  + localY;
}

void FillLoupeFromPatch(
    const PixelPatch& patch,
    int32_t centerScreenX,
    int32_t centerScreenY,
    uint32_t outLoupe[ColorTriggerPreviewSnapshot::kLoupeSize * ColorTriggerPreviewSnapshot::kLoupeSize]
) noexcept {
    constexpr int32_t kHalf = ColorTriggerPreviewSnapshot::kLoupeSize / 2; // 7
    for (int32_t row = 0; row < ColorTriggerPreviewSnapshot::kLoupeSize; ++row) {
        const int32_t sy = centerScreenY + (row - kHalf);
        for (int32_t col = 0; col < ColorTriggerPreviewSnapshot::kLoupeSize; ++col) {
            const int32_t sx = centerScreenX + (col - kHalf);
            outLoupe[static_cast<size_t>(row * ColorTriggerPreviewSnapshot::kLoupeSize + col)] =
                patch.SampleClamped(sx, sy);
        }
    }
}

void PushAuxCommandToShared(
    mask::core::EngineSharedState& sharedState,
    const mask::core::AuxOutputCommand& cmd
) noexcept {
    if (sharedState.auxOutputQueue.try_push(cmd)) {
        mask::input::WakeEngine();
    }
}

void ReleaseHeldKeySlot(mask::core::EngineSharedState& sharedState, TriggerRuntime& rt) noexcept {
    if (!rt.isHoldingKey) {
        return;
    }
    if (rt.heldVk != 0U) {
        mask::core::AuxOutputCommand cmd{};
        unsigned int aux = 0;
        cmd.timestampTsc = __rdtscp(&aux);
        cmd.kind         = static_cast<uint8_t>(mask::core::AuxActionKind::KeyUp);
        cmd.vk           = rt.heldVk;
        PushAuxCommandToShared(sharedState, cmd);
    }
    rt.isHoldingKey = false;
    rt.heldVk       = 0U;
}

void ReleaseAllHeldKeySlots(
    mask::core::EngineSharedState& sharedState,
    std::array<TriggerRuntime, mask::core::kMaxColorTriggers>& runtime
) noexcept {
    for (auto& rt : runtime) {
        ReleaseHeldKeySlot(sharedState, rt);
        rt.delayPending      = false;
        rt.firedWhileMatched = false;
        rt.reanchorPending   = false;
    }
}

[[nodiscard]] bool DispatchTriggerActionSlot(
    mask::core::EngineSharedState& sharedState,
    const mask::core::ColorTriggerConfig& cfg,
    TriggerRuntime& rt
) noexcept {
    mask::core::AuxOutputCommand cmd{};
    unsigned int aux = 0;
    cmd.timestampTsc = __rdtscp(&aux);

    const auto kind = static_cast<mask::core::ColorTriggerActionKind>(cfg.actionKind);
    switch (kind) {
        case mask::core::ColorTriggerActionKind::ClickKey: {
            const uint16_t vk = static_cast<uint16_t>(cfg.actionVk & 0xFFU);
            if (vk == 0U) {
                return false;
            }
            cmd.kind   = static_cast<uint8_t>(mask::core::AuxActionKind::KeyClick);
            cmd.vk     = vk;
            cmd.holdMs = cfg.holdMs;
            PushAuxCommandToShared(sharedState, cmd);
            return true;
        }
        case mask::core::ColorTriggerActionKind::HoldKey: {
            const uint16_t vk = static_cast<uint16_t>(cfg.actionVk & 0xFFU);
            if (vk == 0U || rt.isHoldingKey) {
                return false;
            }
            cmd.kind = static_cast<uint8_t>(mask::core::AuxActionKind::KeyDown);
            cmd.vk   = vk;
            PushAuxCommandToShared(sharedState, cmd);
            rt.isHoldingKey = true;
            rt.heldVk       = vk;
            return true;
        }
        case mask::core::ColorTriggerActionKind::RunMacroSlot: {
            cmd.kind     = static_cast<uint8_t>(mask::core::AuxActionKind::TriggerMacroSlot);
            cmd.auxIndex = static_cast<uint8_t>(cfg.linkedIndex % mask::core::kMaxMacroSlots);
            PushAuxCommandToShared(sharedState, cmd);
            return true;
        }
        case mask::core::ColorTriggerActionKind::RunComplexSeq: {
            cmd.kind     = static_cast<uint8_t>(mask::core::AuxActionKind::TriggerComplexSeq);
            cmd.auxIndex = static_cast<uint8_t>(cfg.linkedIndex % mask::core::kMaxComplexSequences);
            PushAuxCommandToShared(sharedState, cmd);
            return true;
        }
        default:
            return false;
    }
}

} // namespace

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
//  PixelTriggerEngine Lifecycle & Public Control API
// =====================================================================================

PixelTriggerEngine::PixelTriggerEngine(mask::core::EngineSharedState& sharedState) noexcept
    : sharedState_(sharedState) {
    for (size_t i = 0; i < mask::core::kMaxColorTriggers; ++i) {
        configs_[i].slotIndex = static_cast<uint8_t>(i);
    }
    wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

PixelTriggerEngine::~PixelTriggerEngine() noexcept {
    Stop();
    if (wakeEvent_ != nullptr) {
        CloseHandle(wakeEvent_);
        wakeEvent_ = nullptr;
    }
}

void PixelTriggerEngine::Start() {
    AcquireSRWLockExclusive(&lifecycleLock_);
    if (workerThread_ != nullptr) {
        ReleaseSRWLockExclusive(&lifecycleLock_);
        return;
    }

    if (wakeEvent_ == nullptr) {
        wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    stopRequested_.store(false, std::memory_order_release);

    workerThread_ = CreateThread(
        nullptr,
        0,
        &PixelTriggerEngine::WorkerThreadProc,
        this,
        0,
        nullptr
    );
    ReleaseSRWLockExclusive(&lifecycleLock_);
}

void PixelTriggerEngine::Stop() noexcept {
    HANDLE threadToJoin = nullptr;

    AcquireSRWLockExclusive(&lifecycleLock_);
    stopRequested_.store(true, std::memory_order_release);
    SignalWake();
    threadToJoin  = workerThread_;
    workerThread_ = nullptr;
    ReleaseSRWLockExclusive(&lifecycleLock_);

    if (threadToJoin != nullptr) {
        WaitForSingleObject(threadToJoin, INFINITE);
        CloseHandle(threadToJoin);
    }
}

void PixelTriggerEngine::SetSnapshotHolder(mask::runtime::CompiledSnapshotHolder* holder) noexcept {
    snapshotHolder_.store(holder, std::memory_order_release);
    SignalWake();
}

void PixelTriggerEngine::NotifySnapshotUpdated() noexcept {
    SignalWake();
}

void PixelTriggerEngine::SetPreviewCondition(bool active, uint32_t condIdx) noexcept {
    previewCondIndex_.store(condIdx, std::memory_order_release);
    previewMode_.store(
        active ? static_cast<uint8_t>(PreviewMode::CompiledCondition)
               : static_cast<uint8_t>(PreviewMode::None),
        std::memory_order_release);
    previewActive_.store(active, std::memory_order_release);
    SignalWake();
}

void PixelTriggerEngine::SetPreviewRoiTarget(
    bool active,
    const mask::runtime::CompiledScreenRoi& roi
) noexcept {
    AcquireSRWLockExclusive(&previewDirectLock_);
    previewDirectRoi_ = roi;
    previewDirectVersion_.fetch_add(1ULL, std::memory_order_release);
    ReleaseSRWLockExclusive(&previewDirectLock_);

    previewMode_.store(
        active ? static_cast<uint8_t>(PreviewMode::DirectRoi)
               : static_cast<uint8_t>(PreviewMode::None),
        std::memory_order_release);
    previewActive_.store(active, std::memory_order_release);
    SignalWake();
}

void PixelTriggerEngine::SetPreviewActive(bool active, uint8_t previewSlotIndex) noexcept {
    const uint8_t clamped = static_cast<uint8_t>(
        previewSlotIndex < mask::core::kMaxColorTriggers ? previewSlotIndex : 0U
    );
    previewSlotIndex_.store(clamped, std::memory_order_release);
    previewMode_.store(
        active ? static_cast<uint8_t>(PreviewMode::LegacySlot)
               : static_cast<uint8_t>(PreviewMode::None),
        std::memory_order_release);
    previewActive_.store(active, std::memory_order_release);
    SignalWake();
}

void PixelTriggerEngine::UpdateConfig(size_t index, const mask::core::ColorTriggerConfig& cfg) noexcept {
    if (index >= mask::core::kMaxColorTriggers) {
        return;
    }
    mask::core::ColorTriggerConfig clean = cfg;
    SanitizeTriggerConfig(clean, index);

    AcquireSRWLockExclusive(&configLock_);
    configs_[index] = clean;
    configVersion_.fetch_add(1ULL, std::memory_order_release);
    ReleaseSRWLockExclusive(&configLock_);

    SignalWake();
}

void PixelTriggerEngine::UpdateAllConfigs(
    const std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers>& cfgs
) noexcept {
    AcquireSRWLockExclusive(&configLock_);
    for (size_t i = 0; i < mask::core::kMaxColorTriggers; ++i) {
        configs_[i] = cfgs[i];
        SanitizeTriggerConfig(configs_[i], i);
    }
    configVersion_.fetch_add(1ULL, std::memory_order_release);
    ReleaseSRWLockExclusive(&configLock_);

    SignalWake();
}

ColorTriggerPreviewSnapshot PixelTriggerEngine::GetPreviewSnapshot() const noexcept {
    ColorTriggerPreviewSnapshot local{};
    uint64_t seq0 = 0;
    uint64_t seq1 = 0;
    do {
        seq0 = previewSeq_.load(std::memory_order_acquire);
        if ((seq0 & 1ULL) != 0ULL) {
            _mm_pause();
            continue;
        }
        std::atomic_signal_fence(std::memory_order_acq_rel);
        local = previewSnapshot_;
        std::atomic_signal_fence(std::memory_order_acq_rel);
        seq1 = previewSeq_.load(std::memory_order_acquire);
    } while (seq0 != seq1);
    return local;
}

void PixelTriggerEngine::ResetArmedStates() noexcept {
    resetRequested_.store(true, std::memory_order_release);
    SignalWake();
}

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

bool PixelTriggerEngine::EvaluateRuleScreenRoiGroup(
    const mask::runtime::CompiledRuleSnapshot& snap,
    const mask::runtime::CompiledRule& rule,
    const mask::runtime::CompiledSnapshotHolder& holder,
    bool* outSkipFirstAction
) noexcept {
    if (outSkipFirstAction != nullptr) {
        *outSkipFirstAction = false;
    }
    if (rule.conditionCount == 0U) {
        return true;
    }

    const bool isAnd     = (rule.conditionOp == mask::rules::ConditionGroupOp::And);
    bool anyPassed       = false;
    bool allPassed       = true;
    bool hasBlockFail    = false;
    bool hasSkipNextFail = false;

    for (uint32_t i = 0U; i < rule.conditionCount; ++i) {
        const uint32_t cIdx = rule.firstConditionIdx + i;
        if (cIdx >= snap.conditions.size()) {
            continue;
        }
        const auto& cond = snap.conditions[cIdx];
        if (cond.kind != mask::rules::ConditionKind::ScreenRoi) {
            continue;
        }

        const bool raw  = holder.IsScreenRoiMatched(snap.generation, cond.screenRoiIndex);
        const bool pass = cond.invert ? !raw : raw;
        if (pass) {
            anyPassed = true;
        } else {
            allPassed = false;
            if (cond.onFail == mask::rules::ConditionFailPolicy::SkipNextNode) {
                hasSkipNextFail = true;
            } else {
                hasBlockFail = true;
            }
        }
    }

    if (isAnd) {
        if (allPassed) {
            return true;
        }
        if (!hasBlockFail && hasSkipNextFail && rule.actionCount > 1U) {
            if (outSkipFirstAction != nullptr) {
                *outSkipFirstAction = true;
            }
            return true;
        }
        return false;
    }

    if (anyPassed) {
        return true;
    }
    if (!hasBlockFail && hasSkipNextFail && rule.actionCount > 1U) {
        if (outSkipFirstAction != nullptr) {
            *outSkipFirstAction = true;
        }
        return true;
    }
    return false;
}

int PixelTriggerEngine::EnumerateMonitors(std::array<MonitorInfoEntry, 8>& outMonitors) noexcept {
    for (auto& m : outMonitors) {
        m = MonitorInfoEntry{};
    }

    MonitorEnumContext ctx{};
    ctx.out   = &outMonitors;
    ctx.count = 0;
    EnumDisplayMonitors(nullptr, nullptr, &EnumMonitorsProc, reinterpret_cast<LPARAM>(&ctx));

    if (ctx.count <= 0) {
        MonitorInfoEntry fallback{};
        const int sx = GetSystemMetrics(SM_CXSCREEN);
        const int sy = GetSystemMetrics(SM_CYSCREEN);
        fallback.left      = 0;
        fallback.top       = 0;
        fallback.width     = (sx > 0) ? sx : 1920;
        fallback.height    = (sy > 0) ? sy : 1080;
        fallback.dpi       = QueryMonitorEffectiveDpi(nullptr);
        fallback.isPrimary = true;
        wcscpy_s(fallback.name, L"Monitor 1 (Primary)");
        outMonitors[0] = fallback;
        return 1;
    }

    for (int i = 1; i < ctx.count; ++i) {
        if (outMonitors[static_cast<size_t>(i)].isPrimary) {
            std::swap(outMonitors[0], outMonitors[static_cast<size_t>(i)]);
            break;
        }
    }

    for (int i = 0; i < ctx.count; ++i) {
        auto& entry = outMonitors[static_cast<size_t>(i)];
        if (entry.isPrimary) {
            std::swprintf(entry.name, std::size(entry.name), L"Monitor %d (Primary)", i + 1);
        } else {
            std::swprintf(entry.name, std::size(entry.name), L"Monitor %d (%dx%d)",
                          i + 1, entry.width, entry.height);
        }
    }

    return ctx.count;
}

bool PixelTriggerEngine::SamplePixelAt(
    int32_t screenX,
    int32_t screenY,
    uint8_t& outR,
    uint8_t& outG,
    uint8_t& outB
) noexcept {
    const HDC screenDc = GetDC(nullptr);
    if (screenDc == nullptr) {
        return false;
    }

    const HDC memDc = CreateCompatibleDC(screenDc);
    if (memDc == nullptr) {
        ReleaseDC(nullptr, screenDc);
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = 1;
    bmi.bmiHeader.biHeight      = -1;
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* rawBits = nullptr;
    const HBITMAP dib = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &rawBits, nullptr, 0);
    if (dib == nullptr || rawBits == nullptr) {
        if (dib != nullptr) {
            DeleteObject(dib);
        }
        DeleteDC(memDc);
        ReleaseDC(nullptr, screenDc);
        return false;
    }

    const HGDIOBJ oldBmp = SelectObject(memDc, dib);
    const BOOL ok        = BitBlt(memDc, 0, 0, 1, 1, screenDc, screenX, screenY, SRCCOPY);
    if (ok != FALSE) {
        const uint32_t bgra = *static_cast<const uint32_t*>(rawBits);
        outB = static_cast<uint8_t>(bgra & 0xFFU);
        outG = static_cast<uint8_t>((bgra >> 8) & 0xFFU);
        outR = static_cast<uint8_t>((bgra >> 16) & 0xFFU);
    }

    SelectObject(memDc, oldBmp);
    DeleteObject(dib);
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
    return ok != FALSE;
}

bool PixelTriggerEngine::CaptureGrayscaleTemplateFromScreen(
    int32_t centerScreenX,
    int32_t centerScreenY,
    uint8_t templateSize,
    uint8_t* outGrayscalePixels,
    size_t outCapacity
) noexcept {
    if (outGrayscalePixels == nullptr || (templateSize != 16U && templateSize != 32U)) {
        return false;
    }
    const int32_t span     = static_cast<int32_t>(templateSize);
    const size_t  byteSize = static_cast<size_t>(span * span);
    if (outCapacity < byteSize) {
        return false;
    }

    std::array<MonitorInfoEntry, kMaxMonitors> mons{};
    const int monCount = EnumerateMonitors(mons);
    int32_t capLeft    = centerScreenX - span / 2;
    int32_t capTop     = centerScreenY - span / 2;
    if (monCount > 0) {
        int bestMon = 0;
        uint64_t bestDist = ~0ULL;
        for (int m = 0; m < monCount; ++m) {
            const auto& mon  = mons[static_cast<size_t>(m)];
            const int32_t mx = mon.left + (std::max<int32_t>)(1, mon.width) - 1;
            const int32_t my = mon.top  + (std::max<int32_t>)(1, mon.height) - 1;
            const int32_t cx = std::clamp(centerScreenX, mon.left, mx);
            const int32_t cy = std::clamp(centerScreenY, mon.top,  my);
            const int64_t dx = static_cast<int64_t>(centerScreenX) - cx;
            const int64_t dy = static_cast<int64_t>(centerScreenY) - cy;
            const uint64_t d = static_cast<uint64_t>(dx * dx + dy * dy);
            if (d < bestDist) {
                bestDist = d;
                bestMon  = m;
                if (d == 0ULL) break;
            }
        }
        const auto& mon = mons[static_cast<size_t>(bestMon)];
        capLeft = std::clamp(capLeft, mon.left, (std::max)(mon.left, mon.left + mon.width - span));
        capTop  = std::clamp(capTop,  mon.top,  (std::max)(mon.top,  mon.top  + mon.height - span));
    }

    GdiRoiCapture gdi{};
    std::array<uint32_t, kPatchSize * kPatchSize> patch{};
    if (!gdi.CaptureRect(capLeft, capTop, span, span, patch.data())) {
        return false;
    }

    for (int32_t y = 0; y < span; ++y) {
        const uint32_t* srcRow = patch.data() + static_cast<size_t>(y * kPatchSize);
        uint8_t* dstRow        = outGrayscalePixels + static_cast<size_t>(y * span);
        for (int32_t x = 0; x < span; ++x) {
            const uint32_t rgb = srcRow[x];
            const uint8_t pr   = static_cast<uint8_t>((rgb >> 16) & 0xFFU);
            const uint8_t pg   = static_cast<uint8_t>((rgb >> 8) & 0xFFU);
            const uint8_t pb   = static_cast<uint8_t>(rgb & 0xFFU);
            dstRow[x]          = RgbToGrayscale(pr, pg, pb);
        }
    }
    return true;
}

bool PixelTriggerEngine::CaptureGrayscaleTemplateFromScreen(
    int32_t centerScreenX,
    int32_t centerScreenY,
    uint8_t templateSize,
    std::vector<uint8_t>& outGrayscalePixels
) {
    if (templateSize != 16U && templateSize != 32U) {
        return false;
    }
    const size_t needed = static_cast<size_t>(templateSize) * static_cast<size_t>(templateSize);
    outGrayscalePixels.resize(needed);
    if (!CaptureGrayscaleTemplateFromScreen(centerScreenX, centerScreenY, templateSize,
                                            outGrayscalePixels.data(), outGrayscalePixels.size())) {
        outGrayscalePixels.clear();
        return false;
    }
    return true;
}

// =====================================================================================
//  Legacy Triggers Binary Load/Save
// =====================================================================================

bool PixelTriggerEngine::SaveTriggers(
    const wchar_t* path,
    const std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers>& cfgs
) noexcept {
    TriggersFileImage image{};
    image.magic    = kTriggersFileMagic;
    image.version  = kTriggersFileVersion;
    image.count    = static_cast<uint32_t>(mask::core::kMaxColorTriggers);
    image.reserved = 0U;
    for (size_t i = 0; i < mask::core::kMaxColorTriggers; ++i) {
        image.triggers[i] = cfgs[i];
        SanitizeTriggerConfig(image.triggers[i], i);
    }
    return WriteFileAtomic(path, &image, sizeof(TriggersFileImage));
}

bool PixelTriggerEngine::LoadTriggers(
    const wchar_t* path,
    std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers>& outCfgs
) noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return false;
    }

    TriggersFileImage loaded{};
    bool ok = ReadTriggersFileRaw(path, loaded);
    if (!ok) {
        wchar_t bak[1040]{};
        if (std::swprintf(bak, std::size(bak), L"%ls.bak", path) >= 0) {
            ok = ReadTriggersFileRaw(bak, loaded);
        }
    }
    if (!ok) {
        return false;
    }

    for (size_t i = 0; i < mask::core::kMaxColorTriggers; ++i) {
        SanitizeTriggerConfig(loaded.triggers[i], i);
        outCfgs[i] = loaded.triggers[i];
    }
    return true;
}

// =====================================================================================
//  Self-Tests (Legacy + Schema v3 HSV / CIELAB / TemplateSad / MultiZone / Anchors)
// =====================================================================================

bool PixelTriggerEngine::RunTriggerSelfTest(double& outAvgUs) noexcept {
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

// =====================================================================================
//  Worker Thread Loop (Legacy Slots + Schema v3 CompiledScreenRoi Sensors)
// =====================================================================================

void PixelTriggerEngine::SignalWake() noexcept {
    if (wakeEvent_ != nullptr) {
        SetEvent(wakeEvent_);
    }
}

void PixelTriggerEngine::PublishPreview(const ColorTriggerPreviewSnapshot& snap) noexcept {
    const uint64_t seq = previewSeq_.load(std::memory_order_relaxed);
    previewSeq_.store(seq + 1ULL, std::memory_order_release);
    std::atomic_signal_fence(std::memory_order_acq_rel);
    previewSnapshot_ = snap;
    std::atomic_signal_fence(std::memory_order_acq_rel);
    previewSeq_.store(seq + 2ULL, std::memory_order_release);
}

void PixelTriggerEngine::PushAuxCommand(const mask::core::AuxOutputCommand& cmd) noexcept {
    PushAuxCommandToShared(sharedState_, cmd);
}

DWORD WINAPI PixelTriggerEngine::WorkerThreadProc(LPVOID param) noexcept {
    auto* self = static_cast<PixelTriggerEngine*>(param);
    if (self != nullptr) {
        self->WorkerLoop();
    }
    return 0;
}

void PixelTriggerEngine::WaitForNextTick(HANDLE waitTimer, uint32_t intervalUs) noexcept {
    if (stopRequested_.load(std::memory_order_acquire)) {
        return;
    }
    if (waitTimer != nullptr) {
        LARGE_INTEGER dueTime{};
        dueTime.QuadPart = -static_cast<LONGLONG>(intervalUs) * 10LL;
        if (SetWaitableTimer(waitTimer, &dueTime, 0, nullptr, nullptr, FALSE) != FALSE) {
            HANDLE handles[2] = { wakeEvent_, waitTimer };
            WaitForMultipleObjects(2U, handles, FALSE, INFINITE);
            return;
        }
    }
    const DWORD ms = (std::max<DWORD>)(1U, static_cast<DWORD>((intervalUs + 999U) / 1000U));
    WaitForSingleObject(wakeEvent_, ms);
}

void PixelTriggerEngine::WorkerLoop() noexcept {
    HANDLE waitTimer = CreateWaitableTimerExW(
        nullptr,
        nullptr,
        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
        TIMER_ALL_ACCESS
    );
    if (waitTimer == nullptr) {
        waitTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }

    std::array<DxgiDesktopCapture, kMaxMonitors> captures{};
    GdiRoiCapture      gdi{};

    std::array<MonitorInfoEntry, kMaxMonitors> monitors{};
    int monitorCount = EnumerateMonitors(monitors);
    uint64_t lastMonitorRefreshUs = QueryMonotonicUs();

    std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers> localConfigs{};
    auto runtimePtr = std::make_unique<std::array<TriggerRuntime, mask::core::kMaxColorTriggers>>();
    if (!runtimePtr) {
        if (waitTimer != nullptr) {
            CloseHandle(waitTimer);
        }
        return;
    }
    auto& runtime = *runtimePtr;
    uint64_t observedConfigVersion = ~0ULL;

    mask::runtime::CompiledSnapshotHolder* observedHolder = nullptr;
    std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> localSnapshot{};
    uint64_t observedSnapshotGen = 0ULL;
    std::vector<CompiledRoiRuntime> roiRuntimes{};
    std::array<uint64_t, 4> prevPublishedRoiBits{};
    bool hasPublishedRoiBits = false;

    mask::runtime::CompiledScreenRoi localPreviewDirectRoi{};
    uint64_t observedPreviewDirectVersion = ~0ULL;
    CompiledRoiRuntime previewDirectRuntime_{};

    enum class TargetKind : uint8_t {
        LegacySlot    = 0,
        CompiledRoi   = 1,
        DirectPreview = 2
    };
    struct MonitorTargetJob {
        TargetKind  kind{TargetKind::LegacySlot};
        size_t      index{0};
        int32_t     patchLeft{0};
        int32_t     patchTop{0};
        int32_t     patchW{1};
        int32_t     patchH{1};
        bool        needGdi{false};
        bool        reused{false};
        bool        dxgiBatchQueued{false};
        PixelPatch* patchPtr{nullptr};
        const PixelPatch* sharedCapture{nullptr};
        uint64_t*   lastGdiSeedUsPtr{nullptr};
    };
    std::vector<MonitorTargetJob> monJobs;
    monJobs.reserve(mask::runtime::kMaxScreenRoiSensors + mask::core::kMaxColorTriggers + 1);
    std::vector<DxgiDesktopCapture::RoiCopyRequest> batchReqs;
    batchReqs.reserve(monJobs.capacity());

    struct CompiledRoiDispatchInfo {
        bool    armed{false};
        bool    needsCapture{false};
        bool    isPreviewTarget{false};
        bool    isContinuousHold{false};
        uint8_t monIdx{0};
        int32_t screenX{0};
        int32_t screenY{0};
        uint64_t ruleCooldownUs{0};
    };
    // Only touch the active prefix. Each entry is initialized below.
    std::array<CompiledRoiDispatchInfo, mask::runtime::kMaxScreenRoiSensors> roiDispatch{};

    DWORD mmcssTask     = 0U;
    HANDLE mmcssHandle  = nullptr;
    bool threadElevated = false;
    auto setLowLatencyThread = [&](bool on) noexcept {
        if (on == threadElevated) {
            return;
        }
        if (on) {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
            mmcssHandle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcssTask);
            if (mmcssHandle == nullptr) {
                mmcssHandle = AvSetMmThreadCharacteristicsW(L"Games", &mmcssTask);
            }
            if (mmcssHandle != nullptr) {
                AvSetMmThreadPriority(mmcssHandle, AVRT_PRIORITY_CRITICAL);
            }
            threadElevated = true;
        } else {
            if (mmcssHandle != nullptr) {
                AvRevertMmThreadCharacteristics(mmcssHandle);
                mmcssHandle = nullptr;
            }
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
            threadElevated = false;
        }
    };

    auto fireSlot = [&](const mask::core::ColorTriggerConfig& cfg, TriggerRuntime& rt) noexcept -> bool {
        return DispatchTriggerActionSlot(sharedState_, cfg, rt);
    };
    auto releaseSlot = [&](TriggerRuntime& rt) noexcept {
        ReleaseHeldKeySlot(sharedState_, rt);
    };

    while (!stopRequested_.load(std::memory_order_acquire)) {
        // 1. Sync legacy 8-slot config updates
        const uint64_t currentVersion = configVersion_.load(std::memory_order_acquire);
        if (currentVersion != observedConfigVersion) {
            const auto prevConfigs = localConfigs;
            AcquireSRWLockShared(&configLock_);
            localConfigs = configs_;
            observedConfigVersion = configVersion_.load(std::memory_order_relaxed);
            ReleaseSRWLockShared(&configLock_);

            for (size_t i = 0; i < mask::core::kMaxColorTriggers; ++i) {
                const auto& oldC = prevConfigs[i];
                const auto& c    = localConfigs[i];
                auto& rt         = runtime[i];
                if (rt.isHoldingKey) {
                    const bool stillHoldSameKey =
                        c.inUse && c.enabled &&
                        c.actionKind == static_cast<uint8_t>(mask::core::ColorTriggerActionKind::HoldKey) &&
                        static_cast<uint16_t>(c.actionVk & 0xFFU) == rt.heldVk;
                    if (!stillHoldSameKey) {
                        ReleaseHeldKeySlot(sharedState_, rt);
                    }
                }
                const bool sampleChanged =
                    oldC.mode != c.mode ||
                    oldC.actionKind != c.actionKind ||
                    oldC.monitorIndex != c.monitorIndex ||
                    oldC.sampleX != c.sampleX ||
                    oldC.sampleY != c.sampleY ||
                    oldC.sampleRadius != c.sampleRadius ||
                    mask::core::GetTriggerMatchRule(oldC) != mask::core::GetTriggerMatchRule(c);
                if (sampleChanged) {
                    rt.vision.Reset();
                    rt.cachedPatch.valid    = false;
                    rt.cachedPatch.fromDxgi = false;
                    rt.delayPending         = false;
                    rt.firedWhileMatched    = false;
                    rt.reanchorPending      = false;
                }
                if (!c.inUse || !c.enabled) {
                    rt.delayPending      = false;
                    rt.firedWhileMatched = false;
                    rt.reanchorPending   = false;
                    rt.vision.Reset();
                    rt.wasArmed          = false;
                }
                if (!c.inUse) {
                    rt.triggersFired  = 0ULL;
                    rt.toggleArmed    = false;
                    rt.lastPipelineUs = 0U;
                    rt.avgPipelineUs  = 0U;
                }
            }
        }

        // 2. Sync Schema v3 CompiledRuleSnapshot from CompiledSnapshotHolder
        mask::runtime::CompiledSnapshotHolder* holder = snapshotHolder_.load(std::memory_order_acquire);
        if (holder != observedHolder) {
            observedHolder      = holder;
            observedSnapshotGen = 0ULL;
            localSnapshot.reset();
            roiRuntimes.clear();
            prevPublishedRoiBits.fill(0ULL);
            hasPublishedRoiBits = false;
        }
        if (holder != nullptr) {
            const uint64_t pubGen = holder->PublishedGeneration();
            if (pubGen != observedSnapshotGen) {
                localSnapshot       = holder->AcquireSnapshot();
                observedSnapshotGen = (localSnapshot != nullptr) ? localSnapshot->generation : pubGen;
                const size_t nRois  = (localSnapshot != nullptr)
                    ? (std::min)(localSnapshot->screenRois.size(), mask::runtime::kMaxScreenRoiSensors)
                    : 0U;
                roiRuntimes.assign(nRois, CompiledRoiRuntime{});
                prevPublishedRoiBits.fill(0ULL);
                hasPublishedRoiBits = false;
            }
        }

        if (resetRequested_.exchange(false, std::memory_order_acq_rel)) {
            ReleaseAllHeldKeySlots(sharedState_, runtime);
            for (auto& rt : runtime) {
                rt.toggleArmed     = false;
                rt.prevArmKeyDown  = false;
                rt.wasArmed        = false;
                rt.cooldownUntilUs = 0ULL;
                rt.vision.Reset();
            }
            for (auto& rts : roiRuntimes) {
                rts.consecutiveMatches = 0U;
                rts.publishedMatched   = false;
                rts.reanchorPending    = false;
                rts.reactionPending    = false;
                rts.vision.Reset();
                rts.cachedDecision = false;
            }
            previewDirectRuntime_.consecutiveMatches = 0U;
            previewDirectRuntime_.publishedMatched   = false;
            previewDirectRuntime_.reanchorPending    = false;
            previewDirectRuntime_.reactionPending    = false;
            previewDirectRuntime_.vision.Reset();
            if (holder != nullptr) {
                holder->ClearScreenRoiStates();
            }
            prevPublishedRoiBits.fill(0ULL);
            hasPublishedRoiBits = false;
        }

        const bool previewOn       = previewActive_.load(std::memory_order_acquire);
        const auto previewMode     = static_cast<PreviewMode>(previewMode_.load(std::memory_order_acquire));
        const uint8_t previewSlot  = previewSlotIndex_.load(std::memory_order_acquire);
        const uint32_t previewCond = previewCondIndex_.load(std::memory_order_acquire);
        const bool isDirectPreview = previewOn && (previewMode == PreviewMode::DirectRoi);
        const bool paused          = sharedState_.automationPaused.load(std::memory_order_acquire) ||
                                     !sharedState_.engineRunning.load(std::memory_order_acquire);
        const bool suppressed      = sharedState_.suppressTriggers.load(std::memory_order_acquire);

        if (isDirectPreview) {
            const uint64_t curDirectVer = previewDirectVersion_.load(std::memory_order_acquire);
            if (curDirectVer != observedPreviewDirectVersion) {
                const auto prevRoi = localPreviewDirectRoi;
                AcquireSRWLockShared(&previewDirectLock_);
                localPreviewDirectRoi = previewDirectRoi_;
                observedPreviewDirectVersion = previewDirectVersion_.load(std::memory_order_relaxed);
                ReleaseSRWLockShared(&previewDirectLock_);

                const bool roiChanged =
                    prevRoi.colorSpace != localPreviewDirectRoi.colorSpace ||
                    prevRoi.matchMode != localPreviewDirectRoi.matchMode ||
                    prevRoi.matchRule != localPreviewDirectRoi.matchRule ||
                    prevRoi.anchor != localPreviewDirectRoi.anchor ||
                    prevRoi.offsetX != localPreviewDirectRoi.offsetX ||
                    prevRoi.offsetY != localPreviewDirectRoi.offsetY ||
                    prevRoi.radiusPx != localPreviewDirectRoi.radiusPx ||
                    prevRoi.monitorIndex != localPreviewDirectRoi.monitorIndex ||
                    prevRoi.templateSize != localPreviewDirectRoi.templateSize;
                if (roiChanged) {
                    previewDirectRuntime_.vision.Reset();
                    previewDirectRuntime_.consecutiveMatches  = 0U;
                    previewDirectRuntime_.publishedMatched    = false;
                    previewDirectRuntime_.reanchorPending     = false;
                    previewDirectRuntime_.reactionPending     = false;
                    previewDirectRuntime_.cachedPatch.valid   = false;
                    previewDirectRuntime_.cachedPatch.fromDxgi = false;
                }
            }
        } else if (previewDirectRuntime_.vision.hasBaseline ||
                   previewDirectRuntime_.publishedMatched ||
                   previewDirectRuntime_.reactionPending) {
            previewDirectRuntime_.vision.Reset();
            previewDirectRuntime_.consecutiveMatches = 0U;
            previewDirectRuntime_.publishedMatched   = false;
            previewDirectRuntime_.reanchorPending    = false;
            previewDirectRuntime_.reactionPending    = false;
        }

        if (paused) {
            ReleaseAllHeldKeySlots(sharedState_, runtime);
            if (holder != nullptr && hasPublishedRoiBits) {
                holder->ClearScreenRoiStates();
                prevPublishedRoiBits.fill(0ULL);
                hasPublishedRoiBits = false;
            }
        }

        bool anyLegacyEnabled = false;
        for (size_t i = 0; i < mask::core::kMaxColorTriggers; ++i) {
            if (localConfigs[i].inUse && localConfigs[i].enabled) {
                anyLegacyEnabled = true;
                break;
            }
        }

        uint32_t previewTargetRoiIdx = mask::runtime::kInvalidIndex;
        if (previewOn && previewMode == PreviewMode::CompiledCondition && localSnapshot != nullptr) {
            if (previewCond < localSnapshot->conditions.size() &&
                localSnapshot->conditions[previewCond].kind == mask::rules::ConditionKind::ScreenRoi) {
                const uint32_t rIdx = localSnapshot->conditions[previewCond].screenRoiIndex;
                if (rIdx < roiRuntimes.size()) {
                    previewTargetRoiIdx = rIdx;
                }
            }
        }

        bool anyCompiledRoiEnabled = false;
        if (localSnapshot != nullptr && !roiRuntimes.empty()) {
            for (size_t r = 0U; r < roiRuntimes.size(); ++r) {
                const auto& roi = localSnapshot->screenRois[r];
                const auto* ownerRule = (roi.ruleIndex != mask::runtime::kInvalidIndex)
                    ? localSnapshot->GetRule(roi.ruleIndex)
                    : nullptr;
                if (ownerRule == nullptr || ownerRule->enabled) {
                    anyCompiledRoiEnabled = true;
                    break;
                }
            }
        }

        // Zero-CPU idle park when no enabled ScreenRoi / legacy slot AND preview is off
        if ((!anyLegacyEnabled && !anyCompiledRoiEnabled && !previewOn) || (paused && !previewOn)) {
            setLowLatencyThread(false);
            for (auto& capture : captures) capture.Shutdown();
            for (auto& rt : runtime) {
                rt.cachedPatch.valid    = false;
                rt.cachedPatch.fromDxgi = false;
            }
            for (auto& rts : roiRuntimes) {
                rts.cachedPatch.valid    = false;
                rts.cachedPatch.fromDxgi = false;
                rts.consecutiveMatches   = 0U;
                rts.publishedMatched     = false;
                rts.reactionPending      = false;
            }
            previewDirectRuntime_.cachedPatch.valid    = false;
            previewDirectRuntime_.cachedPatch.fromDxgi = false;
            previewDirectRuntime_.consecutiveMatches   = 0U;
            previewDirectRuntime_.publishedMatched     = false;
            previewDirectRuntime_.reactionPending      = false;
            if (holder != nullptr && hasPublishedRoiBits) {
                holder->ClearScreenRoiStates();
                prevPublishedRoiBits.fill(0ULL);
                hasPublishedRoiBits = false;
            }
            WaitForSingleObject(wakeEvent_, INFINITE);
            lastMonitorRefreshUs = 0ULL;
            continue;
        }

        const uint64_t nowUs = QueryMonotonicUs();
        if (lastMonitorRefreshUs == 0ULL || (nowUs - lastMonitorRefreshUs) >= 2'000'000ULL) {
            const auto previous = monitors;
            monitorCount = EnumerateMonitors(monitors);
            for (size_t i = 0; i < captures.size(); ++i) {
                const auto& a = previous[i];
                const auto& b = monitors[i];
                if (i >= static_cast<size_t>(monitorCount) || a.left != b.left || a.top != b.top ||
                    a.width != b.width || a.height != b.height || std::wcscmp(a.name, b.name) != 0)
                    captures[i].Shutdown();
            }
            lastMonitorRefreshUs = nowUs;
        }

        std::array<bool, mask::core::kMaxColorTriggers> slotArmed{};
        std::array<bool, mask::core::kMaxColorTriggers> slotNeedsCapture{};
        std::array<int32_t, mask::core::kMaxColorTriggers> slotScreenX{};
        std::array<int32_t, mask::core::kMaxColorTriggers> slotScreenY{};
        std::array<uint8_t, mask::core::kMaxColorTriggers> slotMonIdx{};
        std::array<bool, kMaxMonitors> monitorNeeded{};

        bool anyArmed     = false;
        bool anyDelaySoon = false;
        for (size_t i = 0; i < mask::core::kMaxColorTriggers; ++i) {
            const auto& cfg = localConfigs[i];
            auto& rt        = runtime[i];

            const uint8_t mIdx = (cfg.monitorIndex < static_cast<uint8_t>(monitorCount))
                ? cfg.monitorIndex : 0U;
            slotMonIdx[i] = mIdx;
            if ((cfg.inUse && cfg.enabled) || (previewOn && i == previewSlot))
                ResolveSampleCoords(cfg, monitors[mIdx], slotScreenX[i], slotScreenY[i]);

            bool armed = false;
            if (cfg.inUse && cfg.enabled && !paused) {
                if (cfg.armMode == 0U) {
                    armed = true;
                } else if (cfg.armMode == 1U) {
                    const uint8_t armVk = static_cast<uint8_t>(cfg.armVk & 0xFFU);
                    armed = (armVk != 0U) &&
                            (sharedState_.physicalKeyState[armVk].load(std::memory_order_acquire) != 0U);
                } else if (cfg.armMode == 2U) {
                    const uint8_t armVk = static_cast<uint8_t>(cfg.armVk & 0xFFU);
                    const bool armDown  = (armVk != 0U) &&
                                          (sharedState_.physicalKeyState[armVk].load(std::memory_order_acquire) != 0U);
                    if (armDown && !rt.prevArmKeyDown && !suppressed) {
                        rt.toggleArmed = !rt.toggleArmed;
                    }
                    rt.prevArmKeyDown = armDown;
                    armed             = (armVk != 0U) && rt.toggleArmed;
                }
            } else {
                rt.prevArmKeyDown = false;
            }

            slotArmed[i] = armed;
            if (armed) {
                anyArmed = true;
                if (rt.delayPending && rt.delayFireAtUs <= nowUs + 2'000ULL) {
                    anyDelaySoon = true;
                }
            } else {
                ReleaseHeldKeySlot(sharedState_, rt);
                rt.delayPending      = false;
                rt.firedWhileMatched = false;
                rt.reanchorPending   = false;
                rt.wasArmed          = false;
                rt.vision.Reset();
            }

            const bool isPreviewTarget =
                previewOn && (previewMode == PreviewMode::LegacySlot) && (i == static_cast<size_t>(previewSlot));
            if (armed || isPreviewTarget) {
                slotNeedsCapture[i] = true;
                monitorNeeded[mIdx] = true;
            }
        }

        // Prepare Schema v3 CompiledScreenRoi coordinates & capture needs
        const size_t nRois = roiRuntimes.size();
        bool needCursorPos = isDirectPreview &&
                             (localPreviewDirectRoi.anchor == mask::rules::RoiAnchor::CursorRelative);
        if (!needCursorPos && localSnapshot != nullptr) {
            for (size_t r = 0U; r < nRois; ++r) {
                if (localSnapshot->screenRois[r].anchor == mask::rules::RoiAnchor::CursorRelative) {
                    needCursorPos = true;
                    break;
                }
            }
        }
        POINT cursorPt{};
        const bool hasCursorPos = needCursorPos && (GetCursorPos(&cursorPt) != FALSE);

        if (localSnapshot != nullptr) {
            for (size_t r = 0U; r < nRois; ++r) {
                const auto& roi       = localSnapshot->screenRois[r];
                const auto* ownerRule = (roi.ruleIndex != mask::runtime::kInvalidIndex)
                    ? localSnapshot->GetRule(roi.ruleIndex)
                    : nullptr;
                const bool ruleEnabled = (ownerRule == nullptr) || ownerRule->enabled;
                bool armed             = ruleEnabled && !paused;
                if (roi.matchMode == mask::rules::RoiMatchMode::ColorChange &&
                    ownerRule != nullptr &&
                    ownerRule->triggerMode == mask::rules::TriggerMode::Hold &&
                    ownerRule->triggerVk != 0U) {
                    armed = ruleEnabled && !paused &&
                            (sharedState_.physicalKeyState[ownerRule->triggerVk & 0xFFU].load(std::memory_order_acquire) != 0U);
                }
                const bool isPrev      = (r == static_cast<size_t>(previewTargetRoiIdx));
                auto& info             = roiDispatch[r];
                info = {};
                info.armed             = armed;
                info.isPreviewTarget   = isPrev;
                if (ownerRule != nullptr) {
                    info.isContinuousHold =
                        ownerRule->hasHoldWhileHeldAction ||
                        ownerRule->hasMomentaryLayerAction ||
                        ownerRule->hasHeldGamepadAction;
                    info.ruleCooldownUs = ownerRule->cooldownNs / 1000ULL;
                }
                ResolveCompiledRoiCoords(
                    roi,
                    monitors.data(),
                    monitorCount,
                    static_cast<int32_t>(cursorPt.x),
                    static_cast<int32_t>(cursorPt.y),
                    hasCursorPos,
                    info.screenX,
                    info.screenY,
                    info.monIdx
                );
                if (armed) {
                    anyArmed = true;
                    if (roiRuntimes[r].reactionPending &&
                        roiRuntimes[r].reactionFireAtUs <= nowUs + 4'000ULL) {
                        anyDelaySoon = true;
                    }
                } else {
                    roiRuntimes[r].consecutiveMatches = 0U;
                    roiRuntimes[r].publishedMatched   = false;
                    roiRuntimes[r].reanchorPending    = false;
                    roiRuntimes[r].reactionPending    = false;
                    roiRuntimes[r].vision.Reset();
                    roiRuntimes[r].cachedDecision = false;
                }
                if (armed || isPrev) {
                    info.needsCapture          = true;
                    monitorNeeded[info.monIdx] = true;
                }
            }
        }

        int32_t directScreenX = 0;
        int32_t directScreenY = 0;
        uint8_t directMonIdx  = 0U;
        if (isDirectPreview) {
            ResolveCompiledRoiCoords(
                localPreviewDirectRoi,
                monitors.data(),
                monitorCount,
                static_cast<int32_t>(cursorPt.x),
                static_cast<int32_t>(cursorPt.y),
                hasCursorPos,
                directScreenX,
                directScreenY,
                directMonIdx
            );
            monitorNeeded[directMonIdx] = true;
            if (previewDirectRuntime_.reactionPending &&
                previewDirectRuntime_.reactionFireAtUs <= nowUs + 4'000ULL) {
                anyDelaySoon = true;
            }
        }

        setLowLatencyThread(anyArmed && !paused);

        int neededMonitorCount = 0;
        for (int m = 0; m < monitorCount; ++m) {
            if (monitorNeeded[static_cast<size_t>(m)]) {
                ++neededMonitorCount;
            }
        }

        const bool useBlockingDxgi = (anyArmed && !paused && neededMonitorCount == 1 && !anyDelaySoon);
        bool dxgiBlockedThisPass   = false;

        for (int m = 0; m < monitorCount; ++m) {
            const size_t mu = static_cast<size_t>(m);
            if (!monitorNeeded[mu]) {
                continue;
            }

            const auto& mon              = monitors[mu];
            auto& dxgi = captures[mu];
            const uint32_t dxgiTimeoutMs = useBlockingDxgi ? 4U : 0U;
            size_t dxgiSlotIdx           = kMaxMonitors;
            const auto status            = dxgi.AcquireMonitorFrame(mon, nowUs, dxgiTimeoutMs, dxgiSlotIdx);
            const uint64_t tMonStartUs   = QueryMonotonicUs();

            if (status == DxgiDesktopCapture::AcquireStatus::AccessLost) {
                lastMonitorRefreshUs = 0ULL;
            }
            if (dxgiTimeoutMs > 0U &&
                (status == DxgiDesktopCapture::AcquireStatus::FrameReady ||
                 status == DxgiDesktopCapture::AcquireStatus::WaitTimeout)) {
                dxgiBlockedThisPass = true;
            }

            const int32_t monRight = mon.left + mon.width;
            const int32_t monBot   = mon.top + mon.height;

            monJobs.clear();
            batchReqs.clear();

            auto computeCompiledPatchBounds = [&](
                const mask::runtime::CompiledScreenRoi& roi,
                int32_t sx,
                int32_t sy,
                bool isPreviewTarget,
                int32_t& outLeft,
                int32_t& outTop,
                int32_t& outW,
                int32_t& outH
            ) noexcept {
                int32_t reqSpan = 1;
                if (roi.matchMode == mask::rules::RoiMatchMode::TemplateSad) {
                    const int32_t tplSpan = (roi.templateSize == 32U) ? 32 : 16;
                    const int32_t half    = tplSpan / 2;
                    reqSpan = tplSpan;
                    outLeft = std::clamp(sx - half, mon.left, (std::max)(mon.left, monRight - reqSpan));
                    outTop  = std::clamp(sy - half, mon.top,  (std::max)(mon.top,  monBot - reqSpan));
                } else {
                    const int32_t rad        = static_cast<int32_t>(std::min<uint8_t>(roi.radiusPx, static_cast<uint8_t>(kMaxZoneRadius)));
                    const int32_t needRadius = isPreviewTarget ? (std::max)(rad, kMaxLoupeRadius) : rad;
                    reqSpan = std::clamp<int32_t>(needRadius * 2 + 1, 1, kPatchSize);
                    outLeft = std::clamp(sx - needRadius, mon.left, (std::max)(mon.left, monRight - reqSpan));
                    outTop  = std::clamp(sy - needRadius, mon.top,  (std::max)(mon.top,  monBot - reqSpan));
                }
                outW = std::clamp(monRight - outLeft, 1, reqSpan);
                outH = std::clamp(monBot - outTop,    1, reqSpan);
            };

            auto enqueueTargetJob = [&](
                TargetKind kind,
                size_t idx,
                int32_t pLeft,
                int32_t pTop,
                int32_t pW,
                int32_t pH,
                PixelPatch& targetPatch,
                uint64_t& lastGdiSeedUs
            ) noexcept {
                MonitorTargetJob job{};
                job.kind             = kind;
                job.index            = idx;
                job.patchLeft        = pLeft;
                job.patchTop         = pTop;
                job.patchW           = pW;
                job.patchH           = pH;
                job.patchPtr         = &targetPatch;
                job.lastGdiSeedUsPtr = &lastGdiSeedUs;

                const bool cacheMatches =
                    targetPatch.valid &&
                    targetPatch.monitorIndex == static_cast<uint8_t>(m) &&
                    targetPatch.originScreenX == pLeft &&
                    targetPatch.originScreenY == pTop &&
                    targetPatch.width == pW &&
                    targetPatch.height == pH;

                if (status == DxgiDesktopCapture::AcquireStatus::FrameReady) {
                    if ((!dxgi.LastFrameHadPixelChange(dxgiSlotIdx) ||
                         !dxgi.DoesRectIntersectDirty(dxgiSlotIdx, pLeft, pTop, pW, pH)) &&
                        cacheMatches && targetPatch.valid && targetPatch.fromDxgi) {
                        job.reused = true;
                    } else {
                        job.dxgiBatchQueued = true;
                    }
                } else if (status == DxgiDesktopCapture::AcquireStatus::WaitTimeout) {
                    job.reused = cacheMatches && targetPatch.fromDxgi;
                    if (!job.reused) {
                        job.needGdi = true;
                    }
                } else {
                    job.needGdi = true;
                }

                // Common case: several rules target the same crosshair.
                // Limit lookup cost on profiles with many unrelated targets.
                if (job.dxgiBatchQueued) {
                    const size_t limit = (std::min<size_t>)(monJobs.size(), 8);
                    for (size_t i = 0; i < limit; ++i) {
                        const auto& prev = monJobs[i];
                        if (prev.dxgiBatchQueued != job.dxgiBatchQueued || prev.needGdi != job.needGdi ||
                            prev.patchLeft != pLeft || prev.patchTop != pTop ||
                            prev.patchW != pW || prev.patchH != pH) continue;
                        job.sharedCapture = prev.patchPtr;
                        break;
                    }
                    if (job.dxgiBatchQueued && !job.sharedCapture) {
                        batchReqs.push_back(DxgiDesktopCapture::RoiCopyRequest{
                            pLeft, pTop, pW, pH, static_cast<uint8_t>(m), &targetPatch
                        });
                    }
                }
                monJobs.push_back(job);
            };

            // 1. Collect capture jobs on this monitor
            for (size_t i = 0; i < mask::core::kMaxColorTriggers; ++i) {
                if (!slotNeedsCapture[i] || slotMonIdx[i] != static_cast<uint8_t>(m)) {
                    continue;
                }
                const auto& cfg            = localConfigs[i];
                auto& rt                   = runtime[i];
                const bool isPreviewTarget =
                    previewOn && (previewMode == PreviewMode::LegacySlot) && (i == static_cast<size_t>(previewSlot));
                const int32_t sx         = slotScreenX[i];
                const int32_t sy         = slotScreenY[i];
                const int32_t rad        = static_cast<int32_t>(
                    std::min<uint8_t>(cfg.sampleRadius, static_cast<uint8_t>(kMaxLoupeRadius)));
                const int32_t needRadius = isPreviewTarget ? kMaxLoupeRadius : rad;
                const int32_t reqSpan    = std::clamp<int32_t>(needRadius * 2 + 1, 1, kPatchSize);
                const int32_t patchLeft  = std::clamp(sx - needRadius, mon.left, (std::max)(mon.left, monRight - reqSpan));
                const int32_t patchTop   = std::clamp(sy - needRadius, mon.top,  (std::max)(mon.top,  monBot - reqSpan));
                const int32_t patchW     = std::clamp(monRight - patchLeft, 1, reqSpan);
                const int32_t patchH     = std::clamp(monBot - patchTop,    1, reqSpan);
                enqueueTargetJob(TargetKind::LegacySlot, i, patchLeft, patchTop, patchW, patchH,
                                 rt.cachedPatch, rt.lastGdiSeedUs);
            }

            if (localSnapshot != nullptr) {
                for (size_t r = 0U; r < nRois; ++r) {
                    const auto& info = roiDispatch[r];
                    if (!info.needsCapture || info.monIdx != static_cast<uint8_t>(m)) {
                        continue;
                    }
                    int32_t pL = 0, pT = 0, pW = 1, pH = 1;
                    computeCompiledPatchBounds(localSnapshot->screenRois[r], info.screenX, info.screenY,
                                               info.isPreviewTarget, pL, pT, pW, pH);
                    enqueueTargetJob(TargetKind::CompiledRoi, r, pL, pT, pW, pH,
                                     roiRuntimes[r].cachedPatch, roiRuntimes[r].lastGdiSeedUs);
                }
            }

            if (isDirectPreview && directMonIdx == static_cast<uint8_t>(m)) {
                int32_t pL = 0, pT = 0, pW = 1, pH = 1;
                computeCompiledPatchBounds(localPreviewDirectRoi, directScreenX, directScreenY,
                                           true, pL, pT, pW, pH);
                enqueueTargetJob(TargetKind::DirectPreview, 0U, pL, pT, pW, pH,
                                 previewDirectRuntime_.cachedPatch, previewDirectRuntime_.lastGdiSeedUs);
            }

            // 2. Batched DXGI atlas copy + immediate ReleaseAcquiredFrame BEFORE CPU analysis
            if (status == DxgiDesktopCapture::AcquireStatus::FrameReady) {
                bool batchOk = true;
                if (!batchReqs.empty()) {
                    batchOk = dxgi.CopyRoiBatchFromAcquiredFrame(
                        dxgiSlotIdx, batchReqs.data(), batchReqs.size()
                    );
                }
                dxgi.ReleaseAcquiredFrame(dxgiSlotIdx);
                if (!batchOk) {
                    for (auto& job : monJobs) {
                        if (job.dxgiBatchQueued) {
                            job.needGdi = true;
                        }
                    }
                }
            }

            // 3. Rate-limited GDI fallback (if DXGI slot alive & awaiting first frame, max 1/33ms per ROI)
            const bool dxgiWaitingFirstFrame =
                dxgi.IsSlotAlive(dxgiSlotIdx) && !dxgi.HasEverReceivedFrame(dxgiSlotIdx);
            const uint64_t gdiCheckUs = dxgiWaitingFirstFrame ? QueryMonotonicUs() : tMonStartUs;
            batchReqs.clear();
            for (const auto& job : monJobs) {
                if (!job.needGdi || job.sharedCapture) {
                    continue;
                }
                PixelPatch& tp = *job.patchPtr;
                if (dxgiWaitingFirstFrame &&
                    *job.lastGdiSeedUsPtr != 0ULL &&
                    (gdiCheckUs - *job.lastGdiSeedUsPtr) < 33'000ULL) {
                    const bool cacheMatches =
                        tp.valid &&
                        tp.monitorIndex == static_cast<uint8_t>(m) &&
                        tp.originScreenX == job.patchLeft &&
                        tp.originScreenY == job.patchTop &&
                        tp.width == job.patchW &&
                        tp.height == job.patchH;
                    if (!cacheMatches) {
                        tp.valid    = false;
                        tp.fromDxgi = false;
                    }
                    continue;
                }

                *job.lastGdiSeedUsPtr = gdiCheckUs;
                batchReqs.push_back({job.patchLeft, job.patchTop, job.patchW, job.patchH,
                                     static_cast<uint8_t>(m), &tp});
            }
            if (!batchReqs.empty()) (void)CaptureGdiBatch(gdi, batchReqs.data(), batchReqs.size());

            // 4. CPU color / template evaluation
            for (const auto& job : monJobs) {
                if (job.sharedCapture) {
                    // The first job was processed earlier in this pass.
                    // Maintain a separate cache so later anchor changes are safe.
                    const auto& src = *job.sharedCapture;
                    auto& dst = *job.patchPtr;
                    dst.valid = src.valid;
                    dst.fromDxgi = src.fromDxgi;
                    if (src.valid) {
                        dst.originScreenX = src.originScreenX;
                        dst.originScreenY = src.originScreenY;
                        dst.monitorIndex = src.monitorIndex;
                        dst.width = src.width;
                        dst.height = src.height;
                        for (int row = 0; row < src.height; ++row) {
                            std::memcpy(dst.pixels + row*kPatchSize, src.pixels + row*kPatchSize,
                                        static_cast<size_t>(src.width) * sizeof(uint32_t));
                        }
                    }
                }
                const uint64_t evalUs = QueryMonotonicUs();
                if (job.kind == TargetKind::LegacySlot) {
                    const size_t i             = job.index;
                    const auto& cfg            = localConfigs[i];
                    auto& rt                   = runtime[i];
                    const bool isPreviewTarget =
                        previewOn && (previewMode == PreviewMode::LegacySlot) && (i == static_cast<size_t>(previewSlot));
                    (void)EvaluateTriggerSlot(
                        cfg,
                        rt,
                        rt.cachedPatch,
                        slotScreenX[i],
                        slotScreenY[i],
                        slotArmed[i],
                        suppressed,
                        evalUs,
                        isPreviewTarget ? rt.lastLoupeMask : nullptr,
                        fireSlot,
                        releaseSlot
                    );
                    if (status == DxgiDesktopCapture::AcquireStatus::FrameReady || !rt.cachedPatch.fromDxgi) {
                        const uint64_t pipeUs64 = QueryMonotonicUs() - tMonStartUs;
                        const uint32_t pipeUs   = static_cast<uint32_t>((std::min<uint64_t>)(999'999ULL, pipeUs64));
                        rt.lastPipelineUs = pipeUs;
                        rt.avgPipelineUs  = (rt.avgPipelineUs == 0U) ? pipeUs : ((rt.avgPipelineUs * 7U + pipeUs) / 8U);
                    }
                } else if (job.kind == TargetKind::CompiledRoi) {
                    const size_t r    = job.index;
                    const auto& info  = roiDispatch[r];
                    const auto& roi   = localSnapshot->screenRois[r];
                    auto& rts         = roiRuntimes[r];
                    // A clean DXGI rectangle or timeout needs no new scan once
                    // persistence has settled. Keep delayed/reanchored rules live.
                    if (job.reused && rts.cachedDecision && !info.isPreviewTarget &&
                        info.armed && !suppressed && !rts.reactionPending && !rts.reanchorPending &&
                        rts.decisionX == info.screenX && rts.decisionY == info.screenY &&
                        roi.matchMode != mask::rules::RoiMatchMode::ColorChange &&
                        (!rts.lastResult.matched || rts.publishedMatched)) continue;
                    rts.cachedDecision = info.armed && !suppressed && rts.cachedPatch.valid && !info.isPreviewTarget;
                    rts.decisionX = info.screenX;
                    rts.decisionY = info.screenY;
                    EvaluateCompiledRoiSlot(
                        roi,
                        localSnapshot.get(),
                        nullptr,
                        rts,
                        rts.cachedPatch,
                        info.screenX,
                        info.screenY,
                        info.armed,
                        suppressed,
                        info.isContinuousHold,
                        info.ruleCooldownUs,
                        evalUs,
                        info.isPreviewTarget ? rts.lastLoupeMask : nullptr
                    );
                    if (status == DxgiDesktopCapture::AcquireStatus::FrameReady || !rts.cachedPatch.fromDxgi) {
                        const uint64_t pipeUs64 = QueryMonotonicUs() - tMonStartUs;
                        const uint32_t pipeUs   = static_cast<uint32_t>((std::min<uint64_t>)(999'999ULL, pipeUs64));
                        rts.lastPipelineUs = pipeUs;
                        rts.avgPipelineUs  = (rts.avgPipelineUs == 0U) ? pipeUs : ((rts.avgPipelineUs * 7U + pipeUs) / 8U);
                    }
                } else {
                    EvaluateCompiledRoiSlot(
                        localPreviewDirectRoi,
                        localSnapshot.get(),
                        nullptr,
                        previewDirectRuntime_,
                        previewDirectRuntime_.cachedPatch,
                        directScreenX,
                        directScreenY,
                        true,
                        false,
                        false,
                        0ULL,
                        evalUs,
                        previewDirectRuntime_.lastLoupeMask
                    );
                    if (status == DxgiDesktopCapture::AcquireStatus::FrameReady ||
                        !previewDirectRuntime_.cachedPatch.fromDxgi) {
                        const uint64_t pipeUs64 = QueryMonotonicUs() - tMonStartUs;
                        const uint32_t pipeUs   = static_cast<uint32_t>((std::min<uint64_t>)(999'999ULL, pipeUs64));
                        previewDirectRuntime_.lastPipelineUs = pipeUs;
                        previewDirectRuntime_.avgPipelineUs  = (previewDirectRuntime_.avgPipelineUs == 0U)
                            ? pipeUs : ((previewDirectRuntime_.avgPipelineUs * 7U + pipeUs) / 8U);
                    }
                }
            }
        }

        // Publish debounced ScreenRoi bitmask to CompiledSnapshotHolder
        if (holder != nullptr && localSnapshot != nullptr && !roiRuntimes.empty()) {
            std::array<uint64_t, 4> matchedBits{};
            if (!paused && !suppressed) {
                for (size_t r = 0U; r < nRois; ++r) {
                    if (roiRuntimes[r].publishedMatched) {
                        const uint32_t roiIdx = localSnapshot->screenRois[r].roiIndex;
                        if (roiIdx < mask::runtime::kMaxScreenRoiSensors) {
                            matchedBits[roiIdx >> 6U] |= (1ULL << (roiIdx & 63U));
                        }
                    }
                }
            }
            const bool changed = !hasPublishedRoiBits || (matchedBits != prevPublishedRoiBits);
            if (changed) {
                holder->PublishScreenRoiStates(localSnapshot->generation, matchedBits.data(), matchedBits.size());
                prevPublishedRoiBits = matchedBits;
                hasPublishedRoiBits  = true;
                mask::input::WakeEngine();
            }
        }

        // Publish 15x15 live preview snapshot via lock-free seqlock
        if (previewOn) {
            ColorTriggerPreviewSnapshot snap{};
            if (previewMode == PreviewMode::DirectRoi) {
                if (previewDirectRuntime_.cachedPatch.valid) {
                    FillLoupeFromPatch(
                        previewDirectRuntime_.cachedPatch,
                        directScreenX,
                        directScreenY,
                        snap.loupePixels
                    );
                    std::memcpy(
                        snap.loupeMatchMask,
                        previewDirectRuntime_.lastLoupeMask,
                        sizeof(snap.loupeMatchMask)
                    );
                }
                snap.sampledR       = previewDirectRuntime_.lastResult.sampledR;
                snap.sampledG       = previewDirectRuntime_.lastResult.sampledG;
                snap.sampledB       = previewDirectRuntime_.lastResult.sampledB;
                snap.colorDelta     = previewDirectRuntime_.lastResult.delta;
                snap.sampleX        = directScreenX;
                snap.sampleY        = directScreenY;
                snap.lastPipelineUs = previewDirectRuntime_.lastPipelineUs;
                snap.avgPipelineUs  = previewDirectRuntime_.avgPipelineUs;
                snap.isMatched      = previewDirectRuntime_.publishedMatched;
                snap.isArmed        = true;
                snap.usingDxgi      = previewDirectRuntime_.cachedPatch.valid && previewDirectRuntime_.cachedPatch.fromDxgi;
                snap.isAtomic1x1    = (localPreviewDirectRoi.radiusPx == 0U &&
                                       localPreviewDirectRoi.matchMode != mask::rules::RoiMatchMode::TemplateSad);
                snap.triggersFired  = previewDirectRuntime_.triggersFired;
                PublishPreview(snap);
            } else if (previewMode == PreviewMode::CompiledCondition &&
                localSnapshot != nullptr &&
                previewTargetRoiIdx < roiRuntimes.size()) {
                const auto& rts  = roiRuntimes[previewTargetRoiIdx];
                const auto& info = roiDispatch[previewTargetRoiIdx];
                const auto& roi  = localSnapshot->screenRois[previewTargetRoiIdx];
                if (rts.cachedPatch.valid) {
                    FillLoupeFromPatch(rts.cachedPatch, info.screenX, info.screenY, snap.loupePixels);
                    std::memcpy(snap.loupeMatchMask, rts.lastLoupeMask, sizeof(snap.loupeMatchMask));
                }
                snap.sampledR       = rts.lastResult.sampledR;
                snap.sampledG       = rts.lastResult.sampledG;
                snap.sampledB       = rts.lastResult.sampledB;
                snap.colorDelta     = rts.lastResult.delta;
                snap.sampleX        = info.screenX;
                snap.sampleY        = info.screenY;
                snap.lastPipelineUs = rts.lastPipelineUs;
                snap.avgPipelineUs  = rts.avgPipelineUs;
                snap.isMatched      = rts.publishedMatched;
                snap.isArmed        = info.armed && !suppressed;
                snap.usingDxgi      = rts.cachedPatch.valid && rts.cachedPatch.fromDxgi;
                snap.isAtomic1x1    = (roi.radiusPx == 0U &&
                                       roi.matchMode != mask::rules::RoiMatchMode::TemplateSad);
                snap.triggersFired  = rts.triggersFired;
                PublishPreview(snap);
            } else if (previewMode == PreviewMode::LegacySlot) {
                const size_t pIdx = static_cast<size_t>(previewSlot);
                const auto& rt    = runtime[pIdx];
                if (rt.cachedPatch.valid) {
                    FillLoupeFromPatch(rt.cachedPatch, slotScreenX[pIdx], slotScreenY[pIdx], snap.loupePixels);
                    std::memcpy(snap.loupeMatchMask, rt.lastLoupeMask, sizeof(snap.loupeMatchMask));
                }
                snap.sampledR       = rt.lastResult.sampledR;
                snap.sampledG       = rt.lastResult.sampledG;
                snap.sampledB       = rt.lastResult.sampledB;
                snap.colorDelta     = rt.lastResult.delta;
                snap.sampleX        = slotScreenX[pIdx];
                snap.sampleY        = slotScreenY[pIdx];
                snap.lastPipelineUs = rt.lastPipelineUs;
                snap.avgPipelineUs  = rt.avgPipelineUs;
                snap.isMatched      = rt.lastResult.matched;
                snap.isArmed        = slotArmed[pIdx];
                snap.usingDxgi      = rt.cachedPatch.valid && rt.cachedPatch.fromDxgi;
                snap.isAtomic1x1    = (localConfigs[pIdx].sampleRadius == 0U);
                snap.triggersFired  = rt.triggersFired;
                PublishPreview(snap);
            }
        }

        if (dxgiBlockedThisPass) {
            continue;
        }
        uint32_t waitUs = 16'000U;
        if (anyArmed && !paused) {
            if (sharedState_.spinPolicy.load(std::memory_order_relaxed) == 1U) {
                // A single DXGI source already blocks on its next frame.
                // In fallback/multi-monitor mode avoid a full millisecond
                // of extra latency after every nonblocking acquisition.
                waitUs = anyDelaySoon ? 50U : 100U;
            } else if (anyDelaySoon) {
                waitUs = 100U;
            } else if (neededMonitorCount > 1) {
                const uint32_t cfgUs = sharedState_.armedPollIntervalUs.load(std::memory_order_relaxed);
                waitUs = std::clamp(cfgUs, 250U, 1'000U);
            } else {
                const uint32_t cfgUs = sharedState_.armedPollIntervalUs.load(std::memory_order_relaxed);
                waitUs = std::clamp(cfgUs, 500U, 16'000U);
            }
        } else if ((anyLegacyEnabled || anyCompiledRoiEnabled) && !paused && !previewOn) {
            waitUs = 4'000U;
        }
        WaitForNextTick(waitTimer, waitUs);
    }

    setLowLatencyThread(false);

    ReleaseAllHeldKeySlots(sharedState_, runtime);
    if (observedHolder != nullptr) {
        observedHolder->ClearScreenRoiStates();
    }
    for (auto& capture : captures) capture.Shutdown();
    gdi.Shutdown();
    if (waitTimer != nullptr) {
        CloseHandle(waitTimer);
    }
}

} // namespace mask::triggers
