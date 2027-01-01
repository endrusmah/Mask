// NativeHidTransport hot path: seqlock frame writer, verified wire encoders, per-device
// submit paths, batch submission, neutral release, LED refresh and telemetry.
// Split from native_hid_transport.cpp so every per-report helper shares one TU.

#include "native_hid_internal.hpp"

namespace mask::hid {

using namespace hid_internal;

namespace {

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

} // namespace

// =====================================================================================
//  Seqlock Frame Writer & Signal Handoff
// =====================================================================================

SubmitResult NativeHidTransport::WriteSlotFrameLocked(
    SlotChannel& slot,
    const uint8_t* data,
    int32_t dataLen,
    const uint8_t* gipData,
    const uint8_t* extData,
    int32_t extLen,
    bool waitForAck,
    const SubmitWait& wait
) noexcept {
    HIDMaestroSharedInput* const shm = slot.inputView;
    if (shm == nullptr) {
        return SubmitResult::Unavailable;
    }

    const int32_t clampedData = (data != nullptr && dataLen > 0)
        ? (std::min)(dataLen, static_cast<int32_t>(kInputDataCapacity))
        : 0;
    const int32_t clampedExt = (extData != nullptr && extLen > 0)
        ? (std::min)(extLen, static_cast<int32_t>(kExtendedReportCapacity))
        : 0;

    const auto previous = slot.localSeqNo;
    const size_t roleIdx = static_cast<size_t>(&slot - slots_.data());
    EdgeSet edges = DiffEdges(slot, roleIdx, extData, clampedExt, data, clampedData);
    if (slot.ring.Offered()) {
        SubmitResult viaRing = SubmitResult::Busy;
        if (WriteRingFrameLocked(slot, edges, clampedData == 0 && gipData == nullptr ? extData : nullptr, clampedExt, wait, viaRing)) {
            return viaRing;
        }
    }

    uint64_t writeTsc = 0ULL; // reading the clock costs as much as writing the frame, so do it once
    // The section holds one frame. On live hardware every write waits for the one before it; a
    // loopback with no reader waits only when asked to.
    if (!slot.isLoopback || slot.paceLikeLive ||
        (slot.ackView && (waitForAck || ackWaitEnabled_.load(std::memory_order_relaxed)))) {
        const SubmitResult room = WaitForRoomLocked(slot, edges, wait, writeTsc);
        if (room != SubmitResult::Written) return room;
    }
    if (wait.roomOnly) return SubmitResult::Room;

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
    if (writeTsc == 0ULL) writeTsc = __rdtsc();
    if (wait.writtenTsc != nullptr) *wait.writtenTsc = writeTsc;
    slot.lastWriteTsc = writeTsc;
    if (slot.paceTokens != 0U && (edges.confirmable == 0U || !slot.ledger.Heard())) --slot.paceTokens;
    if (edges.total != 0U) {
        slot.lastEdgeTsc = writeTsc;
        // Before the frame is visible, so a report from Windows always finds its entry.
        if (edges.confirmable != 0U && (!slot.isLoopback || slot.paceLikeLive)) {
            if (slot.firstEdgeTsc == 0ULL) slot.firstEdgeTsc = writeTsc;
            for (uint32_t i = 0; i < edges.confirmable; ++i) {
                slot.ledger.OnSent(edges.edges[i].code, edges.edges[i].down, evenSeq, writeTsc);
            }
        }
        slot.lastState = edges.state;
        BumpGuarded<uint64_t>(slot.sentEdges, edges.total);
        slot.unacceptedEdges.store(edges.total, std::memory_order_relaxed);
        slot.unacceptedUnseen = edges.total - edges.confirmable;
    }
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

        // The new sequence number must be visible before we ask whether the companion is parked.
        if (hCEv != nullptr) std::atomic_thread_fence(std::memory_order_seq_cst);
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

    BumpGuarded<uint64_t>(slot.packets, 1ULL);
    return SubmitResult::Written;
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

SubmitResult NativeHidTransport::SubmitMouseLocked(
    SlotChannel& slot, NativeMouseReport& report, bool waitForAck, const SubmitWait& wait) noexcept {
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
        const SubmitResult r = WriteSlotFrameLocked(slot, nullptr, 0, nullptr, frame, frameLen, waitForAck, wait);
        if (r != SubmitResult::Written) {
            return r;
        }
        report.dx = remX;
        report.dy = remY;
        report.wheel = remW;
        report.pan = remP;
    } while (remX != 0 || remY != 0 || remW != 0 || remP != 0);

    return SubmitResult::Written;
}

SubmitResult NativeHidTransport::SubmitKeyboardLocked(
    SlotChannel& slot, const NativeKeyboardReport& report, bool waitForAck, const SubmitWait& wait) noexcept {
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
    return WriteSlotFrameLocked(slot, nullptr, 0, nullptr, frame, frameLen, waitForAck, wait);
}

SubmitResult NativeHidTransport::SubmitGamepadLocked(
    SlotChannel& slot, const NativeGamepadReport& report, bool waitForAck, const SubmitWait& wait) noexcept {
    switch (slot.info.gpWireMode) {
        case GamepadWireMode::DualSenseExtended: {
            uint8_t ext[64]{};
            EncodeGamepadDualSenseExtended64(report, slot.dualSenseSeq++, ext);
            return WriteSlotFrameLocked(slot, nullptr, 0, nullptr, ext, 64, waitForAck, wait);
        }
        case GamepadWireMode::XboxSeriesXInputHid: {
            uint8_t data[17]{};
            EncodeGamepadXboxSeriesData17(report, data);
            return WriteSlotFrameLocked(slot, data, 17, nullptr, nullptr, 0, waitForAck, wait);
        }
        case GamepadWireMode::XInputCanonical12: {
            const mask::core::OutputBatchItem tmp = mask::core::OutputBatchItem::MakeGamepad(
                report.buttons, report.lt, report.rt, report.lx, report.ly, report.rx, report.ry);
            uint8_t payload[12]{};
            tmp.FillGamepadXInputPayload12(payload);
            return WriteSlotFrameLocked(slot, payload, 12, nullptr, nullptr, 0, waitForAck, wait);
        }
        case GamepadWireMode::Xbox360Companion:
        case GamepadWireMode::Auto:
        default: {
            uint8_t data[18]{};
            uint8_t gip[14]{};
            EncodeGamepadXbox360Data18(report, data, gip);
            return WriteSlotFrameLocked(slot, data, 18, gip, nullptr, 0, waitForAck, wait);
        }
    }
}

SubmitResult NativeHidTransport::SubmitNeutralLocked(SlotChannel& slot, size_t roleIdx) noexcept {
    const SubmitWait wait{SubmitWait::Mode::Release, nullptr, 0ULL};
    if (roleIdx == static_cast<size_t>(HidDeviceRole::Mouse)) {
        NativeMouseReport neutral{};
        return SubmitMouseLocked(slot, neutral, false, wait);
    }
    if (roleIdx == static_cast<size_t>(HidDeviceRole::Keyboard)) {
        return SubmitKeyboardLocked(slot, NativeKeyboardReport{}, false, wait);
    }
    return SubmitGamepadLocked(slot, NativeGamepadReport{}, false, wait);
}

SubmitResult NativeHidTransport::SubmitItemLocked(
    SlotChannel& slot, mask::core::OutputBatchItem& item, bool waitForAck, const SubmitWait& wait) noexcept {
    if (item.IsMouse()) {
        NativeMouseReport rpt{ item.buttonsMask, item.dx, item.dy, item.wheel, item.pan, item.deviceSlot };
        const SubmitResult r = SubmitMouseLocked(slot, rpt, waitForAck, wait);
        item.dx = rpt.dx;
        item.dy = rpt.dy;
        item.wheel = rpt.wheel;
        item.pan = rpt.pan;
        return r;
    }
    if (item.IsKeyboard()) {
        NativeKeyboardReport rpt{};
        rpt.modifiersMask = item.modifiersMask;
        rpt.keyCount      = (item.keyCount <= 6U) ? item.keyCount : 6U;
        rpt.deviceSlot    = item.deviceSlot;
        std::memcpy(rpt.hidKeyCodes, item.hidKeyCodes, 6U);
        return SubmitKeyboardLocked(slot, rpt, waitForAck, wait);
    }
    if (item.IsGamepad()) {
        const NativeGamepadReport rpt{
            item.gpButtons, item.gpLt, item.gpRt, item.gpLx, item.gpLy, item.gpRx, item.gpRy, 0xFFU, item.deviceSlot
        };
        return SubmitGamepadLocked(slot, rpt, waitForAck, wait);
    }
    return SubmitResult::Unavailable;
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
    NativeMouseReport rest = report;
    const bool ok = slot.attached.load(std::memory_order_acquire) &&
                    SubmitMouseLocked(slot, rest, waitForAck, SubmitWait{}) == SubmitResult::Written;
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
    const bool ok = slot.attached.load(std::memory_order_acquire) &&
                    SubmitKeyboardLocked(slot, report, waitForAck, SubmitWait{}) == SubmitResult::Written;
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
    const bool ok = slot.attached.load(std::memory_order_acquire) &&
                    SubmitGamepadLocked(slot, report, waitForAck, SubmitWait{}) == SubmitResult::Written;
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
    mask::core::OutputBatchItem rest = item;
    const bool ok = slot.attached.load(std::memory_order_acquire) &&
                    SubmitItemLocked(slot, rest, waitForAck, SubmitWait{}) == SubmitResult::Written;
    ReleaseSpin(slot.spinGuard);
    if (ok) {
        submittedBatches_.fetch_add(1ULL, std::memory_order_release);
    }
    return ok;
}

bool NativeHidTransport::SuppressesWrites(
    const mask::core::OutputBatchItem& item, bool dryRun, bool simulateOnly) const noexcept {
    return item.IsSimulated() || simulateOnly || simulateOnly_.load(std::memory_order_acquire) ||
           (dryRun && (!loopbackActive_.load(std::memory_order_acquire) || UsesWindowsInput(item)));
}

SubmitResult NativeHidTransport::SubmitLaneItem(
    mask::core::OutputBatchItem& item, bool suppress, const SubmitWait& wait) noexcept {
    if (item.kind >= slots_.size()) {
        return SubmitResult::Unavailable;
    }
    if (suppress) {
        dryRunSink_.fetch_xor(SimulateOutputItem(item), std::memory_order_relaxed);
        simulatedPackets_.fetch_add(1ULL, std::memory_order_relaxed);
        return SubmitResult::Written;
    }
    if (UsesWindowsInput(item)) {
        return wait.roomOnly ? SubmitResult::Room : SubmitWindowsInput(item, wait);
    }
    SlotChannel& slot = slots_[item.kind];
    if (!slot.attached.load(std::memory_order_acquire) ||
        (!controllersLive_.load(std::memory_order_acquire) && !loopbackActive_.load(std::memory_order_acquire))) {
        return SubmitResult::Unavailable;
    }
    if (wait.inlineTry) {
        if (!TryAcquireSpinBounded(slot.spinGuard, 32U)) return SubmitResult::Busy;
    } else {
        AcquireSpin(slot.spinGuard);
    }
    // Switched to Windows input while waiting for the slot: Cancelled makes the lane try again, that way.
    const SubmitResult r = UsesWindowsInput(item) ? SubmitResult::Cancelled
        : slot.attached.load(std::memory_order_acquire) ? SubmitItemLocked(slot, item, true, wait)
        : SubmitResult::Unavailable;
    if (r == SubmitResult::Written) BumpGuarded<uint64_t>(slot.batches, 1ULL);
    ReleaseSpin(slot.spinGuard);
    return r;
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
                    WriteSlotFrameLocked(slot, data, dataLen, gipData, extData, extLen, waitAck, SubmitWait{}) == SubmitResult::Written;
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
            if (items[i].kind < 3U && !UsesWindowsInput(items[i])) {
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
        const bool viaWindows = UsesWindowsInput(item);
        const bool itemSuppressed = suppressAllWrites || item.IsSimulated() || (dryRun && viaWindows);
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

        if (item.kind >= 3U) {
            ++failedCount;
            continue;
        }
        if (viaWindows) {
            mask::core::OutputBatchItem rest = item;
            if (SubmitWindowsInput(rest, SubmitWait{}) == SubmitResult::Written) {
                ++batchWritten;
            } else {
                ++failedCount;
            }
            continue;
        }
        SlotChannel& slot = slots_[item.kind];
        if ((!isLive && !isLoopback) || !slot.attached.load(std::memory_order_acquire)) {
            ++failedCount;
            continue;
        }
        mask::core::OutputBatchItem rest = item;
        if (SubmitItemLocked(slot, rest, itemWaitAck, SubmitWait{}) == SubmitResult::Written) {
            ++batchWritten;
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
    bool allOk = windowsInput_.ReleaseAll();
    releasePending_.fetch_add(1U, std::memory_order_seq_cst);
    for (size_t i = 0U; i < slots_.size(); ++i) {
        SlotChannel& slot = slots_[i];
        if (!slot.attached.load(std::memory_order_acquire)) {
            continue;
        }
        AcquireSpin(slot.spinGuard);
        if (slot.attached.load(std::memory_order_acquire) &&
            SubmitNeutralLocked(slot, i) != SubmitResult::Written) {
            allOk = false;
        }
        ReleaseSpin(slot.spinGuard);
    }
    releasePending_.fetch_sub(1U, std::memory_order_seq_cst);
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
    out.submittedPackets = SubmittedPackets();
    out.submittedBatches = SubmittedBatches();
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
        out.mouseSeqNo = mSlot.ring.InUse() ? mSlot.localSeqNo : std::atomic_ref<uint32_t>(mSlot.inputView->seqNo).load(std::memory_order_acquire);
    }
    if (kLive && kSlot.inputView != nullptr) {
        out.kbSeqNo = kSlot.ring.InUse() ? kSlot.localSeqNo : std::atomic_ref<uint32_t>(kSlot.inputView->seqNo).load(std::memory_order_acquire);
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

} // namespace mask::hid
