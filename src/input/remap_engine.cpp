// RemapEngine core: lifecycle, monitor/nickname tables, rule + compiled snapshot
// configuration, layer state queries and legacy remaps.bin persistence.
// Devices/hook thread, event dispatch and self-tests live in the sibling remap_*.cpp parts.

#include "core/timing_engine.hpp"
#include "remap_internal.hpp"

namespace mask::remap {

using namespace remap_internal;

namespace {

[[nodiscard]] bool SanitizeBool(const bool& value) noexcept {
    uint8_t raw = 0;
    std::memcpy(&raw, &value, 1);
    return raw != 0U;
}

void CopyUtf8ToWideCapped(std::string_view utf8, wchar_t* dst, size_t dstCap) noexcept {
    if (dst == nullptr || dstCap == 0U) {
        return;
    }
    dst[0] = L'\0';
    if (utf8.empty()) {
        return;
    }
    const int n = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), dst, static_cast<int>(dstCap - 1U));
    if (n > 0) {
        dst[static_cast<size_t>(n)] = L'\0';
    } else {
        dst[0] = L'\0';
    }
}

[[nodiscard]] uint64_t Estimate50MsTscCycles() noexcept {
    DWORD mhz = 0;
    DWORD sz  = sizeof(mhz);
    if (RegGetValueW(
            HKEY_LOCAL_MACHINE,
            L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
            L"~MHz",
            RRF_RT_REG_DWORD,
            nullptr,
            &mhz,
            &sz) == ERROR_SUCCESS && mhz >= 500U && mhz <= 10'000U) {
        return static_cast<uint64_t>(mhz) * 50'000ULL;
    }
    return 150'000'000ULL;
}

[[nodiscard]] bool ReadRemapsFileRaw(const wchar_t* path, RemapsFilePayload& out) noexcept {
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
    const bool sizeOk = GetFileSizeEx(h, &fileSize) != FALSE &&
                        fileSize.QuadPart == static_cast<LONGLONG>(sizeof(RemapsFilePayload));

    bool ok = false;
    if (sizeOk) {
        DWORD bytesRead = 0;
        if (ReadFile(h, &out, static_cast<DWORD>(sizeof(RemapsFilePayload)), &bytesRead, nullptr) != FALSE &&
            bytesRead == static_cast<DWORD>(sizeof(RemapsFilePayload)) &&
            out.magic == kRemapRulesMagic &&
            out.count == static_cast<uint32_t>(mask::core::kMaxRemapRules)) {
            if (out.version == kRemapRulesVersion) {
                ok = true;
            } else if (out.version == kRemapRulesVersionV1) {
                out.version  = kRemapRulesVersion;
                out.reserved = 0U;
                ok           = true;
            }
        }
    }

    CloseHandle(h);
    return ok;
}

[[nodiscard]] uint32_t QueryMonitorDpi(HMONITOR hMon) noexcept {
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static GetDpiForMonitorFn fn = []() noexcept -> GetDpiForMonitorFn {
        HMODULE shcore = GetModuleHandleW(L"shcore.dll");
        if (shcore == nullptr) {
            shcore = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (shcore == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"));
    }();

    if (fn != nullptr) {
        UINT dpiX = 96;
        UINT dpiY = 96;
        if (SUCCEEDED(fn(hMon, 0 /* MDT_EFFECTIVE_DPI */, &dpiX, &dpiY)) && dpiX >= 72U && dpiX <= 480U) {
            return static_cast<uint32_t>(dpiX);
        }
    }

    const HDC hdc = GetDC(nullptr);
    uint32_t fallbackDpi = 96U;
    if (hdc != nullptr) {
        const int px = GetDeviceCaps(hdc, LOGPIXELSX);
        if (px >= 72 && px <= 480) {
            fallbackDpi = static_cast<uint32_t>(px);
        }
        ReleaseDC(nullptr, hdc);
    }
    return fallbackDpi;
}

} // namespace

namespace remap_internal {

void SanitizeRemapRule(mask::core::RemapRuleConfig& r, size_t slotIdx) noexcept {
    r.slotIndex        = static_cast<uint8_t>(slotIdx);
    r.enabled          = SanitizeBool(r.enabled);
    r.inUse            = SanitizeBool(r.inUse);
    r.suppressOriginal = SanitizeBool(r.suppressOriginal);
    r.anyDevice        = SanitizeBool(r.anyDevice);
    if (r.deviceKind > 2U) {
        r.deviceKind = 0U;
    }
    if (r.layerIndex >= mask::core::kMaxRemapLayers) {
        r.layerIndex = 0U;
    }
    if (r.unlockPolicy > static_cast<uint8_t>(mask::core::RemapUnlockPolicy::WhenLocked)) {
        r.unlockPolicy = static_cast<uint8_t>(mask::core::RemapUnlockPolicy::Always);
    }
    if (r.actionKind > static_cast<uint8_t>(mask::core::RemapLayerAction::WarpToMonitor)) {
        r.actionKind = static_cast<uint8_t>(mask::core::RemapLayerAction::RemapKey);
    }
    if (r.targetLayer >= mask::core::kMaxRemapLayers) {
        r.targetLayer = 0U;
    }
    if (r.monitorIndex < -1 || r.monitorIndex >= static_cast<int8_t>(kMaxMonitors)) {
        r.monitorIndex = -1;
    }
    r.reserved = 0U;
    r.sourceVk = static_cast<uint16_t>(r.sourceVk & 0xFFU);
    r.targetVk = static_cast<uint16_t>(r.targetVk & 0xFFU);

    r.deviceLabel[std::size(r.deviceLabel) - 1] = L'\0';
    if (r.deviceLabel[0] == L'\0') {
        wcscpy_s(r.deviceLabel, L"Any device");
    }
    r.name[std::size(r.name) - 1] = L'\0';
    if (r.name[0] == L'\0') {
        std::swprintf(r.name, std::size(r.name), L"Remap %zu", slotIdx + 1U);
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

} // namespace remap_internal

std::atomic<RemapEngine*> RemapEngine::activeInstance_{nullptr};

RemapEngine::RemapEngine(mask::core::EngineSharedState& sharedState) noexcept
    : sharedState_(sharedState)
    , echoWindowTsc_(Estimate50MsTscCycles()) {
    InitializeSRWLock(&ruleLock_);
    InitializeSRWLock(&snapLock_);
    InitializeSRWLock(&mouseCurveLock_);
    InitializeSRWLock(&monitorLock_);
    InitializeSRWLock(&holdLock_);
    InitializeSRWLock(&rawLock_);
    InitializeSRWLock(&corrLock_);
    InitializeSRWLock(&hookLock_);

    tscFreqHz_.store(echoWindowTsc_.load(std::memory_order_relaxed) * 20ULL, std::memory_order_relaxed);
    for (size_t i = 0; i < mask::core::kMaxRemapRules; ++i) {
        rules_[i].slotIndex = static_cast<uint8_t>(i);
    }
    RefreshMonitors();
    RefreshRawInputDevices();
}

RemapEngine::~RemapEngine() noexcept {
    Stop();
}

void RemapEngine::Start() {
    started_.store(true, std::memory_order_release);
    RefreshMonitors();
    RefreshRawInputDevices();
    RecomputeSuppressedMask();
}

void RemapEngine::Stop() noexcept {
    started_.store(false, std::memory_order_release);
    ResetStateAndSuppression();
    ShutdownHooks();
}

int RemapEngine::EnumMonitors(std::array<MonitorRectInfo, kMaxMonitors>& outMonitors) noexcept {
    struct EnumCtx {
        std::array<MonitorRectInfo, kMaxMonitors> list{};
        int count{0};
    } ctx{};

    auto enumProc = [](HMONITOR hMon, HDC /*hdc*/, LPRECT /*rect*/, LPARAM lParam) -> BOOL {
        auto* c = reinterpret_cast<EnumCtx*>(lParam);
        if (c == nullptr || c->count >= static_cast<int>(kMaxMonitors)) {
            return FALSE;
        }
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi) == FALSE) {
            return TRUE;
        }
        auto& info     = c->list[static_cast<size_t>(c->count)];
        info.left      = mi.rcMonitor.left;
        info.top       = mi.rcMonitor.top;
        info.right     = mi.rcMonitor.right;
        info.bottom    = mi.rcMonitor.bottom;
        info.dpi       = QueryMonitorDpi(hMon);
        info.isPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0U;
        ++c->count;
        return TRUE;
    };

    EnumDisplayMonitors(nullptr, nullptr, enumProc, reinterpret_cast<LPARAM>(&ctx));

    if (ctx.count == 0) {
        ctx.count          = 1;
        ctx.list[0].left   = 0;
        ctx.list[0].top    = 0;
        ctx.list[0].right  = GetSystemMetrics(SM_CXSCREEN);
        ctx.list[0].bottom = GetSystemMetrics(SM_CYSCREEN);
        if (ctx.list[0].right <= 0) {
            ctx.list[0].right = 1920;
        }
        if (ctx.list[0].bottom <= 0) {
            ctx.list[0].bottom = 1080;
        }
        ctx.list[0].dpi       = 96U;
        ctx.list[0].isPrimary = true;
    } else {
        for (int i = 1; i < ctx.count; ++i) {
            if (ctx.list[static_cast<size_t>(i)].isPrimary) {
                std::swap(ctx.list[0], ctx.list[static_cast<size_t>(i)]);
                break;
            }
        }
    }

    for (int i = 0; i < ctx.count; ++i) {
        auto& m = ctx.list[static_cast<size_t>(i)];
        if (m.isPrimary) {
            std::swprintf(m.name, std::size(m.name), L"Monitor %d (Primary)", i + 1);
        } else {
            std::swprintf(m.name, std::size(m.name), L"Monitor %d", i + 1);
        }
    }

    outMonitors = ctx.list;
    return ctx.count;
}

void RemapEngine::RefreshMonitors() noexcept {
    std::array<MonitorRectInfo, kMaxMonitors> list{};
    const int count = EnumMonitors(list);

    AcquireSRWLockExclusive(&monitorLock_);
    monitors_     = list;
    monitorCount_ = count;
    ReleaseSRWLockExclusive(&monitorLock_);

    RefreshRawInputDevices();
}

int RemapEngine::GetMonitors(std::array<MonitorRectInfo, 8>& outMonitors) const noexcept {
    AcquireSRWLockShared(&monitorLock_);
    outMonitors     = monitors_;
    const int count = monitorCount_;
    ReleaseSRWLockShared(&monitorLock_);
    return count;
}

void RemapEngine::ApplyNicknamesLocked() noexcept {
    for (int i = 0; i < rawDeviceCount_; ++i) {
        auto& dev = rawDevices_[static_cast<size_t>(i)];
        const auto& hwName = rawHardwareNames_[static_cast<size_t>(i)];
        dev.nickname[0] = L'\0';
        std::wmemcpy(dev.displayName, hwName.data(), hwName.size());
        dev.displayName[std::size(dev.displayName) - 1] = L'\0';

        const mask::rules::DeviceNickname* matched = nullptr;
        for (const auto& dn : deviceNicknames_) {
            if (!dn.deviceId.empty() && EqualsIgnoreCaseAscii(dn.deviceId, dev.deviceIdHex) && !dn.nickname.empty()) {
                matched = &dn;
                break;
            }
        }
        if (matched == nullptr && (dev.vendorId != 0U || dev.productId != 0U)) {
            for (const auto& dn : deviceNicknames_) {
                if ((dn.vid != 0U || dn.pid != 0U) &&
                    dn.vid == dev.vendorId && dn.pid == dev.productId && !dn.nickname.empty()) {
                    matched = &dn;
                    break;
                }
            }
        }
        if (matched != nullptr) {
            CopyUtf8ToWideCapped(matched->nickname, dev.nickname, std::size(dev.nickname));
            if (dev.nickname[0] != L'\0') {
                wcsncpy_s(dev.displayName, dev.nickname, _TRUNCATE);
            }
        }
    }
}

void RemapEngine::ApplyDeviceNicknames(const std::vector<mask::rules::DeviceNickname>& nicknames) noexcept {
    ApplyDeviceNicknames(nicknames.data(), nicknames.size());
}

void RemapEngine::ApplyDeviceNicknames(const mask::rules::DeviceNickname* nicknames, size_t count) noexcept {
    AcquireSRWLockExclusive(&rawLock_);
    deviceNicknames_.clear();
    if (nicknames != nullptr && count > 0U) {
        deviceNicknames_.assign(nicknames, nicknames + count);
    }
    ApplyNicknamesLocked();
    ReleaseSRWLockExclusive(&rawLock_);
}


void RemapEngine::UpdateRule(size_t index, const mask::core::RemapRuleConfig& rule) noexcept {
    if (index >= mask::core::kMaxRemapRules) {
        return;
    }
    mask::core::RemapRuleConfig clean = rule;
    SanitizeRemapRule(clean, index);

    AcquireSRWLockExclusive(&ruleLock_);
    rules_[index] = clean;
    ReleaseSRWLockExclusive(&ruleLock_);

    RecomputeSuppressedMask();
}

void RemapEngine::UpdateAllRules(
    const std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules>& rules
) noexcept {
    AcquireSRWLockExclusive(&ruleLock_);
    for (size_t i = 0; i < mask::core::kMaxRemapRules; ++i) {
        mask::core::RemapRuleConfig clean = rules[i];
        SanitizeRemapRule(clean, i);
        rules_[i] = clean;
    }
    ReleaseSRWLockExclusive(&ruleLock_);

    RecomputeSuppressedMask();
}

void RemapEngine::SetSnapshotHolder(mask::runtime::CompiledSnapshotHolder* holder) noexcept {
    AcquireSRWLockExclusive(&snapLock_);
    snapshotHolder_ = holder;
    std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> acquired;
    uint64_t newGen = 0ULL;
    if (holder != nullptr) {
        newGen   = holder->PublishedGeneration(); // first: if a newer one lands in between, it is picked up later
        acquired = holder->AcquireSnapshot();
    }
    activeSnapshot_ = acquired;
    NoteSnapshotCurves();
    cachedSnapshotGen_.store(newGen, std::memory_order_release);
    ReleaseSRWLockExclusive(&snapLock_);

    ResetMouseCurveTracking();
    RecomputeSuppressedMask();
}

void RemapEngine::SetCompiledSnapshot(std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> snapshot) noexcept {
    const uint64_t newGen = (snapshot != nullptr) ? snapshot->generation : 0ULL;
    AcquireSRWLockExclusive(&snapLock_);
    snapshotHolder_ = nullptr;
    activeSnapshot_ = std::move(snapshot);
    NoteSnapshotCurves();
    cachedSnapshotGen_.store(newGen, std::memory_order_release);
    ReleaseSRWLockExclusive(&snapLock_);

    ResetMouseCurveTracking();
    RecomputeSuppressedMask();
}

void RemapEngine::SyncSnapshotIfChanged() noexcept {
    mask::runtime::CompiledSnapshotHolder* const holder = snapshotHolder_.load(std::memory_order_acquire);
    if (holder == nullptr) {
        return;
    }
    const uint64_t pubGen = holder->PublishedGeneration();
    if (pubGen != cachedSnapshotGen_.load(std::memory_order_acquire)) {
        auto acquired = holder->AcquireSnapshot();
        AcquireSRWLockExclusive(&snapLock_);
        if (snapshotHolder_ == holder) {
            activeSnapshot_ = std::move(acquired);
            NoteSnapshotCurves();
            cachedSnapshotGen_.store(pubGen, std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&snapLock_);
        ResetMouseCurveTracking();
        RecomputeSuppressedMask();
    }
}

void RemapEngine::NoteSnapshotCurves() noexcept {
    bool any = false;
    if (activeSnapshot_ != nullptr) {
        for (const auto& c : activeSnapshot_->layerMouseCurves) any |= IsMouseCurveNonIdentity(c);
    }
    snapshotHasCurves_.store(any, std::memory_order_relaxed);
}

// True for the usual profile, which leaves mouse movement alone on every layer: a fast mouse sends thousands of
// moves a second and none needs more than this. The generation is stored after the flag, so seeing the current
// one here means the flag belongs to it. A snapshot that does have curves resets the tracked cursor position
// when it arrives, so not following it meanwhile is safe.
bool RemapEngine::MouseMovesAreUntouched() const noexcept {
    const auto* const holder = snapshotHolder_.load(std::memory_order_acquire);
    if (holder != nullptr && holder->PublishedGeneration() != cachedSnapshotGen_.load(std::memory_order_acquire)) return false;
    return !snapshotHasCurves_.load(std::memory_order_relaxed);
}

std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> RemapEngine::GetSnapshotCopy() const noexcept {
    AcquireSRWLockShared(&snapLock_);
    std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> copy = activeSnapshot_;
    ReleaseSRWLockShared(&snapLock_);
    return copy;
}

uint32_t RemapEngine::GetActiveLayerMask() const noexcept {
    uint32_t mask = sharedState_.activeLayerMask.load(std::memory_order_acquire) | 1U;
    const uint8_t legacyLayer = sharedState_.activeRemapLayer.load(std::memory_order_acquire);
    if (legacyLayer < mask::core::kMaxLayers) {
        mask |= (1U << legacyLayer);
    }
    return mask;
}

uint8_t RemapEngine::GetHighestActiveLayer() const noexcept {
    const uint32_t mask = GetActiveLayerMask();
    unsigned long highest = 0;
    if (mask != 0U && _BitScanReverse(&highest, mask)) {
        return static_cast<uint8_t>(highest);
    }
    return 0U;
}

bool RemapEngine::IsMouseCurveNonIdentity(const mask::runtime::LayerMouseCurve& curve) noexcept {
    if (!curve.enabled) {
        return false;
    }
    constexpr float kEps = 1e-4f;
    return (std::fabs(curve.sensMultiplier - 1.0f) > kEps) ||
           (std::fabs(curve.accelStrength) > kEps) ||
           (std::fabs(curve.xScale - 1.0f) > kEps) ||
           (std::fabs(curve.yScale - 1.0f) > kEps);
}

void RemapEngine::ResetMouseCurveTracking() noexcept {
    AcquireSRWLockExclusive(&mouseCurveLock_);
    hasLastHookPt_    = false;
    mouseFracAccumX_  = 0.0;
    mouseFracAccumY_  = 0.0;
    lastMouseMoveTsc_ = 0ULL;
    ReleaseSRWLockExclusive(&mouseCurveLock_);
}

void RemapEngine::StampVirtualMouseMoveEcho(uint64_t nowTsc) noexcept {
    if (nowTsc == 0ULL) {
        nowTsc = mask::timing::TimingEngine::ReadTsc();
    }
    const uint64_t winTsc  = echoWindowTsc_.load(std::memory_order_relaxed);
    const uint64_t prevTsc = virtualMoveEchoTsc_.exchange(nowTsc, std::memory_order_acq_rel);
    if (prevTsc != 0ULL && nowTsc > prevTsc && (nowTsc - prevTsc) > winTsc) {
        virtualMoveEchoCount_.store(1U, std::memory_order_release);
    } else {
        virtualMoveEchoCount_.fetch_add(1U, std::memory_order_acq_rel);
    }
}

bool RemapEngine::ConsumeVirtualMouseMoveEcho(uint64_t nowTsc) noexcept {
    const uint64_t winTsc = echoWindowTsc_.load(std::memory_order_relaxed);
    constexpr uint64_t kMaxCrossCoreSkewTsc = 100'000ULL;
    uint32_t cnt = virtualMoveEchoCount_.load(std::memory_order_acquire);
    while (cnt > 0U) {
        const uint64_t stampTsc = virtualMoveEchoTsc_.load(std::memory_order_acquire);
        const bool fresh = (nowTsc >= stampTsc)
            ? ((nowTsc - stampTsc) <= winTsc)
            : ((stampTsc - nowTsc) <= kMaxCrossCoreSkewTsc);
        if (!fresh) {
            if (virtualMoveEchoTsc_.load(std::memory_order_acquire) == stampTsc) {
                virtualMoveEchoCount_.compare_exchange_strong(cnt, 0U, std::memory_order_acq_rel, std::memory_order_acquire);
            } else {
                cnt = virtualMoveEchoCount_.load(std::memory_order_acquire);
                continue;
            }
            return false;
        }
        if (virtualMoveEchoCount_.compare_exchange_weak(cnt, cnt - 1U, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}


bool RemapEngine::SaveRemaps(
    const wchar_t* path,
    const std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules>& rules
) noexcept {
    std::unique_ptr<RemapsFilePayload> payload(new (std::nothrow) RemapsFilePayload{});
    if (!payload) {
        return false;
    }
    payload->magic    = kRemapRulesMagic;
    payload->version  = kRemapRulesVersion;
    payload->count    = static_cast<uint32_t>(mask::core::kMaxRemapRules);
    payload->reserved = 0U;
    for (size_t i = 0; i < mask::core::kMaxRemapRules; ++i) {
        payload->rules[i] = rules[i];
        SanitizeRemapRule(payload->rules[i], i);
    }
    return WriteFileAtomic(path, payload.get(), sizeof(RemapsFilePayload));
}

bool RemapEngine::LoadRemaps(
    const wchar_t* path,
    std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules>& outRules
) noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return false;
    }
    std::unique_ptr<RemapsFilePayload> payload(new (std::nothrow) RemapsFilePayload{});
    if (!payload) {
        return false;
    }

    bool ok = ReadRemapsFileRaw(path, *payload);
    if (!ok) {
        wchar_t bak[1040]{};
        if (std::swprintf(bak, std::size(bak), L"%ls.bak", path) >= 0) {
            ok = ReadRemapsFileRaw(bak, *payload);
        }
    }
    if (!ok) {
        return false;
    }

    for (size_t i = 0; i < mask::core::kMaxRemapRules; ++i) {
        SanitizeRemapRule(payload->rules[i], i);
        outRules[i] = payload->rules[i];
    }
    return true;
}


} // namespace mask::remap
