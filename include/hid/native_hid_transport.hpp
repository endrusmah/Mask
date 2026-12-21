#pragma once

#include "core/core_contracts.hpp"

#include <windows.h>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace mask::hid {

// =====================================================================================
//  Verified HIDMaestro v2.1.0 Binary Shared-Memory IPC Layout (#pragma pack(push, 1))
// =====================================================================================

inline constexpr size_t kInputDataCapacity         = 256U;
inline constexpr size_t kGipSliceLength            = 14U;
inline constexpr size_t kExtendedReportCapacity    = 80U;
inline constexpr size_t kSharedInputBytes          = 362U;
inline constexpr size_t kAckReleaseSlots           = 8U;
inline constexpr size_t kAckReleaseSlotBytes       = 84U;
inline constexpr size_t kSharedAckBytes            = 688U;
inline constexpr size_t kSharedSignalBytes         = 256U;
inline constexpr size_t kSharedVersionBytes        = 64U;
inline constexpr size_t kOutputRingSlots           = 64U;
inline constexpr size_t kOutputRingSlotBytes       = 264U;
inline constexpr size_t kSharedOutputBytes         = 16904U;

inline constexpr uint32_t kInputAckCapDelivered    = 1U << 0;
inline constexpr uint32_t kInputAckCapReleaseExit  = 1U << 1;
inline constexpr uint32_t kSignalCapInputWaiters   = 1U << 0;

#pragma pack(push, 1)

struct HIDMaestroSharedInput {
    uint32_t seqNo;                                        // 0x000: Odd = writer busy, even = stable (0 skipped -> 2)
    int32_t  dataSize;                                     // 0x004: Payload length in data[] (0..256)
    uint8_t  data[kInputDataCapacity];                     // 0x008: Standard HID report buffer
    uint8_t  gipData[kGipSliceLength];                     // 0x108: Xbox 360 companion 14-byte XUSB/GIP slice
    int32_t  extendedReportSize;                           // 0x116: Extended/raw payload length (0..80)
    uint8_t  extendedReportData[kExtendedReportCapacity];  // 0x11A: Raw/extended HID report bytes
};

struct HIDMaestroAckReleaseSlot {
    int32_t size;
    uint8_t frame[kExtendedReportCapacity];
};

struct HIDMaestroSharedAck {
    uint32_t                 deliveredSeq;                 // 0x000: Last frame SeqNo delivered by UMDF2 driver
    uint32_t                 caps;                         // 0x004: Bit 0 = Delivered ack, Bit 1 = Release-on-exit
    uint32_t                 releaseSeq;                   // 0x008: Seqlock for release-on-exit frames
    int32_t                  releaseCount;                 // 0x00C: Count of valid releaseSlots (0..8)
    HIDMaestroAckReleaseSlot releaseSlots[kAckReleaseSlots]; // 0x010: Fail-safe release frames
};

struct HIDMaestroSharedSignal {
    int32_t  layout;                                       // 0x000: Must be 1
    uint32_t driverCaps;                                   // 0x004: Bit 0 = kSignalCapInputWaiters
    uint32_t companionCaps;                                // 0x008
    uint8_t  reserved0[52];                                // 0x00C
    int32_t  inputWaiters;                                 // 0x040: Active driver reader waiter count
    uint32_t inputHandoff;                                 // 0x044: Zero-syscall usermode handoff SeqNo
    uint8_t  reserved1[56];                                // 0x048
    int32_t  companionParked;                              // 0x080
    uint8_t  reserved2[124];                               // 0x084
};

struct HIDMaestroOutputSlot {
    uint32_t seqNo;                                        // 0x000
    uint8_t  source;                                       // 0x004 (0 = HID Output/LED, 0xF0 = device reset)
    uint8_t  reportId;                                     // 0x005
    uint16_t size;                                         // 0x006
    uint8_t  data[kInputDataCapacity];                     // 0x008
};

struct HIDMaestroSharedOutput {
    uint32_t             headSeq;                          // 0x000
    uint32_t             reserved;                         // 0x004
    HIDMaestroOutputSlot slots[kOutputRingSlots];          // 0x008
};

struct HIDMaestroSharedVersion {
    int32_t  layout;                                       // 0x000
    int32_t  sdkProtocolMin;                               // 0x004
    int32_t  sdkProtocolMax;                               // 0x008
    uint16_t sdkMajor;                                     // 0x00C
    uint16_t sdkMinor;                                     // 0x00E
    uint16_t sdkBuild;                                     // 0x010
    uint16_t sdkReserved;                                  // 0x012
    int32_t  driverProtocol;                               // 0x014
    uint16_t driverMajor;                                  // 0x018
    uint16_t driverMinor;                                  // 0x01A
    uint16_t driverBuild;                                  // 0x01C
    uint16_t driverRevision;                               // 0x01E
    uint32_t driverCaps;                                   // 0x020
    int32_t  driverProtocolMin;                            // 0x024
    int32_t  companionProtocol;                            // 0x028
    int32_t  companionProtocolMin;                         // 0x02C
    uint64_t identityTag;                                  // 0x030
    int32_t  driverConfigError;                            // 0x038
    int32_t  companionConfigError;                         // 0x03C
};

#pragma pack(pop)

static_assert(sizeof(HIDMaestroSharedInput) == kSharedInputBytes, "HIDMaestroSharedInput must be 362 bytes.");
static_assert(offsetof(HIDMaestroSharedInput, seqNo) == 0x000, "seqNo offset mismatch.");
static_assert(offsetof(HIDMaestroSharedInput, dataSize) == 0x004, "dataSize offset mismatch.");
static_assert(offsetof(HIDMaestroSharedInput, data) == 0x008, "data offset mismatch.");
static_assert(offsetof(HIDMaestroSharedInput, gipData) == 0x108, "gipData offset mismatch.");
static_assert(offsetof(HIDMaestroSharedInput, extendedReportSize) == 0x116, "extendedReportSize offset mismatch.");
static_assert(offsetof(HIDMaestroSharedInput, extendedReportData) == 0x11A, "extendedReportData offset mismatch.");
static_assert(sizeof(HIDMaestroAckReleaseSlot) == kAckReleaseSlotBytes, "HIDMaestroAckReleaseSlot must be 84 bytes.");
static_assert(sizeof(HIDMaestroSharedAck) == kSharedAckBytes, "HIDMaestroSharedAck must be 688 bytes.");
static_assert(sizeof(HIDMaestroSharedSignal) == kSharedSignalBytes, "HIDMaestroSharedSignal must be 256 bytes.");
static_assert(offsetof(HIDMaestroSharedSignal, inputWaiters) == 0x040, "inputWaiters offset mismatch.");
static_assert(offsetof(HIDMaestroSharedSignal, inputHandoff) == 0x044, "inputHandoff offset mismatch.");
static_assert(sizeof(HIDMaestroOutputSlot) == kOutputRingSlotBytes, "HIDMaestroOutputSlot must be 264 bytes.");
static_assert(sizeof(HIDMaestroSharedOutput) == kSharedOutputBytes, "HIDMaestroSharedOutput must be 16904 bytes.");
static_assert(sizeof(HIDMaestroSharedVersion) == kSharedVersionBytes, "HIDMaestroSharedVersion must be 64 bytes.");

// =====================================================================================
//  Native C++23 POD Report Contracts & Telemetry
// =====================================================================================

enum class HidDeviceRole : uint8_t {
    Mouse    = 0,
    Keyboard = 1,
    Gamepad  = 2
};

enum class GamepadWireMode : uint8_t {
    Auto                = 0,
    Xbox360Companion    = 1,
    XboxSeriesXInputHid = 2,
    DualSenseExtended   = 3,
    XInputCanonical12   = 4
};

struct NativeMouseReport {
    uint32_t buttonsMask{0};
    int32_t  dx{0};
    int32_t  dy{0};
    int32_t  wheel{0};
    int32_t  pan{0};
    uint8_t  deviceSlot{0};
};

struct NativeKeyboardReport {
    uint8_t modifiersMask{0};
    uint8_t keyCount{0};
    uint8_t hidKeyCodes[6]{};
    uint8_t deviceSlot{0};
};

struct NativeGamepadReport {
    uint16_t buttons{0}; // Standard XInput bitmask (0x0001..0x8000)
    uint8_t  lt{0};      // 0..255
    uint8_t  rt{0};      // 0..255
    int16_t  lx{0};      // -32768..32767 (0 = center)
    int16_t  ly{0};      // -32768..32767 (0 = center)
    int16_t  rx{0};      // -32768..32767 (0 = center)
    int16_t  ry{0};      // -32768..32767 (0 = center)
    uint8_t  hat{0xFF};  // 0xFF = derive from buttons D-pad bits; 0..8 overrides HMHat directly
    uint8_t  deviceSlot{0};
};

struct ProvisionedDeviceInfo {
    bool            active{false};
    int32_t         transportIdx{-1};
    uint16_t        vid{0};
    uint16_t        pid{0};
    uint8_t         reportId{0};
    uint16_t        reportLength{8};
    bool            deliversEveryReport{false};
    bool            releasesOnExit{false};
    GamepadWireMode gpWireMode{GamepadWireMode::Xbox360Companion};
    wchar_t         profileId[64]{};
};

struct NativeHidTelemetry {
    bool     initialized{false};
    bool     controllersLive{false};
    bool     loopbackActive{false};
    bool     simulateOnly{false};
    bool     elevated{false};
    bool     driverInstalled{false};
    bool     ackEnabled{false};
    bool     deliversEveryReport{false};
    bool     releasesOnExit{false};
    int32_t  mouseTransportIdx{-1};
    int32_t  kbTransportIdx{-1};
    int32_t  gamepadTransportIdx{-1};
    uint32_t mouseSeqNo{0};
    uint32_t kbSeqNo{0};
    uint32_t gamepadSeqNo{0};
    uint16_t mouseVid{0};
    uint16_t mousePid{0};
    uint16_t kbVid{0};
    uint16_t kbPid{0};
    uint16_t gamepadVid{0};
    uint16_t gamepadPid{0};
    uint8_t  keyboardLeds{0};
    int32_t  profileCount{0};
    wchar_t  driverVersion[32]{};
    // Last published per role. Bits 63..62 identify the lane, 61..32
    // distinguish attachments/wraps, and 31..0 match the driver sequence.
    std::array<uint64_t, 3> reportTags{};
    std::array<uint32_t, 3> deliveredSeq{};
    std::array<bool, 3> deliverySupported{};
    uint64_t ackTimeouts{0};
    uint64_t submittedPackets{0};
    uint64_t submittedBatches{0};
    uint64_t simulatedPackets{0};
    uint64_t dryRunSink{0};
};

/**
 * @brief 100% Native C++23 UMDF2 HID Shared-Memory Transport (zero .NET/CoreCLR on hot path).
 * Writes lock-free seqlock frames directly to Global\HIDMaestroInput<N> and signals
 * Global\HIDMaestroInputEvent<N> (or usermode Global\HIDMaestroSignal<N> handoff).
 */
class NativeHidTransport {
public:
    static NativeHidTransport& Instance() noexcept;

    NativeHidTransport() noexcept;
    ~NativeHidTransport() noexcept;

    NativeHidTransport(const NativeHidTransport&) = delete;
    NativeHidTransport& operator=(const NativeHidTransport&) = delete;

    // ---- Native OS & Protocol Helpers -----------------------------------------------
    [[nodiscard]] static bool IsProcessElevated() noexcept;
    [[nodiscard]] static bool IsUmdf2DriverInstalled() noexcept;
    [[nodiscard]] static constexpr uint32_t NextEvenSeq(uint32_t oddSeq) noexcept {
        const uint32_t next = oddSeq + 1U;
        return (next == 0U) ? 2U : next;
    }

    // ---- Cold-Path Initialization & Provisioner Lifecycle ---------------------------
    bool InitializeLiveHardware(
        const wchar_t* mouseProfileId = L"logitech-g502-hero",
        const wchar_t* keyboardProfileId = L"keychron-q6",
        const wchar_t* gamepadProfileId = nullptr
    ) noexcept;

    bool StartProvisionerProcess(
        const wchar_t* mouseProfileId,
        const wchar_t* keyboardProfileId,
        const wchar_t* gamepadProfileId = nullptr
    ) noexcept;

    bool InitializeLoopbackBench(bool enableAck = false) noexcept;

    bool AttachSharedSlot(HidDeviceRole role, const ProvisionedDeviceInfo& info) noexcept;

    void Shutdown(bool sweepEverything = false) noexcept;

    // ---- Hot-Path Report Submission (Zero .NET, Zero Heap Allocations) --------------
    bool SubmitMouse(const NativeMouseReport& report) noexcept;
    bool SubmitMouse(
        uint32_t buttonsMask,
        int32_t dx,
        int32_t dy,
        int32_t wheel = 0,
        int32_t pan = 0,
        uint8_t slot = 0U
    ) noexcept;

    bool SubmitKeyboard(const NativeKeyboardReport& report) noexcept;
    bool SubmitKeyboard(
        uint8_t modifiersMask,
        const uint8_t* hidKeyCodes,
        int32_t keyCount,
        uint8_t slot = 0U
    ) noexcept;

    bool SubmitGamepad(const NativeGamepadReport& report) noexcept;

    bool SubmitMouseAdaptive(const NativeMouseReport& report, bool waitForAck) noexcept;
    bool SubmitKeyboardAdaptive(const NativeKeyboardReport& report, bool waitForAck) noexcept;
    bool SubmitGamepadAdaptive(const NativeGamepadReport& report, bool waitForAck) noexcept;
    bool SubmitSingleItem(
        const mask::core::OutputBatchItem& item,
        bool dryRun,
        bool simulateOnly,
        bool waitForAck
    ) noexcept;

    bool SubmitRawPacket(
        HidDeviceRole role,
        const uint8_t* data,
        int32_t dataLen,
        const uint8_t* gipData = nullptr,
        const uint8_t* extData = nullptr,
        int32_t extLen = 0
    ) noexcept;

    int32_t SubmitBatch(
        const mask::core::OutputBatchItem* items,
        int32_t count,
        bool dryRun = false,
        bool simulateOnly = false
    ) noexcept;

    [[nodiscard]] bool SubmitBatchAllOk(
        const mask::core::OutputBatchItem* items,
        int32_t count,
        bool dryRun = false,
        bool simulateOnly = false
    ) noexcept {
        return SubmitBatch(items, count, dryRun, simulateOnly) == 0;
    }

    // ---- Runtime Modes & Fail-Safe Teardown -----------------------------------------
    void SetSimulateOnly(bool simulateOnly) noexcept {
        simulateOnly_.store(simulateOnly, std::memory_order_release);
    }
    [[nodiscard]] bool IsSimulateOnly() const noexcept {
        return simulateOnly_.load(std::memory_order_acquire);
    }

    void SetAckWaitEnabled(bool enabled) noexcept {
        ackWaitEnabled_.store(enabled, std::memory_order_release);
    }
    void SetAckWaitEnabled(bool enabled, uint32_t timeoutMs) noexcept {
        SetAckTimeoutUs(timeoutMs >= 50U ? 50000U : timeoutMs * 1000U);
        SetAckWaitEnabled(enabled);
    }

    void SetTscFrequencyHz(uint64_t hz) noexcept;
    void SetAckTimeoutUs(uint32_t us) noexcept;
    [[nodiscard]] bool WaitAckPending(HidDeviceRole role) const noexcept;

    bool ReleaseAllNeutral() noexcept;
    void EmergencyTeardown(bool sweepEverything) noexcept;

    // ---- Telemetry & Inspection -----------------------------------------------------
    [[nodiscard]] uint64_t SubmittedPackets() const noexcept {
        return submittedPackets_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t SubmittedBatches() const noexcept {
        return submittedBatches_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t SimulatedPackets() const noexcept {
        return simulatedPackets_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t DryRunSink() const noexcept {
        return dryRunSink_.load(std::memory_order_relaxed);
    }

    void QueryTelemetry(NativeHidTelemetry& out) const noexcept;

    void GetActiveHardwareIds(
        uint16_t& outMouseVid,
        uint16_t& outMousePid,
        uint16_t& outKbVid,
        uint16_t& outKbPid,
        uint16_t* outGamepadVid = nullptr,
        uint16_t* outGamepadPid = nullptr
    ) const noexcept;

    [[nodiscard]] const wchar_t* GetLastStatusMessage() const noexcept { return lastStatusMessage_; }
    [[nodiscard]] const wchar_t* GetActiveMouseProfileId() const noexcept { return activeMouseProfileId_; }
    [[nodiscard]] const wchar_t* GetActiveKeyboardProfileId() const noexcept { return activeKeyboardProfileId_; }
    [[nodiscard]] const wchar_t* GetActiveGamepadProfileId() const noexcept { return activeGamepadProfileId_; }

    [[nodiscard]] bool AreControllersLive() const noexcept {
        return controllersLive_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool IsLoopbackActive() const noexcept {
        return loopbackActive_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool IsInitialized() const noexcept {
        return initialized_.load(std::memory_order_acquire);
    }

    // ---- Deterministic Wire Encoders (tested by RunTransportSelfTest) ---------------
    static void EncodeMouseG502Frame8(
        uint32_t buttonsMask,
        int16_t dx,
        int16_t dy,
        int8_t wheel,
        int8_t pan,
        uint8_t outFrame[8]
    ) noexcept;

    static void EncodeKeyboardBootFrame8(
        uint8_t modifiersMask,
        const uint8_t* hidKeyCodes,
        int32_t keyCount,
        uint8_t outFrame[8]
    ) noexcept;

    static void EncodeGamepadXbox360Data18(
        const NativeGamepadReport& report,
        uint8_t outData[18],
        uint8_t outGip14[14]
    ) noexcept;

    static void EncodeGamepadXboxSeriesData17(
        const NativeGamepadReport& report,
        uint8_t outData[17]
    ) noexcept;

    static void EncodeGamepadDualSenseExtended64(
        const NativeGamepadReport& report,
        uint8_t rollingSeq,
        uint8_t outExt[64]
    ) noexcept;

    // ---- Self-Test ------------------------------------------------------------------
    [[nodiscard]] static bool RunDeliveryProbe(uint32_t count, double& rate) noexcept;
    [[nodiscard]] static bool RunTransportSelfTest() noexcept;

private:
    struct alignas(64) SlotChannel {
        std::atomic_flag          spinGuard = ATOMIC_FLAG_INIT;
        std::atomic<bool>         attached{false};
        bool                      isLoopback{false};
        HANDLE                    inputMapping{nullptr};
        HIDMaestroSharedInput*    inputView{nullptr};
        HANDLE                    inputEvent{nullptr};
        HANDLE                    companionInputEvent{nullptr};
        HANDLE                    signalMapping{nullptr};
        HIDMaestroSharedSignal*   signalView{nullptr};
        HANDLE                    ackMapping{nullptr};
        const HIDMaestroSharedAck* ackView{nullptr};
        HANDLE                    ackEvent{nullptr};
        HANDLE                    outputMapping{nullptr};
        const HIDMaestroSharedOutput* outputView{nullptr};
        uint32_t                  localSeqNo{0};
        uint32_t                  tagEpoch{0};
        std::atomic<uint64_t>     reportTag{0};
        uint32_t                  lastOutputSeq{0};
        uint8_t                   cachedLeds{0};
        uint8_t                   dualSenseSeq{0};
        ProvisionedDeviceInfo     info{};
    };

    static void AcquireSpin(std::atomic_flag& flag) noexcept;
    static bool TryAcquireSpinBounded(std::atomic_flag& flag, uint32_t maxSpins) noexcept;
    static void ReleaseSpin(std::atomic_flag& flag) noexcept;

    void CloseSlotLocked(SlotChannel& slot) noexcept;
    void StopProvisionerLocked(bool sweepEverything) noexcept;
    bool LocateProvisionerExe(wchar_t* outPath, size_t maxChars) const noexcept;
    bool ReadProvisionerJsonLine(wchar_t* outStatus, size_t outStatusChars, uint32_t timeoutMs) noexcept;
    bool ApplyProvisionedJson(const char* jsonUtf8) noexcept;

    void CalibrateTscFallback() noexcept;

    bool WriteSlotFrameLocked(
        SlotChannel& slot,
        const uint8_t* data,
        int32_t dataLen,
        const uint8_t* gipData,
        const uint8_t* extData,
        int32_t extLen,
        bool waitForAck = false
    ) noexcept;

    bool SubmitMouseLocked(SlotChannel& slot, const NativeMouseReport& report, bool waitForAck = false) noexcept;
    bool SubmitKeyboardLocked(SlotChannel& slot, const NativeKeyboardReport& report, bool waitForAck = false) noexcept;
    bool SubmitGamepadLocked(SlotChannel& slot, const NativeGamepadReport& report, bool waitForAck = false) noexcept;

    uint8_t RefreshKeyboardLeds(SlotChannel& kbSlot) const noexcept;

    mutable SRWLOCK       lifecycleLock_ = SRWLOCK_INIT;
    std::array<SlotChannel, 3> slots_{};

    HANDLE                hJob_{nullptr};
    HANDLE                hProvisionerProcess_{nullptr};
    HANDLE                hStdinWrite_{nullptr};
    HANDLE                hStdoutRead_{nullptr};
    std::atomic<bool>     provisionerRunning_{false};

    std::atomic<bool>     initialized_{false};
    std::atomic<bool>     controllersLive_{false};
    std::atomic<bool>     loopbackActive_{false};
    std::atomic<bool>     simulateOnly_{false};
    std::atomic<bool>     ackWaitEnabled_{false};
    std::atomic<uint64_t> tscTicksPerUs_{3000ULL};
    std::atomic<uint32_t> ackTimeoutUs_{8000U};
    std::atomic<bool>     tscFreqExplicitlySet_{false};
    mutable std::atomic<bool> driverInstalledCached_{false};

    std::atomic<int32_t>  profileCount_{0};
    std::atomic<uint64_t> ackTimeouts_{0};
    std::atomic<uint64_t> submittedPackets_{0};
    std::atomic<uint64_t> submittedBatches_{0};
    std::atomic<uint64_t> simulatedPackets_{0};
    std::atomic<uint64_t> dryRunSink_{0};

    wchar_t               driverVersion_[32]{L"2.1.0"};
    wchar_t               activeMouseProfileId_[64]{L"logitech-g502-hero"};
    wchar_t               activeKeyboardProfileId_[64]{L"keychron-q6"};
    wchar_t               activeGamepadProfileId_[64]{};
    wchar_t               lastStatusMessage_[256]{L"Native C++23 HID Transport Uninitialized"};
};

} // namespace mask::hid
