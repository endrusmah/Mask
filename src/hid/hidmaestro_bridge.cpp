#include "hid/hidmaestro_bridge.hpp"

namespace mask::bridge {

HIDMaestroHost& HIDMaestroHost::Instance() noexcept {
    static HIDMaestroHost instance{};
    return instance;
}

bool HIDMaestroHost::LoadAndInitialize(
    const wchar_t* mouseProfileId,
    const wchar_t* keyboardProfileId,
    const wchar_t* gamepadProfileId
) noexcept {
    return mask::hid::NativeHidTransport::Instance().InitializeLiveHardware(
        mouseProfileId,
        keyboardProfileId,
        gamepadProfileId
    );
}

void HIDMaestroHost::ReleaseAllNeutralHardware() noexcept {
    (void)mask::hid::NativeHidTransport::Instance().ReleaseAllNeutral();
}

void HIDMaestroHost::EmergencyTeardownHardware(bool sweepEverything) noexcept {
    mask::hid::NativeHidTransport::Instance().EmergencyTeardown(sweepEverything);
}

void HIDMaestroHost::QueryDriverTelemetry(
    bool& outControllersLive,
    bool& outProcessElevated,
    bool& outDriverInstalled,
    int32_t& outMouseTransportIdx,
    int32_t& outKbTransportIdx,
    bool& outDeliversEveryReport,
    bool& outReleasesOnExit,
    uint8_t& outKeyboardLeds
) const noexcept {
    mask::hid::NativeHidTelemetry t{};
    mask::hid::NativeHidTransport::Instance().QueryTelemetry(t);

    outControllersLive     = t.controllersLive;
    outProcessElevated     = t.elevated;
    outDriverInstalled     = t.driverInstalled;
    outMouseTransportIdx   = t.controllersLive ? t.mouseTransportIdx : -1;
    outKbTransportIdx      = t.controllersLive ? t.kbTransportIdx : -1;
    outDeliversEveryReport = t.controllersLive && t.deliversEveryReport;
    outReleasesOnExit      = t.controllersLive && t.releasesOnExit;
    outKeyboardLeds        = t.keyboardLeds;
}

void HIDMaestroHost::GetActiveVirtualHardwareIds(
    uint16_t& outMouseVid,
    uint16_t& outMousePid,
    uint16_t& outKbVid,
    uint16_t& outKbPid
) const noexcept {
    mask::hid::NativeHidTransport::Instance().GetActiveHardwareIds(
        outMouseVid,
        outMousePid,
        outKbVid,
        outKbPid
    );
}

} // namespace mask::bridge
