# Frame ring for the HIDMaestro 2.1.0 driver

Today Mask hands the driver one frame at a time and waits until Windows has taken it. With this change up to
63 frames wait in a queue in shared memory, and the driver answers each read of Windows' HID class from it.
A burst no longer pauses after every frame.

**Nothing here is built, signed or installed.** Mask runs with the unchanged driver exactly as before, and
uses the queue only once a driver joins it.

| File | What it is |
| --- | --- |
| `../../include/hid/hid_ring_contract.hpp` | The shared layout and its ordering rules. Plain C. |
| `hm_ring_reader.h`, `hm_ring_reader.c` | The driver's half. No allocation, no waiting, no system calls. Mask compiles the same file into its tests. |
| `hidmaestro-2.1.0-frame-ring.patch` | The change to HIDMaestro at commit `68040e2ab0654091018b19a6e753b4bf435492d1`. |

HIDMaestro is MIT licensed (`THIRD-PARTY-NOTICES.md`). The patch quotes lines of it.

## What the patch changes

- `driver.h`: the ring's name, mapping and reader state in the device context.
- `driver.c`
  - `PumpRing` (worker thread) maps `Global\HIDMaestroRing<N>` once Mask has made it, joins its session, and
    gives parked reads what waits. It runs with every map, wakeup and 500 ms idle tick.
  - `TakeReportLocked` takes from the ring after the release frames and after a frame of the old section.
  - `IOCTL_HID_READ_REPORT` confirms the previous frame to the ring where it already confirmed it to the
    acknowledgement section, then takes one frame, or parks. After parking it raises the waiting flag and looks
    once more, so a frame cannot lie beside a sleeping read.
  - `OwnerGone` drops what a program that ended left in the ring, then sends its release frames as before.
  - `ProcessSharedInput` ignores the empty one-frame section Mask leaves behind when it moves to the ring.
- `hm_contract.h`: a note only. No version number changes, because the capability is in the ring itself.
- `scripts/build.cmd`: compiles and links `hm_ring_reader.c`.

Gamepads keep the one-frame section: the Xbox companion reads it, and a pad only wants its newest state.

## What holds

- One frame per read, never twice, never skipped except by a stop. A frame is taken by one compare-exchange that
  also checks who owns the ring, so it goes out once even while an old and a new device overlap.
- A read is never completed with an old frame: a slot counts only when it carries exactly the wanted position.
- A stop is the next frame out, whatever waits before it. What it overtakes is marked, and Mask counts it.
- After a device restart the next device goes on where the last one stopped. After a program crash its leftovers
  are dropped and the next program starts behind them.
- Old driver, new Mask: nobody joins, the one-frame section is used. New driver, old Mask: there is no ring.
  A ring of another layout is left alone by both.

## Build

Needs Visual Studio with C++, the Windows SDK and the WDK (UMDF 2.15 headers and `WdfDriverStubUm.lib`).

```bat
git clone https://github.com/hifihedgehog/HIDMaestro && cd HIDMaestro
git checkout 68040e2ab0654091018b19a6e753b4bf435492d1
git apply <mask>\third_party\hidmaestro_ring\hidmaestro-2.1.0-frame-ring.patch
mkdir include\hid
copy <mask>\include\hid\hid_ring_contract.hpp include\hid\
copy <mask>\third_party\hidmaestro_ring\hm_ring_reader.* driver\
scripts\build_all.cmd
```

If Git says the patch does not apply, the checkout has CRLF line ends: clone with `-c core.autocrlf=false`.

## Signing

The driver runs in user mode, so it needs neither test-signing mode nor a certificate from Microsoft. Windows
does want a signed catalog from a publisher the PC trusts. HIDMaestro's SDK already does that at install time:
it makes a self-signed certificate, puts it in the machine's Root and TrustedPublisher stores, signs the DLLs
and the catalog, and installs the package. All of it needs administrator rights.

The SDK carries the driver inside `HIDMaestro.Core.dll` and checks it by hash, so replacing the DLL in the
driver store does not work. `HIDMaestro.Core` has to be rebuilt with the new driver and take the place of
`lib/HIDMaestro.Core.dll`. For other people's PCs, a certificate from a public authority would be better than
one more self-signed root.

## Risks

- **It has never run inside Windows' driver host.** The patched `driver.c` was compiled against a small
  stand-in for the WDK headers and run in an ordinary process against Mask's writer. Real HID class timing,
  sleep, unplugging and removal are untested.
- One driver is installed per PC. Every other program that uses HIDMaestro gets the patched one, and its next
  version replaces it, after which Mask is back to one frame at a time.
- Frames in the ring are real input that has not happened yet. If Windows stops reading, up to 63 frames wait.
  Mask drops them after 2 seconds and counts them; a stop drops them at once.
- A stop drops waiting clicks at once, where the one-frame path gave its single frame 2 ms to get through.
- Windows keeps about 100 raw-input entries per device. The ring can fill that faster than one frame at a time
  could, so Mask's limit on unconfirmed presses must stay on.
- With two reads out at once, a frame can be confirmed a few microseconds before Windows has copied it, when it
  is completed between the previous one and the read that follows it. Nothing is written over early, but the
  confirmation is that much less exact.
- `HidD_GetInputReport` answers with the last frame a read took, not the newest one in the ring.
