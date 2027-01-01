// Self-test (--self-test) for GameInput readings: a stream of made-up readings from two mice, in which movement
// is skipped early, must still queue every button edge exactly once. Nothing is sent to Windows. Cold path only.

#include "input/input_pipeline.hpp"

#include <cstdio>
#include <memory>

namespace mask::input {

namespace {

// GameInput objects with only the few calls ProcessGameInputReading makes, by their place in the interface.
struct FakeObject {
    void* const* calls{nullptr};
};
struct FakeDevice : FakeObject {
    GameInputDeviceInfo info{};
};
struct FakeReading : FakeObject {
    FakeDevice*         device{nullptr};
    uint64_t            timestamp{0};
    GameInputMouseState mouse{};
};

ULONG STDMETHODCALLTYPE Release(FakeObject*) noexcept { return 1U; }
const GameInputDeviceInfo* STDMETHODCALLTYPE GetInfo(FakeDevice* d) noexcept { return &d->info; }
GameInputKind STDMETHODCALLTYPE GetKind(FakeReading*) noexcept { return GameInputKindMouse; }
uint64_t STDMETHODCALLTYPE GetTime(FakeReading* r) noexcept { return r->timestamp; }
void STDMETHODCALLTYPE GetDevice(FakeReading* r, FakeDevice** out) noexcept { *out = r->device; }
bool STDMETHODCALLTYPE GetMouse(FakeReading* r, GameInputMouseState* out) noexcept { *out = r->mouse; return true; }

} // namespace

bool RunReadingSelfTest() noexcept {
    using Global = GameInputGlobalContext;
    if (Global::gameInputInstance.load(std::memory_order_acquire) != nullptr) return true; // live input: leave it alone

    void* deviceCalls[32]{};
    deviceCalls[2] = reinterpret_cast<void*>(&Release);
    deviceCalls[3] = reinterpret_cast<void*>(&GetInfo);
    void* readingCalls[32]{};
    readingCalls[3]  = reinterpret_cast<void*>(&GetKind);
    readingCalls[5]  = reinterpret_cast<void*>(&GetTime);
    readingCalls[6]  = reinterpret_cast<void*>(&GetDevice);
    readingCalls[16] = reinterpret_cast<void*>(&GetMouse);

    static constexpr char kOurs[] = "hidmaestro mouse";
    const GameInputString oursName{sizeof(kOurs), sizeof(kOurs) - 1U, kOurs};
    FakeDevice devices[3]{};
    for (uint8_t i = 0U; i < 3U; ++i) {
        devices[i].calls                  = deviceCalls;
        devices[i].info.vendorId          = 0x1532U;
        devices[i].info.productId         = static_cast<uint16_t>(0x00B0U + i);
        devices[i].info.deviceId.value[0] = static_cast<uint8_t>(i + 1U);
        devices[i].info.supportedInput    = GameInputKindMouse;
    }
    devices[2].info.displayName = &oursName;

    const auto state = std::make_unique<mask::core::EngineSharedState>();
    auto* const oldState  = Global::sharedState;
    const auto oldDevices = std::make_unique<decltype(Global::deviceStates)>(Global::deviceStates);
    const uint32_t oldMask = Global::prevCombinedMouseButtonsMask;
    Global::sharedState = state.get();
    Global::deviceStates.fill(PerDeviceInputState{});
    Global::prevCombinedMouseButtonsMask = 0U;

    uint64_t now = 100ULL;
    const auto send = [&](size_t device, uint32_t buttons, uint64_t time) noexcept {
        FakeReading r{};
        r.calls         = readingCalls;
        r.device        = &devices[device];
        r.timestamp     = time;
        r.mouse.buttons = static_cast<GameInputMouseButtons>(buttons);
        ProcessGameInputReading(reinterpret_cast<IGameInputReading*>(&r));
    };
    const auto expect = [&](uint16_t vk, int down) noexcept { // down < 0: nothing may have been queued
        mask::core::InputTriggerEvent ev{};
        if (down < 0) return !state->inputEventQueue.try_pop(ev);
        return state->inputEventQueue.try_pop(ev) && ev.vkCode == vk && ev.isDown == (down != 0) &&
               !state->inputEventQueue.try_pop(ev);
    };

    constexpr uint32_t kLeft = GameInputMouseLeftButton;
    constexpr uint32_t kBack = GameInputMouseButton4;
    bool ok = true;
    // The first reading a device ever sends can already carry a press.
    send(0U, kLeft, ++now);
    ok = ok && expect(VK_LBUTTON, 1);
    for (int i = 0; i < 100; ++i) send(0U, kLeft, ++now); // moving with the button held
    ok = ok && expect(0U, -1);
    send(1U, 0U, ++now);
    send(1U, kLeft, ++now); // the other mouse presses the same button: already down
    ok = ok && expect(0U, -1);
    send(0U, 0U, ++now);
    ok = ok && expect(0U, -1);
    send(1U, 0U, ++now); // only now has the last one let go
    ok = ok && expect(VK_LBUTTON, 0);
    for (int i = 0; i < 200 && ok; ++i) {
        const uint32_t held = ((i & 1) == 0) ? kBack : 0U;
        send(0U, held, ++now);
        send(0U, held, now); // the same reading again, from the polling thread
        send(1U, 0U, ++now);
        ok = expect(VK_XBUTTON1, held != 0U ? 1 : 0);
    }
    send(2U, kLeft, ++now); // one of our own devices, known by its name
    ok = ok && expect(0U, -1) && Global::deviceStates[0].hasMetadata && Global::deviceStates[1].hasMetadata &&
         !Global::deviceStates[2].active;

    Global::sharedState                  = oldState;
    Global::deviceStates                 = *oldDevices;
    Global::prevCombinedMouseButtonsMask = oldMask;
    if (!ok) std::printf("  [RunReadingSelfTest FAIL] a mouse button edge was lost, doubled or wrong\n");
    return ok;
}

} // namespace mask::input
