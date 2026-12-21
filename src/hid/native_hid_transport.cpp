#include "hid/native_hid_transport.hpp"

#include <intrin.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <limits>
#include <thread>

namespace mask::hid {

namespace {

struct SrwExclusiveLock {
    SRWLOCK& lock;
    explicit SrwExclusiveLock(SRWLOCK& l) noexcept : lock(l) { AcquireSRWLockExclusive(&lock); }
    ~SrwExclusiveLock() noexcept { ReleaseSRWLockExclusive(&lock); }
    SrwExclusiveLock(const SrwExclusiveLock&) = delete;
    SrwExclusiveLock& operator=(const SrwExclusiveLock&) = delete;
};

struct SrwSharedLock {
    SRWLOCK& lock;
    explicit SrwSharedLock(SRWLOCK& l) noexcept : lock(l) { AcquireSRWLockShared(&lock); }
    ~SrwSharedLock() noexcept { ReleaseSRWLockShared(&lock); }
    SrwSharedLock(const SrwSharedLock&) = delete;
    SrwSharedLock& operator=(const SrwSharedLock&) = delete;
};

constexpr uint32_t NextTagEpoch(uint32_t epoch, size_t lane) noexcept {
    return (static_cast<uint32_t>(lane + 1U) << 30U) | ((epoch + 1U) & 0x3fffffffU);
}

// Zero is reserved for "no delivery", including just before wrap.
constexpr bool HasDelivered(uint32_t delivered, uint32_t target) noexcept {
    return delivered != 0U && static_cast<int32_t>(delivered - target) >= 0;
}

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

[[nodiscard]] inline uint16_t ClampSigned16Delta(int32_t v) noexcept {
    const int32_t c = (std::clamp)(v, -32767, 32767);
    return static_cast<uint16_t>(static_cast<int16_t>(c));
}

[[nodiscard]] inline int16_t ConsumeStep16(int32_t& rem) noexcept {
    if (rem == 0) {
        return 0;
    }
    const int32_t clamped = (std::clamp)(rem, -32767, 32767);
    rem -= clamped;
    return static_cast<int16_t>(clamped);
}

[[nodiscard]] inline int8_t ConsumeStep8(int32_t& rem) noexcept {
    if (rem == 0) {
        return 0;
    }
    const int32_t clamped = (std::clamp)(rem, -127, 127);
    rem -= clamped;
    return static_cast<int8_t>(clamped);
}

[[nodiscard]] constexpr uint8_t XInputDpadToHat(uint16_t xButtons) noexcept {
    const bool up    = (xButtons & 0x0001U) != 0U;
    const bool down  = (xButtons & 0x0002U) != 0U;
    const bool left  = (xButtons & 0x0004U) != 0U;
    const bool right = (xButtons & 0x0008U) != 0U;
    if (up && !down) {
        if (right && !left) return 2U; // NorthEast
        if (left && !right) return 8U; // NorthWest
        return 1U;                     // North
    }
    if (down && !up) {
        if (right && !left) return 4U; // SouthEast
        if (left && !right) return 6U; // SouthWest
        return 5U;                     // South
    }
    if (right && !left) return 3U;     // East
    if (left && !right) return 7U;     // West
    return 0U;                         // Neutral
}

[[nodiscard]] constexpr uint32_t XInputButtonsToHMButtons(uint16_t xButtons) noexcept {
    uint32_t hm = 0U;
    if ((xButtons & 0x1000U) != 0U) hm |= (1U << 0);  // A / Cross
    if ((xButtons & 0x2000U) != 0U) hm |= (1U << 1);  // B / Circle
    if ((xButtons & 0x4000U) != 0U) hm |= (1U << 2);  // X / Square
    if ((xButtons & 0x8000U) != 0U) hm |= (1U << 3);  // Y / Triangle
    if ((xButtons & 0x0100U) != 0U) hm |= (1U << 4);  // LeftBumper
    if ((xButtons & 0x0200U) != 0U) hm |= (1U << 5);  // RightBumper
    if ((xButtons & 0x0020U) != 0U) hm |= (1U << 6);  // Back
    if ((xButtons & 0x0010U) != 0U) hm |= (1U << 7);  // Start
    if ((xButtons & 0x0040U) != 0U) hm |= (1U << 8);  // LeftStick
    if ((xButtons & 0x0080U) != 0U) hm |= (1U << 9);  // RightStick
    if ((xButtons & 0x0400U) != 0U) hm |= (1U << 10); // Guide
    return hm;
}

[[nodiscard]] constexpr uint16_t StickInt16ToUInt16X(int16_t v) noexcept {
    return static_cast<uint16_t>(static_cast<int32_t>(v) + 32768);
}

[[nodiscard]] constexpr uint16_t StickInt16ToUInt16YInverted(int16_t v) noexcept {
    // XInput int16_t Y: +32767 = UP, -32768 = DOWN; HID Y: 0 = UP, 65535 = DOWN.
    return static_cast<uint16_t>(32767 - static_cast<int32_t>(v));
}

[[nodiscard]] constexpr uint8_t StickInt16ToUInt8X(int16_t v) noexcept {
    const uint16_t u16 = StickInt16ToUInt16X(v);
    return static_cast<uint8_t>(u16 >> 8U);
}

[[nodiscard]] constexpr uint8_t StickInt16ToUInt8YInverted(int16_t v) noexcept {
    const uint16_t u16 = StickInt16ToUInt16YInverted(v);
    return static_cast<uint8_t>(u16 >> 8U);
}

[[nodiscard]] constexpr uint16_t TriggerUInt8To10Bit(uint8_t v) noexcept {
    return static_cast<uint16_t>((static_cast<uint32_t>(v) * 1023U + 127U) / 255U);
}

inline void WriteLe16(uint8_t* dst, uint16_t val) noexcept {
    dst[0] = static_cast<uint8_t>(val & 0xFFU);
    dst[1] = static_cast<uint8_t>((val >> 8U) & 0xFFU);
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

[[nodiscard]] uint64_t SimulateOutputItem(const mask::core::OutputBatchItem& item) noexcept {
    if (item.IsMouse()) {
        uint8_t frame[8]{};
        NativeHidTransport::EncodeMouseG502Frame8(
            item.buttonsMask,
            static_cast<int16_t>((std::clamp)(item.dx, -32767, 32767)),
            static_cast<int16_t>((std::clamp)(item.dy, -32767, 32767)),
            static_cast<int8_t>((std::clamp)(item.wheel, -127, 127)),
            static_cast<int8_t>((std::clamp)(item.pan, -127, 127)),
            frame
        );
        return static_cast<uint64_t>(frame[0]) ^ (static_cast<uint64_t>(frame[2]) << 8U) ^ item.benchToken;
    }
    if (item.IsKeyboard()) {
        uint8_t frame[8]{};
        NativeHidTransport::EncodeKeyboardBootFrame8(
            item.modifiersMask, item.hidKeyCodes, static_cast<int32_t>(item.keyCount), frame
        );
        return static_cast<uint64_t>(frame[0]) ^ (static_cast<uint64_t>(frame[2]) << 8U) ^ item.benchToken;
    }
    if (item.IsGamepad()) {
        uint8_t payload[12]{};
        item.FillGamepadXInputPayload12(payload);
        return static_cast<uint64_t>(payload[0]) ^ (static_cast<uint64_t>(payload[4]) << 16U) ^ item.benchToken;
    }
    return 0ULL;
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

    // Best-effort bounded neutral zeroing directly in shared memory before tearing down handles.
    for (size_t i = 0U; i < slots_.size(); ++i) {
        SlotChannel& slot = slots_[i];
        if (!slot.attached.load(std::memory_order_acquire)) {
            continue;
        }
        if (TryAcquireSpinBounded(slot.spinGuard, 20000U)) {
            if (slot.attached.load(std::memory_order_acquire)) {
                if (i == static_cast<size_t>(HidDeviceRole::Mouse)) {
                    (void)SubmitMouseLocked(slot, NativeMouseReport{}, false);
                } else if (i == static_cast<size_t>(HidDeviceRole::Keyboard)) {
                    (void)SubmitKeyboardLocked(slot, NativeKeyboardReport{}, false);
                } else if (i == static_cast<size_t>(HidDeviceRole::Gamepad)) {
                    (void)SubmitGamepadLocked(slot, NativeGamepadReport{}, false);
                }
            }
            ReleaseSpin(slot.spinGuard);
        }
    }

    Shutdown(sweepEverything);
}

// =====================================================================================
//  Seqlock Frame Writer & Signal Handoff
// =====================================================================================

bool NativeHidTransport::WriteSlotFrameLocked(
    SlotChannel& slot,
    const uint8_t* data,
    int32_t dataLen,
    const uint8_t* gipData,
    const uint8_t* extData,
    int32_t extLen,
    bool waitForAck
) noexcept {
    HIDMaestroSharedInput* const shm = slot.inputView;
    if (shm == nullptr) {
        return false;
    }

    const int32_t clampedData = (data != nullptr && dataLen > 0)
        ? (std::min)(dataLen, static_cast<int32_t>(kInputDataCapacity))
        : 0;
    const int32_t clampedExt = (extData != nullptr && extLen > 0)
        ? (std::min)(extLen, static_cast<int32_t>(kExtendedReportCapacity))
        : 0;

    const auto previous = slot.localSeqNo;
    if (slot.ackView && previous != 0U &&
        (waitForAck || ackWaitEnabled_.load(std::memory_order_relaxed)) &&
        (std::atomic_ref<const uint32_t>(slot.ackView->caps).load(std::memory_order_acquire) & kInputAckCapDelivered)) {
        const std::atomic_ref<const uint32_t> delivered(slot.ackView->deliveredSeq);
        auto ready = [&]() noexcept {
            return HasDelivered(delivered.load(std::memory_order_acquire), previous);
        };
        // Most late ACKs arrive during the next few cache-line probes.
        for (unsigned i = 0; i < 4 && !ready(); ++i) _mm_pause();
        if (!ready()) {
            const auto ticks = tscTicksPerUs_.load(std::memory_order_relaxed);
            const auto budget = ticks * ackTimeoutUs_.load(std::memory_order_relaxed);
            unsigned aux = 0;
            const auto start = __rdtscp(&aux);
            bool nudge = slot.signalView && slot.inputEvent;
            // Poll the ACK cache line directly. Amortize serializing clock reads
            // across several polls, and park only while a full millisecond fits.
            for (;;) {
                for (unsigned n = 0; n < 16 && !ready(); ++n) _mm_pause();
                if (ready()) break;
                const auto elapsed = __rdtscp(&aux) - start;
                if (elapsed >= budget) {
                    // Keep releases possible if the driver has stopped responding.
                    if (!ready()) {
                        ackTimeouts_.fetch_add(1ULL, std::memory_order_relaxed);
                        // A verification reader must never race a payload overwrite.
                        if (slot.isLoopback && ackWaitEnabled_.load(std::memory_order_relaxed)) return false;
                    }
                    break;
                }
                if (elapsed < 150ULL * ticks) continue;
                if (nudge) {
                    // A parked reader may have missed the fast handoff. Wake it
                    // once without reissuing the relative motion or changing seq.
                    nudge = false;
                    auto& handoff = slot.signalView->inputHandoff;
                    if (std::atomic_ref<uint32_t>(handoff).load(std::memory_order_acquire) == previous &&
                        !ready()) (void)SetEvent(slot.inputEvent);
                }
                if (slot.ackEvent && budget - elapsed >= 1000ULL * ticks) {
                    (void)WaitForSingleObject(slot.ackEvent, 1U);
                }
            }
        }
    }

    // 1. Transition SeqNo to ODD (write in progress).
    const uint32_t oddSeq = previous + 1U;
    std::atomic_ref<uint32_t>(shm->seqNo).store(oddSeq, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);

    // 2. Copy payload bytes.
    shm->dataSize = clampedData;
    if (clampedData > 0) {
        std::memcpy(shm->data, data, static_cast<size_t>(clampedData));
    }
    if (gipData != nullptr) {
        std::memcpy(shm->gipData, gipData, kGipSliceLength);
    }
    shm->extendedReportSize = clampedExt;
    if (clampedExt > 0) {
        std::memcpy(shm->extendedReportData, extData, static_cast<size_t>(clampedExt));
    }

    // 3. Release barrier before publishing EVEN SeqNo.
    std::atomic_thread_fence(std::memory_order_release);
    const uint32_t evenSeq = NextEvenSeq(oddSeq);
    // Sidecar metadata stays outside the fixed HID descriptor and ABI.
    if (evenSeq < previous) [[unlikely]] {
        slot.tagEpoch = NextTagEpoch(slot.tagEpoch, static_cast<size_t>(&slot - slots_.data()));
    }
    slot.reportTag.store((static_cast<uint64_t>(slot.tagEpoch) << 32) | evenSeq, std::memory_order_release);
    std::atomic_ref<uint32_t>(slot.localSeqNo).store(evenSeq, std::memory_order_release);
    std::atomic_ref<uint32_t>(shm->seqNo).store(evenSeq, std::memory_order_release);

    // 4. Signal consumer via zero-syscall Signal handoff when supported, else SetEvent.
    HANDLE hEv  = slot.inputEvent;
    HANDLE hCEv = (gipData != nullptr) ? slot.companionInputEvent : nullptr;
    HIDMaestroSharedSignal* sig = slot.signalView;

    if (sig != nullptr) {
        if (hEv != nullptr &&
            (std::atomic_ref<uint32_t>(sig->driverCaps).load(std::memory_order_acquire) & kSignalCapInputWaiters) != 0U) {
            std::atomic_ref<uint32_t> handoffRef(sig->inputHandoff);
            uint32_t cur = handoffRef.load(std::memory_order_acquire);
            if (cur != 0U && (cur & 1U) == 0U &&
                handoffRef.compare_exchange_strong(cur, evenSeq, std::memory_order_acq_rel, std::memory_order_acquire)) {
                hEv = nullptr;
            } else if (std::atomic_ref<int32_t>(sig->inputWaiters).load(std::memory_order_acquire) == 0) {
                uint32_t pending = evenSeq | 1U;
                (void)handoffRef.exchange(pending, std::memory_order_acq_rel);
                if ((std::atomic_ref<uint32_t>(sig->driverCaps).load(std::memory_order_acquire) & kSignalCapInputWaiters) != 0U &&
                    std::atomic_ref<int32_t>(sig->inputWaiters).load(std::memory_order_acquire) == 0) {
                    if (handoffRef.compare_exchange_strong(pending, evenSeq, std::memory_order_acq_rel, std::memory_order_acquire)) {
                        hEv = nullptr;
                    }
                } else {
                    (void)handoffRef.compare_exchange_strong(pending, 0U, std::memory_order_acq_rel, std::memory_order_acquire);
                }
            }
        } else {
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }

        if (hCEv != nullptr &&
            (std::atomic_ref<uint32_t>(sig->companionCaps).load(std::memory_order_acquire) & 1U) != 0U &&
            std::atomic_ref<int32_t>(sig->companionParked).load(std::memory_order_acquire) == 0) {
            hCEv = nullptr;
        }
    }

    if (hEv != nullptr) {
        (void)SetEvent(hEv);
    }
    if (hCEv != nullptr) {
        (void)SetEvent(hCEv);
    }

    submittedPackets_.fetch_add(1ULL, std::memory_order_release);
    return true;
}

// =====================================================================================
//  Verified Wire Encoders
// =====================================================================================

void NativeHidTransport::EncodeMouseG502Frame8(
    uint32_t buttonsMask,
    int16_t dx,
    int16_t dy,
    int8_t wheel,
    int8_t pan,
    uint8_t outFrame[8]
) noexcept {
    if (outFrame == nullptr) return;
    // Logitech G502 HERO HID layout (67-byte descriptor, no Report ID):
    //   [0..1] uint16_t buttons (16 buttons)
    //   [2..3] int16_t  X (-32767..32767)
    //   [4..5] int16_t  Y (-32767..32767)
    //   [6]    int8_t   Wheel (-127..127)
    //   [7]    int8_t   AC Pan (-127..127)
    WriteLe16(outFrame + 0, static_cast<uint16_t>(buttonsMask & 0xFFFFU));
    WriteLe16(outFrame + 2, ClampSigned16Delta(dx));
    WriteLe16(outFrame + 4, ClampSigned16Delta(dy));
    outFrame[6] = static_cast<uint8_t>(wheel);
    outFrame[7] = static_cast<uint8_t>(pan);
}

void NativeHidTransport::EncodeKeyboardBootFrame8(
    uint8_t modifiersMask,
    const uint8_t* hidKeyCodes,
    int32_t keyCount,
    uint8_t outFrame[8]
) noexcept {
    if (outFrame == nullptr) return;
    uint8_t mods = modifiersMask;
    uint8_t keys[6]{};
    int32_t outIdx = 0;

    if (hidKeyCodes != nullptr && keyCount > 0) {
        const int32_t clamped = (std::min)(keyCount, 14);
        for (int32_t i = 0; i < clamped; ++i) {
            const uint8_t k = hidKeyCodes[i];
            if (k == 0U) continue;
            if (k >= 224U && k <= 231U) {
                mods = static_cast<uint8_t>(mods | (1U << (k - 224U)));
                continue;
            }
            bool dup = false;
            for (int32_t j = 0; j < outIdx; ++j) {
                if (keys[j] == k) {
                    dup = true;
                    break;
                }
            }
            if (!dup && outIdx < 6) {
                keys[outIdx++] = k;
            }
        }
    }

    outFrame[0] = mods;
    outFrame[1] = 0U;
    std::memcpy(outFrame + 2, keys, 6U);
}

void NativeHidTransport::EncodeGamepadXbox360Data18(
    const NativeGamepadReport& report,
    uint8_t outData[18],
    uint8_t outGip14[14]
) noexcept {
    const uint16_t lx  = StickInt16ToUInt16X(report.lx);
    const uint16_t ly  = StickInt16ToUInt16YInverted(report.ly);
    const uint16_t rx  = StickInt16ToUInt16X(report.rx);
    const uint16_t ry  = StickInt16ToUInt16YInverted(report.ry);
    const uint8_t  hat = (report.hat <= 8U) ? report.hat : XInputDpadToHat(report.buttons);
    const uint32_t hm  = XInputButtonsToHMButtons(report.buttons);

    if (outData != nullptr) {
        std::memset(outData, 0, 18U);
        const uint16_t lt16 = static_cast<uint16_t>(static_cast<uint16_t>(report.lt) * 257U);
        const uint16_t rt16 = static_cast<uint16_t>(static_cast<uint16_t>(report.rt) * 257U);
        const int32_t combined = 32768 + (static_cast<int32_t>(report.lt) - static_cast<int32_t>(report.rt)) * 128;
        const uint16_t z16 = static_cast<uint16_t>((std::clamp)(combined, 0, 65535));

        WriteLe16(outData + 0, lx);
        WriteLe16(outData + 2, ly);
        WriteLe16(outData + 4, rx);
        WriteLe16(outData + 6, ry);
        WriteLe16(outData + 8, z16);
        WriteLe16(outData + 10, lt16);
        WriteLe16(outData + 12, rt16);
        outData[14] = static_cast<uint8_t>(hm & 0xFFU);
        outData[15] = static_cast<uint8_t>(((hm >> 8U) & 0x03U) | ((static_cast<uint32_t>(hat) & 0x0FU) << 2U));
    }

    if (outGip14 != nullptr) {
        // Matches HMController::PackXusbSlice (14 bytes: 0=UP, 0x7FFF=center, 0xFFFF=DOWN for Y)
        const uint16_t gipLy = static_cast<uint16_t>(32767 - static_cast<int32_t>(report.ly));
        const uint16_t gipRy = static_cast<uint16_t>(32767 - static_cast<int32_t>(report.ry));
        const uint16_t lt10  = TriggerUInt8To10Bit(report.lt);
        const uint16_t rt10  = TriggerUInt8To10Bit(report.rt);
        WriteLe16(outGip14 + 0, lx);
        WriteLe16(outGip14 + 2, gipLy);
        WriteLe16(outGip14 + 4, rx);
        WriteLe16(outGip14 + 6, gipRy);
        WriteLe16(outGip14 + 8, lt10);
        WriteLe16(outGip14 + 10, rt10);
        outGip14[12] = static_cast<uint8_t>((hm & 0x3FU) | ((hm & 0x300U) >> 2U));
        outGip14[13] = static_cast<uint8_t>(((hm & 0xC0U) >> 6U) | ((static_cast<uint32_t>(hat) & 0x0FU) << 2U) | ((hm & 0x400U) >> 4U));
    }
}

void NativeHidTransport::EncodeGamepadXboxSeriesData17(
    const NativeGamepadReport& report,
    uint8_t outData[17]
) noexcept {
    if (outData == nullptr) return;
    std::memset(outData, 0, 17U);

    const uint16_t lx   = StickInt16ToUInt16X(report.lx);
    const uint16_t ly   = StickInt16ToUInt16YInverted(report.ly);
    const uint16_t rx   = StickInt16ToUInt16X(report.rx);
    const uint16_t ry   = StickInt16ToUInt16YInverted(report.ry);
    const uint16_t lt10 = TriggerUInt8To10Bit(report.lt);
    const uint16_t rt10 = TriggerUInt8To10Bit(report.rt);
    const uint8_t  hat  = (report.hat <= 8U) ? report.hat : XInputDpadToHat(report.buttons);
    const uint32_t hm   = XInputButtonsToHMButtons(report.buttons);

    WriteLe16(outData + 0, lx);
    WriteLe16(outData + 2, ly);
    WriteLe16(outData + 4, rx);
    WriteLe16(outData + 6, ry);
    WriteLe16(outData + 8, lt10);
    WriteLe16(outData + 10, rt10);
    outData[12] = static_cast<uint8_t>(hm & 0xFFU);
    outData[13] = static_cast<uint8_t>((hm >> 8U) & 0x03U);
    outData[14] = static_cast<uint8_t>(hat & 0x0FU);
    outData[15] = ((hm & (1U << 10)) != 0U) ? 1U : 0U; // Guide
    outData[16] = 0U;                                  // Battery
}

void NativeHidTransport::EncodeGamepadDualSenseExtended64(
    const NativeGamepadReport& report,
    uint8_t rollingSeq,
    uint8_t outExt[64]
) noexcept {
    if (outExt == nullptr) return;
    std::memset(outExt, 0, 64U);

    const uint8_t hmHat = (report.hat <= 8U) ? report.hat : XInputDpadToHat(report.buttons);
    const uint8_t dsHat = (hmHat >= 1U && hmHat <= 8U) ? static_cast<uint8_t>(hmHat - 1U) : 8U;
    const uint32_t hm   = XInputButtonsToHMButtons(report.buttons);

    // DualSense USB Report 0x01 (64 bytes)
    outExt[0] = 0x01U;
    outExt[1] = StickInt16ToUInt8X(report.lx);
    outExt[2] = StickInt16ToUInt8YInverted(report.ly);
    outExt[3] = StickInt16ToUInt8X(report.rx);
    outExt[4] = StickInt16ToUInt8YInverted(report.ry);
    outExt[5] = report.lt;
    outExt[6] = report.rt;
    outExt[7] = rollingSeq;

    // Byte 8: bits 0..3 = hat (0..7, 8=neutral); bits 4..7 = Square(X=bit2), Cross(A=bit0), Circle(B=bit1), Triangle(Y=bit3)
    uint8_t faceNibble = 0U;
    if ((hm & (1U << 2)) != 0U) faceNibble |= 0x01U; // X / Square
    if ((hm & (1U << 0)) != 0U) faceNibble |= 0x02U; // A / Cross
    if ((hm & (1U << 1)) != 0U) faceNibble |= 0x04U; // B / Circle
    if ((hm & (1U << 3)) != 0U) faceNibble |= 0x08U; // Y / Triangle
    outExt[8] = static_cast<uint8_t>((dsHat & 0x0FU) | (faceNibble << 4U));

    // Byte 9: LB, RB, LT_digital, RT_digital, Back/Create, Start/Options, LS, RS
    uint8_t b9 = 0U;
    if ((hm & (1U << 4)) != 0U) b9 |= 0x01U;
    if ((hm & (1U << 5)) != 0U) b9 |= 0x02U;
    if (report.lt >= 128U)      b9 |= 0x04U;
    if (report.rt >= 128U)      b9 |= 0x08U;
    if ((hm & (1U << 6)) != 0U) b9 |= 0x10U;
    if ((hm & (1U << 7)) != 0U) b9 |= 0x20U;
    if ((hm & (1U << 8)) != 0U) b9 |= 0x40U;
    if ((hm & (1U << 9)) != 0U) b9 |= 0x80U;
    outExt[9] = b9;

    // Byte 10: Guide(PS)
    outExt[10] = ((hm & (1U << 10)) != 0U) ? 0x01U : 0x00U;
}

// =====================================================================================
//  Hot-Path Report Writers
// =====================================================================================

bool NativeHidTransport::SubmitMouseLocked(SlotChannel& slot, const NativeMouseReport& report, bool waitForAck) noexcept {
    int32_t remX = report.dx;
    int32_t remY = report.dy;
    int32_t remW = report.wheel;
    int32_t remP = report.pan;

    uint8_t frame[9]{};
    const bool hasReportId = (slot.info.reportId != 0U);
    const int32_t frameLen = hasReportId ? 9 : 8;

    do {
        const int16_t stepX = ConsumeStep16(remX);
        const int16_t stepY = ConsumeStep16(remY);
        const int8_t  stepW = ConsumeStep8(remW);
        const int8_t  stepP = ConsumeStep8(remP);

        if (hasReportId) {
            frame[0] = slot.info.reportId;
            EncodeMouseG502Frame8(report.buttonsMask, stepX, stepY, stepW, stepP, frame + 1);
        } else {
            EncodeMouseG502Frame8(report.buttonsMask, stepX, stepY, stepW, stepP, frame);
        }

        // Matches HMController::SubmitMouse -> WriteKbmFrame -> ExtendedReportData[0..7]
        if (!WriteSlotFrameLocked(slot, nullptr, 0, nullptr, frame, frameLen, waitForAck)) {
            return false;
        }
    } while (remX != 0 || remY != 0 || remW != 0 || remP != 0);

    return true;
}

bool NativeHidTransport::SubmitKeyboardLocked(SlotChannel& slot, const NativeKeyboardReport& report, bool waitForAck) noexcept {
    uint8_t frame[9]{};
    const bool hasReportId = (slot.info.reportId != 0U);
    const int32_t frameLen = hasReportId ? 9 : 8;

    if (hasReportId) {
        frame[0] = slot.info.reportId;
        EncodeKeyboardBootFrame8(report.modifiersMask, report.hidKeyCodes, static_cast<int32_t>(report.keyCount), frame + 1);
    } else {
        EncodeKeyboardBootFrame8(report.modifiersMask, report.hidKeyCodes, static_cast<int32_t>(report.keyCount), frame);
    }

    // Matches HMController::SubmitKeyboard -> WriteKbmFrame -> ExtendedReportData[0..7]
    return WriteSlotFrameLocked(slot, nullptr, 0, nullptr, frame, frameLen, waitForAck);
}

bool NativeHidTransport::SubmitGamepadLocked(SlotChannel& slot, const NativeGamepadReport& report, bool waitForAck) noexcept {
    switch (slot.info.gpWireMode) {
        case GamepadWireMode::DualSenseExtended: {
            uint8_t ext[64]{};
            EncodeGamepadDualSenseExtended64(report, slot.dualSenseSeq++, ext);
            return WriteSlotFrameLocked(slot, nullptr, 0, nullptr, ext, 64, waitForAck);
        }
        case GamepadWireMode::XboxSeriesXInputHid: {
            uint8_t data[17]{};
            EncodeGamepadXboxSeriesData17(report, data);
            return WriteSlotFrameLocked(slot, data, 17, nullptr, nullptr, 0, waitForAck);
        }
        case GamepadWireMode::XInputCanonical12: {
            const mask::core::OutputBatchItem tmp = mask::core::OutputBatchItem::MakeGamepad(
                report.buttons, report.lt, report.rt, report.lx, report.ly, report.rx, report.ry);
            uint8_t payload[12]{};
            tmp.FillGamepadXInputPayload12(payload);
            return WriteSlotFrameLocked(slot, payload, 12, nullptr, nullptr, 0, waitForAck);
        }
        case GamepadWireMode::Xbox360Companion:
        case GamepadWireMode::Auto:
        default: {
            uint8_t data[18]{};
            uint8_t gip[14]{};
            EncodeGamepadXbox360Data18(report, data, gip);
            return WriteSlotFrameLocked(slot, data, 18, gip, nullptr, 0, waitForAck);
        }
    }
}

bool NativeHidTransport::SubmitMouseAdaptive(const NativeMouseReport& report, bool waitForAck) noexcept {
    if (simulateOnly_.load(std::memory_order_acquire)) {
        uint8_t frame[8]{};
        EncodeMouseG502Frame8(report.buttonsMask,
                              static_cast<int16_t>((std::clamp)(report.dx, -32767, 32767)),
                              static_cast<int16_t>((std::clamp)(report.dy, -32767, 32767)),
                              static_cast<int8_t>((std::clamp)(report.wheel, -127, 127)),
                              static_cast<int8_t>((std::clamp)(report.pan, -127, 127)),
                              frame);
        dryRunSink_.fetch_xor(frame[0] | (static_cast<uint64_t>(frame[2]) << 8U), std::memory_order_relaxed);
        simulatedPackets_.fetch_add(1ULL, std::memory_order_relaxed);
        return true;
    }

    SlotChannel& slot = slots_[static_cast<size_t>(HidDeviceRole::Mouse)];
    if (!slot.attached.load(std::memory_order_acquire)) {
        return false;
    }

    AcquireSpin(slot.spinGuard);
    const bool ok = slot.attached.load(std::memory_order_acquire) && SubmitMouseLocked(slot, report, waitForAck);
    ReleaseSpin(slot.spinGuard);
    if (ok) {
        submittedBatches_.fetch_add(1ULL, std::memory_order_release);
    }
    return ok;
}

bool NativeHidTransport::SubmitMouse(const NativeMouseReport& report) noexcept {
    return SubmitMouseAdaptive(report, ackWaitEnabled_.load(std::memory_order_relaxed));
}

bool NativeHidTransport::SubmitMouse(
    uint32_t buttonsMask,
    int32_t dx,
    int32_t dy,
    int32_t wheel,
    int32_t pan,
    uint8_t slot
) noexcept {
    const NativeMouseReport rpt{ buttonsMask, dx, dy, wheel, pan, slot };
    return SubmitMouse(rpt);
}

bool NativeHidTransport::SubmitKeyboardAdaptive(const NativeKeyboardReport& report, bool waitForAck) noexcept {
    if (simulateOnly_.load(std::memory_order_acquire)) {
        uint8_t frame[8]{};
        EncodeKeyboardBootFrame8(report.modifiersMask, report.hidKeyCodes, static_cast<int32_t>(report.keyCount), frame);
        dryRunSink_.fetch_xor(frame[0] | (static_cast<uint64_t>(frame[2]) << 8U), std::memory_order_relaxed);
        simulatedPackets_.fetch_add(1ULL, std::memory_order_relaxed);
        return true;
    }

    SlotChannel& slot = slots_[static_cast<size_t>(HidDeviceRole::Keyboard)];
    if (!slot.attached.load(std::memory_order_acquire)) {
        return false;
    }

    AcquireSpin(slot.spinGuard);
    const bool ok = slot.attached.load(std::memory_order_acquire) && SubmitKeyboardLocked(slot, report, waitForAck);
    ReleaseSpin(slot.spinGuard);
    if (ok) {
        submittedBatches_.fetch_add(1ULL, std::memory_order_release);
    }
    return ok;
}

bool NativeHidTransport::SubmitKeyboard(const NativeKeyboardReport& report) noexcept {
    return SubmitKeyboardAdaptive(report, ackWaitEnabled_.load(std::memory_order_relaxed));
}

bool NativeHidTransport::SubmitKeyboard(
    uint8_t modifiersMask,
    const uint8_t* hidKeyCodes,
    int32_t keyCount,
    uint8_t slot
) noexcept {
    NativeKeyboardReport rpt{};
    rpt.modifiersMask = modifiersMask;
    rpt.deviceSlot    = slot;
    const int32_t clamped = (hidKeyCodes != nullptr && keyCount > 0) ? (std::min)(keyCount, 6) : 0;
    rpt.keyCount = static_cast<uint8_t>(clamped);
    for (int32_t i = 0; i < clamped; ++i) {
        rpt.hidKeyCodes[i] = hidKeyCodes[i];
    }
    return SubmitKeyboard(rpt);
}

bool NativeHidTransport::SubmitGamepadAdaptive(const NativeGamepadReport& report, bool waitForAck) noexcept {
    if (simulateOnly_.load(std::memory_order_acquire)) {
        uint8_t data[18]{};
        uint8_t gip[14]{};
        EncodeGamepadXbox360Data18(report, data, gip);
        dryRunSink_.fetch_xor(data[14] | (static_cast<uint64_t>(gip[12]) << 8U), std::memory_order_relaxed);
        simulatedPackets_.fetch_add(1ULL, std::memory_order_relaxed);
        return true;
    }

    SlotChannel& slot = slots_[static_cast<size_t>(HidDeviceRole::Gamepad)];
    if (!slot.attached.load(std::memory_order_acquire)) {
        return false;
    }

    AcquireSpin(slot.spinGuard);
    const bool ok = slot.attached.load(std::memory_order_acquire) && SubmitGamepadLocked(slot, report, waitForAck);
    ReleaseSpin(slot.spinGuard);
    if (ok) {
        submittedBatches_.fetch_add(1ULL, std::memory_order_release);
    }
    return ok;
}

bool NativeHidTransport::SubmitGamepad(const NativeGamepadReport& report) noexcept {
    return SubmitGamepadAdaptive(report, ackWaitEnabled_.load(std::memory_order_relaxed));
}

bool NativeHidTransport::SubmitSingleItem(
    const mask::core::OutputBatchItem& item,
    bool dryRun,
    bool simulateOnly,
    bool waitForAck
) noexcept {
    if (item.kind >= 3U) {
        return false;
    }
    const bool globalSim = simulateOnly || simulateOnly_.load(std::memory_order_acquire);
    const bool isLoopback = loopbackActive_.load(std::memory_order_acquire);
    const bool isLive     = controllersLive_.load(std::memory_order_acquire);
    const bool suppressAllWrites = globalSim || (dryRun && !isLoopback);

    if (suppressAllWrites || item.IsSimulated()) {
        dryRunSink_.fetch_xor(SimulateOutputItem(item), std::memory_order_relaxed);
        simulatedPackets_.fetch_add(1ULL, std::memory_order_relaxed);
        return true;
    }

    if (!isLive && !isLoopback) {
        return false;
    }

    SlotChannel& slot = slots_[item.kind];
    if (!slot.attached.load(std::memory_order_acquire)) {
        return false;
    }

    AcquireSpin(slot.spinGuard);
    bool ok = false;
    if (slot.attached.load(std::memory_order_acquire)) {
        if (item.IsMouse()) {
            const NativeMouseReport rpt{ item.buttonsMask, item.dx, item.dy, item.wheel, item.pan, item.deviceSlot };
            ok = SubmitMouseLocked(slot, rpt, waitForAck);
        } else if (item.IsKeyboard()) {
            NativeKeyboardReport rpt{};
            rpt.modifiersMask = item.modifiersMask;
            rpt.keyCount      = (item.keyCount <= 6U) ? item.keyCount : 6U;
            rpt.deviceSlot    = item.deviceSlot;
            std::memcpy(rpt.hidKeyCodes, item.hidKeyCodes, 6U);
            ok = SubmitKeyboardLocked(slot, rpt, waitForAck);
        } else if (item.IsGamepad()) {
            const NativeGamepadReport rpt{
                item.gpButtons, item.gpLt, item.gpRt, item.gpLx, item.gpLy, item.gpRx, item.gpRy, 0xFFU, item.deviceSlot
            };
            ok = SubmitGamepadLocked(slot, rpt, waitForAck);
        }
    }
    ReleaseSpin(slot.spinGuard);
    if (ok) {
        submittedBatches_.fetch_add(1ULL, std::memory_order_release);
    }
    return ok;
}

bool NativeHidTransport::SubmitRawPacket(
    HidDeviceRole role,
    const uint8_t* data,
    int32_t dataLen,
    const uint8_t* gipData,
    const uint8_t* extData,
    int32_t extLen
) noexcept {
    const size_t roleIdx = static_cast<size_t>(role);
    if (roleIdx >= slots_.size()) {
        return false;
    }
    if (simulateOnly_.load(std::memory_order_acquire)) {
        simulatedPackets_.fetch_add(1ULL, std::memory_order_relaxed);
        return true;
    }
    SlotChannel& slot = slots_[roleIdx];
    if (!slot.attached.load(std::memory_order_acquire)) {
        return false;
    }

    const bool waitAck = ackWaitEnabled_.load(std::memory_order_relaxed);
    AcquireSpin(slot.spinGuard);
    const bool ok = slot.attached.load(std::memory_order_acquire) &&
                    WriteSlotFrameLocked(slot, data, dataLen, gipData, extData, extLen, waitAck);
    ReleaseSpin(slot.spinGuard);
    if (ok) {
        submittedBatches_.fetch_add(1ULL, std::memory_order_release);
    }
    return ok;
}

int32_t NativeHidTransport::SubmitBatch(
    const mask::core::OutputBatchItem* items,
    int32_t count,
    bool dryRun,
    bool simulateOnly
) noexcept {
    if (count <= 0) {
        return (count == 0) ? 0 : 1;
    }
    if (items == nullptr) {
        return count;
    }

    const bool globalSim = simulateOnly || simulateOnly_.load(std::memory_order_acquire);
    const bool isLoopback = loopbackActive_.load(std::memory_order_acquire);
    const bool isLive     = controllersLive_.load(std::memory_order_acquire);
    const bool globalAckWait = ackWaitEnabled_.load(std::memory_order_relaxed);

    // Dry-run executes real Win32 loopback shared memory + SetEvent when LoopbackBench is active and not Simulate-Only;
    // when neither live nor loopback is attached, dryRun evaluates encoders cleanly into dryRunSink_.
    const bool suppressAllWrites = globalSim || (dryRun && !isLoopback);

    bool needRole[3]{false, false, false};
    if (!suppressAllWrites) {
        for (int32_t i = 0; i < count; ++i) {
            if (items[i].IsSimulated()) continue;
            if (items[i].kind < 3U) {
                needRole[items[i].kind] = true;
            }
        }
    }

    bool lockedRole[3]{false, false, false};
    if (!suppressAllWrites) {
        for (size_t r = 0U; r < 3U; ++r) {
            if (needRole[r]) {
                AcquireSpin(slots_[r].spinGuard);
                lockedRole[r] = true;
            }
        }
    }

    int32_t failedCount = 0;
    uint64_t sinkAcc = 0ULL;
    uint64_t simCount = 0ULL;
    uint64_t batchWritten = 0ULL;

    for (int32_t i = 0; i < count; ++i) {
        const mask::core::OutputBatchItem& item = items[i];
        const bool itemSuppressed = suppressAllWrites || item.IsSimulated();
        const bool itemWaitAck = globalAckWait || item.RequiresAck();

        if (itemSuppressed) {
            if (item.kind < 3U) {
                sinkAcc ^= SimulateOutputItem(item);
                ++simCount;
            } else {
                ++failedCount;
            }
            continue;
        }

        if (item.IsMouse()) {
            SlotChannel& mSlot = slots_[static_cast<size_t>(HidDeviceRole::Mouse)];
            if ((!isLive && !isLoopback) || !mSlot.attached.load(std::memory_order_acquire)) {
                ++failedCount;
                continue;
            }
            const NativeMouseReport rpt{ item.buttonsMask, item.dx, item.dy, item.wheel, item.pan, item.deviceSlot };
            if (!SubmitMouseLocked(mSlot, rpt, itemWaitAck)) {
                ++failedCount;
            } else {
                ++batchWritten;
            }
        } else if (item.IsKeyboard()) {
            SlotChannel& kSlot = slots_[static_cast<size_t>(HidDeviceRole::Keyboard)];
            if ((!isLive && !isLoopback) || !kSlot.attached.load(std::memory_order_acquire)) {
                ++failedCount;
                continue;
            }
            NativeKeyboardReport rpt{};
            rpt.modifiersMask = item.modifiersMask;
            rpt.keyCount      = (item.keyCount <= 6U) ? item.keyCount : 6U;
            rpt.deviceSlot    = item.deviceSlot;
            std::memcpy(rpt.hidKeyCodes, item.hidKeyCodes, 6U);
            if (!SubmitKeyboardLocked(kSlot, rpt, itemWaitAck)) {
                ++failedCount;
            } else {
                ++batchWritten;
            }
        } else if (item.IsGamepad()) {
            SlotChannel& gSlot = slots_[static_cast<size_t>(HidDeviceRole::Gamepad)];
            if ((!isLive && !isLoopback) || !gSlot.attached.load(std::memory_order_acquire)) {
                ++failedCount;
                continue;
            }
            const NativeGamepadReport rpt{
                item.gpButtons, item.gpLt, item.gpRt, item.gpLx, item.gpLy, item.gpRx, item.gpRy, 0xFFU, item.deviceSlot
            };
            if (!SubmitGamepadLocked(gSlot, rpt, itemWaitAck)) {
                ++failedCount;
            } else {
                ++batchWritten;
            }
        } else {
            ++failedCount;
        }
    }

    for (int r = 2; r >= 0; --r) {
        if (lockedRole[r]) {
            ReleaseSpin(slots_[static_cast<size_t>(r)].spinGuard);
        }
    }

    if (batchWritten > 0ULL) {
        submittedBatches_.fetch_add(1ULL, std::memory_order_release);
    }
    if (simCount > 0ULL) {
        dryRunSink_.fetch_xor(sinkAcc, std::memory_order_relaxed);
        simulatedPackets_.fetch_add(simCount, std::memory_order_relaxed);
    }

    return failedCount;
}

bool NativeHidTransport::ReleaseAllNeutral() noexcept {
    bool allOk = true;
    const bool waitAck = ackWaitEnabled_.load(std::memory_order_relaxed);
    for (size_t i = 0U; i < slots_.size(); ++i) {
        SlotChannel& slot = slots_[i];
        if (!slot.attached.load(std::memory_order_acquire)) {
            continue;
        }
        AcquireSpin(slot.spinGuard);
        if (slot.attached.load(std::memory_order_acquire)) {
            bool ok = true;
            if (i == static_cast<size_t>(HidDeviceRole::Mouse)) {
                ok = SubmitMouseLocked(slot, NativeMouseReport{}, waitAck);
            } else if (i == static_cast<size_t>(HidDeviceRole::Keyboard)) {
                ok = SubmitKeyboardLocked(slot, NativeKeyboardReport{}, waitAck);
            } else if (i == static_cast<size_t>(HidDeviceRole::Gamepad)) {
                ok = SubmitGamepadLocked(slot, NativeGamepadReport{}, waitAck);
            }
            if (!ok) allOk = false;
        }
        ReleaseSpin(slot.spinGuard);
    }
    return allOk;
}

uint8_t NativeHidTransport::RefreshKeyboardLeds(SlotChannel& kbSlot) const noexcept {
    const HIDMaestroSharedOutput* out = kbSlot.outputView;
    if (out == nullptr) {
        return kbSlot.cachedLeds;
    }
    const uint32_t head = std::atomic_ref<const uint32_t>(out->headSeq).load(std::memory_order_acquire);
    if (head == kbSlot.lastOutputSeq) {
        return kbSlot.cachedLeds;
    }
    uint32_t seq = kbSlot.lastOutputSeq + 1U;
    if (static_cast<int32_t>(head - seq) >= static_cast<int32_t>(kOutputRingSlots)) {
        seq = head - static_cast<uint32_t>(kOutputRingSlots) + 1U;
    }
    while (static_cast<int32_t>(head - seq) >= 0) {
        const HIDMaestroOutputSlot& slot = out->slots[(seq - 1U) % kOutputRingSlots];
        if (std::atomic_ref<const uint32_t>(slot.seqNo).load(std::memory_order_acquire) == seq) {
            if (slot.source == 0U && slot.size >= 1U) {
                kbSlot.cachedLeds = static_cast<uint8_t>(slot.data[0] & 0x1FU);
            }
        }
        ++seq;
    }
    kbSlot.lastOutputSeq = head;
    return kbSlot.cachedLeds;
}

void NativeHidTransport::QueryTelemetry(NativeHidTelemetry& out) const noexcept {
    static const bool s_processElevated = IsProcessElevated();

    out = {};
    out.initialized      = initialized_.load(std::memory_order_acquire);
    out.controllersLive  = controllersLive_.load(std::memory_order_acquire);
    out.loopbackActive   = loopbackActive_.load(std::memory_order_acquire);
    out.simulateOnly     = simulateOnly_.load(std::memory_order_acquire);
    out.elevated         = s_processElevated;
    bool drvInstalled    = driverInstalledCached_.load(std::memory_order_acquire);
    if (!drvInstalled) {
        drvInstalled = IsUmdf2DriverInstalled();
        if (drvInstalled) {
            driverInstalledCached_.store(true, std::memory_order_release);
        }
    }
    out.driverInstalled  = drvInstalled;
    out.ackEnabled       = ackWaitEnabled_.load(std::memory_order_acquire);
    out.profileCount     = profileCount_.load(std::memory_order_acquire);
    out.ackTimeouts = ackTimeouts_.load(std::memory_order_relaxed);
    out.submittedPackets = submittedPackets_.load(std::memory_order_acquire);
    out.submittedBatches = submittedBatches_.load(std::memory_order_acquire);
    out.simulatedPackets = simulatedPackets_.load(std::memory_order_acquire);
    out.dryRunSink       = dryRunSink_.load(std::memory_order_relaxed);

    SrwSharedLock lock(lifecycleLock_);
    wcsncpy_s(out.driverVersion, driverVersion_, _TRUNCATE);

    const SlotChannel& mSlot = slots_[static_cast<size_t>(HidDeviceRole::Mouse)];
    const SlotChannel& kSlot = slots_[static_cast<size_t>(HidDeviceRole::Keyboard)];
    const SlotChannel& gSlot = slots_[static_cast<size_t>(HidDeviceRole::Gamepad)];

    const bool mLive = mSlot.attached.load(std::memory_order_acquire);
    const bool kLive = kSlot.attached.load(std::memory_order_acquire);
    const bool gLive = gSlot.attached.load(std::memory_order_acquire);

    out.mouseTransportIdx   = mLive ? mSlot.info.transportIdx : -1;
    out.kbTransportIdx      = kLive ? kSlot.info.transportIdx : -1;
    out.gamepadTransportIdx = gLive ? gSlot.info.transportIdx : -1;

    out.mouseVid   = mLive ? mSlot.info.vid : 0U;
    out.mousePid   = mLive ? mSlot.info.pid : 0U;
    out.kbVid      = kLive ? kSlot.info.vid : 0U;
    out.kbPid      = kLive ? kSlot.info.pid : 0U;
    out.gamepadVid = gLive ? gSlot.info.vid : 0U;
    out.gamepadPid = gLive ? gSlot.info.pid : 0U;

    if (mLive && mSlot.inputView != nullptr) {
        out.mouseSeqNo = std::atomic_ref<uint32_t>(mSlot.inputView->seqNo).load(std::memory_order_acquire);
    }
    if (kLive && kSlot.inputView != nullptr) {
        out.kbSeqNo = std::atomic_ref<uint32_t>(kSlot.inputView->seqNo).load(std::memory_order_acquire);
        out.keyboardLeds = RefreshKeyboardLeds(const_cast<SlotChannel&>(kSlot));
    }
    if (gLive && gSlot.inputView != nullptr) {
        out.gamepadSeqNo = std::atomic_ref<uint32_t>(gSlot.inputView->seqNo).load(std::memory_order_acquire);
    }

    auto slotHasAck = [](const SlotChannel& s) noexcept -> bool {
        if (!s.attached.load(std::memory_order_acquire)) return false;
        if (s.ackView != nullptr) {
            return (std::atomic_ref<const uint32_t>(s.ackView->caps).load(std::memory_order_acquire) & kInputAckCapDelivered) != 0U;
        }
        return s.info.deliversEveryReport;
    };
    for (size_t i = 0; i < slots_.size(); ++i) {
        const auto& slot = slots_[i];
        out.reportTags[i] = slot.reportTag.load(std::memory_order_acquire);
        out.deliverySupported[i] = slot.ackView != nullptr && slotHasAck(slot);
        out.deliveredSeq[i] = out.deliverySupported[i]
            ? std::atomic_ref<const uint32_t>(slot.ackView->deliveredSeq).load(std::memory_order_acquire) : 0U;
    }
    auto slotHasRel = [](const SlotChannel& s) noexcept -> bool {
        if (!s.attached.load(std::memory_order_acquire)) return false;
        if (s.ackView != nullptr) {
            return (std::atomic_ref<const uint32_t>(s.ackView->caps).load(std::memory_order_acquire) & kInputAckCapReleaseExit) != 0U;
        }
        return s.info.releasesOnExit;
    };

    out.deliversEveryReport = mLive && kLive && slotHasAck(mSlot) && slotHasAck(kSlot);
    out.releasesOnExit      = mLive && kLive && slotHasRel(mSlot) && slotHasRel(kSlot);
}

void NativeHidTransport::GetActiveHardwareIds(
    uint16_t& outMouseVid,
    uint16_t& outMousePid,
    uint16_t& outKbVid,
    uint16_t& outKbPid,
    uint16_t* outGamepadVid,
    uint16_t* outGamepadPid
) const noexcept {
    SrwSharedLock lock(lifecycleLock_);
    const SlotChannel& m = slots_[static_cast<size_t>(HidDeviceRole::Mouse)];
    const SlotChannel& k = slots_[static_cast<size_t>(HidDeviceRole::Keyboard)];
    const SlotChannel& g = slots_[static_cast<size_t>(HidDeviceRole::Gamepad)];

    const bool liveOrLoop = controllersLive_.load(std::memory_order_acquire);
    outMouseVid = (liveOrLoop && m.attached.load(std::memory_order_acquire)) ? m.info.vid : 0U;
    outMousePid = (liveOrLoop && m.attached.load(std::memory_order_acquire)) ? m.info.pid : 0U;
    outKbVid    = (liveOrLoop && k.attached.load(std::memory_order_acquire)) ? k.info.vid : 0U;
    outKbPid    = (liveOrLoop && k.attached.load(std::memory_order_acquire)) ? k.info.pid : 0U;
    if (outGamepadVid != nullptr) {
        *outGamepadVid = (liveOrLoop && g.attached.load(std::memory_order_acquire)) ? g.info.vid : 0U;
    }
    if (outGamepadPid != nullptr) {
        *outGamepadPid = (liveOrLoop && g.attached.load(std::memory_order_acquire)) ? g.info.pid : 0U;
    }
}

// =====================================================================================
//  Self-Test (Seqlock Atomicity, Encoders, Win32 Loopback Signaling, Simulate-Only)
// =====================================================================================

// Separate reader, anonymous Win32 mappings only. Start near wrap and
// include repeated, byte-identical frames as well as down/up transitions.
bool NativeHidTransport::RunDeliveryProbe(uint32_t count, double& rate) noexcept {
    rate = 0;
    if (count < 8 || count % 4 != 0) return false;
    NativeHidTransport probe;
    if (!probe.InitializeLoopbackBench(true)) return false;
    auto& slot = probe.slots_[0];
    if (!slot.ackView || !slot.ackEvent) return false;
    slot.signalMapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                           0, sizeof(HIDMaestroSharedSignal), nullptr);
    if (!slot.signalMapping) return false;
    slot.signalView = static_cast<HIDMaestroSharedSignal*>(
        MapViewOfFile(slot.signalMapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(HIDMaestroSharedSignal)));
    if (!slot.signalView) return false;
    auto& signal = *slot.signalView;
    signal.layout = 1;
    signal.driverCaps = kSignalCapInputWaiters;
    auto& ack = *const_cast<HIDMaestroSharedAck*>(slot.ackView);
    auto& input = *slot.inputView;
    constexpr uint32_t seed = 0xfffffff8U;
    slot.localSeqNo = input.seqNo = ack.deliveredSeq = seed;
    const auto initialEpoch = slot.tagEpoch;
    probe.SetAckWaitEnabled(true, 50U);
    const auto deadline = GetTickCount64() + 10000ULL;
    std::atomic<bool> failed{false};
    std::atomic<bool> ready{false};
    const auto buttons = [](uint32_t i) { return (i % 4U < 2U) ? 1U : 0U; };
    uint32_t received = 0;
    std::thread reader([&] {
        uint32_t last = seed;
        uint64_t lastTag = static_cast<uint64_t>(initialEpoch) << 32 | seed;
        ready.store(true, std::memory_order_release);
        while (received < count && !failed.load(std::memory_order_acquire)) {
            const auto handoff = std::atomic_ref<uint32_t>(signal.inputHandoff).load(std::memory_order_acquire);
            if (handoff == 0 || handoff == last || (handoff & 1U)) {
                if (GetTickCount64() >= deadline) break;
                _mm_pause();
                continue;
            }
            const auto seq = std::atomic_ref<uint32_t>(input.seqNo).load(std::memory_order_acquire);
            if (handoff != seq) break;
            const auto tag = slot.reportTag.load(std::memory_order_acquire);
            const uint8_t expected[8]{static_cast<uint8_t>(buttons(received))};
            if (seq != NextEvenSeq(last + 1U) || tag <= lastTag ||
                static_cast<uint32_t>(tag) != seq || (tag >> 62) != 1U ||
                input.extendedReportSize != 8 ||
                std::memcmp(input.extendedReportData, expected, sizeof(expected)) != 0 ||
                std::atomic_ref<uint32_t>(input.seqNo).load(std::memory_order_acquire) != seq) break;
            last = seq;
            lastTag = tag;
            ++received;
            std::atomic_ref<uint32_t>(ack.deliveredSeq).store(seq, std::memory_order_release);
            // Wake parked writers periodically. The fast path must also work
            // when only the shared acknowledgment changes.
            if ((received & 63U) == 0U) (void)SetEvent(slot.ackEvent);
        }
        if (received != count) failed.store(true, std::memory_order_release);
    });
    while (!ready.load(std::memory_order_acquire)) SwitchToThread();
    LARGE_INTEGER start{}, finish{}, frequency{};
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    for (uint32_t i = 0; i < count; ++i) {
        if (failed.load(std::memory_order_acquire) || GetTickCount64() >= deadline ||
            !probe.SubmitMouse(NativeMouseReport{buttons(i)}) ||
            probe.ackTimeouts_.load(std::memory_order_relaxed) != 0) {
            failed.store(true, std::memory_order_release);
            break;
        }
    }
    reader.join();
    QueryPerformanceCounter(&finish);
    if (failed.load() || received != count || probe.SubmittedPackets() != count ||
        probe.WaitAckPending(HidDeviceRole::Mouse) || finish.QuadPart <= start.QuadPart) return false;
    rate = static_cast<double>(count) * frequency.QuadPart / (finish.QuadPart - start.QuadPart);
    return true;
}

bool NativeHidTransport::RunTransportSelfTest() noexcept {
    // 1. Verify NextEvenSeq wrap-around (skipping 0 -> 2).
    if (NextEvenSeq(1U) != 2U || NextEvenSeq(0xFFFFFFFFU) != 2U) {
        return false;
    }

    // 2. Verify Logitech G502 HERO 8-byte mouse wire layout (exact match to HIDMaestro.Core).
    {
        uint8_t frame[8]{};
        EncodeMouseG502Frame8(0x0003U, 123, -45, 1, -2, frame);
        const uint8_t expected[8]{ 0x03U, 0x00U, 0x7BU, 0x00U, 0xD3U, 0xFFU, 0x01U, 0xFEU };
        if (std::memcmp(frame, expected, 8U) != 0) {
            return false;
        }
    }

    // 3. Verify Keychron Q6 8-byte keyboard wire layout + modifier folding.
    {
        uint8_t frame[8]{};
        const uint8_t keys[3]{ 0x04U /* A */, 0xE1U /* LShift */, 0x2CU /* Space */ };
        EncodeKeyboardBootFrame8(0x01U /* LCtrl */, keys, 3, frame);
        const uint8_t expected[8]{ 0x03U, 0x00U, 0x04U, 0x2CU, 0x00U, 0x00U, 0x00U, 0x00U };
        if (std::memcmp(frame, expected, 8U) != 0) {
            return false;
        }
    }

    // 4. Verify Xbox 360 + Xbox Series + DualSense gamepad encoders.
    {
        NativeGamepadReport gp{};
        gp.buttons = 0x1011U; // A (0x1000) + Start (0x0010) + DPad Up (0x0001 -> Hat=1)
        gp.lt      = 128U;
        gp.rt      = 255U;
        gp.lx      = 32767;
        gp.ly      = 32767;   // UP
        gp.rx      = -16384;
        gp.ry      = -16384;

        uint8_t xb360[18]{};
        uint8_t gip14[14]{};
        EncodeGamepadXbox360Data18(gp, xb360, gip14);
        // Check LX=0xFFFF, LY=0x0000, A(bit0)+Start(bit7)=0x81, Hat=1 (<<2 = 0x04)
        if (xb360[0] != 0xFFU || xb360[1] != 0xFFU || xb360[2] != 0x00U || xb360[3] != 0x00U ||
            xb360[14] != 0x81U || xb360[15] != 0x04U) {
            return false;
        }
        if (gip14[2] != 0x00U || gip14[3] != 0x00U ||
            gip14[12] != 0x01U || (gip14[13] & 0x3EU) != ((1U << 2U) | 0x02U)) {
            return false;
        }

        uint8_t xbSeries[17]{};
        EncodeGamepadXboxSeriesData17(gp, xbSeries);
        if (xbSeries[0] != 0xFFU || xbSeries[1] != 0xFFU || xbSeries[12] != 0x81U || xbSeries[14] != 1U) {
            return false;
        }

        uint8_t ds[64]{};
        EncodeGamepadDualSenseExtended64(gp, 7U, ds);
        // ReportId=0x01, LX=0xFF, LY=0x00, LT=128, RT=255, seq=7, hat=0 (North) | Cross(0x20), Start(0x20)|LTdig(0x04)|RTdig(0x08)=0x2C
        if (ds[0] != 0x01U || ds[1] != 0xFFU || ds[2] != 0x00U || ds[5] != 128U || ds[6] != 255U ||
            ds[7] != 7U || ds[8] != 0x20U || ds[9] != 0x2CU) {
            return false;
        }
    }

    // 5. Verify Win32 Loopback Shared-Memory + Seqlock Even Atomicity + Event Signal + Simulate-Only Suppression.
    {
        NativeHidTransport testTransport{};
        if (!testTransport.InitializeLoopbackBench(true)) {
            return false;
        }

        SlotChannel& mSlot = testTransport.slots_[0];
        SlotChannel& kSlot = testTransport.slots_[1];
        SlotChannel& gSlot = testTransport.slots_[2];
        if (!mSlot.inputView || !mSlot.inputEvent || !kSlot.inputView || !gSlot.inputView) {
            return false;
        }

        // Batch submit 1 mouse, 1 keyboard, 1 gamepad item (dryRun=true allowed in LoopbackBench when !simulateOnly).
        const uint8_t keyA[1]{ 0x04U };
        const mask::core::OutputBatchItem items[3]{
            mask::core::OutputBatchItem::MakeMouse(1U, 10, -5, 1, 0),
            mask::core::OutputBatchItem::MakeKeyboard(0x02U, keyA, 1U),
            mask::core::OutputBatchItem::MakeGamepad(0x1000U, 200U, 0U, 1000, -1000, 0, 0)
        };
        if (testTransport.SubmitBatch(items, 3, true, false) != 0) {
            return false;
        }

        const uint32_t mSeq1 = std::atomic_ref<uint32_t>(mSlot.inputView->seqNo).load(std::memory_order_acquire);
        const uint32_t kSeq1 = std::atomic_ref<uint32_t>(kSlot.inputView->seqNo).load(std::memory_order_acquire);
        const uint32_t gSeq1 = std::atomic_ref<uint32_t>(gSlot.inputView->seqNo).load(std::memory_order_acquire);
        if (mSeq1 != 2U || kSeq1 != 2U || gSeq1 != 2U) {
            return false;
        }
        if ((mSeq1 & 1U) != 0U || (kSeq1 & 1U) != 0U || (gSeq1 & 1U) != 0U) {
            return false;
        }
        if (mSlot.inputView->extendedReportSize != 8 || mSlot.inputView->extendedReportData[0] != 1U ||
            kSlot.inputView->extendedReportSize != 8 || kSlot.inputView->extendedReportData[0] != 2U ||
            kSlot.inputView->extendedReportData[2] != 0x04U ||
            gSlot.inputView->dataSize != 18 || gSlot.inputView->data[14] != 1U) {
            return false;
        }

        // Verify Win32 auto-reset events were genuinely signaled and consume them.
        if (WaitForSingleObject(mSlot.inputEvent, 0U) != WAIT_OBJECT_0 ||
            WaitForSingleObject(kSlot.inputEvent, 0U) != WAIT_OBJECT_0 ||
            WaitForSingleObject(gSlot.inputEvent, 0U) != WAIT_OBJECT_0) {
            return false;
        }

        // Simulate-Only must suppress shared memory writes & event signaling completely.
        testTransport.SetSimulateOnly(true);
        if (testTransport.SubmitBatch(items, 3, false, true) != 0) {
            return false;
        }
        if (std::atomic_ref<uint32_t>(mSlot.inputView->seqNo).load(std::memory_order_acquire) != 2U ||
            std::atomic_ref<uint32_t>(kSlot.inputView->seqNo).load(std::memory_order_acquire) != 2U ||
            std::atomic_ref<uint32_t>(gSlot.inputView->seqNo).load(std::memory_order_acquire) != 2U) {
            return false;
        }
        if (WaitForSingleObject(mSlot.inputEvent, 0U) != WAIT_TIMEOUT ||
            WaitForSingleObject(kSlot.inputEvent, 0U) != WAIT_TIMEOUT ||
            WaitForSingleObject(gSlot.inputEvent, 0U) != WAIT_TIMEOUT) {
            return false;
        }

        // Verify per-item simulatedFlag suppression when global simulateOnly is off.
        testTransport.SetSimulateOnly(false);
        mask::core::OutputBatchItem simItem = mask::core::OutputBatchItem::MakeMouse(1U, 0, 0);
        simItem.SetSimulated(true);
        if (testTransport.SubmitBatch(&simItem, 1, false, false) != 0) {
            return false;
        }
        if (std::atomic_ref<uint32_t>(mSlot.inputView->seqNo).load(std::memory_order_acquire) != 2U ||
            WaitForSingleObject(mSlot.inputEvent, 0U) != WAIT_TIMEOUT) {
            return false;
        }

        // Verify ReleaseAllNeutral writes neutral frame & signals events.
        if (!testTransport.ReleaseAllNeutral()) {
            return false;
        }
        if (std::atomic_ref<uint32_t>(mSlot.inputView->seqNo).load(std::memory_order_acquire) != 4U ||
            mSlot.inputView->extendedReportData[0] != 0U ||
            kSlot.inputView->extendedReportData[2] != 0U) {
            return false;
        }

        NativeHidTelemetry telem{};
        testTransport.QueryTelemetry(telem);
        if (!telem.initialized || !telem.loopbackActive || telem.controllersLive ||
            telem.submittedPackets < 6ULL || telem.simulatedPackets != 4ULL) {
            return false;
        }

        if (HasDelivered(0U, 0xfffffffeU) || !HasDelivered(2U, 0xfffffffeU) ||
            telem.reportTags[0] == telem.reportTags[1] || telem.reportTags[1] == telem.reportTags[2] ||
            static_cast<uint32_t>(telem.reportTags[0]) != telem.mouseSeqNo) return false;
        // The loopback ACK mapping is writable and has no driver consumer.
        if (!mSlot.ackView) return false;
        auto& ack = *const_cast<HIDMaestroSharedAck*>(mSlot.ackView);
        const auto timeouts = telem.ackTimeouts;
        if (!testTransport.SubmitSingleItem(items[0], true, false, true)) return false;
        testTransport.QueryTelemetry(telem);
        if (telem.ackTimeouts != timeouts + 1) return false;
        std::atomic_ref<uint32_t>(ack.deliveredSeq).store(mSlot.localSeqNo, std::memory_order_release);
        if (!testTransport.SubmitSingleItem(items[0], true, false, true)) return false;
        testTransport.QueryTelemetry(telem);
        if (telem.ackTimeouts != timeouts + 1) return false;
        testTransport.Shutdown(false);
    }

    // 6. Verify native Win32 OS checks run cleanly.
    (void)IsUmdf2DriverInstalled();
    (void)IsProcessElevated();

    return true;
}

} // namespace mask::hid
