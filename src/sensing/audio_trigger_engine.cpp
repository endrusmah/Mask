#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "sensing/audio_trigger_engine.hpp"
#include "input/input_pipeline.hpp"

#include <windows.h>
#include <avrt.h>
#include <objbase.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <intrin.h>

#ifdef _MSC_VER
#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "ole32.lib")
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace mask::triggers {

namespace {

inline constexpr double kPi                 = 3.14159265358979323846;
inline constexpr double kButterworthQ       = 0.70710678118654752440; // 1 / sqrt(2)
inline constexpr double kLowCutoffHz        = 250.0;
inline constexpr double kHighCutoffHz       = 4000.0;
inline constexpr double kSilenceFloorDb     = -96.0;
inline constexpr int32_t kSilenceFloorDbX100 = -9600;
inline constexpr uint64_t kWasapiRetryUs    = 500'000ULL;
inline constexpr uint64_t kSilentDecayUs    = 40'000ULL;
inline constexpr uint64_t kMaxSilentStepUs  = 100'000ULL;
inline constexpr uint64_t kDefaultDeviceCheckUs = 1'000'000ULL;

// Standard GUIDs for WAVE_FORMAT_EXTENSIBLE without needing <ksmedia.h> include-order workarounds
inline constexpr GUID kSubFormatPcm = {
    0x00000001U, 0x0000U, 0x0010U, { 0x80U, 0x00U, 0x00U, 0xAAU, 0x00U, 0x38U, 0x9BU, 0x71U }
};
inline constexpr GUID kSubFormatIeeeFloat = {
    0x00000003U, 0x0000U, 0x0010U, { 0x80U, 0x00U, 0x00U, 0xAAU, 0x00U, 0x38U, 0x9BU, 0x71U }
};

template <typename T>
inline void SafeRelease(T*& ptr) noexcept {
    if (ptr != nullptr) {
        ptr->Release();
        ptr = nullptr;
    }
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
//  2nd-Order IIR Butterworth Biquad Filter (Direct Form II Transposed, double precision)
// =====================================================================================

class BiquadFilter {
public:
    void ConfigureLowPass(double sampleRateHz, double cutoffHz, double q = kButterworthQ) noexcept {
        const double safeFs = (std::max)(1000.0, sampleRateHz);
        const double safeFc = std::clamp(cutoffHz, 10.0, safeFs * 0.45);
        const double w0     = (2.0 * kPi * safeFc) / safeFs;
        const double cosW0  = std::cos(w0);
        const double sinW0  = std::sin(w0);
        const double alpha  = sinW0 / (2.0 * (std::max)(0.1, q));

        const double a0 = 1.0 + alpha;
        b0_ = ((1.0 - cosW0) * 0.5) / a0;
        b1_ = (1.0 - cosW0) / a0;
        b2_ = b0_;
        a1_ = (-2.0 * cosW0) / a0;
        a2_ = (1.0 - alpha) / a0;
    }

    void ConfigureHighPass(double sampleRateHz, double cutoffHz, double q = kButterworthQ) noexcept {
        const double safeFs = (std::max)(1000.0, sampleRateHz);
        const double safeFc = std::clamp(cutoffHz, 10.0, safeFs * 0.45);
        const double w0     = (2.0 * kPi * safeFc) / safeFs;
        const double cosW0  = std::cos(w0);
        const double sinW0  = std::sin(w0);
        const double alpha  = sinW0 / (2.0 * (std::max)(0.1, q));

        const double a0 = 1.0 + alpha;
        b0_ = ((1.0 + cosW0) * 0.5) / a0;
        b1_ = (-(1.0 + cosW0)) / a0;
        b2_ = b0_;
        a1_ = (-2.0 * cosW0) / a0;
        a2_ = (1.0 - alpha) / a0;
    }

    void Reset() noexcept {
        z1_ = 0.0;
        z2_ = 0.0;
    }

    [[nodiscard]] double Process(double x) noexcept {
        const double y = b0_ * x + z1_;
        z1_ = b1_ * x - a1_ * y + z2_;
        z2_ = b2_ * x - a2_ * y;
        return y;
    }

private:
    friend class BiquadPair;
    double b0_{1.0}, b1_{0.0}, b2_{0.0}, a1_{0.0}, a2_{0.0};
    double z1_{0.0}, z2_{0.0};
};

// Two different filters fed with the same samples, for the price of one.
class BiquadPair {
public:
    void Configure(const BiquadFilter& a, const BiquadFilter& b) noexcept {
        b0_ = _mm_setr_pd(a.b0_, b.b0_);
        b1_ = _mm_setr_pd(a.b1_, b.b1_);
        b2_ = _mm_setr_pd(a.b2_, b.b2_);
        a1_ = _mm_setr_pd(a.a1_, b.a1_);
        a2_ = _mm_setr_pd(a.a2_, b.a2_);
    }

    void Reset() noexcept { z1_ = z2_ = _mm_setzero_pd(); }

    [[nodiscard]] __m128d Process(__m128d x) noexcept {
        const __m128d y = _mm_add_pd(_mm_mul_pd(b0_, x), z1_);
        z1_ = _mm_add_pd(_mm_sub_pd(_mm_mul_pd(b1_, x), _mm_mul_pd(a1_, y)), z2_);
        z2_ = _mm_sub_pd(_mm_mul_pd(b2_, x), _mm_mul_pd(a2_, y));
        return y;
    }

private:
    __m128d b0_{}, b1_{}, b2_{}, a1_{}, a2_{}, z1_{}, z2_{};
};

// =====================================================================================
//  4-Band Cascaded Biquad DSP + Persistence State Machine
// =====================================================================================

class AudioDspPipeline {
public:
    struct BandLevelsDbX100 {
        int32_t dbX100[4]{kSilenceFloorDbX100, kSilenceFloorDbX100, kSilenceFloorDbX100, kSilenceFloorDbX100};
    };

    void ConfigureSampleRate(uint32_t sampleRateHz) noexcept {
        const uint32_t sr = (sampleRateHz >= 8000U) ? sampleRateHz : 48000U;
        if (configuredSampleRate_ == sr) {
            return;
        }
        configuredSampleRate_ = sr;
        const double fs = static_cast<double>(sr);

        BiquadFilter low{}, high{};
        low.ConfigureLowPass(fs, kLowCutoffHz);
        high.ConfigureHighPass(fs, kHighCutoffHz);
        lowHigh1_.Configure(low, high);
        lowHigh2_.Configure(low, high);

        midHp1_.ConfigureHighPass(fs, kLowCutoffHz);
        midHp2_.ConfigureHighPass(fs, kLowCutoffHz);
        midLp1_.ConfigureLowPass(fs, kHighCutoffHz);
        midLp2_.ConfigureLowPass(fs, kHighCutoffHz);

        ResetFilters();
    }

    void ResetFilters() noexcept {
        lowHigh1_.Reset();
        lowHigh2_.Reset();
        midHp1_.Reset();
        midHp2_.Reset();
        midLp1_.Reset();
        midLp2_.Reset();
    }

    void ResetPersistence() noexcept {
        aboveDurationUs_.fill(0ULL);
        matchedFlags_.fill(0U);
    }

    static constexpr uint32_t kFull = 1U, kLow = 2U, kMid = 4U, kHigh = 8U, kAllBands = 15U;

    // Bands nobody listens to are not computed and read as silence. Returns the bands whose filters had to
    // start afresh: they ring for a moment, so their next block must not trigger anything.
    [[nodiscard]] uint32_t SetBands(uint32_t bands) noexcept {
        const uint32_t added = bands & ~bands_ & ~kFull;
        const bool pairRunning = (bands_ & (kLow | kHigh)) != 0U;
        bands_ = bands;
        // The pair always runs together, so it is up to date unless neither was wanted before.
        if ((added & (kLow | kHigh)) != 0U && !pairRunning) { lowHigh1_.Reset(); lowHigh2_.Reset(); }
        if ((added & kMid) != 0U) { midHp1_.Reset(); midHp2_.Reset(); midLp1_.Reset(); midLp2_.Reset(); }
        return added;
    }

    [[nodiscard]] BandLevelsDbX100 ProcessMonoBlock(const float* monoSamples, size_t frameCount) noexcept {
        return Process([monoSamples](size_t i) { return static_cast<double>(monoSamples[i]); },
                       monoSamples != nullptr ? frameCount : 0U);
    }

    [[nodiscard]] BandLevelsDbX100 ProcessSilenceBlock(size_t frameCount) noexcept {
        return Process([](size_t) { return 0.0; }, frameCount);
    }

    template <typename Source>
    [[nodiscard]] BandLevelsDbX100 Process(const Source& sample, size_t frameCount) noexcept {
        BandLevelsDbX100 out{};
        if (frameCount == 0U) {
            return out;
        }
        if (configuredSampleRate_ == 0U) {
            ConfigureSampleRate(48000U);
        }
        const double invN = 1.0 / static_cast<double>(frameCount);

        if ((bands_ & kFull) != 0U) {
            double sum = 0.0;
            for (size_t i = 0U; i < frameCount; ++i) {
                const double x = sample(i);
                sum += x * x;
            }
            out.dbX100[0] = RmsSqToDbX100(sum * invN);
        }
        if ((bands_ & (kLow | kHigh)) != 0U) {
            __m128d sum = _mm_setzero_pd();
            for (size_t i = 0U; i < frameCount; ++i) {
                const __m128d y = lowHigh2_.Process(lowHigh1_.Process(_mm_set1_pd(sample(i))));
                sum = _mm_add_pd(sum, _mm_mul_pd(y, y));
            }
            alignas(16) double both[2];
            _mm_store_pd(both, sum);
            if ((bands_ & kLow) != 0U) out.dbX100[1] = RmsSqToDbX100(both[0] * invN);
            if ((bands_ & kHigh) != 0U) out.dbX100[3] = RmsSqToDbX100(both[1] * invN);
        }
        if ((bands_ & kMid) != 0U) {
            double sum = 0.0;
            for (size_t i = 0U; i < frameCount; ++i) {
                const double y = midLp2_.Process(midLp1_.Process(midHp2_.Process(midHp1_.Process(sample(i)))));
                sum += y * y;
            }
            out.dbX100[2] = RmsSqToDbX100(sum * invN);
        }
        return out;
    }

    void EvaluateConditions(
        const mask::runtime::CompiledRuleSnapshot* snap,
        const BandLevelsDbX100& levels,
        uint64_t blockDurationUs,
        bool pausedOrSuppressed,
        std::array<uint64_t, 4>& outMatchedBits
    ) noexcept {
        outMatchedBits.fill(0ULL);
        aboveBits_.fill(0ULL);
        if (snap == nullptr || pausedOrSuppressed) {
            ResetPersistence();
            return;
        }

        for (const auto& cond : snap->conditions) {
            if (cond.kind != mask::rules::ConditionKind::AudioPeak) {
                continue;
            }
            const uint16_t slot = cond.audioSensorSlot;
            if (slot >= kMaxAudioConditionSlots) {
                continue;
            }

            const size_t band = (static_cast<size_t>(cond.audioBand) < 4U)
                ? static_cast<size_t>(cond.audioBand) : 0U;
            const int32_t peakDbX100 = levels.dbX100[band];
            const int32_t threshX100 = static_cast<int32_t>(std::llround(
                static_cast<double>(cond.audioThresholdDb) * 100.0));
            const bool above = (peakDbX100 >= threshX100);

            if (!above) {
                aboveDurationUs_[slot] = 0ULL;
                matchedFlags_[slot]    = 0U;
                continue;
            }
            aboveBits_[slot >> 6U] |= (1ULL << (slot & 63U));

            if (cond.audioPersistenceMs == 0U) {
                matchedFlags_[slot] = 1U;
            } else {
                const uint64_t reqUs = static_cast<uint64_t>(cond.audioPersistenceMs) * 1000ULL;
                aboveDurationUs_[slot] += blockDurationUs;
                if (aboveDurationUs_[slot] >= reqUs) {
                    matchedFlags_[slot] = 1U;
                }
            }

            if (matchedFlags_[slot] != 0U) {
                outMatchedBits[slot >> 6U] |= (1ULL << (slot & 63U));
            }
        }
    }

    // Conditions whose band was loud enough in the last block, whether or not it lasted long enough yet.
    [[nodiscard]] const std::array<uint64_t, 4>& AboveBits() const noexcept { return aboveBits_; }

private:
    [[nodiscard]] static int32_t RmsSqToDbX100(double meanSq) noexcept {
        if (!(meanSq > 1.0e-12)) {
            return kSilenceFloorDbX100;
        }
        const double rms = std::sqrt(meanSq);
        double db        = 20.0 * std::log10(rms);
        if (!std::isfinite(db) || db < kSilenceFloorDb) {
            db = kSilenceFloorDb;
        } else if (db > 6.0) {
            db = 6.0;
        }
        return static_cast<int32_t>(std::llround(db * 100.0));
    }

    uint32_t configuredSampleRate_{0U};

    uint32_t bands_{kAllBands};

    BiquadPair lowHigh1_{}, lowHigh2_{};
    BiquadFilter midHp1_{}, midHp2_{}, midLp1_{}, midLp2_{};

    std::array<uint64_t, 4> aboveBits_{};
    std::array<uint64_t, kMaxAudioConditionSlots> aboveDurationUs_{};
    std::array<uint8_t,  kMaxAudioConditionSlots> matchedFlags_{};
};

// =====================================================================================
//  Sample Format Conversion (IEEE Float32, PCM 16-bit, PCM 24-bit, PCM 32-bit -> Mono)
// =====================================================================================

enum class PcmSampleFormat : uint8_t {
    Unsupported = 0,
    Float32     = 1,
    Int16       = 2,
    Int24       = 3,
    Int32       = 4
};

[[nodiscard]] PcmSampleFormat ClassifyWaveFormat(const WAVEFORMATEX* wfx) noexcept {
    if (wfx == nullptr || wfx->nChannels == 0U || wfx->nSamplesPerSec == 0U) {
        return PcmSampleFormat::Unsupported;
    }

    if (wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wfx->wBitsPerSample == 32U) {
        return PcmSampleFormat::Float32;
    }
    if (wfx->wFormatTag == WAVE_FORMAT_PCM) {
        if (wfx->wBitsPerSample == 16U) return PcmSampleFormat::Int16;
        if (wfx->wBitsPerSample == 24U) return PcmSampleFormat::Int24;
        if (wfx->wBitsPerSample == 32U) return PcmSampleFormat::Int32;
        return PcmSampleFormat::Unsupported;
    }
    if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        wfx->cbSize >= (sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfx);
        if (IsEqualGUID(ext->SubFormat, kSubFormatIeeeFloat) && wfx->wBitsPerSample == 32U) {
            return PcmSampleFormat::Float32;
        }
        if (IsEqualGUID(ext->SubFormat, kSubFormatPcm)) {
            if (wfx->wBitsPerSample == 16U) return PcmSampleFormat::Int16;
            if (wfx->wBitsPerSample == 24U) return PcmSampleFormat::Int24;
            if (wfx->wBitsPerSample == 32U) return PcmSampleFormat::Int32;
        }
    }
    return PcmSampleFormat::Unsupported;
}

// Where the bass-effects channel (the ".1") sits in a frame, or kNoLfe.
constexpr uint16_t kNoLfe = 0xFFFFU;
[[nodiscard]] uint16_t LfeChannelOf(const WAVEFORMATEX* wfx) noexcept {
    if (wfx == nullptr || wfx->nChannels <= 2U || wfx->wFormatTag != WAVE_FORMAT_EXTENSIBLE ||
        wfx->cbSize < (sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))) return kNoLfe;
    const DWORD mask = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfx)->dwChannelMask;
    if ((mask & SPEAKER_LOW_FREQUENCY) == 0U) return kNoLfe;
    const auto index = static_cast<uint16_t>(std::popcount(static_cast<uint32_t>(mask & (SPEAKER_LOW_FREQUENCY - 1U))));
    return index < wfx->nChannels ? index : kNoLfe;
}

// `lfe` is left out: its rumble would drown, and its silence would water down, what the other speakers play.
void DownmixFramesToMonoFloat(
    const uint8_t* rawData,
    uint32_t frames,
    uint16_t channels,
    PcmSampleFormat fmt,
    std::vector<float>& outMono,
    uint16_t lfe = kNoLfe
) noexcept {
    if (rawData == nullptr || frames == 0U || channels == 0U || fmt == PcmSampleFormat::Unsupported) {
        outMono.clear();
        return;
    }
    outMono.resize(frames);
    const float invCh = 1.0f / static_cast<float>(lfe < channels && channels > 1U ? channels - 1U : channels);

    switch (fmt) {
        case PcmSampleFormat::Float32: {
            const auto* src = reinterpret_cast<const float*>(rawData);
            if (channels == 2U) { // what nearly every device uses
                const __m128 half = _mm_set1_ps(0.5f);
                const __m128 inf  = _mm_castsi128_ps(_mm_set1_epi32(0x7F800000));
                const auto finite = [&](__m128 v) { // infinities and NaNs count as silence
                    return _mm_and_ps(v, _mm_cmplt_ps(_mm_and_ps(v, _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF))), inf));
                };
                uint32_t f = 0U;
                for (; f + 4U <= frames; f += 4U) {
                    const __m128 a = finite(_mm_loadu_ps(src + static_cast<size_t>(f) * 2U));
                    const __m128 b = finite(_mm_loadu_ps(src + static_cast<size_t>(f) * 2U + 4U));
                    const __m128 left = _mm_shuffle_ps(a, b, _MM_SHUFFLE(2, 0, 2, 0));
                    const __m128 right = _mm_shuffle_ps(a, b, _MM_SHUFFLE(3, 1, 3, 1));
                    _mm_storeu_ps(outMono.data() + f, _mm_mul_ps(_mm_add_ps(left, right), half));
                }
                for (; f < frames; ++f) {
                    const float l = src[static_cast<size_t>(f) * 2U], r = src[static_cast<size_t>(f) * 2U + 1U];
                    outMono[f] = ((std::isfinite(l) ? l : 0.0f) + (std::isfinite(r) ? r : 0.0f)) * 0.5f;
                }
                break;
            }
            for (uint32_t f = 0U; f < frames; ++f) {
                double sum = 0.0;
                const size_t base = static_cast<size_t>(f) * channels;
                for (uint16_t ch = 0U; ch < channels; ++ch) {
                    if (ch == lfe) continue;
                    const float s = src[base + ch];
                    sum += std::isfinite(s) ? static_cast<double>(s) : 0.0;
                }
                outMono[f] = static_cast<float>(sum * static_cast<double>(invCh));
            }
            break;
        }

        case PcmSampleFormat::Int16: {
            const auto* src = reinterpret_cast<const int16_t*>(rawData);
            constexpr double kScale16 = 1.0 / 32768.0;
            for (uint32_t f = 0U; f < frames; ++f) {
                double sum = 0.0;
                const size_t base = static_cast<size_t>(f) * channels;
                for (uint16_t ch = 0U; ch < channels; ++ch) {
                    if (ch == lfe) continue;
                    sum += static_cast<double>(src[base + ch]) * kScale16;
                }
                outMono[f] = static_cast<float>(sum * static_cast<double>(invCh));
            }
            break;
        }

        case PcmSampleFormat::Int24: {
            constexpr double kScale24 = 1.0 / 8388608.0;
            for (uint32_t f = 0U; f < frames; ++f) {
                double sum = 0.0;
                const size_t base = static_cast<size_t>(f) * channels * 3U;
                for (uint16_t ch = 0U; ch < channels; ++ch) {
                    if (ch == lfe) continue;
                    const size_t off = base + static_cast<size_t>(ch) * 3U;
                    int32_t v = static_cast<int32_t>(rawData[off]) |
                                (static_cast<int32_t>(rawData[off + 1U]) << 8) |
                                (static_cast<int32_t>(static_cast<int8_t>(rawData[off + 2U])) << 16);
                    sum += static_cast<double>(v) * kScale24;
                }
                outMono[f] = static_cast<float>(sum * static_cast<double>(invCh));
            }
            break;
        }

        case PcmSampleFormat::Int32: {
            const auto* src = reinterpret_cast<const int32_t*>(rawData);
            constexpr double kScale32 = 1.0 / 2147483648.0;
            for (uint32_t f = 0U; f < frames; ++f) {
                double sum = 0.0;
                const size_t base = static_cast<size_t>(f) * channels;
                for (uint16_t ch = 0U; ch < channels; ++ch) {
                    if (ch == lfe) continue;
                    sum += static_cast<double>(src[base + ch]) * kScale32;
                }
                outMono[f] = static_cast<float>(sum * static_cast<double>(invCh));
            }
            break;
        }

        default:
            outMono.assign(frames, 0.0f);
            break;
    }
}

// =====================================================================================
//  WASAPI Loopback Client (Render Endpoint Loopback Capture)
// =====================================================================================

class WasapiLoopbackCapture {
public:
    WasapiLoopbackCapture() noexcept = default;
    ~WasapiLoopbackCapture() noexcept { Shutdown(); }

    WasapiLoopbackCapture(const WasapiLoopbackCapture&) = delete;
    WasapiLoopbackCapture& operator=(const WasapiLoopbackCapture&) = delete;

    void Shutdown() noexcept {
        if (started_ && audioClient_ != nullptr) {
            (void)audioClient_->Stop();
        }
        started_            = false;
        usingEventCallback_ = false;
        SafeRelease(captureClient_);
        SafeRelease(audioClient_);
        if (audioEvent_ != nullptr) {
            (void)CloseHandle(audioEvent_);
            audioEvent_ = nullptr;
        }
        SafeRelease(device_);
        SafeRelease(enumerator_);
        sampleRateHz_ = 0U;
        channels_     = 0U;
        format_       = PcmSampleFormat::Unsupported;
    }

    [[nodiscard]] bool IsReady() const noexcept {
        return started_ && audioClient_ != nullptr && captureClient_ != nullptr;
    }

    [[nodiscard]] uint32_t SampleRateHz() const noexcept { return sampleRateHz_; }
    [[nodiscard]] uint16_t Channels() const noexcept { return channels_; }
    [[nodiscard]] PcmSampleFormat Format() const noexcept { return format_; }
    [[nodiscard]] HANDLE EventHandle() const noexcept { return usingEventCallback_ ? audioEvent_ : nullptr; }

    [[nodiscard]] bool EnsureStarted(uint64_t nowUs) noexcept {
        if (IsReady()) {
            return true;
        }
        if (nowUs < retryAfterUs_) {
            return false;
        }

        Shutdown();

        HRESULT hr = CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator),
            reinterpret_cast<void**>(&enumerator_)
        );
        if (FAILED(hr) || enumerator_ == nullptr) {
            Shutdown();
            retryAfterUs_ = nowUs + kWasapiRetryUs;
            return false;
        }

        hr = enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &device_);
        if (FAILED(hr) || device_ == nullptr) {
            Shutdown();
            retryAfterUs_ = nowUs + kWasapiRetryUs;
            return false;
        }

        hr = device_->Activate(
            __uuidof(IAudioClient),
            CLSCTX_ALL,
            nullptr,
            reinterpret_cast<void**>(&audioClient_)
        );
        if (FAILED(hr) || audioClient_ == nullptr) {
            Shutdown();
            retryAfterUs_ = nowUs + kWasapiRetryUs;
            return false;
        }

        WAVEFORMATEX* pwfx = nullptr;
        hr = audioClient_->GetMixFormat(&pwfx);
        if (FAILED(hr) || pwfx == nullptr) {
            if (pwfx != nullptr) CoTaskMemFree(pwfx);
            Shutdown();
            retryAfterUs_ = nowUs + kWasapiRetryUs;
            return false;
        }

        const PcmSampleFormat fmt = ClassifyWaveFormat(pwfx);
        const uint32_t sr         = pwfx->nSamplesPerSec;
        const uint16_t ch         = pwfx->nChannels;
        lfe_                      = LfeChannelOf(pwfx);

        if (fmt == PcmSampleFormat::Unsupported) {
            CoTaskMemFree(pwfx);
            Shutdown();
            retryAfterUs_ = nowUs + kWasapiRetryUs;
            return false;
        }

        // 20 ms buffer in 100-ns units; standard IAudioClient::Initialize supports
        // shared-mode loopback + EVENTCALLBACK (unlike IAudioClient3::InitializeSharedAudioStream).
        constexpr REFERENCE_TIME kRequestedDuration = 200'000LL;
        bool usingEventCallback = false;

        audioEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (audioEvent_ != nullptr) {
            hr = audioClient_->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                kRequestedDuration,
                0,
                pwfx,
                nullptr
            );
            if (SUCCEEDED(hr)) {
                hr = audioClient_->SetEventHandle(audioEvent_);
                if (SUCCEEDED(hr)) {
                    usingEventCallback = true;
                }
            }
            if (!usingEventCallback) {
                // Re-activate a fresh IAudioClient before falling back so the failed
                // EVENTCALLBACK attempt cannot leave the object in an initialized state.
                SafeRelease(audioClient_);
                (void)CloseHandle(audioEvent_);
                audioEvent_ = nullptr;
                hr = device_->Activate(
                    __uuidof(IAudioClient),
                    CLSCTX_ALL,
                    nullptr,
                    reinterpret_cast<void**>(&audioClient_)
                );
                if (FAILED(hr) || audioClient_ == nullptr) {
                    CoTaskMemFree(pwfx);
                    Shutdown();
                    retryAfterUs_ = nowUs + kWasapiRetryUs;
                    return false;
                }
            }
        }

        if (!usingEventCallback) {
            hr = audioClient_->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_LOOPBACK,
                kRequestedDuration,
                0,
                pwfx,
                nullptr
            );
        }
        CoTaskMemFree(pwfx);

        if (FAILED(hr)) {
            Shutdown();
            retryAfterUs_ = nowUs + kWasapiRetryUs;
            return false;
        }

        hr = audioClient_->GetService(
            __uuidof(IAudioCaptureClient),
            reinterpret_cast<void**>(&captureClient_)
        );
        if (FAILED(hr) || captureClient_ == nullptr) {
            Shutdown();
            retryAfterUs_ = nowUs + kWasapiRetryUs;
            return false;
        }

        hr = audioClient_->Start();
        if (FAILED(hr)) {
            Shutdown();
            retryAfterUs_ = nowUs + kWasapiRetryUs;
            return false;
        }

        sampleRateHz_       = sr;
        channels_           = ch;
        format_             = fmt;
        usingEventCallback_ = usingEventCallback;
        started_            = true;
        return true;
    }

    // True once Windows plays through another default device than the one being listened to. Without
    // this the old one keeps capturing silence for as long as it stays plugged in.
    [[nodiscard]] bool DefaultDeviceChanged() const noexcept {
        if (!IsReady()) return false;
        IMMDevice* now = nullptr;
        if (FAILED(enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &now)) || now == nullptr) {
            SafeRelease(now);
            return false;
        }
        LPWSTR nowId = nullptr;
        LPWSTR ourId = nullptr;
        const bool changed = SUCCEEDED(now->GetId(&nowId)) && SUCCEEDED(device_->GetId(&ourId)) &&
                             nowId != nullptr && ourId != nullptr && wcscmp(nowId, ourId) != 0;
        CoTaskMemFree(nowId);
        CoTaskMemFree(ourId);
        SafeRelease(now);
        return changed;
    }

    enum class DrainStatus : uint8_t {
        GotAudio      = 0,
        NoPackets     = 1,
        DeviceLost    = 2
    };

    template <typename Callback>
    [[nodiscard]] DrainStatus DrainPackets(
        std::vector<float>& scratchMono,
        Callback&& onBlock
    ) noexcept {
        if (!IsReady()) {
            return DrainStatus::DeviceLost;
        }

        bool gotAny = false;
        UINT32 packetFrames = 0U;
        for (;;) {
            HRESULT hr = captureClient_->GetNextPacketSize(&packetFrames);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED ||
                hr == AUDCLNT_E_SERVICE_NOT_RUNNING ||
                FAILED(hr)) {
                Shutdown();
                retryAfterUs_ = QueryMonotonicUs() + kWasapiRetryUs;
                return DrainStatus::DeviceLost;
            }
            if (packetFrames == 0U) {
                break;
            }

            BYTE* pData        = nullptr;
            UINT32 numFrames   = 0U;
            DWORD flags        = 0U;
            hr = captureClient_->GetBuffer(&pData, &numFrames, &flags, nullptr, nullptr);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED ||
                hr == AUDCLNT_E_SERVICE_NOT_RUNNING ||
                FAILED(hr)) {
                Shutdown();
                retryAfterUs_ = QueryMonotonicUs() + kWasapiRetryUs;
                return DrainStatus::DeviceLost;
            }

            if (numFrames > 0U) {
                gotAny = true;
                const bool isSilent = ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0U) || (pData == nullptr);
                if (!isSilent) {
                    DownmixFramesToMonoFloat(pData, numFrames, channels_, format_, scratchMono, lfe_);
                }
                onBlock(isSilent ? nullptr : scratchMono.data(), numFrames, isSilent);
            }

            hr = captureClient_->ReleaseBuffer(numFrames);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED ||
                hr == AUDCLNT_E_SERVICE_NOT_RUNNING ||
                FAILED(hr)) {
                Shutdown();
                retryAfterUs_ = QueryMonotonicUs() + kWasapiRetryUs;
                return DrainStatus::DeviceLost;
            }
        }

        return gotAny ? DrainStatus::GotAudio : DrainStatus::NoPackets;
    }

private:
    IMMDeviceEnumerator* enumerator_{nullptr};
    IMMDevice*           device_{nullptr};
    IAudioClient*        audioClient_{nullptr};
    IAudioCaptureClient* captureClient_{nullptr};
    HANDLE               audioEvent_{nullptr};
    uint32_t             sampleRateHz_{0U};
    uint16_t             channels_{0U};
    uint16_t             lfe_{kNoLfe};
    PcmSampleFormat      format_{PcmSampleFormat::Unsupported};
    uint64_t             retryAfterUs_{0ULL};
    bool                 usingEventCallback_{false};
    bool                 started_{false};
};

} // namespace

// =====================================================================================
//  AudioTriggerEngine Lifecycle & Public Control API
// =====================================================================================

AudioTriggerEngine::AudioTriggerEngine(mask::core::EngineSharedState& sharedState) noexcept
    : sharedState_(sharedState) {
    wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

AudioTriggerEngine::~AudioTriggerEngine() noexcept {
    Stop();
    if (wakeEvent_ != nullptr) {
        CloseHandle(wakeEvent_);
        wakeEvent_ = nullptr;
    }
}

void AudioTriggerEngine::Start() {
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
        &AudioTriggerEngine::WorkerThreadProc,
        this,
        0,
        nullptr
    );
    ReleaseSRWLockExclusive(&lifecycleLock_);
}

void AudioTriggerEngine::Stop() noexcept {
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

void AudioTriggerEngine::SetSnapshotHolder(mask::runtime::CompiledSnapshotHolder* holder) noexcept {
    snapshotHolder_.store(holder, std::memory_order_release);
    SignalWake();
}

void AudioTriggerEngine::NotifySnapshotUpdated() noexcept {
    SignalWake();
}

void AudioTriggerEngine::SetPreviewActive(bool active) noexcept {
    previewActive_.store(active, std::memory_order_release);
    SignalWake();
}

void AudioTriggerEngine::ResetState() noexcept {
    resetRequested_.store(true, std::memory_order_release);
    SignalWake();
}

AudioMeterSnapshot AudioTriggerEngine::GetMeterSnapshot() const noexcept {
    AudioMeterSnapshot local{};
    uint64_t seq0 = 0ULL;
    uint64_t seq1 = 0ULL;
    do {
        seq0 = meterSeq_.load(std::memory_order_acquire);
        if ((seq0 & 1ULL) != 0ULL) {
            _mm_pause();
            continue;
        }
        std::atomic_signal_fence(std::memory_order_acq_rel);
        local = meterSnapshot_;
        std::atomic_signal_fence(std::memory_order_acq_rel);
        seq1 = meterSeq_.load(std::memory_order_acquire);
    } while (seq0 != seq1);
    return local;
}

bool AudioTriggerEngine::IsAudioConditionMatched(
    uint64_t snapshotGen,
    uint16_t audioSensorSlot
) const noexcept {
    if (snapshotGen == 0ULL ||
        audioSensorSlot >= kMaxAudioConditionSlots ||
        matchedGen_.load(std::memory_order_acquire) != snapshotGen) {
        return false;
    }
    const uint64_t bits = matchedBits_[audioSensorSlot >> 6U].load(std::memory_order_acquire);
    return ((bits >> (audioSensorSlot & 63U)) & 1ULL) != 0ULL &&
           matchedGen_.load(std::memory_order_relaxed) == snapshotGen;
}

void AudioTriggerEngine::SignalWake() noexcept {
    if (wakeEvent_ != nullptr) {
        SetEvent(wakeEvent_);
    }
}

void AudioTriggerEngine::PublishMeterSnapshot(const AudioMeterSnapshot& snap) noexcept {
    const uint64_t seq = meterSeq_.load(std::memory_order_relaxed);
    meterSeq_.store(seq + 1ULL, std::memory_order_release);
    std::atomic_signal_fence(std::memory_order_acq_rel);
    meterSnapshot_ = snap;
    std::atomic_signal_fence(std::memory_order_acq_rel);
    meterSeq_.store(seq + 2ULL, std::memory_order_release);
}

void AudioTriggerEngine::PublishMatchedBits(
    uint64_t snapshotGen,
    const std::array<uint64_t, 4>& bits
) noexcept {
    // The bits only mean something for one workspace. While they are swapped for another one's, no generation
    // is valid. Each bit is stored with release, so a reader that sees a new bit also sees the generation
    // taken away when it looks again, and answers no.
    if (matchedGen_.load(std::memory_order_relaxed) != snapshotGen) {
        matchedGen_.store(0ULL, std::memory_order_relaxed);
    }
    for (size_t w = 0U; w < 4U; ++w) {
        matchedBits_[w].store(bits[w], std::memory_order_release);
    }
    matchedGen_.store(snapshotGen, std::memory_order_release);
}

void AudioTriggerEngine::ClearPublishedAudioState() noexcept {
    for (auto& peak : sharedState_.audioPeakDbX100) {
        peak.store(kSilenceFloorDbX100, std::memory_order_release);
    }
    PublishMatchedBits(0ULL, {});
    PublishMeterSnapshot(AudioMeterSnapshot{});
}

DWORD WINAPI AudioTriggerEngine::WorkerThreadProc(LPVOID param) noexcept {
    (void)SetThreadDescription(GetCurrentThread(), L"Mask audio");
    auto* self = static_cast<AudioTriggerEngine*>(param);
    if (self != nullptr) {
        self->WorkerLoop();
    }
    return 0;
}

// =====================================================================================
//  Worker Thread Loop (COINIT_MULTITHREADED + WASAPI Loopback + 0% CPU Idle Park)
// =====================================================================================

void AudioTriggerEngine::WorkerLoop() noexcept {
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInited = SUCCEEDED(comHr);
    // Fading filters end in denormal numbers, which are very slow to compute with: treat them as zero.
    _mm_setcsr(_mm_getcsr() | 0x8040U);

    {
        WasapiLoopbackCapture loopback{};
        auto dspPtr = std::make_unique<AudioDspPipeline>();
        if (!dspPtr) {
            if (comInited) {
                CoUninitialize();
            }
            return;
        }
        auto& dsp = *dspPtr;

        std::vector<float> scratchMono{};
        scratchMono.reserve(4096U);

        mask::runtime::CompiledSnapshotHolder* observedHolder = nullptr;
        std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> localSnapshot{};
        uint64_t observedSnapshotGen = 0ULL;

        std::array<uint64_t, 4> prevPublishedMatched{};
        std::array<uint64_t, 4> prevAbove{};
        bool hasPublishedMatched = false;
        uint32_t freshBands      = 0U;
        uint64_t lastPacketUs    = 0ULL;
        uint64_t deviceCheckedUs = 0ULL;
        AudioDspPipeline::BandLevelsDbX100 latestLevels{};

        DWORD mmcssTask     = 0U;
        HANDLE mmcssHandle  = nullptr;
        bool threadElevated = false;
        auto setAudioThreadPriority = [&](bool active) noexcept {
            if (active == threadElevated) {
                return;
            }
            if (active) { // high, because this thread runs the engine's reaction itself (EngineBorrow)
                (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
                mmcssTask   = 0U;
                mmcssHandle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcssTask);
                threadElevated = true;
            } else {
                if (mmcssHandle != nullptr) {
                    (void)AvRevertMmThreadCharacteristics(mmcssHandle);
                    mmcssHandle = nullptr;
                    mmcssTask   = 0U;
                }
                (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
                threadElevated = false;
            }
        };

        while (!stopRequested_.load(std::memory_order_acquire)) {
            mask::runtime::CompiledSnapshotHolder* holder = snapshotHolder_.load(std::memory_order_acquire);
            if (holder != observedHolder) {
                observedHolder      = holder;
                observedSnapshotGen = 0ULL;
                localSnapshot.reset();
                dsp.ResetPersistence();
                prevPublishedMatched.fill(0ULL);
                hasPublishedMatched = false;
            }
            if (holder != nullptr) {
                const uint64_t pubGen = holder->PublishedGeneration();
                if (pubGen != observedSnapshotGen) {
                    localSnapshot       = holder->AcquireSnapshot();
                    observedSnapshotGen = (localSnapshot != nullptr) ? localSnapshot->generation : pubGen;
                    dsp.ResetPersistence();
                    prevPublishedMatched.fill(0ULL);
                    hasPublishedMatched = false;
                }
            }

            if (resetRequested_.exchange(false, std::memory_order_acq_rel)) {
                dsp.ResetFilters();
                dsp.ResetPersistence();
                latestLevels = AudioDspPipeline::BandLevelsDbX100{};
                ClearPublishedAudioState();
                prevPublishedMatched.fill(0ULL);
                hasPublishedMatched = false;
            }

            const bool previewOn  = previewActive_.load(std::memory_order_acquire);
            const bool paused     = sharedState_.automationPaused.load(std::memory_order_acquire) ||
                                    !sharedState_.engineRunning.load(std::memory_order_acquire);
            const bool suppressed = sharedState_.suppressTriggers.load(std::memory_order_acquire);

            uint32_t bands = 0U; // the ones some condition listens to
            if (localSnapshot != nullptr) {
                for (const auto& cond : localSnapshot->conditions) {
                    if (cond.kind == mask::rules::ConditionKind::AudioPeak) {
                        const size_t b = static_cast<size_t>(cond.audioBand);
                        bands |= 1U << (b < 4U ? b : 0U);
                    }
                }
            }
            const bool anyAudioPeakEnabled = bands != 0U;

            // Completely park at 0% CPU whenever zero AudioPeak conditions exist AND preview is off
            if ((!anyAudioPeakEnabled && !previewOn) || (paused && !previewOn)) {
                loopback.Shutdown();
                setAudioThreadPriority(false);
                dsp.ResetFilters();
                dsp.ResetPersistence();
                latestLevels = AudioDspPipeline::BandLevelsDbX100{};
                ClearPublishedAudioState();
                prevPublishedMatched.fill(0ULL);
                hasPublishedMatched = false;
                lastPacketUs        = 0ULL;
                WaitForSingleObject(wakeEvent_, INFINITE);
                continue;
            }

            const uint64_t nowUs = QueryMonotonicUs();
            if (nowUs - deviceCheckedUs >= kDefaultDeviceCheckUs) {
                deviceCheckedUs = nowUs;
                if (loopback.DefaultDeviceChanged()) {
                    loopback.Shutdown();
                    dsp.ResetFilters();
                }
            }
            if (!loopback.EnsureStarted(nowUs)) {
                setAudioThreadPriority(false);
                ClearPublishedAudioState();
                WaitForSingleObject(wakeEvent_, 200U);
                continue;
            }

            setAudioThreadPriority(true);
            dsp.ConfigureSampleRate(loopback.SampleRateHz());
            freshBands |= dsp.SetBands(previewOn ? AudioDspPipeline::kAllBands : bands);
            const uint64_t tStartUs = QueryMonotonicUs();
            bool processedBlock = false;
            std::array<uint64_t, 4> matchedBits{};
            const uint64_t gen = (localSnapshot != nullptr) ? localSnapshot->generation : 0ULL;

            // Every block is told to the engine on its own, before the next one is looked at: a short sound in
            // the first of two blocks is neither late nor lost. The engine only needs waking when a condition
            // starts or stops being loud enough, or has lasted; it times the rest itself.
            const auto publishBlock = [&](uint64_t durationUs) noexcept {
                const mask::input::EngineBorrow borrow; // the reaction runs right here if the engine is parked
                for (size_t b = 0U; b < 4U; ++b) {
                    if ((freshBands & (1U << b)) != 0U) latestLevels.dbX100[b] = kSilenceFloorDbX100;
                    sharedState_.audioPeakDbX100[b].store(latestLevels.dbX100[b], std::memory_order_release);
                }
                freshBands = 0U;
                dsp.EvaluateConditions(localSnapshot.get(), latestLevels, durationUs, paused || suppressed, matchedBits);
                if (!hasPublishedMatched || matchedBits != prevPublishedMatched || dsp.AboveBits() != prevAbove) {
                    PublishMatchedBits(gen, matchedBits);
                    prevPublishedMatched = matchedBits;
                    prevAbove            = dsp.AboveBits();
                    hasPublishedMatched  = true;
                    mask::input::WakeEngine();
                }
            };

            const auto status = loopback.DrainPackets(
                scratchMono,
                [&](const float* monoData, uint32_t frames, bool isSilent) noexcept {
                    processedBlock = true;
                    lastPacketUs   = QueryMonotonicUs();

                    latestLevels = isSilent
                        ? dsp.ProcessSilenceBlock(frames)
                        : dsp.ProcessMonoBlock(monoData, frames);

                    publishBlock((static_cast<uint64_t>(frames) * 1'000'000ULL) /
                                 (std::max<uint32_t>)(1U, loopback.SampleRateHz()));
                }
            );

            if (status == WasapiLoopbackCapture::DrainStatus::DeviceLost) {
                setAudioThreadPriority(false);
                ClearPublishedAudioState();
                WaitForSingleObject(wakeEvent_, 100U);
                continue;
            }

            if (!processedBlock) {
                if (lastPacketUs == 0ULL) {
                    lastPacketUs = nowUs;
                } else if ((nowUs - lastPacketUs) >= kSilentDecayUs) {
                    const uint32_t sr         = (std::max<uint32_t>)(8000U, loopback.SampleRateHz());
                    // Nothing is playing, so nothing arrives: account for all the time since the last look.
                    const uint64_t silentUs   = (std::min)(nowUs - lastPacketUs, kMaxSilentStepUs);
                    const size_t silentFrames = static_cast<size_t>(sr * silentUs / 1'000'000ULL);
                    latestLevels              = dsp.ProcessSilenceBlock(silentFrames);
                    publishBlock(silentUs);
                    processedBlock = true;
                    lastPacketUs   = nowUs;
                }
            }

            if (processedBlock) {
                if (previewOn) {
                    const uint64_t elapsedUs = QueryMonotonicUs() - tStartUs;
                    AudioMeterSnapshot meter{};
                    for (size_t b = 0U; b < 4U; ++b) {
                        meter.bandDbX100[b]           = latestLevels.dbX100[b];
                        meter.matchedConditionBits[b] = matchedBits[b];
                    }
                    meter.snapshotGen   = gen;
                    meter.sampleRateHz  = loopback.SampleRateHz();
                    meter.channels      = loopback.Channels();
                    meter.lastBlockUs   = static_cast<uint32_t>((std::min<uint64_t>)(999'999ULL, elapsedUs));
                    meter.usingLoopback = true;
                    meter.active        = true;
                    PublishMeterSnapshot(meter);
                }
            }

            HANDLE const audioEvent = loopback.EventHandle();
            if (wakeEvent_ != nullptr && audioEvent != nullptr) {
                const HANDLE waitHandles[2] = { wakeEvent_, audioEvent };
                (void)WaitForMultipleObjects(2U, waitHandles, FALSE, 25U);
            } else if (wakeEvent_ != nullptr) {
                (void)WaitForSingleObject(wakeEvent_, 10U);
            } else if (audioEvent != nullptr) {
                (void)WaitForSingleObject(audioEvent, 25U);
            } else {
                Sleep(10U);
            }
        }

        loopback.Shutdown();
        setAudioThreadPriority(false);
        ClearPublishedAudioState();
    }

    if (comInited) {
        CoUninitialize();
    }
}

// =====================================================================================
//  Deterministic Offline DSP + Persistence Self-Test
// =====================================================================================

bool AudioTriggerEngine::RunAudioTriggerSelfTest() noexcept {
    using namespace mask::rules;
    using namespace mask::runtime;
    using namespace mask::core;

    constexpr uint32_t kSampleRate = 48000U;
    constexpr size_t   kBlockFrames = 480U; // 10 ms at 48 kHz (exact integer periods for 100 Hz, 1 kHz, 8 kHz)
    constexpr uint64_t kBlockDurUs  = 10'000ULL;

    auto genSineBlock = [](
        std::vector<float>& outMono,
        double freqHz,
        double targetRmsDb,
        size_t frames,
        uint32_t sr,
        size_t sampleOffset
    ) {
        outMono.resize(frames);
        const double rmsAmp  = std::pow(10.0, targetRmsDb / 20.0);
        const double peakAmp = rmsAmp * 1.4142135623730951; // sqrt(2)
        const double w       = (2.0 * kPi * freqHz) / static_cast<double>(sr);
        for (size_t i = 0U; i < frames; ++i) {
            outMono[i] = static_cast<float>(peakAmp * std::sin(w * static_cast<double>(sampleOffset + i)));
        }
    };

    auto sharedPtr = std::make_unique<EngineSharedState>();
    auto dspPtr    = std::make_unique<AudioDspPipeline>();
    if (!sharedPtr || !dspPtr) {
        return false;
    }
    auto& shared = *sharedPtr;
    auto& dsp    = *dspPtr;
    dsp.ConfigureSampleRate(kSampleRate);

    // Build compiled snapshot with 4 AudioPeak conditions:
    //  slot 0: Low (<250 Hz),  thresh = -12.0 dB, persistence = 30 ms
    //  slot 1: Mid (250-4k),   thresh = -12.0 dB, persistence = 20 ms
    //  slot 2: High (>4k Hz),  thresh = -12.0 dB, persistence = 0 ms
    //  slot 3: Full,           thresh = -10.0 dB, persistence = 30 ms
    RuleProfile prof{};
    prof.EnsureBaseLayer();

    auto makeAudioRule = [](AudioBand band, float threshDb, uint32_t persistMs) {
        RuleChain r = CreateRuleFromTemplate(TemplateKind::BlankChain);
        r.enabled = true;
        r.trigger.type = TriggerType::AlwaysActive;
        r.trigger.mode = TriggerMode::AlwaysActive;
        ConditionNode c{};
        c.kind = ConditionKind::AudioPeak;
        c.audioPeak.band = band;
        c.audioPeak.thresholdDb = threshDb;
        c.audioPeak.persistenceMs = persistMs;
        r.conditions.nodes.push_back(c);
        return r;
    };

    prof.rules = {
        makeAudioRule(AudioBand::Low,  -12.0f, 30U),
        makeAudioRule(AudioBand::Mid,  -12.0f, 20U),
        makeAudioRule(AudioBand::High, -12.0f, 0U),
        makeAudioRule(AudioBand::Full, -10.0f, 30U)
    };

    const auto snap = RuleCompiler::Compile(prof, 77ULL);
    if (!snap || snap->conditions.size() != 4U) {
        return false;
    }

    std::vector<float> mono{};
    std::array<uint64_t, 4> matchedBits{};

    // 1. Silence test: must read -9600 (-96.00 dBFS) across all 4 bands & trigger nothing
    {
        mono.assign(kBlockFrames, 0.0f);
        const auto lvl = dsp.ProcessMonoBlock(mono.data(), mono.size());
        for (int b = 0; b < 4; ++b) {
            if (lvl.dbX100[b] != kSilenceFloorDbX100) {
                return false;
            }
            shared.audioPeakDbX100[b].store(lvl.dbX100[b], std::memory_order_release);
        }
        dsp.EvaluateConditions(snap.get(), lvl, kBlockDurUs, false, matchedBits);
        if (matchedBits[0] != 0ULL) {
            return false;
        }
    }

    // 2. Low 100 Hz bass spike (-6.00 dBFS RMS) across 3 blocks (30 ms total) -> tests persistenceMs=30 & Low isolation
    {
        dsp.ResetFilters();
        dsp.ResetPersistence();
        AudioDspPipeline::BandLevelsDbX100 steadyLvl{};
        for (size_t blk = 0U; blk < 3U; ++blk) {
            genSineBlock(mono, 100.0, -6.0, kBlockFrames, kSampleRate, blk * kBlockFrames);
            steadyLvl = dsp.ProcessMonoBlock(mono.data(), mono.size());
            dsp.EvaluateConditions(snap.get(), steadyLvl, kBlockDurUs, false, matchedBits);

            if (blk < 2U) {
                // Before 30 ms -> Low (slot 0) and Full (slot 3) MUST NOT have matched yet!
                if ((matchedBits[0] & ((1ULL << 0U) | (1ULL << 3U))) != 0ULL) {
                    return false;
                }
            }
        }

        // After 30 ms: slot 0 (Low) & slot 3 (Full) MUST match; slot 1 (Mid) & slot 2 (High) MUST NOT!
        if ((matchedBits[0] & (1ULL << 0U)) == 0ULL ||
            (matchedBits[0] & (1ULL << 3U)) == 0ULL ||
            (matchedBits[0] & (1ULL << 1U)) != 0ULL ||
            (matchedBits[0] & (1ULL << 2U)) != 0ULL) {
            return false;
        }
        // Verify exact dBFS levels & isolation: Full ~ -600, Low ~ -610, Mid < -3000, High < -7000
        if (steadyLvl.dbX100[0] < -650 || steadyLvl.dbX100[0] > -550 ||
            steadyLvl.dbX100[1] < -700 || steadyLvl.dbX100[1] > -550 ||
            steadyLvl.dbX100[2] > -3000 ||
            steadyLvl.dbX100[3] > -7000) {
            return false;
        }
        for (size_t b = 0U; b < 4U; ++b) {
            shared.audioPeakDbX100[b].store(steadyLvl.dbX100[b], std::memory_order_release);
        }
        if (shared.audioPeakDbX100[1].load(std::memory_order_acquire) != steadyLvl.dbX100[1]) {
            return false;
        }
    }

    // 3. Silence drop + Persistence gating interruption check (loud 10ms -> silence 10ms -> loud 10ms -> MUST NOT match)
    {
        genSineBlock(mono, 100.0, -6.0, kBlockFrames, kSampleRate, 0U);
        (void)dsp.ProcessMonoBlock(mono.data(), mono.size());

        mono.assign(kBlockFrames, 0.0f);
        auto silLvl = dsp.ProcessMonoBlock(mono.data(), mono.size());
        dsp.EvaluateConditions(snap.get(), silLvl, kBlockDurUs, false, matchedBits);
        if (matchedBits[0] != 0ULL) {
            return false;
        }

        // One 10ms 100Hz block -> not enough for 30ms
        genSineBlock(mono, 100.0, -6.0, kBlockFrames, kSampleRate, 0U);
        auto l1 = dsp.ProcessMonoBlock(mono.data(), mono.size());
        dsp.EvaluateConditions(snap.get(), l1, kBlockDurUs, false, matchedBits);
        if ((matchedBits[0] & (1ULL << 0U)) != 0ULL) {
            return false;
        }

        // Interrupted by 10ms silence -> persistence resets
        mono.assign(kBlockFrames, 0.0f);
        auto lSil = dsp.ProcessMonoBlock(mono.data(), mono.size());
        dsp.EvaluateConditions(snap.get(), lSil, kBlockDurUs, false, matchedBits);

        // Two more 10ms blocks (only 20ms continuous) -> STILL must not match slot 0 (needs 30ms continuous)
        for (size_t blk = 0U; blk < 2U; ++blk) {
            genSineBlock(mono, 100.0, -6.0, kBlockFrames, kSampleRate, blk * kBlockFrames);
            auto l2 = dsp.ProcessMonoBlock(mono.data(), mono.size());
            dsp.EvaluateConditions(snap.get(), l2, kBlockDurUs, false, matchedBits);
            if ((matchedBits[0] & (1ULL << 0U)) != 0ULL) {
                return false;
            }
        }
    }

    // 4. Mid 1 kHz burst (-6.00 dBFS RMS) -> isolates Mid, rejects Low & High
    {
        dsp.ResetFilters();
        dsp.ResetPersistence();
        AudioDspPipeline::BandLevelsDbX100 steadyLvl{};
        for (size_t blk = 0U; blk < 3U; ++blk) {
            genSineBlock(mono, 1000.0, -6.0, kBlockFrames, kSampleRate, blk * kBlockFrames);
            steadyLvl = dsp.ProcessMonoBlock(mono.data(), mono.size());
            dsp.EvaluateConditions(snap.get(), steadyLvl, kBlockDurUs, false, matchedBits);
        }
        if ((matchedBits[0] & (1ULL << 1U)) == 0ULL || // Mid (persistence 20ms) matched
            (matchedBits[0] & (1ULL << 0U)) != 0ULL || // Low rejected
            (matchedBits[0] & (1ULL << 2U)) != 0ULL) { // High rejected
            return false;
        }
        if (steadyLvl.dbX100[2] < -650 || steadyLvl.dbX100[2] > -550 ||
            steadyLvl.dbX100[1] > -4000 ||
            steadyLvl.dbX100[3] > -4000) {
            return false;
        }
    }

    // 5. High 8 kHz burst (-6.00 dBFS RMS) + 16-bit PCM stereo downmix verification -> isolates High
    {
        dsp.ResetFilters();
        dsp.ResetPersistence();

        std::vector<int16_t> stereoPcm16(kBlockFrames * 2U);
        const double rmsAmp  = std::pow(10.0, -6.0 / 20.0);
        const double peakAmp = rmsAmp * 1.4142135623730951;
        const double w       = (2.0 * kPi * 8000.0) / static_cast<double>(kSampleRate);

        AudioDspPipeline::BandLevelsDbX100 steadyLvl{};
        for (size_t blk = 0U; blk < 3U; ++blk) {
            for (size_t i = 0U; i < kBlockFrames; ++i) {
                const double s   = peakAmp * std::sin(w * static_cast<double>(blk * kBlockFrames + i));
                const int16_t q  = static_cast<int16_t>(std::llround(std::clamp(s, -1.0, 1.0) * 32767.0));
                stereoPcm16[i * 2U]      = q;
                stereoPcm16[i * 2U + 1U] = q;
            }
            DownmixFramesToMonoFloat(
                reinterpret_cast<const uint8_t*>(stereoPcm16.data()),
                static_cast<uint32_t>(kBlockFrames),
                2U,
                PcmSampleFormat::Int16,
                mono
            );
            steadyLvl = dsp.ProcessMonoBlock(mono.data(), mono.size());
            dsp.EvaluateConditions(snap.get(), steadyLvl, kBlockDurUs, false, matchedBits);
        }
        if ((matchedBits[0] & (1ULL << 2U)) == 0ULL || // High (persistence 0ms) matched
            (matchedBits[0] & (1ULL << 0U)) != 0ULL || // Low rejected
            (matchedBits[0] & (1ULL << 1U)) != 0ULL) { // Mid rejected
            return false;
        }
        if (steadyLvl.dbX100[3] < -700 || steadyLvl.dbX100[3] > -550 ||
            steadyLvl.dbX100[1] > -7000 ||
            steadyLvl.dbX100[2] > -2400) {
            return false;
        }
    }

    // 5b. Surround: the bass-effects channel counts for nothing, every other channel equally.
    {
        WAVEFORMATEXTENSIBLE surround{};
        surround.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        surround.Format.nChannels  = 8U;
        surround.Format.cbSize     = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        surround.dwChannelMask     = KSAUDIO_SPEAKER_7POINT1_SURROUND;
        const uint16_t lfe = LfeChannelOf(&surround.Format);
        float frames[16]{};
        frames[3] = 1.0f;                                             // first frame: only the bass channel
        for (size_t c = 8U; c < 16U; ++c) frames[c] = c == 11U ? 0.0f : 0.5f; // second: all the others
        DownmixFramesToMonoFloat(reinterpret_cast<const uint8_t*>(frames), 2U, 8U, PcmSampleFormat::Float32, mono, lfe);
        if (lfe != 3U || mono.size() != 2U || mono[0] != 0.0f || std::abs(mono[1] - 0.5f) > 1.0e-6f) return false;
    }

    // 6. Idle Start/Stop zero-CPU park sanity check
    {
        auto engine = std::make_unique<AudioTriggerEngine>(shared);
        if (!engine) return false;
        CompiledSnapshotHolder holder{};
        RuleProfile emptyProf{};
        emptyProf.EnsureBaseLayer();
        holder.PublishSnapshot(RuleCompiler::Compile(emptyProf, 1ULL), &shared);
        engine->SetSnapshotHolder(&holder);
        engine->Start();
        Sleep(15);
        const auto meter = engine->GetMeterSnapshot();
        engine->Stop();
        if (meter.active) {
            return false;
        }
    }

    return true;
}

} // namespace mask::triggers
