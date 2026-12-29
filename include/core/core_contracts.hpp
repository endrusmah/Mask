#pragma once

#include "core/graph_telemetry.hpp"

#include <cstdint>
#include <cstddef>
#include <atomic>
#include <array>
#include <type_traits>
#include <new>
#include <string_view>

namespace mask::core {

inline constexpr size_t kCacheLineSize = 64;
inline constexpr size_t kMaxMacroSlots = 64;
inline constexpr size_t kMaxSequenceSteps = 8;
inline constexpr size_t kMaxComplexSequences = 16;
inline constexpr size_t kMaxComplexSteps = 128;
inline constexpr size_t kMaxColorTriggers = 8;
inline constexpr size_t kMaxRemapRules = 32;
inline constexpr size_t kMaxRemapLayers = 4;
inline constexpr size_t kMaxLayers = 32;
inline constexpr uint64_t kMinimumPulseFloorNs = 0ULL; // Unrestricted: no artificial minimum pulse floor
inline constexpr uint16_t kVkLeftButton   = 0x0001U;        // VK_LBUTTON (avoids <windows.h> dependency here)
inline constexpr uint16_t kVkDefaultPause = 0x0077U;        // VK_F8
inline constexpr uint16_t kVkWheelUp      = 0x00F1U;        // Output-only pseudo-VK for mouse wheel up tick
inline constexpr uint16_t kVkWheelDown    = 0x00F2U;        // Output-only pseudo-VK for mouse wheel down tick

// Timing values are passed through unmodified without any artificial CPS/ms or microsecond floor clamping.
// A release ("recovery") time of 0 is preserved cleanly for caller-defined 0 ms or full-duty behavior.
[[nodiscard]] constexpr uint64_t ClampPressNs(uint64_t ns) noexcept {
    return ns;
}
[[nodiscard]] constexpr uint64_t ClampReleaseNs(uint64_t ns) noexcept {
    return ns;
}

// Why the watchdog last forced everything to stop (shown in the UI).
enum class SafeStopReason : uint8_t {
    None        = 0,
    PanicChord  = 1, // L-Ctrl + R-Ctrl + Esc
    EngineStall = 2  // engine thread stopped making progress
};

/**
 * @brief Complete 5 Execution Modes per Macro Slot.
 */
enum class MacroMode : uint8_t {
    HoldToLoop         = 0, // Hold-to-Loop (While Held): Split-Phase Dwell -> Recovery while trigger held
    InfiniteToggleLoop = 1, // Infinite Toggle Loop (On/Off Toggle): Press once to start, press again to stop cleanly
    RepeatNTimes       = 2, // Repeat N Times (Burst Mode): Press once to execute repeatCount cycles and stop
    Sequence           = 3, // Multi-Key Sequence Mode: Executes up to 8 customizable steps (key/button + dwell/recovery)
    SocdPair           = 4  // SOCD (Snap-Tap / Last-Input Priority): Pairs triggerVk and outputVk with zero neutral dead-time
};

enum class SlotPhase : uint8_t {
    IDLE                  = 0,
    PHASE_1_DWELL_ACTIVE  = 1,
    PHASE_2_RECOVERY_WAIT = 2
};

/**
 * @brief Customizable step inside a Multi-Key Sequence (up to 8 steps per macro slot).
 */
struct SequenceStepConfig {
    uint64_t dwellDurationNs{15'000'000ULL};    // Step KeyDown hold time in ns (default 15,000 us)
    uint64_t recoveryDurationNs{20'000'000ULL}; // Step KeyUp separation delay in ns; 0 = next step starts with no gap
    uint16_t outputVk{'1'};                     // Virtual key or mouse button VK emitted at this step
    bool     isMouse{false};                    // True if outputVk is a mouse button (VK_LBUTTON..VK_XBUTTON2)
    bool     enabled{true};                     // Whether this step is active
    uint8_t  reserved[4]{0, 0, 0, 0};
};

// Data-Oriented Input Trigger Event pushed from Microsoft GameInput to Engine Thread
struct alignas(16) InputTriggerEvent {
    uint64_t timestampTsc{0};
    uint16_t vkCode{0};
    bool     isDown{false};
    uint8_t  reserved[5]{0, 0, 0, 0, 0};
};

// Data-Oriented Macro Configuration pushed from UI Thread to Engine Thread and serialized to disk
struct alignas(64) MacroConfig {
    uint64_t dwellDurationNs{5'000'000ULL};    // Phase 1 KeyDown/ButtonDown hold duration (ns) - default 5000 us
    uint64_t recoveryDurationNs{5'000'000ULL}; // Phase 2 KeyUp/ButtonUp separation duration (ns); 0 = 100% duty cycle
    int32_t  mouseDeltaX{0};                   // Optional per-cycle un-coalesced mouse X delta
    int32_t  mouseDeltaY{0};                   // Optional per-cycle un-coalesced mouse Y delta
    uint32_t repeatCount{10};                  // Burst count for RepeatNTimes mode (1..9999)
    uint16_t triggerVk{0};                     // Primary trigger Virtual Key (or Primary SOCD key)
    uint16_t outputVk{0};                      // Output Virtual Key / Mouse button VK (or Opposing SOCD key)
    uint8_t  mode{0};                          // Maps to MacroMode (0..4)
    bool     isMouse{false};                   // True if output dispatches mouse button/movement
    uint8_t  slotIndex{0};                     // 0..63 explicit slot index
    bool     enabled{false};                   // Master Enable/Disable switch for this slot
    uint8_t  stepCount{4};                     // Number of active steps in Sequence mode (1..8)
    uint8_t  reserved[3]{0, 0, 0};             // [0] = 1 once created (UI bookkeeping), [1] = humanizePct (0..50)
    wchar_t  name[24]{L"Macro Slot"};          // Human-readable slot label
    std::array<SequenceStepConfig, kMaxSequenceSteps> steps{};
};

static_assert(sizeof(MacroConfig) == 320, "MacroConfig size must remain 320 bytes for profiles.bin compatibility.");
static_assert(std::is_trivially_copyable_v<MacroConfig>, "MacroConfig must remain trivially copyable.");

[[nodiscard]] constexpr uint8_t HumanizePercent(const MacroConfig& c) noexcept {
    return c.reserved[1];
}
constexpr void SetHumanizePercent(MacroConfig& c, uint8_t pct) noexcept {
    c.reserved[1] = pct;
}

// =====================================================================================
//  Auxiliary Lock-Free Output / Workflow Command Contract
// =====================================================================================

enum class AuxActionKind : uint8_t {
    KeyDown           = 0,
    KeyUp             = 1,
    KeyClick          = 2,
    MouseMoveRel      = 3,
    MouseMoveAbs      = 4,
    MouseScroll       = 5,
    SetLayer          = 6,
    ToggleUnlock      = 7,
    TriggerMacroSlot  = 8,
    TriggerComplexSeq = 9
};

// How a key reaches apps. Chosen per key action; a key goes up the way it went down.
enum class KeySend : uint8_t {
    Settings      = 0, // whatever the "Send input through Windows" setting says
    Device        = 1, // the virtual keyboard
    Windows       = 2, // through Windows; changes that are due together share one call
    WindowsSingle = 3  // through Windows, one call per change
};

struct alignas(32) AuxOutputCommand {
    uint64_t timestampTsc{0};
    int32_t  argX{0};
    int32_t  argY{0};
    uint32_t holdMs{0};
    uint16_t vk{0};
    uint8_t  kind{0};
    uint8_t  auxIndex{0};
    KeySend  send{KeySend::Settings}; // KeyDown
    uint8_t  reserved[3]{0, 0, 0};
};

static_assert(sizeof(AuxOutputCommand) == 32, "AuxOutputCommand must remain 32 bytes.");
static_assert(std::is_trivially_copyable_v<AuxOutputCommand>, "AuxOutputCommand must be trivially copyable.");

// =====================================================================================
//  Complex Sequences (Multi-Step Workflow Automation)
// =====================================================================================

enum class ComplexStepKind : uint8_t {
    KeyClick      = 0,
    KeyDown       = 1,
    KeyUp         = 2,
    MouseMoveRel  = 3,
    MouseMoveAbs  = 4,
    MouseScroll   = 5,
    WaitMs        = 6,
    WaitForColor  = 7,
    LoopStart     = 8,
    LoopEnd       = 9,
    LaunchProgram = 10,
    RunCommand    = 11,
    SetLayer      = 12,
    ToggleMacro   = 13,
    IfCheck       = 14,
    ElseBranch    = 15,
    EndIf         = 16
};

enum class ComplexConditionKind : uint8_t {
    KeyHeld       = 0,
    ColorMatches  = 1,
    LayerIs       = 2,
    UnlockStateIs = 3,
    MacroActive   = 4,
    RandomChance  = 5
};

inline constexpr uint8_t kComplexCondMask   = 0x0FU;
inline constexpr uint8_t kComplexFlagNegate = 0x10U;

struct ComplexStep {
    uint8_t  kind{0};
    uint8_t  flags{0};
    uint16_t vk{0};
    int32_t  x{0};
    int32_t  y{0};
    uint32_t durationMs{20};
    uint32_t param{0};       // loop count / monitor index / layer / macro slot / scroll delta / timeout ms / chance%
    uint8_t  r{0};
    uint8_t  g{0};
    uint8_t  b{0};
    uint8_t  tolerance{20};
    wchar_t  text[128]{};    // program path or command string
};

static_assert(std::is_trivially_copyable_v<ComplexStep>, "ComplexStep must be trivially copyable.");

[[nodiscard]] constexpr ComplexConditionKind GetStepConditionKind(const ComplexStep& s) noexcept {
    const uint8_t raw = static_cast<uint8_t>(s.flags & kComplexCondMask);
    return (raw <= static_cast<uint8_t>(ComplexConditionKind::RandomChance))
        ? static_cast<ComplexConditionKind>(raw)
        : ComplexConditionKind::KeyHeld;
}

constexpr void SetStepConditionKind(ComplexStep& s, ComplexConditionKind cond) noexcept {
    s.flags = static_cast<uint8_t>((s.flags & ~kComplexCondMask) |
                                   (static_cast<uint8_t>(cond) & kComplexCondMask));
}

[[nodiscard]] constexpr bool IsStepConditionNegated(const ComplexStep& s) noexcept {
    return (s.flags & kComplexFlagNegate) != 0U;
}

constexpr void SetStepConditionNegated(ComplexStep& s, bool neg) noexcept {
    if (neg) {
        s.flags = static_cast<uint8_t>(s.flags | kComplexFlagNegate);
    } else {
        s.flags = static_cast<uint8_t>(s.flags & ~kComplexFlagNegate);
    }
}

struct ComplexSequenceConfig {
    uint8_t  slotIndex{0};
    bool     enabled{false};
    bool     inUse{false};
    uint8_t  triggerMode{0}; // 0=RunOnce, 1=ToggleLoop, 2=WhileHeld
    uint16_t triggerVk{0};
    uint16_t stepCount{0};
    uint8_t  humanizePct{0};
    uint8_t  reserved[3]{0, 0, 0};
    wchar_t  name[32]{L"Sequence"};
    std::array<ComplexStep, kMaxComplexSteps> steps{};
};

static_assert(std::is_trivially_copyable_v<ComplexSequenceConfig>, "ComplexSequenceConfig must be trivially copyable.");

inline constexpr uint8_t kSeqFlagUntrustedImport = 0x01U;

[[nodiscard]] constexpr bool IsSequenceUntrustedImport(const ComplexSequenceConfig& s) noexcept {
    return (s.reserved[0] & kSeqFlagUntrustedImport) != 0U;
}

constexpr void SetSequenceUntrustedImport(ComplexSequenceConfig& s, bool untrusted) noexcept {
    if (untrusted) {
        s.reserved[0] = static_cast<uint8_t>(s.reserved[0] | kSeqFlagUntrustedImport);
    } else {
        s.reserved[0] = static_cast<uint8_t>(s.reserved[0] & ~kSeqFlagUntrustedImport);
    }
}

// =====================================================================================
//  Batched Hardware Output Contract (64-byte unified Mouse / Keyboard / Gamepad item)
// =====================================================================================

enum class OutputBatchKind : uint8_t {
    Mouse    = 0,
    Keyboard = 1,
    Gamepad  = 2
};

inline constexpr uint8_t kOutputFlagSimulated  = 0x01U;
inline constexpr uint8_t kOutputFlagRequireAck = 0x02U;
inline constexpr uint8_t kOutputFlagTransition = 0x04U;

struct alignas(8) OutputBatchItem {
    uint8_t  kind{0};          // offset  0: OutputBatchKind (0=Mouse, 1=Keyboard, 2=Gamepad)
    uint8_t  modifiersMask{0}; // offset  1: Keyboard HMKeyModifiers bitmask
    uint8_t  keyCount{0};      // offset  2: Keyboard rollover count (0..6)
    uint8_t  deviceSlot{0};    // offset  3: Target virtual device slot index
    uint32_t buttonsMask{0};   // offset  4: Mouse buttons bitmask
    int32_t  dx{0};            // offset  8: Mouse relative X delta
    int32_t  dy{0};            // offset 12: Mouse relative Y delta
    int32_t  wheel{0};         // offset 16: Mouse vertical wheel delta
    int32_t  pan{0};           // offset 20: Mouse horizontal pan delta
    uint8_t  hidKeyCodes[6]{}; // offset 24: Keyboard USB HID Usage Page 0x07 keycodes
    uint8_t  simulatedFlag{0}; // offset 30: Bit-flags (kOutputFlagSimulated | kOutputFlagRequireAck | kOutputFlagTransition)
    uint8_t  keySend{0};       // offset 31: KeySend (keyboard items; 0 = as the setting says)
    uint64_t enqueueTsc{0};    // offset 32: Enqueue RDTSC timestamp (for --bench / Inspector latency)
    uint64_t benchToken{0};    // offset 40: Benchmark correlation token (non-zero in --bench)
    uint16_t gpButtons{0};     // offset 48: Gamepad digital button bitmask (Xbox / XInput layout)
    uint8_t  gpLt{0};          // offset 50: Gamepad left trigger (0..255)
    uint8_t  gpRt{0};          // offset 51: Gamepad right trigger (0..255)
    int16_t  gpLx{0};          // offset 52: Gamepad left stick X (-32768..32767)
    int16_t  gpLy{0};          // offset 54: Gamepad left stick Y (-32768..32767)
    int16_t  gpRx{0};          // offset 56: Gamepad right stick X (-32768..32767)
    int16_t  gpRy{0};          // offset 58: Gamepad right stick Y (-32768..32767)
    int32_t  ruleIndex{-1};    // offset 60: Originating compiled rule index (-1 if none)

    [[nodiscard]] constexpr OutputBatchKind Kind() const noexcept {
        return static_cast<OutputBatchKind>(kind);
    }
    [[nodiscard]] constexpr bool IsMouse() const noexcept {
        return kind == static_cast<uint8_t>(OutputBatchKind::Mouse);
    }
    [[nodiscard]] constexpr bool IsKeyboard() const noexcept {
        return kind == static_cast<uint8_t>(OutputBatchKind::Keyboard);
    }
    [[nodiscard]] constexpr bool IsGamepad() const noexcept {
        return kind == static_cast<uint8_t>(OutputBatchKind::Gamepad);
    }
    [[nodiscard]] constexpr KeySend Send() const noexcept { return static_cast<KeySend>(keySend); }
    [[nodiscard]] constexpr bool IsSimulated() const noexcept {
        return (simulatedFlag & kOutputFlagSimulated) != 0U;
    }
    constexpr void SetSimulated(bool sim) noexcept {
        if (sim) {
            simulatedFlag = static_cast<uint8_t>(simulatedFlag | kOutputFlagSimulated);
        } else {
            simulatedFlag = static_cast<uint8_t>(simulatedFlag & ~kOutputFlagSimulated);
        }
    }
    [[nodiscard]] constexpr bool RequiresAck() const noexcept {
        return (simulatedFlag & kOutputFlagRequireAck) != 0U;
    }
    constexpr void SetRequireAck(bool req) noexcept {
        if (req) {
            simulatedFlag = static_cast<uint8_t>(simulatedFlag | kOutputFlagRequireAck);
        } else {
            simulatedFlag = static_cast<uint8_t>(simulatedFlag & ~kOutputFlagRequireAck);
        }
    }
    [[nodiscard]] constexpr bool IsTransition() const noexcept {
        return (simulatedFlag & kOutputFlagTransition) != 0U;
    }
    constexpr void SetTransition(bool trans) noexcept {
        if (trans) {
            simulatedFlag = static_cast<uint8_t>(simulatedFlag | kOutputFlagTransition);
        } else {
            simulatedFlag = static_cast<uint8_t>(simulatedFlag & ~kOutputFlagTransition);
        }
    }

    [[nodiscard]] static constexpr OutputBatchItem MakeMouse(
        uint32_t buttons,
        int32_t deltaX,
        int32_t deltaY,
        int32_t wheelDelta = 0,
        int32_t panDelta = 0,
        uint64_t tsc = 0ULL,
        uint64_t token = 0ULL,
        int32_t ruleIdx = -1,
        uint8_t devSlot = 0U,
        bool simulated = false
    ) noexcept {
        OutputBatchItem item{};
        item.kind          = static_cast<uint8_t>(OutputBatchKind::Mouse);
        item.deviceSlot    = devSlot;
        item.buttonsMask   = buttons;
        item.dx            = deltaX;
        item.dy            = deltaY;
        item.wheel         = wheelDelta;
        item.pan           = panDelta;
        item.simulatedFlag = simulated ? kOutputFlagSimulated : 0U;
        item.enqueueTsc    = tsc;
        item.benchToken    = token;
        item.ruleIndex     = ruleIdx;
        return item;
    }

    [[nodiscard]] static constexpr OutputBatchItem MakeKeyboard(
        uint8_t modsMask,
        const uint8_t* keys,
        uint8_t count,
        uint64_t tsc = 0ULL,
        uint64_t token = 0ULL,
        int32_t ruleIdx = -1,
        uint8_t devSlot = 0U,
        bool simulated = false
    ) noexcept {
        OutputBatchItem item{};
        item.kind          = static_cast<uint8_t>(OutputBatchKind::Keyboard);
        item.modifiersMask = modsMask;
        item.deviceSlot    = devSlot;
        item.simulatedFlag = simulated ? kOutputFlagSimulated : 0U;
        item.enqueueTsc    = tsc;
        item.benchToken    = token;
        item.ruleIndex     = ruleIdx;
        const uint8_t clamped = (count <= 6U) ? count : 6U;
        item.keyCount = clamped;
        if (keys != nullptr) {
            for (uint8_t i = 0U; i < clamped; ++i) {
                item.hidKeyCodes[i] = keys[i];
            }
        }
        return item;
    }

    [[nodiscard]] static constexpr OutputBatchItem MakeGamepad(
        uint16_t buttons,
        uint8_t lt,
        uint8_t rt,
        int16_t lx,
        int16_t ly,
        int16_t rx,
        int16_t ry,
        uint64_t tsc = 0ULL,
        uint64_t token = 0ULL,
        int32_t ruleIdx = -1,
        uint8_t devSlot = 0U,
        bool simulated = false
    ) noexcept {
        OutputBatchItem item{};
        item.kind          = static_cast<uint8_t>(OutputBatchKind::Gamepad);
        item.deviceSlot    = devSlot;
        item.simulatedFlag = simulated ? kOutputFlagSimulated : 0U;
        item.enqueueTsc    = tsc;
        item.benchToken    = token;
        item.gpButtons     = buttons;
        item.gpLt          = lt;
        item.gpRt          = rt;
        item.gpLx          = lx;
        item.gpLy          = ly;
        item.gpRx          = rx;
        item.gpRy          = ry;
        item.ruleIndex     = ruleIdx;
        return item;
    }

    constexpr void FillKeyboardBootReport8(uint8_t outReport[8]) const noexcept {
        if (outReport == nullptr) return;
        outReport[0] = modifiersMask;
        outReport[1] = 0U;
        const uint8_t n = (keyCount <= 6U) ? keyCount : 6U;
        for (uint8_t i = 0U; i < 6U; ++i) {
            outReport[2U + i] = (i < n) ? hidKeyCodes[i] : 0U;
        }
    }

    constexpr void FillGamepadXInputPayload12(uint8_t outReport[12]) const noexcept {
        if (outReport == nullptr) return;
        outReport[0]  = static_cast<uint8_t>(gpButtons & 0xFFU);
        outReport[1]  = static_cast<uint8_t>((gpButtons >> 8U) & 0xFFU);
        outReport[2]  = gpLt;
        outReport[3]  = gpRt;
        const uint16_t ulx = static_cast<uint16_t>(gpLx);
        const uint16_t uly = static_cast<uint16_t>(gpLy);
        const uint16_t urx = static_cast<uint16_t>(gpRx);
        const uint16_t ury = static_cast<uint16_t>(gpRy);
        outReport[4]  = static_cast<uint8_t>(ulx & 0xFFU);
        outReport[5]  = static_cast<uint8_t>((ulx >> 8U) & 0xFFU);
        outReport[6]  = static_cast<uint8_t>(uly & 0xFFU);
        outReport[7]  = static_cast<uint8_t>((uly >> 8U) & 0xFFU);
        outReport[8]  = static_cast<uint8_t>(urx & 0xFFU);
        outReport[9]  = static_cast<uint8_t>((urx >> 8U) & 0xFFU);
        outReport[10] = static_cast<uint8_t>(ury & 0xFFU);
        outReport[11] = static_cast<uint8_t>((ury >> 8U) & 0xFFU);
    }
};

static_assert(sizeof(OutputBatchItem) == 64, "OutputBatchItem must be 64 bytes.");
static_assert(alignof(OutputBatchItem) == 8, "OutputBatchItem must be 8-byte aligned.");
static_assert(std::is_trivially_copyable_v<OutputBatchItem>, "OutputBatchItem must be trivially copyable.");
static_assert(offsetof(OutputBatchItem, enqueueTsc) == 32, "OutputBatchItem::enqueueTsc offset check.");
static_assert(offsetof(OutputBatchItem, benchToken) == 40, "OutputBatchItem::benchToken offset check.");
static_assert(offsetof(OutputBatchItem, gpButtons) == 48, "OutputBatchItem::gpButtons offset check.");
static_assert(offsetof(OutputBatchItem, ruleIndex) == 60, "OutputBatchItem::ruleIndex offset check.");

// =====================================================================================
//  Live Event Inspector Contract & Lock-Free Overwriting Ring Buffer
// =====================================================================================

struct alignas(8) InspectorEvent {
    uint64_t timestampTsc{0};
    float    latencyUs{0.0f};
    int32_t  matchedRuleIdx{-1};
    uint16_t rawVk{0};
    bool     isDown{false};
    uint8_t  activeLayer{0};
    uint8_t  deviceSlot{0};
    uint8_t  outputKind{0}; // OutputBatchKind or 0xFF for none/blocked
    bool     simulated{false};
    uint8_t  batchCount{0};
    wchar_t  summaryText[48]{};

    constexpr void SetSummary(const wchar_t* text) noexcept {
        for (size_t i = 0U; i < 48U; ++i) {
            summaryText[i] = L'\0';
        }
        if (text == nullptr) return;
        for (size_t i = 0U; i < 47U && text[i] != L'\0'; ++i) {
            summaryText[i] = text[i];
        }
    }

    constexpr void SetSummaryAscii(const char* text) noexcept {
        for (size_t i = 0U; i < 48U; ++i) {
            summaryText[i] = L'\0';
        }
        if (text == nullptr) return;
        for (size_t i = 0U; i < 47U && text[i] != '\0'; ++i) {
            const unsigned char ch = static_cast<unsigned char>(text[i]);
            summaryText[i] = static_cast<wchar_t>(ch < 0x80U ? ch : '?');
        }
    }
};

static_assert(std::is_trivially_copyable_v<InspectorEvent>, "InspectorEvent must be trivially copyable.");

template <size_t Capacity>
class alignas(kCacheLineSize) InspectorEventRing {
    static_assert((Capacity >= 2U) && ((Capacity & (Capacity - 1U)) == 0U),
                  "InspectorEventRing Capacity must be a power of 2 >= 2.");

    struct alignas(kCacheLineSize) Slot {
        std::atomic<uint32_t> writing{0U};
        std::atomic<uint64_t> seq{0ULL};
        uint64_t              ticket{0ULL};
        InspectorEvent        event{};
    };

public:
    InspectorEventRing() noexcept = default;
    ~InspectorEventRing() noexcept = default;

    InspectorEventRing(const InspectorEventRing&) = delete;
    InspectorEventRing& operator=(const InspectorEventRing&) = delete;

    void Push(const InspectorEvent& ev) noexcept {
        const uint64_t t = writeSeq.fetch_add(1ULL, std::memory_order_acq_rel);
        Slot& s = slots[t & kIndexMask];
        while (s.writing.exchange(1U, std::memory_order_acquire) != 0U) {
            // Contention occurs only if >= Capacity writers wrap simultaneously onto the exact same slot.
        }
        const uint64_t curSeq = s.seq.load(std::memory_order_relaxed);
        s.seq.store(curSeq + 1ULL, std::memory_order_release); // Odd: write in progress
        std::atomic_signal_fence(std::memory_order_acq_rel);
        s.ticket = t;
        s.event  = ev;
        std::atomic_signal_fence(std::memory_order_acq_rel);
        s.seq.store(curSeq + 2ULL, std::memory_order_release); // Even: consistent
        s.writing.store(0U, std::memory_order_release);
    }

    [[nodiscard]] size_t DrainSince(
        uint64_t& inOutCursor,
        InspectorEvent* outBuffer,
        size_t maxOut
    ) const noexcept {
        if (outBuffer == nullptr || maxOut == 0U) {
            return 0U;
        }
        const uint64_t head = writeSeq.load(std::memory_order_acquire);
        if (head <= inOutCursor) {
            return 0U;
        }
        if ((head - inOutCursor) > Capacity) {
            inOutCursor = head - Capacity;
        }

        size_t count = 0U;
        while (inOutCursor < head && count < maxOut) {
            const uint64_t target = inOutCursor;
            const Slot& s = slots[target & kIndexMask];
            const uint64_t s0 = s.seq.load(std::memory_order_acquire);
            if ((s0 & 1ULL) != 0ULL || s0 == 0ULL) {
                break;
            }
            std::atomic_signal_fence(std::memory_order_acq_rel);
            const uint64_t slotTicket = s.ticket;
            const InspectorEvent localEv = s.event;
            std::atomic_signal_fence(std::memory_order_acq_rel);
            const uint64_t s1 = s.seq.load(std::memory_order_acquire);
            if (s0 != s1) {
                const uint64_t curHead = writeSeq.load(std::memory_order_acquire);
                if ((curHead - target) > Capacity) {
                    inOutCursor = curHead - Capacity;
                }
                continue;
            }
            if (slotTicket == target) {
                outBuffer[count++] = localEv;
                ++inOutCursor;
            } else if (slotTicket > target) {
                const uint64_t curHead = writeSeq.load(std::memory_order_acquire);
                inOutCursor = (curHead > Capacity) ? (curHead - Capacity) : (target + 1ULL);
            } else {
                break;
            }
        }
        return count;
    }

    [[nodiscard]] size_t CopyRecent(InspectorEvent* outBuffer, size_t maxOut) const noexcept {
        if (outBuffer == nullptr || maxOut == 0U) {
            return 0U;
        }
        const uint64_t head = writeSeq.load(std::memory_order_acquire);
        const uint64_t window = (maxOut < Capacity) ? static_cast<uint64_t>(maxOut) : static_cast<uint64_t>(Capacity);
        uint64_t cursor = (head > window) ? (head - window) : 0ULL;
        return DrainSince(cursor, outBuffer, maxOut);
    }

    void Clear() noexcept {
        const uint64_t head = writeSeq.load(std::memory_order_acquire);
        for (auto& s : slots) {
            while (s.writing.exchange(1U, std::memory_order_acquire) != 0U) {}
            const uint64_t cur = s.seq.load(std::memory_order_relaxed);
            s.seq.store(cur + 1ULL, std::memory_order_release);
            s.ticket = 0ULL;
            s.event  = InspectorEvent{};
            s.seq.store(0ULL, std::memory_order_release);
            s.writing.store(0U, std::memory_order_release);
        }
        (void)head;
        writeSeq.store(0ULL, std::memory_order_release);
    }

    [[nodiscard]] uint64_t WriteSeq() const noexcept {
        return writeSeq.load(std::memory_order_acquire);
    }

    alignas(kCacheLineSize) std::atomic<uint64_t> writeSeq{0ULL};
    alignas(kCacheLineSize) std::array<Slot, Capacity> slots{};

private:
    static constexpr size_t kIndexMask = Capacity - 1U;
};

// =====================================================================================
//  Pixel / Color Triggers (Ring-3 DXGI/GDI Screen Color Automation)
// =====================================================================================

enum class ColorTriggerMode : uint8_t {
    MatchColor   = 0,
    ColorChanged = 1
};

enum class ColorTriggerActionKind : uint8_t {
    ClickKey      = 0,
    HoldKey       = 1,
    RunMacroSlot  = 2,
    RunComplexSeq = 3
};

enum class ColorTriggerMatchRule : uint8_t {
    AnyPixel    = 0,
    ZoneAverage = 1
};

struct ColorTriggerConfig {
    uint8_t  slotIndex{0};
    bool     enabled{false};
    bool     inUse{false};
    uint8_t  mode{0};                 // ColorTriggerMode
    uint8_t  actionKind{0};           // ColorTriggerActionKind
    uint8_t  armMode{0};              // 0=AlwaysArmed, 1=WhileArmHeld, 2=ToggleArmed
    uint8_t  r{255};
    uint8_t  g{50};
    uint8_t  b{50};
    uint8_t  tolerance{28};
    uint8_t  monitorIndex{0};
    uint8_t  sampleRadius{2};
    uint16_t armVk{0};
    uint16_t actionVk{kVkLeftButton};
    int32_t  sampleX{-1};             // -1 = monitor center
    int32_t  sampleY{-1};
    uint32_t delayMs{0};
    uint32_t holdMs{15};
    uint32_t cooldownMs{80};
    uint8_t  linkedIndex{0};
    uint8_t  reserved[3]{0, 0, 0};    // [0]=ColorTriggerMatchRule (0=AnyPixel, 1=ZoneAverage)
    wchar_t  name[32]{L"Color trigger"};
};

static_assert(std::is_trivially_copyable_v<ColorTriggerConfig>, "ColorTriggerConfig must be trivially copyable.");

[[nodiscard]] constexpr ColorTriggerMatchRule GetTriggerMatchRule(const ColorTriggerConfig& c) noexcept {
    return (c.reserved[0] == static_cast<uint8_t>(ColorTriggerMatchRule::ZoneAverage))
        ? ColorTriggerMatchRule::ZoneAverage
        : ColorTriggerMatchRule::AnyPixel;
}

constexpr void SetTriggerMatchRule(ColorTriggerConfig& c, ColorTriggerMatchRule rule) noexcept {
    c.reserved[0] = (rule == ColorTriggerMatchRule::ZoneAverage)
        ? static_cast<uint8_t>(ColorTriggerMatchRule::ZoneAverage)
        : static_cast<uint8_t>(ColorTriggerMatchRule::AnyPixel);
}

// =====================================================================================
//  Multi-Device / Multi-Monitor Remapping
// =====================================================================================

enum class RemapUnlockPolicy : uint8_t {
    Always       = 0,
    WhenUnlocked = 1,
    WhenLocked   = 2
};

enum class RemapLayerAction : uint8_t {
    RemapKey          = 0,
    BlockKey          = 1,
    ShiftLayerHold    = 2,
    ToggleLayer       = 3,
    ToggleUnlockState = 4,
    WarpToMonitor     = 5
};

struct RemapRuleConfig {
    uint8_t  slotIndex{0};
    bool     enabled{false};
    bool     inUse{false};
    bool     suppressOriginal{false};
    bool     anyDevice{true};
    uint8_t  deviceKind{0};           // 0=Any, 1=Keyboard, 2=Mouse
    uint8_t  layerIndex{0};
    uint8_t  unlockPolicy{0};         // RemapUnlockPolicy
    uint8_t  actionKind{0};           // RemapLayerAction
    uint8_t  targetLayer{0};
    int8_t   monitorIndex{-1};        // -1=Any
    uint8_t  reserved{0};
    uint16_t sourceVk{0};
    uint16_t targetVk{0};
    uint8_t  deviceIdBytes[32]{};
    wchar_t  deviceLabel[40]{L"Any device"};
    wchar_t  name[32]{L"Remap rule"};
};

static_assert(std::is_trivially_copyable_v<RemapRuleConfig>, "RemapRuleConfig must be trivially copyable.");

// Telemetry snapshot exported lock-free from Engine Thread to UI Thread
struct alignas(64) TelemetrySnapshot {
    uint64_t calibratedTscFreqHz{0};
    uint64_t totalEventsDispatched{0};
    uint64_t totalHookEventsProcessed{0};
    uint64_t p50JitterNs{0};
    uint64_t p99JitterNs{0};
    uint64_t maxJitterNs{0};
    uint64_t engineLoopIterations{0};
    uint64_t activeSlotBitmask{0};             // Bit i = 1 if slot i is currently running
    uint64_t toggledSlotBitmask{0};            // Bit i = 1 if slot i is toggled ON
    uint32_t activeSlotCount{0};
    bool     avx2Bmi2Active{false};
    uint32_t gameInputDeviceCount{0};
    uint32_t jitterHistogram[4]{0, 0, 0, 0};   // <100ns, 100-500ns, 500ns-2us, >=2us
};

static_assert(std::is_trivially_copyable_v<TelemetrySnapshot>, "TelemetrySnapshot must remain trivially copyable.");

/**
 * @brief Lock-Free, Wait-Free Single-Producer Single-Consumer (SPSC) Ring Buffer.
 * Uses cache-line padding to eliminate false sharing between Producer and Consumer cores.
 * Capacity must be a power of two.
 */
template <typename T, size_t Capacity>
class alignas(kCacheLineSize) SPSCQueue {
    static_assert((Capacity != 0) && ((Capacity & (Capacity - 1)) == 0),
                  "SPSCQueue Capacity must be a power of 2.");
    static_assert(std::is_trivially_copyable_v<T>,
                  "SPSCQueue requires T to be trivially copyable for zero-overhead lock-free transfer.");

public:
    constexpr SPSCQueue() noexcept = default;
    ~SPSCQueue() noexcept = default;

    SPSCQueue(const SPSCQueue&) = delete;
    SPSCQueue& operator=(const SPSCQueue&) = delete;

    [[nodiscard]] bool try_push(const T& item) noexcept {
        const size_t currentTail = tail_.load(std::memory_order_relaxed);
        const size_t nextTail = (currentTail + 1) & kIndexMask;

        if (nextTail == headCache_) [[unlikely]] {
            headCache_ = head_.load(std::memory_order_acquire);
            if (nextTail == headCache_) [[unlikely]] {
                return false; // Queue full
            }
        }

        buffer_[currentTail] = item;
        tail_.store(nextTail, std::memory_order_release);
        return true;
    }

    // Producer-only. One release publishes both edges, including across wrap.
    // The single consumer can only increase the space available after this check.
    [[nodiscard]] bool can_push_pair() noexcept {
        const auto t = tail_.load(std::memory_order_relaxed);
        const auto enough = [&] { return ((headCache_ - t - 1) & kIndexMask) >= 2; };
        if (!enough()) headCache_ = head_.load(std::memory_order_acquire);
        return enough();
    }

    // Producer-only: space for `n` more items right now.
    [[nodiscard]] bool has_room(size_t n) noexcept {
        const auto t = tail_.load(std::memory_order_relaxed);
        const auto enough = [&] { return ((headCache_ - t - 1) & kIndexMask) >= n; };
        if (!enough()) headCache_ = head_.load(std::memory_order_acquire);
        return enough();
    }

    [[nodiscard]] bool try_push_pair(const T& first, const T& second) noexcept {
        if (!can_push_pair()) return false;
        const auto t = tail_.load(std::memory_order_relaxed);
        buffer_[t] = first;
        buffer_[(t + 1) & kIndexMask] = second;
        tail_.store((t + 2) & kIndexMask, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool try_pop(T& outItem) noexcept {
        const size_t currentHead = head_.load(std::memory_order_relaxed);

        if (currentHead == tailCache_) [[unlikely]] {
            tailCache_ = tail_.load(std::memory_order_acquire);
            if (currentHead == tailCache_) [[unlikely]] {
                return false; // Queue empty
            }
        }

        outItem = buffer_[currentHead];
        head_.store((currentHead + 1) & kIndexMask, std::memory_order_release);
        return true;
    }

    // Consumer-only: the item try_pop would return next, or null.
    [[nodiscard]] const T* peek() noexcept {
        const size_t h = head_.load(std::memory_order_relaxed);
        if (h == tailCache_) tailCache_ = tail_.load(std::memory_order_acquire);
        return h == tailCache_ ? nullptr : &buffer_[h];
    }

    [[nodiscard]] size_t size_approx() const noexcept {
        const size_t t = tail_.load(std::memory_order_acquire);
        const size_t h = head_.load(std::memory_order_acquire);
        return (t - h) & kIndexMask;
    }

    [[nodiscard]] bool empty() const noexcept {
        return head_.load(std::memory_order_acquire) == tail_.load(std::memory_order_acquire);
    }

private:
    static constexpr size_t kIndexMask = Capacity - 1;

    // Producer-owned cache line
    alignas(kCacheLineSize) std::atomic<size_t> tail_{0};
    size_t headCache_{0};
    uint8_t padProducer_[kCacheLineSize - sizeof(std::atomic<size_t>) - sizeof(size_t)]{};

    // Consumer-owned cache line
    alignas(kCacheLineSize) std::atomic<size_t> head_{0};
    size_t tailCache_{0};
    uint8_t padConsumer_[kCacheLineSize - sizeof(std::atomic<size_t>) - sizeof(size_t)]{};

    // Data storage aligned to cache line boundary
    alignas(kCacheLineSize) std::array<T, Capacity> buffer_{};
};

/**
 * @brief Lock-Free, Zero-Allocation Bounded Multi-Producer Single-Consumer (MPSC) Ring Buffer
 * (Vyukov per-slot sequence protocol with CAS on tail_ and wait-free single consumer).
 * Capacity must be a power of two >= 2.
 */
template <typename T, size_t Capacity>
class alignas(kCacheLineSize) MPSCQueue {
    static_assert((Capacity >= 2) && ((Capacity & (Capacity - 1)) == 0),
                  "MPSCQueue Capacity must be a power of 2 >= 2.");
    static_assert(std::is_trivially_copyable_v<T>,
                  "MPSCQueue requires T to be trivially copyable for zero-overhead lock-free transfer.");

    struct Cell {
        std::atomic<size_t> sequence{0};
        T data{};
    };

public:
    MPSCQueue() noexcept {
        for (size_t i = 0; i < Capacity; ++i) {
            buffer_[i].sequence.store(i, std::memory_order_relaxed);
        }
    }
    ~MPSCQueue() noexcept = default;

    MPSCQueue(const MPSCQueue&) = delete;
    MPSCQueue& operator=(const MPSCQueue&) = delete;

    [[nodiscard]] bool try_push(const T& item) noexcept {
        Cell* cell = nullptr;
        size_t pos = tail_.load(std::memory_order_relaxed);
        for (;;) {
            cell = &buffer_[pos & kIndexMask];
            const size_t seq = cell->sequence.load(std::memory_order_acquire);
            const intptr_t dif = static_cast<intptr_t>(seq - pos);
            if (dif == 0) {
                if (tail_.compare_exchange_weak(pos, pos + 1,
                                                std::memory_order_acq_rel,
                                                std::memory_order_relaxed)) {
                    break;
                }
            } else if (dif < 0) {
                return false; // Queue full
            } else {
                pos = tail_.load(std::memory_order_relaxed);
            }
        }
        cell->data = item;
        cell->sequence.store(pos + 1, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool try_pop(T& outItem) noexcept {
        const size_t pos = head_.load(std::memory_order_relaxed);
        Cell& cell = buffer_[pos & kIndexMask];
        const size_t seq = cell.sequence.load(std::memory_order_acquire);
        const intptr_t dif = static_cast<intptr_t>(seq - (pos + 1));
        if (dif < 0) {
            return false; // Queue empty or producer still publishing
        }
        outItem = cell.data;
        cell.sequence.store(pos + Capacity, std::memory_order_release);
        head_.store(pos + 1, std::memory_order_release);
        return true;
    }

    [[nodiscard]] size_t size_approx() const noexcept {
        const size_t t = tail_.load(std::memory_order_acquire);
        const size_t h = head_.load(std::memory_order_acquire);
        const intptr_t diff = static_cast<intptr_t>(t - h);
        return diff > 0 ? static_cast<size_t>(diff) : 0U;
    }

    [[nodiscard]] bool empty() const noexcept {
        return head_.load(std::memory_order_acquire) == tail_.load(std::memory_order_acquire);
    }

private:
    static constexpr size_t kIndexMask = Capacity - 1;

    // Producer-shared cache line (claimed via CAS by concurrent producers)
    alignas(kCacheLineSize) std::atomic<size_t> tail_{0};
    uint8_t padProducer_[kCacheLineSize - sizeof(std::atomic<size_t>)]{};

    // Consumer-owned cache line (advanced solely by the single consumer)
    alignas(kCacheLineSize) std::atomic<size_t> head_{0};
    uint8_t padConsumer_[kCacheLineSize - sizeof(std::atomic<size_t>)]{};

    // Data storage aligned to cache line boundary
    alignas(kCacheLineSize) std::array<Cell, Capacity> buffer_{};
};

/**
 * @brief Shared Engine State across GameInput Thread, Real-Time Engine Thread, Watchdog Thread, and UI Thread.
 * Strictly pre-allocated and cache-line segregated.
 */
struct alignas(kCacheLineSize) EngineSharedState {
    // Cache Line 0: Lifecycle, Watchdog Heartbeat & Interactive Key-Binding Capture State
    alignas(kCacheLineSize) std::atomic<uint64_t> heartbeatCounter{0};
    std::atomic<bool>     engineRunning{true};
    std::atomic<bool>     emergencyPanicTriggered{false}; // Set by the input thread on the panic chord; consumed by the watchdog
    std::atomic<bool>     automationPaused{false};
    std::atomic<bool>     flushAllRequested{false};
    std::atomic<bool>     gameInputConnected{false};
    std::atomic<bool>     suppressTriggers{false};    // True while the user types in a UI text field
    std::atomic<uint8_t>  captureBindTarget{0};       // 0 = None, 1 = TriggerVk, 2 = OutputVk, 3..10 = Sequence Step 0..7
    std::atomic<uint8_t>  safeStopReason{0};          // SafeStopReason of the most recent watchdog stop (0 once resumed)
    std::atomic<uint16_t> capturedVk{0};              // Written by GameInput or UI when captureBindTarget != 0
    std::atomic<uint32_t> captureSerial{0};           // Incremented every time a new key-capture session starts
    std::atomic<uint32_t> outputFailureStreak{0};     // Consecutive failed hardware report submissions
    std::atomic<uint64_t> lastSyntheticHardwareWriteTsc{0}; // Used by GameInput pipeline as secondary echo guard
    std::atomic<uint32_t> activeMouseButtonMask{0};         // Tracked HMMouseButtons bitmask currently held on virtual mouse
    std::atomic<uint8_t>  activeKeyModifierMask{0};         // Tracked HMKeyModifiers bitmask currently held on virtual keyboard
    std::atomic<uint64_t> telemetrySequence{0};
    TelemetrySnapshot     telemetry{};

    // Keys the input thread must verify by polling (macro triggers + built-in hotkeys). Written by the UI thread.
    alignas(kCacheLineSize) std::array<std::atomic<uint64_t>, 4> watchedVkBits{};
    std::atomic<bool>     anyMacroEnabled{false};

    // Global runtime policy, hotkeys, and remapping layer state (written by UI/Input, read across threads)
    alignas(kCacheLineSize) std::atomic<uint16_t> globalPauseVk{kVkDefaultPause};
    std::atomic<uint16_t> globalStopAllVk{0};
    std::atomic<uint8_t>  activeRemapLayer{0};
    std::atomic<bool>     remapUnlocked{true};
    std::atomic<bool>     lowPowerUiMode{false};
    std::atomic<uint32_t> armedPollIntervalUs{1000};
    std::atomic<uint32_t> spinPolicy{0};              // 0=Auto, 1=MaxPrecision, 2=Eco
    std::atomic<uint8_t>  registrationMode{0};        // core::RegistrationMode
    std::atomic<uint8_t>  frameSafeHoldMs{20};        // FrameSafe: shortest press
    std::atomic<uint8_t>  frameSafeGapMs{20};         // FrameSafe: shortest gap before the same press again
    std::atomic<bool>     panicChordEnabled{true};
    std::atomic<bool>     soundFeedbackEnabled{false};

    // Suppressed physical VK bitmask (for remap rules with suppressOriginal / BlockKey)
    alignas(kCacheLineSize) std::array<std::atomic<uint64_t>, 4> suppressedVkBits{};
    std::atomic<bool>     anySuppressionActive{false};

    // Per-VK virtual echo tracking for HIDMaestro output pass-through in hooks
    alignas(kCacheLineSize) std::array<std::atomic<uint32_t>, 256> virtualEchoDownCount{};
    alignas(kCacheLineSize) std::array<std::atomic<uint32_t>, 256> virtualEchoUpCount{};
    alignas(kCacheLineSize) std::array<std::atomic<uint64_t>, 256> virtualEchoDownTsc{};
    alignas(kCacheLineSize) std::array<std::atomic<uint64_t>, 256> virtualEchoUpTsc{};

    // Cache Line 1+: Physical Key/Button State (Updated by GameInput hardware stream, read by Engine)
    alignas(kCacheLineSize) std::array<std::atomic<uint8_t>, 256> physicalKeyState{};

    // Cache Line 5+: Synthetic Held State (Updated by HIDMaestro Dispatcher BEFORE hardware write, read by Watchdog on emergency)
    alignas(kCacheLineSize) std::array<std::atomic<uint8_t>, 256> syntheticHeldState{};
    alignas(kCacheLineSize) std::array<std::atomic<uint64_t>, 4> syntheticKeyBits{};

    // Lock-Free Queues (MPSC for multi-producer input/aux feeds; SPSC for UI->Engine config & Engine->Bridge output batching)
    MPSCQueue<InputTriggerEvent, 4096> inputEventQueue{};
    SPSCQueue<MacroConfig, 256>        uiCommandQueue{};
    MPSCQueue<AuxOutputCommand, 1024>  auxOutputQueue{};
    SPSCQueue<OutputBatchItem, 4096>   outputBatchQueue{};

    // Benchmark Instrumentation (--bench E2E latency & dry-run verification)
    alignas(kCacheLineSize) std::atomic<bool> benchDryRunOutput{false};
    std::atomic<uint64_t> benchLastCompleteTsc{0};
    std::atomic<uint64_t> benchLastCompleteToken{0};
    std::atomic<uint64_t> benchCompletedCount{0};
    std::atomic<uint64_t> benchTotalBatches{0};

    // Schema v3 Runtime Controls, Multi-Layer Mask, Audio Peaks, Radial Menu & Live Inspector
    alignas(kCacheLineSize) std::atomic<bool> simulateOnly{false};
    std::atomic<bool>     inspectorEnabled{false};
    std::atomic<uint32_t> activeLayerMask{1U};        // Bitmask across up to 32 layers (bit 0 = Base)
    std::array<std::atomic<int32_t>, 4> audioPeakDbX100{}; // Full(0)/Low(1)/Mid(2)/High(3) peak in dBFS * 100
    std::atomic<uint64_t> compiledSnapshotGen{0ULL};
    std::atomic<bool>     radialMenuVisible{false};
    std::atomic<int32_t>  radialSelectedSlice{-1};
    InspectorEventRing<256> inspectorRing{};

    // Node-graph execution telemetry (written by engine, read by UI for signal animations)
    GraphTelemetry graphTelemetry{};

    // Foreground app tracking & lock-free wakeup sequence counters
    alignas(kCacheLineSize) std::atomic<uint32_t> foregroundExeSeq{0U};
    char                  foregroundExeLower[64]{};
    std::atomic<uint32_t> engineWakeSeq{0U};
    std::atomic<uint32_t> sensorWakeSeq{0U};

    EngineSharedState() noexcept {
        benchDryRunOutput.store(false, std::memory_order_relaxed);
        benchLastCompleteTsc.store(0, std::memory_order_relaxed);
        benchLastCompleteToken.store(0, std::memory_order_relaxed);
        benchCompletedCount.store(0, std::memory_order_relaxed);
        benchTotalBatches.store(0, std::memory_order_relaxed);
        simulateOnly.store(false, std::memory_order_relaxed);
        inspectorEnabled.store(false, std::memory_order_relaxed);
        activeLayerMask.store(1U, std::memory_order_relaxed);
        for (auto& peak : audioPeakDbX100) {
            peak.store(-9600, std::memory_order_relaxed);
        }
        compiledSnapshotGen.store(0ULL, std::memory_order_relaxed);
        radialMenuVisible.store(false, std::memory_order_relaxed);
        radialSelectedSlice.store(-1, std::memory_order_relaxed);
        foregroundExeSeq.store(0U, std::memory_order_relaxed);
        for (size_t i = 0U; i < sizeof(foregroundExeLower); ++i) {
            foregroundExeLower[i] = '\0';
        }
        engineWakeSeq.store(0U, std::memory_order_relaxed);
        sensorWakeSeq.store(0U, std::memory_order_relaxed);
        for (size_t i = 0; i < 256; ++i) {
            physicalKeyState[i].store(0, std::memory_order_relaxed);
            syntheticHeldState[i].store(0, std::memory_order_relaxed);
            virtualEchoDownCount[i].store(0, std::memory_order_relaxed);
            virtualEchoUpCount[i].store(0, std::memory_order_relaxed);
            virtualEchoDownTsc[i].store(0, std::memory_order_relaxed);
            virtualEchoUpTsc[i].store(0, std::memory_order_relaxed);
        }
        for (auto& w : syntheticKeyBits) {
            w.store(0, std::memory_order_relaxed);
        }
        for (auto& w : watchedVkBits) {
            w.store(0, std::memory_order_relaxed);
        }
        for (auto& w : suppressedVkBits) {
            w.store(0, std::memory_order_relaxed);
        }
    }

    void SetLayerActive(uint8_t layer, bool active) noexcept {
        if (layer >= kMaxLayers) return;
        const uint32_t bit = (1U << layer);
        if (active) {
            activeLayerMask.fetch_or(bit, std::memory_order_acq_rel);
        } else {
            activeLayerMask.fetch_and(~bit, std::memory_order_acq_rel);
        }
    }

    [[nodiscard]] bool IsLayerActive(uint8_t layer) const noexcept {
        if (layer >= kMaxLayers) return false;
        return (activeLayerMask.load(std::memory_order_acquire) & (1U << layer)) != 0U;
    }

    void TryPushInspectorEvent(const InspectorEvent& ev) noexcept {
        if (inspectorEnabled.load(std::memory_order_acquire)) {
            inspectorRing.Push(ev);
        }
    }

    void PublishTelemetry(const TelemetrySnapshot& snap) noexcept {
        const uint64_t seq = telemetrySequence.load(std::memory_order_relaxed);
        telemetrySequence.store(seq + 1, std::memory_order_release); // Odd = write in progress
        std::atomic_signal_fence(std::memory_order_acq_rel);
        telemetry = snap;
        std::atomic_signal_fence(std::memory_order_acq_rel);
        telemetrySequence.store(seq + 2, std::memory_order_release); // Even = consistent
    }

    [[nodiscard]] TelemetrySnapshot ReadTelemetry() const noexcept {
        TelemetrySnapshot local{};
        uint64_t seq0 = 0;
        uint64_t seq1 = 0;
        do {
            seq0 = telemetrySequence.load(std::memory_order_acquire);
            if (seq0 & 1ULL) {
                continue;
            }
            std::atomic_signal_fence(std::memory_order_acq_rel);
            local = telemetry;
            std::atomic_signal_fence(std::memory_order_acq_rel);
            seq1 = telemetrySequence.load(std::memory_order_acquire);
        } while (seq0 != seq1);
        return local;
    }

    void SetForegroundExeLower(std::string_view exe) noexcept {
        const uint32_t seq = foregroundExeSeq.load(std::memory_order_relaxed);
        foregroundExeSeq.store(seq + 1U, std::memory_order_release); // Odd = write in progress
        std::atomic_signal_fence(std::memory_order_acq_rel);
        const size_t n = (exe.size() < 63U) ? exe.size() : 63U;
        for (size_t i = 0U; i < n; ++i) {
            char c = exe[i];
            if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c + ('a' - 'A'));
            }
            foregroundExeLower[i] = c;
        }
        for (size_t i = n; i < 64U; ++i) {
            foregroundExeLower[i] = '\0';
        }
        std::atomic_signal_fence(std::memory_order_acq_rel);
        foregroundExeSeq.store(seq + 2U, std::memory_order_release); // Even = consistent
    }

    void ReadForegroundExeLower(char out[64]) const noexcept {
        if (out == nullptr) return;
        uint32_t seq0 = 0U;
        uint32_t seq1 = 0U;
        do {
            seq0 = foregroundExeSeq.load(std::memory_order_acquire);
            if ((seq0 & 1U) != 0U) {
                continue;
            }
            std::atomic_signal_fence(std::memory_order_acq_rel);
            for (size_t i = 0U; i < 64U; ++i) {
                out[i] = foregroundExeLower[i];
            }
            std::atomic_signal_fence(std::memory_order_acq_rel);
            seq1 = foregroundExeSeq.load(std::memory_order_acquire);
        } while (seq0 != seq1);
        out[63] = '\0';
    }
};

} // namespace mask::core
