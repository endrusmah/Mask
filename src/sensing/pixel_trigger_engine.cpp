// PixelTriggerEngine public API: lifecycle, config/preview control, monitor enumeration,
// one-shot screen sampling, multi-zone ScreenRoi evaluation and legacy triggers.bin I/O.
// Capture, vision, worker loop and self-tests live in the sibling pixel_trigger_*.cpp parts.

#include "pixel_trigger_internal.hpp"

namespace mask::triggers::pixel_internal {

namespace {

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

} // namespace

// =====================================================================================
//  Legacy Binary Persistence & Atomic I/O
// =====================================================================================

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

} // namespace mask::triggers::pixel_internal

namespace mask::triggers {

using namespace pixel_internal;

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
//  Multi-Zone Evaluator, Monitor Enumeration & Screen Template Helpers
// =====================================================================================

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

} // namespace mask::triggers
