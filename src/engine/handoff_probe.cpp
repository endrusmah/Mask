// The simulated device and the thread-pausing tools behind the handoff self-tests. Test code only.

#include "engine/handoff_probe.hpp"

#include "input/input_pipeline.hpp"

#include <algorithm>
#include <cstring>

namespace mask::runtime {

namespace {

[[nodiscard]] uint32_t NextRandom() noexcept {
    thread_local uint64_t x = __rdtsc() | 1ULL;
    x ^= x << 13U;
    x ^= x >> 7U;
    x ^= x << 17U;
    return static_cast<uint32_t>(x >> 16U);
}

[[nodiscard]] double TicksPerUs() noexcept {
    static const double rate = [] {
        LARGE_INTEGER f{}, a{}, b{};
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        const uint64_t t0 = __rdtsc();
        do QueryPerformanceCounter(&b); while ((b.QuadPart - a.QuadPart) * 50 < f.QuadPart);
        const double us = static_cast<double>(b.QuadPart - a.QuadPart) * 1e6 / static_cast<double>(f.QuadPart);
        return static_cast<double>(__rdtsc() - t0) / us;
    }();
    return rate;
}

#if defined(MASK_HANDOFF_HOOKS)
void PauseHere(mask::core::HandoffPoint) noexcept {
    const uint32_t r = NextRandom();
    if ((r & 7U) == 0U) HandoffSpinUs((r >> 8U) % 30U);
    else if ((r & 127U) == 1U) (void)SwitchToThread();
    else if ((r & 511U) == 2U) Sleep(1U);
}
#endif

} // namespace

void HandoffSpinUs(uint32_t us) noexcept {
    const uint64_t until = __rdtsc() + static_cast<uint64_t>(us * TicksPerUs());
    while (__rdtsc() < until) _mm_pause();
}

double HandoffUsSince(uint64_t tsc) noexcept { return static_cast<double>(__rdtsc() - tsc) / TicksPerUs(); }

bool HandoffDevice::Start() {
    Stop();
    (void)TicksPerUs();
    if (!mask::hid::NativeHidTransport::Instance().InitializeLoopbackBench(true)) return false;
    for (size_t i = 0; i < 2U; ++i) {
        auto& slot = mask::core::HandoffProbe::Slot(i);
        if (slot.inputView == nullptr || slot.ackView == nullptr) return false;
        slot.paceLikeLive = true;
    }
    Forget();
    stop_.store(false);
    thread_ = std::thread([this] { Main(); });
    return true;
}

void HandoffDevice::Stop() {
    if (!thread_.joinable()) return;
    stop_.store(true);
    thread_.join();
    mask::hid::NativeHidTransport::Instance().Shutdown(false);
}

void HandoffDevice::Main() noexcept {
    using namespace mask::hid;
    (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    auto& transport = NativeHidTransport::Instance();
    uint32_t seen[2]{};
    uint8_t last[2][8]{};
    const auto note = [&](HidDeviceRole role, uint16_t code, bool down) {
        const size_t n = count_.load(std::memory_order_relaxed);
        if (n < kCapacity) {
            edges_[n] = Edge{__rdtsc(), static_cast<uint16_t>(code + (role == HidDeviceRole::Keyboard ? kKeyBase : 0U)), down};
            count_.store(n + 1U, std::memory_order_release);
        }
        transport.OnWindowsReportedEdge(role, static_cast<uint8_t>(code), down);
    };
    while (!stop_.load(std::memory_order_acquire)) {
        for (size_t i = 0; i < 2U; ++i) {
            auto& slot = mask::core::HandoffProbe::Slot(i);
            auto& in = *slot.inputView;
            const uint32_t seq = std::atomic_ref<uint32_t>(in.seqNo).load(std::memory_order_acquire);
            if (seq == seen[i] || (seq & 1U) != 0U) continue;
            uint8_t now[8]{};
            std::memcpy(now, in.extendedReportData, sizeof(now));
            std::atomic_thread_fence(std::memory_order_acquire);
            if (std::atomic_ref<uint32_t>(in.seqNo).load(std::memory_order_relaxed) != seq) continue;
            seen[i] = seq;
            auto& ack = *const_cast<HIDMaestroSharedAck*>(slot.ackView);
            std::atomic_ref<uint32_t>(ack.deliveredSeq).store(seq, std::memory_order_release);
            if (i == 0U) {
                for (uint8_t b = 0; b < 5U; ++b) {
                    if (((last[0][0] ^ now[0]) >> b) & 1U) note(HidDeviceRole::Mouse, b, ((now[0] >> b) & 1U) != 0U);
                }
                wheel_.fetch_add(static_cast<int8_t>(now[6]));
            } else {
                const auto has = [](const uint8_t* s, uint8_t k) { return std::find(s + 2, s + 8, k) != s + 8; };
                for (size_t k = 2; k < 8U; ++k) if (last[1][k] != 0U && !has(now, last[1][k])) note(HidDeviceRole::Keyboard, last[1][k], false);
                for (uint8_t b = 0; b < 8U; ++b) {
                    if (((last[1][0] ^ now[0]) >> b) & 1U) note(HidDeviceRole::Keyboard, static_cast<uint8_t>(224U + b), ((now[0] >> b) & 1U) != 0U);
                }
                for (size_t k = 2; k < 8U; ++k) if (now[k] != 0U && !has(last[1], now[k])) note(HidDeviceRole::Keyboard, now[k], true);
            }
            std::memcpy(last[i], now, sizeof(now));
        }
        _mm_pause();
    }
}

uint32_t HandoffDevice::Edges(uint16_t code, bool down) const noexcept {
    uint32_t n = 0U;
    for (size_t i = 0, end = Count(); i < end; ++i) n += (edges_[i].code == code && edges_[i].down == down) ? 1U : 0U;
    return n;
}

bool HandoffDevice::AllUp() const noexcept {
    bool down[0x200]{};
    for (size_t i = 0, end = Count(); i < end; ++i) down[edges_[i].code & 0x1FFU] = edges_[i].down;
    return std::none_of(std::begin(down), std::end(down), [](bool d) { return d; });
}

bool HandoffDevice::WaitForCount(size_t count, uint32_t timeoutMs) const noexcept {
    const ULONGLONG until = GetTickCount64() + timeoutMs;
    while (Count() < count) {
        if (GetTickCount64() > until) return false;
        _mm_pause();
    }
    return true;
}

uint16_t HandoffDevice::CodeOf(uint16_t vk) noexcept {
    if (mask::input::InputDispatcher::IsMouseVirtualKey(vk)) {
        const uint32_t bit = mask::bridge::hm::VkToHMMouseButtonBit(vk);
        uint16_t n = 0U;
        while (((bit >> n) & 1U) == 0U && n < 5U) ++n;
        return n;
    }
    static constexpr auto table = mask::input::detail::BuildVkToHidAndModTable();
    return static_cast<uint16_t>(kKeyBase + (table[vk & 0xFFU] & 0xFFU));
}

HandoffChaos::HandoffChaos(std::vector<HANDLE> threads) : threads_(std::move(threads)) {
#if defined(MASK_HANDOFF_HOOKS)
    mask::core::g_handoffHook.store(&PauseHere);
#endif
    if (threads_.empty()) return;
    thread_ = std::thread([this] {
        (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        while (!stop_.load()) {
            HandoffSpinUs(NextRandom() % 200U);
            const uint32_t r = NextRandom();
            const FrozenThread frozen(threads_[r % threads_.size()]);
            HandoffSpinUs((r & 0xF0000U) == 0U ? 900U : (r >> 20U) % 60U);
        }
    });
}

HandoffChaos::~HandoffChaos() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
#if defined(MASK_HANDOFF_HOOKS)
    mask::core::g_handoffHook.store(nullptr);
#endif
}

} // namespace mask::runtime
