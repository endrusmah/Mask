#pragma once

// Ring-3 WASAPI Loopback Audio Peak & Frequency-Band Trigger Engine.
// Non-hot-path worker thread:
//  - Initializes COM (`COINIT_MULTITHREADED`) cleanly on the worker thread.
//  - Captures system audio via WASAPI Loopback (`IMMDeviceEnumerator`, `IAudioClient` w/ `AUDCLNT_STREAMFLAGS_LOOPBACK`,
//    `IAudioCaptureClient`).
//  - Parks at 0% CPU on its wake event whenever the active `CompiledRuleSnapshot` has ZERO enabled
//    `AudioPeak` conditions AND live UI audio meter preview is off.
//  - Splits incoming audio into 4 bands (`Full`, `Low <250 Hz`, `Mid 250-4000 Hz`, `High >4000 Hz`) via
//    cascaded 2nd-order IIR Butterworth biquad filters, computes RMS dBFS, publishes atomic `int32_t dB * 100`
//    to `EngineSharedState::audioPeakDbX100[0..3]`, evaluates `persistenceMs` per compiled AudioPeak condition,
//    and maintains lock-free matched condition flags + seqlock meter telemetry.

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

namespace mask::triggers {

inline constexpr size_t kMaxAudioConditionSlots = 256U;

struct AudioMeterSnapshot {
    int32_t  bandDbX100[4]{-9600, -9600, -9600, -9600}; // Full(0), Low(1), Mid(2), High(3) in dBFS * 100
    uint64_t matchedConditionBits[4]{};                 // Up to 256 AudioPeak sensor slots
    uint64_t snapshotGen{0ULL};
    uint32_t sampleRateHz{0U};
    uint16_t channels{0U};
    uint32_t lastBlockUs{0U};
    bool     usingLoopback{false};
    bool     active{false};
};

static_assert(std::is_trivially_copyable_v<AudioMeterSnapshot>,
              "AudioMeterSnapshot must remain trivially copyable for seqlock transfer.");

class AudioTriggerEngine {
public:
    explicit AudioTriggerEngine(mask::core::EngineSharedState& sharedState) noexcept;
    ~AudioTriggerEngine() noexcept;

    AudioTriggerEngine(const AudioTriggerEngine&) = delete;
    AudioTriggerEngine& operator=(const AudioTriggerEngine&) = delete;

    void Start();
    void Stop() noexcept;

    void SetSnapshotHolder(mask::runtime::CompiledSnapshotHolder* holder) noexcept;
    void NotifySnapshotUpdated() noexcept;
    void SetPreviewActive(bool active) noexcept;
    void ResetState() noexcept;

    [[nodiscard]] AudioMeterSnapshot GetMeterSnapshot() const noexcept;
    [[nodiscard]] bool IsAudioConditionMatched(uint64_t snapshotGen, uint16_t audioSensorSlot) const noexcept;

    /**
     * @brief Deterministic offline verification feeding synthetic PCM sine bursts
     *        (100 Hz bass, 1 kHz mid, 8 kHz high, silence) through the 3-band biquad DSP +
     *        persistenceMs state machine, verifying exact dBFS measurements, band isolation,
     *        threshold triggering, and MacroRuntime/EngineSharedState integration.
     */
    [[nodiscard]] static bool RunAudioTriggerSelfTest() noexcept;

private:
    void SignalWake() noexcept;
    void PublishMeterSnapshot(const AudioMeterSnapshot& snap) noexcept;
    void PublishMatchedBits(uint64_t snapshotGen, const std::array<uint64_t, 4>& bits) noexcept;
    void ClearPublishedAudioState() noexcept;

    static DWORD WINAPI WorkerThreadProc(LPVOID param) noexcept;
    void WorkerLoop() noexcept;

    mask::core::EngineSharedState& sharedState_;

    SRWLOCK lifecycleLock_ = SRWLOCK_INIT;
    HANDLE  workerThread_{nullptr};
    HANDLE  wakeEvent_{nullptr};

    std::atomic<mask::runtime::CompiledSnapshotHolder*> snapshotHolder_{nullptr};

    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> resetRequested_{false};
    std::atomic<bool> previewActive_{false};

    alignas(mask::core::kCacheLineSize) std::atomic<uint64_t> matchedGen_{0ULL};
    std::array<std::atomic<uint64_t>, 4>                      matchedBits_{};

    alignas(mask::core::kCacheLineSize) std::atomic<uint64_t> meterSeq_{0ULL};
    AudioMeterSnapshot                                        meterSnapshot_{};
};

} // namespace mask::triggers

namespace mask::audio {
using AudioMeterSnapshot = mask::triggers::AudioMeterSnapshot;
using AudioTriggerEngine = mask::triggers::AudioTriggerEngine;
} // namespace mask::audio
