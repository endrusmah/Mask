// NativeHidTransport lifecycle: singleton, TSC calibration, spin locks, elevation/driver
// checks, shared-memory slot attach, provisioner process + JSON handshake, teardown.
// Report encoding/submission and self-tests live in native_hid_output.cpp / native_hid_selftest.cpp.

#include "native_hid_internal.hpp"

namespace mask::hid {

using namespace hid_internal;

namespace {

struct SrwExclusiveLock {
    SRWLOCK& lock;
    explicit SrwExclusiveLock(SRWLOCK& l) noexcept : lock(l) { AcquireSRWLockExclusive(&lock); }
    ~SrwExclusiveLock() noexcept { ReleaseSRWLockExclusive(&lock); }
    SrwExclusiveLock(const SrwExclusiveLock&) = delete;
    SrwExclusiveLock& operator=(const SrwExclusiveLock&) = delete;
};


[[nodiscard]] constexpr uint32_t EvenAbove(uint32_t a, uint32_t b) noexcept {
    uint32_t chosen = b;
    if (a != 0U) {
        if (b == 0U) {
            chosen = a;
        } else {
            const int32_t diff = static_cast<int32_t>(b - a);
            chosen = (diff > 0) ? b : a;
        }
    }
    if ((chosen & 1U) != 0U) {
        return NativeHidTransport::NextEvenSeq(chosen);
    }
    return chosen;
}


inline void AppendJsonEscapedWideToUtf8(const wchar_t* src, char* dst, size_t dstCap, size_t& pos) noexcept {
    if (src == nullptr || dst == nullptr || pos >= dstCap) {
        return;
    }
    char utf8[256]{};
    const int n = WideCharToMultiByte(CP_UTF8, 0, src, -1, utf8, static_cast<int>(sizeof(utf8)), nullptr, nullptr);
    if (n <= 1) {
        return;
    }
    for (int i = 0; i < n - 1 && pos + 2U < dstCap; ++i) {
        const char c = utf8[i];
        if (c == '\\' || c == '"') {
            if (pos + 3U >= dstCap) break;
            dst[pos++] = '\\';
        }
        dst[pos++] = c;
    }
    dst[pos] = '\0';
}

// Lightweight zero-dependency JSON field extractors for Provisioner stdout lines.
const char* SkipWs(const char* p, const char* end) noexcept {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
        ++p;
    }
    return p;
}

bool ExtractSubObjectRange(
    const char* json,
    const char* key,
    const char*& outBegin,
    const char*& outEnd
) noexcept {
    if (json == nullptr || key == nullptr) return false;
    char pattern[64]{};
    std::snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char* hit = std::strstr(json, pattern);
    if (hit == nullptr) return false;
    const char* p = hit + std::strlen(pattern);
    while (*p == ' ' || *p == '\t') ++p;
    if (*p != ':') return false;
    ++p;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p != '{') return false;

    int depth = 0;
    bool inStr = false;
    const char* start = p;
    for (; *p != '\0'; ++p) {
        const char ch = *p;
        if (ch == '"' && (p == start || p[-1] != '\\')) {
            inStr = !inStr;
        } else if (!inStr) {
            if (ch == '{') ++depth;
            else if (ch == '}') {
                --depth;
                if (depth == 0) {
                    outBegin = start;
                    outEnd   = p + 1;
                    return true;
                }
            }
        }
    }
    return false;
}

const char* FindKeyValueStart(const char* begin, const char* end, const char* key) noexcept {
    if (begin == nullptr || end == nullptr || key == nullptr) return nullptr;
    char pattern[64]{};
    const int patLen = std::snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    if (patLen <= 0) return nullptr;

    int depth = 0;
    bool inStr = false;
    for (const char* p = begin; p < end; ++p) {
        const char ch = *p;
        if (ch == '"' && (p == begin || p[-1] != '\\')) {
            if (!inStr && depth == 1 && (end - p) >= patLen && std::memcmp(p, pattern, static_cast<size_t>(patLen)) == 0) {
                const char* q = SkipWs(p + patLen, end);
                if (q < end && *q == ':') {
                    return SkipWs(q + 1, end);
                }
            }
            inStr = !inStr;
        } else if (!inStr) {
            if (ch == '{') ++depth;
            else if (ch == '}') --depth;
        }
    }
    return nullptr;
}

bool JsonGetBool(const char* begin, const char* end, const char* key, bool& outVal) noexcept {
    const char* v = FindKeyValueStart(begin, end, key);
    if (v == nullptr) return false;
    if ((end - v) >= 4 && std::memcmp(v, "true", 4) == 0) {
        outVal = true;
        return true;
    }
    if ((end - v) >= 5 && std::memcmp(v, "false", 5) == 0) {
        outVal = false;
        return true;
    }
    return false;
}

bool JsonGetInt64(const char* begin, const char* end, const char* key, int64_t& outVal) noexcept {
    const char* v = FindKeyValueStart(begin, end, key);
    if (v == nullptr || v >= end) return false;
    if (*v != '-' && (*v < '0' || *v > '9')) return false;
    char* parseEnd = nullptr;
    const long long parsed = std::strtoll(v, &parseEnd, 10);
    if (parseEnd == v) return false;
    outVal = static_cast<int64_t>(parsed);
    return true;
}

bool JsonGetWideString(const char* begin, const char* end, const char* key, wchar_t* outBuf, size_t maxChars) noexcept {
    if (outBuf == nullptr || maxChars == 0U) return false;
    outBuf[0] = L'\0';
    const char* v = FindKeyValueStart(begin, end, key);
    if (v == nullptr || v >= end || *v != '"') return false;
    ++v;
    char utf8[256]{};
    size_t uLen = 0U;
    while (v < end && *v != '"' && uLen + 1U < sizeof(utf8)) {
        if (*v == '\\' && (v + 1) < end) {
            ++v;
            switch (*v) {
                case 'n': utf8[uLen++] = '\n'; break;
                case 'r': utf8[uLen++] = '\r'; break;
                case 't': utf8[uLen++] = '\t'; break;
                default:  utf8[uLen++] = *v; break;
            }
        } else {
            utf8[uLen++] = *v;
        }
        ++v;
    }
    utf8[uLen] = '\0';
    const int written = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, outBuf, static_cast<int>(maxChars));
    if (written <= 0) {
        outBuf[0] = L'\0';
        return false;
    }
    return true;
}

[[nodiscard]] GamepadWireMode ParseGamepadModeString(const wchar_t* modeStr) noexcept {
    if (modeStr == nullptr) return GamepadWireMode::Xbox360Companion;
    if (_wcsicmp(modeStr, L"xinputhid") == 0) {
        return GamepadWireMode::XboxSeriesXInputHid;
    }
    if (_wcsicmp(modeStr, L"extended-64") == 0) {
        return GamepadWireMode::DualSenseExtended;
    }
    if (_wcsicmp(modeStr, L"xusb-companion") == 0) {
        return GamepadWireMode::Xbox360Companion;
    }
    return GamepadWireMode::Xbox360Companion;
}

void PopulateDeviceInfoFromSubJson(const char* begin, const char* end, ProvisionedDeviceInfo& outInfo, bool isGamepad) noexcept {
    outInfo = {};
    int64_t num = 0;
    if (JsonGetInt64(begin, end, "transportIdx", num)) outInfo.transportIdx = static_cast<int32_t>(num);
    if (JsonGetInt64(begin, end, "vid", num)) outInfo.vid = static_cast<uint16_t>(num & 0xFFFF);
    if (JsonGetInt64(begin, end, "pid", num)) outInfo.pid = static_cast<uint16_t>(num & 0xFFFF);
    if (JsonGetInt64(begin, end, "reportId", num)) outInfo.reportId = static_cast<uint8_t>(num & 0xFF);
    if (JsonGetInt64(begin, end, "reportLength", num)) outInfo.reportLength = static_cast<uint16_t>(num & 0xFFFF);
    (void)JsonGetBool(begin, end, "deliversEveryReport", outInfo.deliversEveryReport);
    (void)JsonGetBool(begin, end, "releasesOnExit", outInfo.releasesOnExit);
    (void)JsonGetWideString(begin, end, "profileId", outInfo.profileId, std::size(outInfo.profileId));
    if (isGamepad) {
        wchar_t modeBuf[32]{};
        if (JsonGetWideString(begin, end, "mode", modeBuf, std::size(modeBuf))) {
            outInfo.gpWireMode = ParseGamepadModeString(modeBuf);
        } else {
            outInfo.gpWireMode = GamepadWireMode::Xbox360Companion;
        }
    }
    outInfo.active = (outInfo.transportIdx >= 0);
}

[[nodiscard]] uint64_t MeasureTscTicksPerUsQpc() noexcept {
    LARGE_INTEGER qpcFreq{};
    QueryPerformanceFrequency(&qpcFreq);
    const uint64_t qpcHz = (qpcFreq.QuadPart > 0) ? static_cast<uint64_t>(qpcFreq.QuadPart) : 10'000'000ULL;

    LARGE_INTEGER qpcStart{};
    LARGE_INTEGER qpcNow{};
    unsigned int aux = 0;
    int cpuInfo[4]{};
    __cpuid(cpuInfo, 0);
    QueryPerformanceCounter(&qpcStart);
    const uint64_t tscStart = __rdtscp(&aux);

    const uint64_t targetQpcDelta = (std::max<uint64_t>)(qpcHz / 200ULL, 1ULL); // 5ms calibration window
    do {
        _mm_pause();
        QueryPerformanceCounter(&qpcNow);
    } while (static_cast<uint64_t>(qpcNow.QuadPart - qpcStart.QuadPart) < targetQpcDelta);

    const uint64_t tscEnd = __rdtscp(&aux);
    const uint64_t qpcDelta = static_cast<uint64_t>(qpcNow.QuadPart - qpcStart.QuadPart);
    const uint64_t tscDelta = tscEnd - tscStart;

    if (qpcDelta > 0ULL && tscDelta > 0ULL) {
        uint64_t prodHigh = 0;
        const uint64_t prodLow = _umul128(tscDelta, qpcHz, &prodHigh);
        if (prodHigh < qpcDelta) {
            uint64_t rem = 0;
            uint64_t hz = _udiv128(prodHigh, prodLow, qpcDelta, &rem);
            if (rem >= (qpcDelta >> 1) && hz < (std::numeric_limits<uint64_t>::max)()) {
                ++hz;
            }
            return (std::max<uint64_t>)((hz + 500'000ULL) / 1'000'000ULL, 1ULL);
        }
    }
    return 3000ULL;
}

} // namespace

// =====================================================================================
//  Singleton & Lifecycle
// =====================================================================================

NativeHidTransport& NativeHidTransport::Instance() noexcept {
    static NativeHidTransport instance{};
    return instance;
}

NativeHidTransport::NativeHidTransport() noexcept {
    static const uint64_t s_initialTicksPerUs = MeasureTscTicksPerUsQpc();
    tscTicksPerUs_.store(s_initialTicksPerUs, std::memory_order_relaxed);
}

NativeHidTransport::~NativeHidTransport() noexcept {
    Shutdown(false);
}

void NativeHidTransport::CalibrateTscFallback() noexcept {
    if (tscFreqExplicitlySet_.load(std::memory_order_acquire)) {
        return;
    }
    const uint64_t ticksPerUs = MeasureTscTicksPerUsQpc();
    if (!tscFreqExplicitlySet_.load(std::memory_order_acquire)) {
        tscTicksPerUs_.store(ticksPerUs, std::memory_order_relaxed);
    }
}

void NativeHidTransport::SetTscFrequencyHz(uint64_t hz) noexcept {
    if (hz == 0ULL) {
        return;
    }
    const uint64_t ticksPerUs = (std::max<uint64_t>)((hz + 500'000ULL) / 1'000'000ULL, 1ULL);
    tscTicksPerUs_.store(ticksPerUs, std::memory_order_relaxed);
    tscFreqExplicitlySet_.store(true, std::memory_order_release);
}

void NativeHidTransport::SetAckTimeoutUs(uint32_t us) noexcept {
    const uint32_t clamped = (std::clamp)(us, 100U, 50000U);
    ackTimeoutUs_.store(clamped, std::memory_order_relaxed);
}

bool NativeHidTransport::WaitAckPending(HidDeviceRole role) const noexcept {
    const size_t roleIdx = static_cast<size_t>(role);
    if (roleIdx >= slots_.size()) {
        return false;
    }
    SrwSharedLock lock(lifecycleLock_);
    const SlotChannel& slot = slots_[roleIdx];
    if (!slot.attached.load(std::memory_order_acquire) || slot.ackView == nullptr) {
        return false;
    }
    const uint32_t targetSeq = std::atomic_ref<const uint32_t>(slot.localSeqNo).load(std::memory_order_acquire);
    if (targetSeq == 0U) {
        return false;
    }
    const uint32_t caps = std::atomic_ref<const uint32_t>(slot.ackView->caps).load(std::memory_order_acquire);
    if ((caps & kInputAckCapDelivered) == 0U) {
        return false;
    }
    const uint32_t delivered = std::atomic_ref<const uint32_t>(slot.ackView->deliveredSeq).load(std::memory_order_acquire);
    return !HasDelivered(delivered, targetSeq);
}

void NativeHidTransport::AcquireSpin(std::atomic_flag& flag) noexcept {
    while (flag.test_and_set(std::memory_order_acquire)) {
        YieldProcessor();
    }
}

bool NativeHidTransport::TryAcquireSpinBounded(std::atomic_flag& flag, uint32_t maxSpins) noexcept {
    for (uint32_t i = 0U; i < maxSpins; ++i) {
        if (!flag.test_and_set(std::memory_order_acquire)) {
            return true;
        }
        YieldProcessor();
    }
    return false;
}

void NativeHidTransport::ReleaseSpin(std::atomic_flag& flag) noexcept {
    flag.clear(std::memory_order_release);
}

bool NativeHidTransport::IsProcessElevated() noexcept {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    TOKEN_ELEVATION elev{};
    DWORD retLen = 0U;
    const BOOL ok = GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &retLen);
    CloseHandle(token);
    return ok && (elev.TokenIsElevated != 0U);
}

bool NativeHidTransport::IsUmdf2DriverInstalled() noexcept {
    // 1. Verify Microsoft UMDF2 HID minidriver & reflector kernel services exist in Registry.
    auto keyExists = [](const wchar_t* subKey) noexcept -> bool {
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, subKey, 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
            RegCloseKey(hKey);
            return true;
        }
        return false;
    };

    const bool mshidOk = keyExists(L"SYSTEM\\CurrentControlSet\\Services\\mshidumdf");
    const bool wudfOk  = keyExists(L"SYSTEM\\CurrentControlSet\\Services\\WUDFRd");
    if (!mshidOk || !wudfOk) {
        return false;
    }

    // 2. Fast wildcard check: %SystemRoot%\System32\DriverStore\FileRepository\hidmaestro.inf_*
    wchar_t winDir[MAX_PATH]{};
    const UINT dirLen = GetSystemWindowsDirectoryW(winDir, MAX_PATH);
    if (dirLen > 0U && dirLen < MAX_PATH - 64U) {
        wchar_t pattern[MAX_PATH]{};
        std::swprintf(pattern, MAX_PATH, L"%ls\\System32\\DriverStore\\FileRepository\\hidmaestro.inf_*", winDir);
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW(pattern, &fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            FindClose(hFind);
            return true;
        }
    }

    // 3. Fallback: enumerate DriverDatabase\DriverPackages for hidmaestro.inf_*
    HKEY hPkgKey = nullptr;
    bool pkgFound = false;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\DriverDatabase\\DriverPackages", 0, KEY_ENUMERATE_SUB_KEYS, &hPkgKey) == ERROR_SUCCESS) {
        wchar_t name[256]{};
        for (DWORD idx = 0U; ; ++idx) {
            DWORD len = static_cast<DWORD>(std::size(name));
            const LSTATUS st = RegEnumKeyExW(hPkgKey, idx, name, &len, nullptr, nullptr, nullptr, nullptr);
            if (st == ERROR_NO_MORE_ITEMS || st != ERROR_SUCCESS) {
                break;
            }
            if (_wcsnicmp(name, L"hidmaestro.inf_", 15) == 0) {
                pkgFound = true;
                break;
            }
        }
        RegCloseKey(hPkgKey);
    }
    return pkgFound;
}

void NativeHidTransport::CloseSlotLocked(SlotChannel& slot) noexcept {
    AcquireSpin(slot.spinGuard);
    slot.attached.store(false, std::memory_order_release);

    if (slot.outputView != nullptr) { UnmapViewOfFile(slot.outputView); slot.outputView = nullptr; }
    if (slot.outputMapping != nullptr) { CloseHandle(slot.outputMapping); slot.outputMapping = nullptr; }

    if (slot.ackEvent != nullptr) { CloseHandle(slot.ackEvent); slot.ackEvent = nullptr; }
    if (slot.ackView != nullptr) { UnmapViewOfFile(slot.ackView); slot.ackView = nullptr; }
    if (slot.ackMapping != nullptr) { CloseHandle(slot.ackMapping); slot.ackMapping = nullptr; }

    if (slot.signalView != nullptr) { UnmapViewOfFile(slot.signalView); slot.signalView = nullptr; }
    if (slot.signalMapping != nullptr) { CloseHandle(slot.signalMapping); slot.signalMapping = nullptr; }

    if (slot.companionInputEvent != nullptr) { CloseHandle(slot.companionInputEvent); slot.companionInputEvent = nullptr; }
    if (slot.inputEvent != nullptr) { CloseHandle(slot.inputEvent); slot.inputEvent = nullptr; }
    if (slot.inputView != nullptr) { UnmapViewOfFile(slot.inputView); slot.inputView = nullptr; }
    if (slot.inputMapping != nullptr) { CloseHandle(slot.inputMapping); slot.inputMapping = nullptr; }

    if (slot.waitTimer != nullptr) { CloseHandle(slot.waitTimer); slot.waitTimer = nullptr; }
    slot.ring.Close();

    slot.isLoopback    = false;
    slot.localSeqNo    = 0U;
    slot.reportTag.store(0ULL, std::memory_order_relaxed);
    slot.lastOutputSeq = 0U;
    slot.cachedLeds    = 0U;
    slot.dualSenseSeq  = 0U;
    slot.info          = {};
    ReleaseSpin(slot.spinGuard);
}

bool NativeHidTransport::AttachSharedSlot(HidDeviceRole role, const ProvisionedDeviceInfo& info) noexcept {
    if (info.transportIdx < 0) {
        return false;
    }
    const size_t roleIdx = static_cast<size_t>(role);
    if (roleIdx >= slots_.size()) {
        return false;
    }

    SlotChannel& slot = slots_[roleIdx];
    CloseSlotLocked(slot);

    const int32_t idx = info.transportIdx;
    wchar_t nameBuf[96]{};

    std::swprintf(nameBuf, std::size(nameBuf), L"Global\\HIDMaestroInput%d", idx);
    HANDLE hInMap = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, nameBuf);
    if (hInMap == nullptr) {
        return false;
    }
    auto* pInView = static_cast<HIDMaestroSharedInput*>(
        MapViewOfFile(hInMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(HIDMaestroSharedInput))
    );
    if (pInView == nullptr) {
        CloseHandle(hInMap);
        return false;
    }

    std::swprintf(nameBuf, std::size(nameBuf), L"Global\\HIDMaestroInputEvent%d", idx);
    HANDLE hInEv = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, nameBuf);
    if (hInEv == nullptr) {
        UnmapViewOfFile(pInView);
        CloseHandle(hInMap);
        return false;
    }

    std::swprintf(nameBuf, std::size(nameBuf), L"Global\\HIDMaestroCompanionInputEvent%d", idx);
    HANDLE hCompEv = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, nameBuf);

    std::swprintf(nameBuf, std::size(nameBuf), L"Global\\HIDMaestroSignal%d", idx);
    HANDLE hSigMap = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, nameBuf);
    HIDMaestroSharedSignal* pSigView = nullptr;
    if (hSigMap != nullptr) {
        pSigView = static_cast<HIDMaestroSharedSignal*>(
            MapViewOfFile(hSigMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(HIDMaestroSharedSignal))
        );
        if (pSigView && pSigView->layout != 1) {
            UnmapViewOfFile(pSigView);
            pSigView = nullptr;
        }
        if (pSigView == nullptr) {
            CloseHandle(hSigMap);
            hSigMap = nullptr;
        }
    }

    std::swprintf(nameBuf, std::size(nameBuf), L"Global\\HIDMaestroInputAck%d", idx);
    HANDLE hAckMap = OpenFileMappingW(FILE_MAP_READ, FALSE, nameBuf);
    const HIDMaestroSharedAck* pAckView = nullptr;
    if (hAckMap != nullptr) {
        pAckView = static_cast<const HIDMaestroSharedAck*>(
            MapViewOfFile(hAckMap, FILE_MAP_READ, 0, 0, sizeof(HIDMaestroSharedAck))
        );
        if (pAckView == nullptr) {
            CloseHandle(hAckMap);
            hAckMap = nullptr;
        }
    }

    std::swprintf(nameBuf, std::size(nameBuf), L"Global\\HIDMaestroInputAckEvent%d", idx);
    HANDLE hAckEv = OpenEventW(SYNCHRONIZE, FALSE, nameBuf);

    std::swprintf(nameBuf, std::size(nameBuf), L"Global\\HIDMaestroOutput%d", idx);
    HANDLE hOutMap = OpenFileMappingW(FILE_MAP_READ, FALSE, nameBuf);
    const HIDMaestroSharedOutput* pOutView = nullptr;
    if (hOutMap != nullptr) {
        pOutView = static_cast<const HIDMaestroSharedOutput*>(
            MapViewOfFile(hOutMap, FILE_MAP_READ, 0, 0, sizeof(HIDMaestroSharedOutput))
        );
        if (pOutView == nullptr) {
            CloseHandle(hOutMap);
            hOutMap = nullptr;
        }
    }

    AcquireSpin(slot.spinGuard);
    slot.isLoopback          = false;
    slot.inputMapping        = hInMap;
    slot.inputView           = pInView;
    slot.inputEvent          = hInEv;
    slot.companionInputEvent = hCompEv;
    slot.signalMapping       = hSigMap;
    slot.signalView          = pSigView;
    slot.ackMapping          = hAckMap;
    slot.ackView             = pAckView;
    slot.ackEvent            = hAckEv;
    slot.outputMapping       = hOutMap;
    slot.outputView          = pOutView;
    slot.info                = info;
    slot.info.active         = true;
    slot.dualSenseSeq        = 0U;
    slot.cachedLeds          = 0U;

    const uint32_t currentSeq = std::atomic_ref<uint32_t>(pInView->seqNo).load(std::memory_order_acquire);
    slot.localSeqNo = EvenAbove(0U, currentSeq);
    slot.tagEpoch = NextTagEpoch(slot.tagEpoch, roleIdx);

    if (pOutView != nullptr) {
        slot.lastOutputSeq = std::atomic_ref<const uint32_t>(pOutView->headSeq).load(std::memory_order_acquire);
    } else {
        slot.lastOutputSeq = 0U;
    }

    OpenSlotCountersLocked(slot, roleIdx);
    OpenRingLocked(slot, roleIdx);
    slot.attached.store(true, std::memory_order_release);
    ReleaseSpin(slot.spinGuard);
    return true;
}

bool NativeHidTransport::InitializeLoopbackBench(bool enableAck) noexcept {
    SrwExclusiveLock lock(lifecycleLock_);
    StopProvisionerLocked(false);

    for (auto& s : slots_) {
        CloseSlotLocked(s);
    }

    auto initLoopbackSlot = [&](size_t idx, HidDeviceRole role, const wchar_t* profId, uint16_t vid, uint16_t pid, uint16_t repLen) -> bool {
        SlotChannel& slot = slots_[idx];
        HANDLE hMap = CreateFileMappingW(
            INVALID_HANDLE_VALUE,
            nullptr,
            PAGE_READWRITE,
            0,
            static_cast<DWORD>(sizeof(HIDMaestroSharedInput)),
            nullptr
        );
        if (hMap == nullptr) return false;

        auto* pView = static_cast<HIDMaestroSharedInput*>(
            MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(HIDMaestroSharedInput))
        );
        if (pView == nullptr) {
            CloseHandle(hMap);
            return false;
        }
        std::memset(pView, 0, sizeof(HIDMaestroSharedInput));

        HANDLE hEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (hEv == nullptr) {
            UnmapViewOfFile(pView);
            CloseHandle(hMap);
            return false;
        }

        HANDLE hAckMap = nullptr;
        const HIDMaestroSharedAck* pAckView = nullptr;
        HANDLE hAckEv = nullptr;
        if (enableAck) {
            hAckMap = CreateFileMappingW(
                INVALID_HANDLE_VALUE,
                nullptr,
                PAGE_READWRITE,
                0,
                static_cast<DWORD>(sizeof(HIDMaestroSharedAck)),
                nullptr
            );
            if (hAckMap != nullptr) {
                auto* pAckRw = static_cast<HIDMaestroSharedAck*>(
                    MapViewOfFile(hAckMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(HIDMaestroSharedAck))
                );
                if (pAckRw != nullptr) {
                    std::memset(pAckRw, 0, sizeof(HIDMaestroSharedAck));
                    pAckRw->caps = kInputAckCapDelivered;
                    pAckView = pAckRw;
                } else {
                    CloseHandle(hAckMap);
                    hAckMap = nullptr;
                }
            }
            hAckEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        }

        AcquireSpin(slot.spinGuard);
        slot.isLoopback           = true;
        slot.inputMapping         = hMap;
        slot.inputView            = pView;
        slot.inputEvent           = hEv;
        slot.ackMapping           = hAckMap;
        slot.ackView              = pAckView;
        slot.ackEvent             = hAckEv;
        slot.localSeqNo           = 0U;
        slot.tagEpoch = NextTagEpoch(slot.tagEpoch, idx);
        slot.lastOutputSeq        = 0U;
        slot.cachedLeds           = 0U;
        slot.dualSenseSeq         = 0U;
        slot.info                 = {};
        slot.info.active          = true;
        slot.info.transportIdx    = static_cast<int32_t>(idx);
        slot.info.vid             = vid;
        slot.info.pid             = pid;
        slot.info.reportLength    = repLen;
        slot.info.deliversEveryReport = enableAck;
        slot.info.gpWireMode      = (role == HidDeviceRole::Gamepad) ? GamepadWireMode::Xbox360Companion : GamepadWireMode::Auto;
        wcsncpy_s(slot.info.profileId, profId, _TRUNCATE);
        OpenSlotCountersLocked(slot, idx);
        slot.attached.store(true, std::memory_order_release);
        ReleaseSpin(slot.spinGuard);
        return true;
    };

    const bool okM = initLoopbackSlot(0U, HidDeviceRole::Mouse, L"logitech-g502-hero", 0x046DU, 0xC08BU, 8U);
    const bool okK = initLoopbackSlot(1U, HidDeviceRole::Keyboard, L"keychron-q6", 0x3434U, 0x0160U, 8U);
    const bool okG = initLoopbackSlot(2U, HidDeviceRole::Gamepad, L"xbox-360-wired", 0x045EU, 0x028EU, 18U);
    if (!okM || !okK || !okG) {
        for (auto& s : slots_) {
            CloseSlotLocked(s);
        }
        loopbackActive_.store(false, std::memory_order_release);
        controllersLive_.store(false, std::memory_order_release);
        initialized_.store(false, std::memory_order_release);
        wcscpy_s(lastStatusMessage_, L"Native Loopback Win32 shared-memory allocation failed.");
        return false;
    }

    const bool drv = IsUmdf2DriverInstalled();
    driverInstalledCached_.store(drv, std::memory_order_release);
    controllersLive_.store(false, std::memory_order_release);
    loopbackActive_.store(true, std::memory_order_release);
    initialized_.store(true, std::memory_order_release);
    std::swprintf(
        lastStatusMessage_,
        std::size(lastStatusMessage_),
        L"Native C++23 Shared-Memory Loopback Ready (UMDF2 %ls). Run as Administrator for live virtual devices.",
        drv ? L"Installed" : L"Not Deployed"
    );
    return true;
}

bool NativeHidTransport::LocateProvisionerExe(wchar_t* outPath, size_t maxChars) const noexcept {
    if (outPath == nullptr || maxChars == 0U) return false;
    wchar_t exePath[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len == 0U || len >= MAX_PATH) {
        return false;
    }
    wchar_t* lastSlash = std::wcsrchr(exePath, L'\\');
    if (lastSlash != nullptr) {
        *lastSlash = L'\0';
    }

    std::swprintf(outPath, maxChars, L"%ls\\MaskHidProvisioner.exe", exePath);
    if (GetFileAttributesW(outPath) != INVALID_FILE_ATTRIBUTES) {
        return true;
    }
    std::swprintf(outPath, maxChars, L"%ls\\provisioner\\MaskHidProvisioner.exe", exePath);
    if (GetFileAttributesW(outPath) != INVALID_FILE_ATTRIBUTES) {
        return true;
    }
    return false;
}

void NativeHidTransport::StopProvisionerLocked(bool sweepEverything) noexcept {
    provisionerRunning_.store(false, std::memory_order_release);

    if (hStdinWrite_ != nullptr) {
        const char* cmd = sweepEverything ? "teardown-all\n" : "teardown\n";
        DWORD written = 0U;
        (void)WriteFile(hStdinWrite_, cmd, static_cast<DWORD>(std::strlen(cmd)), &written, nullptr);
        FlushFileBuffers(hStdinWrite_);
        CloseHandle(hStdinWrite_);
        hStdinWrite_ = nullptr;
    }

    if (hProvisionerProcess_ != nullptr) {
        const DWORD waitRc = WaitForSingleObject(hProvisionerProcess_, 3000U);
        if (waitRc == WAIT_TIMEOUT && hJob_ != nullptr) {
            TerminateJobObject(hJob_, 1U);
        }
        CloseHandle(hProvisionerProcess_);
        hProvisionerProcess_ = nullptr;
    }

    if (hStdoutRead_ != nullptr) {
        CloseHandle(hStdoutRead_);
        hStdoutRead_ = nullptr;
    }

    if (hJob_ != nullptr) {
        CloseHandle(hJob_);
        hJob_ = nullptr;
    }
}

bool NativeHidTransport::ReadProvisionerJsonLine(
    wchar_t* outStatus,
    size_t outStatusChars,
    uint32_t timeoutMs
) noexcept {
    if (hStdoutRead_ == nullptr) {
        if (outStatus != nullptr && outStatusChars > 0U) {
            wcsncpy_s(outStatus, outStatusChars, L"Provisioner stdout pipe not open.", _TRUNCATE);
        }
        return false;
    }

    char lineBuf[4096]{};
    size_t lineLen = 0U;
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);

    for (;;) {
        DWORD avail = 0U;
        if (!PeekNamedPipe(hStdoutRead_, nullptr, 0U, nullptr, &avail, nullptr)) {
            break;
        }

        if (avail > 0U) {
            while (avail > 0U && lineLen + 1U < sizeof(lineBuf)) {
                char ch = '\0';
                DWORD bytesRead = 0U;
                if (!ReadFile(hStdoutRead_, &ch, 1U, &bytesRead, nullptr) || bytesRead == 0U) {
                    avail = 0U;
                    break;
                }
                --avail;
                if (ch == '\r') {
                    continue;
                }
                if (ch == '\n') {
                    lineBuf[lineLen] = '\0';
                    if (lineLen > 0U && lineBuf[0] == '{') {
                        return ApplyProvisionedJson(lineBuf);
                    }
                    lineLen = 0U;
                    continue;
                }
                lineBuf[lineLen++] = ch;
            }
            if (lineLen + 1U >= sizeof(lineBuf)) {
                lineBuf[lineLen] = '\0';
                return ApplyProvisionedJson(lineBuf);
            }
        }

        if (hProvisionerProcess_ != nullptr) {
            DWORD exitCode = STILL_ACTIVE;
            if (GetExitCodeProcess(hProvisionerProcess_, &exitCode) && exitCode != STILL_ACTIVE) {
                // Drain any remaining buffered bytes
                DWORD rem = 0U;
                if (PeekNamedPipe(hStdoutRead_, nullptr, 0U, nullptr, &rem, nullptr) && rem > 0U) {
                    continue;
                }
                if (lineLen > 0U) {
                    lineBuf[lineLen] = '\0';
                    return ApplyProvisionedJson(lineBuf);
                }
                break;
            }
        }

        if (GetTickCount64() >= deadline) {
            if (outStatus != nullptr && outStatusChars > 0U) {
                wcsncpy_s(outStatus, outStatusChars, L"Timed out waiting for MaskHidProvisioner.exe handshake.", _TRUNCATE);
            }
            return false;
        }
        Sleep(2U);
    }

    if (outStatus != nullptr && outStatusChars > 0U && outStatus[0] == L'\0') {
        wcsncpy_s(outStatus, outStatusChars, L"MaskHidProvisioner.exe exited before emitting hardware map.", _TRUNCATE);
    }
    return false;
}

bool NativeHidTransport::ApplyProvisionedJson(const char* jsonUtf8) noexcept {
    if (jsonUtf8 == nullptr || jsonUtf8[0] == '\0') {
        return false;
    }
    const char* rootBegin = jsonUtf8;
    const char* rootEnd   = jsonUtf8 + std::strlen(jsonUtf8);

    bool okFlag = false;
    bool drvInstalled = false;
    int64_t profCount = 0;
    (void)JsonGetBool(rootBegin, rootEnd, "ok", okFlag);
    if (JsonGetBool(rootBegin, rootEnd, "driverInstalled", drvInstalled)) {
        driverInstalledCached_.store(drvInstalled, std::memory_order_release);
    }
    if (JsonGetInt64(rootBegin, rootEnd, "profileCount", profCount)) {
        profileCount_.store(static_cast<int32_t>(profCount), std::memory_order_release);
    }
    (void)JsonGetWideString(rootBegin, rootEnd, "driverVersion", driverVersion_, std::size(driverVersion_));

    if (!okFlag) {
        wchar_t errMsg[200]{};
        if (JsonGetWideString(rootBegin, rootEnd, "error", errMsg, std::size(errMsg)) && errMsg[0] != L'\0') {
            std::swprintf(lastStatusMessage_, std::size(lastStatusMessage_), L"Provisioner Error: %ls", errMsg);
        } else {
            wcscpy_s(lastStatusMessage_, L"Provisioner failed to create virtual HID controllers.");
        }
        return false;
    }

    const char* mBeg = nullptr, *mEnd = nullptr;
    const char* kBeg = nullptr, *kEnd = nullptr;
    const char* gBeg = nullptr, *gEnd = nullptr;

    ProvisionedDeviceInfo mouseInfo{};
    ProvisionedDeviceInfo kbInfo{};
    ProvisionedDeviceInfo gpInfo{};

    if (!ExtractSubObjectRange(jsonUtf8, "mouse", mBeg, mEnd)) {
        wcscpy_s(lastStatusMessage_, L"Provisioner JSON missing mouse descriptor.");
        return false;
    }
    PopulateDeviceInfoFromSubJson(mBeg, mEnd, mouseInfo, false);

    if (!ExtractSubObjectRange(jsonUtf8, "keyboard", kBeg, kEnd)) {
        wcscpy_s(lastStatusMessage_, L"Provisioner JSON missing keyboard descriptor.");
        return false;
    }
    PopulateDeviceInfoFromSubJson(kBeg, kEnd, kbInfo, false);

    const bool hasGamepad = ExtractSubObjectRange(jsonUtf8, "gamepad", gBeg, gEnd);
    if (hasGamepad) {
        PopulateDeviceInfoFromSubJson(gBeg, gEnd, gpInfo, true);
    }

    if (!AttachSharedSlot(HidDeviceRole::Mouse, mouseInfo) ||
        !AttachSharedSlot(HidDeviceRole::Keyboard, kbInfo)) {
        wcscpy_s(lastStatusMessage_, L"Failed to open Global\\HIDMaestroInput shared memory (Admin rights required).");
        return false;
    }

    if (hasGamepad && gpInfo.active) {
        (void)AttachSharedSlot(HidDeviceRole::Gamepad, gpInfo);
    } else {
        CloseSlotLocked(slots_[static_cast<size_t>(HidDeviceRole::Gamepad)]);
    }

    wcsncpy_s(activeMouseProfileId_, mouseInfo.profileId, _TRUNCATE);
    wcsncpy_s(activeKeyboardProfileId_, kbInfo.profileId, _TRUNCATE);
    if (gpInfo.active) {
        wcsncpy_s(activeGamepadProfileId_, gpInfo.profileId, _TRUNCATE);
    } else {
        activeGamepadProfileId_[0] = L'\0';
    }

    loopbackActive_.store(false, std::memory_order_release);
    controllersLive_.store(true, std::memory_order_release);
    initialized_.store(true, std::memory_order_release);

    if (gpInfo.active) {
        std::swprintf(
            lastStatusMessage_,
            std::size(lastStatusMessage_),
            L"Native C++23 UMDF2 LIVE [Drv %ls] | Mouse #%d | KB #%d | Pad #%d",
            driverVersion_,
            mouseInfo.transportIdx,
            kbInfo.transportIdx,
            gpInfo.transportIdx
        );
    } else {
        std::swprintf(
            lastStatusMessage_,
            std::size(lastStatusMessage_),
            L"Native C++23 UMDF2 LIVE [Drv %ls] | Mouse: %ls (#%d) | KB: %ls (#%d)",
            driverVersion_,
            activeMouseProfileId_,
            mouseInfo.transportIdx,
            activeKeyboardProfileId_,
            kbInfo.transportIdx
        );
    }

    return true;
}

bool NativeHidTransport::StartProvisionerProcess(
    const wchar_t* mouseProfileId,
    const wchar_t* keyboardProfileId,
    const wchar_t* gamepadProfileId
) noexcept {
    const wchar_t* reqMouse = (mouseProfileId != nullptr && mouseProfileId[0] != L'\0')
        ? mouseProfileId : L"logitech-g502-hero";
    const wchar_t* reqKb = (keyboardProfileId != nullptr && keyboardProfileId[0] != L'\0')
        ? keyboardProfileId : L"keychron-q6";
    const wchar_t* reqGp = (gamepadProfileId != nullptr && gamepadProfileId[0] != L'\0' &&
                            _wcsicmp(gamepadProfileId, L"none") != 0)
        ? gamepadProfileId : nullptr;

    wchar_t mouseCopy[64]{};
    wchar_t kbCopy[64]{};
    wchar_t gpCopy[64]{};
    wcsncpy_s(mouseCopy, reqMouse, _TRUNCATE);
    wcsncpy_s(kbCopy, reqKb, _TRUNCATE);
    if (reqGp != nullptr) {
        wcsncpy_s(gpCopy, reqGp, _TRUNCATE);
    }

    SrwExclusiveLock lock(lifecycleLock_);

    // Fast no-op path if live provisioner already owns matching profiles.
    if (provisionerRunning_.load(std::memory_order_acquire) &&
        controllersLive_.load(std::memory_order_acquire) &&
        _wcsicmp(activeMouseProfileId_, mouseCopy) == 0 &&
        _wcsicmp(activeKeyboardProfileId_, kbCopy) == 0 &&
        _wcsicmp(activeGamepadProfileId_, gpCopy) == 0) {
        DWORD exitCode = STILL_ACTIVE;
        if (hProvisionerProcess_ != nullptr &&
            GetExitCodeProcess(hProvisionerProcess_, &exitCode) &&
            exitCode == STILL_ACTIVE) {
            return true;
        }
    }

    // Attempt live swap if provisioner is already alive.
    if (provisionerRunning_.load(std::memory_order_acquire) &&
        hProvisionerProcess_ != nullptr &&
        hStdinWrite_ != nullptr) {
        DWORD exitCode = STILL_ACTIVE;
        if (GetExitCodeProcess(hProvisionerProcess_, &exitCode) && exitCode == STILL_ACTIVE) {
            controllersLive_.store(false, std::memory_order_release);
            for (auto& s : slots_) {
                CloseSlotLocked(s);
            }
            char swapJson[384]{};
            size_t pos = 0U;
            auto appendLiteral = [&](const char* lit) noexcept {
                const size_t n = std::strlen(lit);
                if (pos + n < sizeof(swapJson)) {
                    std::memcpy(swapJson + pos, lit, n);
                    pos += n;
                    swapJson[pos] = '\0';
                }
            };
            appendLiteral("{\"mouse\":\"");
            AppendJsonEscapedWideToUtf8(mouseCopy, swapJson, sizeof(swapJson), pos);
            appendLiteral("\",\"keyboard\":\"");
            AppendJsonEscapedWideToUtf8(kbCopy, swapJson, sizeof(swapJson), pos);
            appendLiteral("\",\"gamepad\":");
            if (gpCopy[0] != L'\0') {
                appendLiteral("\"");
                AppendJsonEscapedWideToUtf8(gpCopy, swapJson, sizeof(swapJson), pos);
                appendLiteral("\"");
            } else {
                appendLiteral("null");
            }
            appendLiteral("}\n");

            DWORD written = 0U;
            if (WriteFile(hStdinWrite_, swapJson, static_cast<DWORD>(pos), &written, nullptr) &&
                written == static_cast<DWORD>(pos)) {
                wchar_t errBuf[256]{};
                if (ReadProvisionerJsonLine(errBuf, std::size(errBuf), 15000U)) {
                    return true;
                }
            }
        }
    }

    controllersLive_.store(false, std::memory_order_release);
    for (auto& s : slots_) {
        CloseSlotLocked(s);
    }
    StopProvisionerLocked(false);

    wchar_t provExe[MAX_PATH]{};
    if (!LocateProvisionerExe(provExe, std::size(provExe))) {
        wcscpy_s(lastStatusMessage_, L"Error: MaskHidProvisioner.exe not found beside executable.");
        return false;
    }

    // Create Job Object with KILL_ON_JOB_CLOSE so child cannot outlive MaskEngine crash.
    HANDLE hJob = CreateJobObjectW(nullptr, nullptr);
    if (hJob != nullptr) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli))) {
            CloseHandle(hJob);
            hJob = nullptr;
        }
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength        = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hStdinRd = nullptr, hStdinWr = nullptr;
    HANDLE hStdoutRd = nullptr, hStdoutWr = nullptr;
    if (!CreatePipe(&hStdinRd, &hStdinWr, &sa, 0U) ||
        !CreatePipe(&hStdoutRd, &hStdoutWr, &sa, 0U)) {
        if (hStdinRd) CloseHandle(hStdinRd);
        if (hStdinWr) CloseHandle(hStdinWr);
        if (hStdoutRd) CloseHandle(hStdoutRd);
        if (hStdoutWr) CloseHandle(hStdoutWr);
        if (hJob) CloseHandle(hJob);
        wcscpy_s(lastStatusMessage_, L"Error: Failed to create provisioner pipes.");
        return false;
    }

    (void)SetHandleInformation(hStdinWr, HANDLE_FLAG_INHERIT, 0U);
    (void)SetHandleInformation(hStdoutRd, HANDLE_FLAG_INHERIT, 0U);

    wchar_t cmdLine[768]{};
    if (gpCopy[0] != L'\0') {
        std::swprintf(
            cmdLine,
            std::size(cmdLine),
            L"\"%ls\" --mouse \"%ls\" --keyboard \"%ls\" --gamepad \"%ls\"",
            provExe, mouseCopy, kbCopy, gpCopy
        );
    } else {
        std::swprintf(
            cmdLine,
            std::size(cmdLine),
            L"\"%ls\" --mouse \"%ls\" --keyboard \"%ls\"",
            provExe, mouseCopy, kbCopy
        );
    }

    STARTUPINFOW si{};
    si.cb          = sizeof(si);
    si.dwFlags     = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput   = hStdinRd;
    si.hStdOutput  = hStdoutWr;
    si.hStdError   = hStdoutWr;

    PROCESS_INFORMATION pi{};
    const BOOL created = CreateProcessW(
        provExe,
        cmdLine,
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi
    );

    CloseHandle(hStdinRd);
    CloseHandle(hStdoutWr);

    if (!created) {
        CloseHandle(hStdinWr);
        CloseHandle(hStdoutRd);
        if (hJob) CloseHandle(hJob);
        std::swprintf(lastStatusMessage_, std::size(lastStatusMessage_),
                      L"Error: Failed to launch MaskHidProvisioner.exe (Win32 %lu).", GetLastError());
        return false;
    }

    CloseHandle(pi.hThread);
    if (hJob != nullptr) {
        (void)AssignProcessToJobObject(hJob, pi.hProcess);
    }

    hJob_                = hJob;
    hProvisionerProcess_ = pi.hProcess;
    hStdinWrite_         = hStdinWr;
    hStdoutRead_         = hStdoutRd;
    provisionerRunning_.store(true, std::memory_order_release);

    wchar_t readErr[256]{};
    if (!ReadProvisionerJsonLine(readErr, std::size(readErr), 20000U)) {
        if (lastStatusMessage_[0] == L'\0' || readErr[0] != L'\0') {
            if (readErr[0] != L'\0') {
                wcsncpy_s(lastStatusMessage_, readErr, _TRUNCATE);
            }
        }
        StopProvisionerLocked(false);
        return false;
    }

    return true;
}

bool NativeHidTransport::InitializeLiveHardware(
    const wchar_t* mouseProfileId,
    const wchar_t* keyboardProfileId,
    const wchar_t* gamepadProfileId
) noexcept {
    if (!tscFreqExplicitlySet_.load(std::memory_order_acquire)) {
        CalibrateTscFallback();
    }

    windowsBlocked_.store(false, std::memory_order_release);
    const bool drvInstalled = IsUmdf2DriverInstalled();
    driverInstalledCached_.store(drvInstalled, std::memory_order_release);

    if (!IsProcessElevated()) {
        // Un-elevated: configure authentic Win32 shared-memory loopback for --bench while
        // keeping AreControllersLive() == false so the UI knows Admin is needed for live hardware.
        (void)InitializeLoopbackBench(false);
        return true;
    }

    // Also protect direct, raw and batched writers that bypass the hub.
    SetAckWaitEnabled(true);

    return StartProvisionerProcess(mouseProfileId, keyboardProfileId, gamepadProfileId);
}

void NativeHidTransport::Shutdown(bool sweepEverything) noexcept {
    (void)ReleaseAllNeutral();

    SrwExclusiveLock lock(lifecycleLock_);
    controllersLive_.store(false, std::memory_order_release);
    loopbackActive_.store(false, std::memory_order_release);
    initialized_.store(false, std::memory_order_release);

    for (auto& s : slots_) {
        CloseSlotLocked(s);
    }

    StopProvisionerLocked(sweepEverything);
    wcscpy_s(lastStatusMessage_, L"Native C++23 HID Transport Safely Released & Torn Down.");
}

void NativeHidTransport::EmergencyTeardown(bool sweepEverything) noexcept {
    controllersLive_.store(false, std::memory_order_release);
    windowsInputOn_.store(false, std::memory_order_release);
    windowsBlocked_.store(true, std::memory_order_seq_cst);
    (void)windowsInput_.ReleaseAll();
    releasePending_.fetch_add(1U, std::memory_order_seq_cst);

    // Best-effort bounded neutral zeroing directly in shared memory before tearing down handles.
    for (size_t i = 0U; i < slots_.size(); ++i) {
        SlotChannel& slot = slots_[i];
        if (!slot.attached.load(std::memory_order_acquire)) {
            continue;
        }
        if (TryAcquireSpinBounded(slot.spinGuard, 200000U)) {
            if (slot.attached.load(std::memory_order_acquire)) {
                (void)SubmitNeutralLocked(slot, i);
            }
            ReleaseSpin(slot.spinGuard);
        }
    }

    releasePending_.fetch_sub(1U, std::memory_order_seq_cst);
    Shutdown(sweepEverything);
}

} // namespace mask::hid
