# Mask

**Mask** is a deterministic, hardware-accelerated Windows x64 C++23 input automation, composable Rule Chain orchestration, multi-device/layer remapping, perceptual vision & audio sensing, and virtual HID suite powered by **Microsoft GameInput**, **Direct3D 11 / Direct2D 1.1 / DirectWrite**, and **HIDMaestro v2.1.0** UMDF2 virtual hardware â€” with **zero `.NET` / CoreCLR (`hostfxr` / `mscoree` / `coreclr`) on the hot path**.

---

## Measured Native C++23 UMDF2 Performance (`--bench` & `--self-test`)

Windows x64 Release medians from nine alternating runs of the previous engine with the new timing harness and the optimized build. Run `.\build\Release\MaskEngine.exe --bench` without elevation to measure loopback. The desktop benchmark samples the first monitor near its center and retains only timings. With elevation and a working driver, the benchmark can send live mouse clicks.

| Test | Previous | Optimized |
| --- | ---: | ---: |
| RGB AnyPixel 1×1 | 32.12 ns | 11.77 ns |
| RGB AnyPixel 7×7 | 373.61 ns | 32.12 ns |
| RGB AnyPixel 15×15 | 1,544.73 ns | 67.83 ns |
| RGB AnyPixel 31×31 | 6,441.04 ns | 206.97 ns |
| Published match, two coordinator ticks and output per click | 751.31 ns | 758.95 ns |
| RepeatOutput per click | 832.53 ns | 837.66 ns |
| Loop tap per click | 818.42 ns | 822.04 ns |
| Key input to submission, p50 | 5.65 µs | 4.84 µs |
| Key input to submission, p99 | 17.72 µs | 17.02 µs |
| Output hub clicks/s | 1,133,424 | 1,186,973 |

The RGB tests alternate misses with a match on the last pixel of a prepared patch. They exclude screen capture. DXGI duplication returned access denied here. The GDI fallback measured 6.98 ms for a single pixel. Four nearby targets on the same monitor took 27.72 ms separately and 7.02 ms grouped. Other GPUs, displays and desktop sessions can give different results.

**Continuous screen taps.** MaxPrecision can recheck a persistent single screen condition without waiting for the 500 µs poll when an eligible atomic tap has zero hold, release and cooldown, and concurrency permits repetition. It took 1.38 µs per click in the 256-click held-match loopback test. This measures repeated action on one sustained match. New visual information still depends on capture cadence. MaxPrecision increases CPU usage. Existing timing settings stay in effect, including the Screen Trigger template's 15 ms hold and 20 ms cooldown. Keep a nonzero hold when the receiving application polls button state.

All nine optimized runs completed 20,000 RepeatOutput clicks and 20,000 loop taps each with exact submission counts. The separate polling receiver verified 180,000 of 180,000 shared-memory reports, including identical payloads and sequence wrap. These tests cannot establish live device delivery or application registration.

Each wire frame carries the existing 32-bit sequence. Mask pairs it with a local 64-bit tag for diagnostics. Tags cannot control Windows message coalescing. The transport waits for the previous delivery on ACK-capable live devices, including direct and batched output. A stalled fast handoff gets one extra wake without resending the payload. After the default 8 ms ACK budget, writes continue so releases can proceed. Check `NativeHidTelemetry::ackTimeouts` for potential losses. The live benchmark requires mouse ACK support, checks the final release and fails on timeouts. MaxPrecision spends additional CPU polling briefly after activity.

**25 / 25 self-tests passed** (`--self-test`), covering calibrated TSC precision & jitter, `NativeHidTransport` seqlock & wire layouts, AVX2/SSE2 SIMD equivalence (`Deadline Scan + SAD 16x16/32x32`), Schema v3 `MacroRuntime`, `PixelTriggerEngine`, `AudioTriggerEngine`, `RemapEngine`, `GamepadEngine`, `MacroRecorder`, `AppSwitcher`, `RadialOverlay`, `ComplexSequenceEngine`, `Watchdog`, and all v1/v2/v3 `.bin` & JSON migrations.

---

## Subsystems & Features

- **Zero-CLR Native C++23 UMDF2 Transport (`NativeHidTransport`)**
  - Zero `SendInput`, `mouse_event`, or `keybd_event`, and zero `.NET` / CoreCLR runtime imports inside `MaskEngine.exe`.
  - All mouse (`logitech-g502-hero`, `razer-deathadder-v3-pro`, `zowie-ec2-cw`, `logitech-g-pro-x-superlight`), keyboard (`keychron-q6`, `wooting-60he`, `razer-huntsman-v3-pro`, `corsair-k70-rgb-pro`), and gamepad (`xbox-360-wired`, `xbox-series-xs`, `dualsense`) output reports write directly in native C++23 through `Global\HIDMaestroInput<N>` lock-free seqlocks + `SetEvent` handoffs using 64-byte `OutputBatchItem` frames on an MMCSS `"Pro Audio"` output thread.
  - When running as Administrator, cold-path hardware provisioning is delegated out-of-process to `MaskHidProvisioner.exe` bound to the parent via `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`.

- **Full-Width Horizontal Rule Chain UI (D3D11 + D2D1.1 + HLSL)**
  - `4-band` borderless **Cosmic Nebula & Starfield** D3D11 Flip-Model (`DXGI_SWAP_EFFECT_FLIP_DISCARD`) + Direct2D 1.1 + DirectWrite interface over deep `#040712` space (`50 px` top bar, `44 px` filter strip, flex Rule Chain canvas / Keymap Grid, `36 px` footer + sliding `200 px` Inspector Drawer).
  - **Expanded & Collapsed Rule Cards:** Glowing `#38BDF8 -> #A855F7` expanded Rule Cards (`TRIGGER -> CONDITION -> ACTIONS` pipeline), `48 px` collapsed cards, **Quick-Start Templates** (`TemplatePicker` with 5 templates + Paste JSON), inline `15x15` ROI loupe, **Pulse Waveform Oscilloscope**, **Pointer Offset Curve** graph, and **Bottom Progressive-Disclosure Modifier Strip** (`Custom Override` indicators & `Reset to Chain Default`).
  - **Keymap Grid & Pop-Out Sequence Studio:** Toggle between Rule Chains and the **Keymap Grid** (visual 104-key ANSI Keyboard + Virtual Mouse diagram with per-layer badges and safety-key lock icons), plus **Wrap Rows** and the `780 x 520` **Pop-Out Sequence Studio** for deep multi-step chains.
  - **`Simulate Only` & Live Event Inspector:** Non-destructive **`Simulate Only`** dry-run toggle paired with the sliding `200 px` **Live Event Inspector Drawer**, plus a centered `760 x 540` 5-tab Settings Modal (`Engine & HID Hardware`, `Devices & Layers`, `Safety & Hotkeys`, `Appearance & Shader`, `Profiles, Import & Security`).
  - **Zero-Idle Resource Discipline:** Focus-gated GPU shader/spring animations (`0%` background CPU when unfocused or minimized), `TrimGpu()` (`IDXGIDevice3::Trim()`), and working-set trim.

- **Universal Remapping & QMK / Kanata Logic**
  - Dynamic compiled rule tables across up to **32 named layers** (`0..31`, 16+ in the Keymap Grid selector) and **unlimited named profiles** with **`Global Base` inheritance** (`RuleWorkspace`).
  - **QMK/Kanata Trigger Mechanics:** **Tap-Hold** (`tappingTermMs`, `permissiveHold`, `holdOnOtherKey`), **Multi-Tap / Tap-Dance** (`Tap` / `DoubleTap` / `TripleTap` / `TapThenHold`), **Chords / Combos** (`chordWindowMs`), and **SOCD Cleaning** (`LastInput`, `FirstInput`, `Neutral`, `AbsolutePrimary`).
  - **Layer Actions & Device Scoping:** `MO` (momentary), `TG` (toggle), `OSL` (one-shot), and `Set` layer switches; Raw Input (`GetRawInputDeviceList`) + GameInput (`APP_LOCAL_DEVICE_ID` / `VID:PID`) per-device scoping and custom device nicknames; on-demand `RemapHookPipeline` (`WH_KEYBOARD_LL` / `WH_MOUSE_LL`) with per-VK virtual echo tokens; and a per-pixel alpha **Radial Menu Overlay** (`UpdateLayeredWindow`).

- **Macros, Unrestricted Autoclicker & Sequencing**
  - **Live Macro Recorder (`MacroRecorder`):** Captures keystrokes, mouse buttons, scroll, and coalesced pointer deltas with post-capture **`Quantize`**, **`Strip Micro-Pauses`**, and **`Scale Speed`** (`0.25x..4.0x`) tools.
  - **Orchestration & State:** Concurrency policies (`Ignore`, `Restart`, `Queue`, `Cancel`, `Parallel`), **Stateful Variables** (`vars[64]`) & **Cooldown Timers** (`cooldownExpireTsc[32]`), **Multi-Point Bezier Pointer Curves** (`PointerDelta`) with fractional sub-pixel accumulator & per-axis variance, and `Exact` / `Uniform` / `Gaussian` timing jitter.
  - **Unrestricted CPS & ms Timings:** Zero artificial minimum pulse floor (`kMinimumPulseFloorNs = 0`), preserving `0 ms` and `<0.05 ms` pulse widths with a non-blocking amber stability notice whenever `CPS > 1,000` or `Hold/Release < 0.05 ms`.
  - **Control Flow:** Up to **8-level nested loops** (`LoopStart` / `LoopEnd`), structured **`If / Else / EndIf`** branching, and isolated `/arch:AVX2` + BMI2 deadline scanning (`src/macro_runtime_avx2.cpp`) with automatic SSE2 fallback.

- **Perceptual Vision & Audio Sensing**
  - **Screen ROI Sensing (`PixelTriggerEngine`):** Pure Ring-3 DXGI Desktop Duplication (`32x32` staging surface) with cached `32x32` GDI `DIBSection` fallback across up to 8 monitors â€” zero process memory reading and zero DLL injection.
  - **Color Spaces, Template Matching & Logic:** **`RGB`**, **`HSV`** with circular hue wrap (`min(|dH|, 360 - |dH|)`), and **`CIELAB`** Delta-E; **`16x16` and `32x32` AVX2/SSE2 Template SAD** matching; Multi-Zone **`AND` / `OR` / `NOT`** condition groups; **Persistence Debounce**; and **`Fixed` / `ScreenCenter` / `CursorRelative`** anchors.
  - **Audio Peak Trigger (`AudioTriggerEngine`):** Optional WASAPI Loopback 4-band RMS dBFS trigger (`Full`, `Low <250 Hz`, `Mid 250â€“4000 Hz`, `High >4000 Hz` biquad filters) that parks at `0%` CPU when no audio condition or meter preview is active.

- **Per-Layer Mouse Curves, Gamepad <-> KBM & Per-App Auto-Switching**
  - **Per-Layer Mouse Curves:** `RawAccel`-style per-layer sensitivity multiplier, acceleration strength, and independent X/Y scaling (`LayerMouseCurve`) with sub-pixel residual tracking.
  - **Bidirectional Gamepad Engine (`GamepadEngine`):** **Stick-to-WASD** with inner/outer deadzones and outer-ring sprint threshold, **Stick/Gyro-to-Mouse** with deadzones & response gamma, **Dual-Stage analog triggers**, and **KBM-to-Virtual-Gamepad** 64-byte report packing.
  - **Per-App Auto-Switching (`AppSwitcher`):** `SetWinEventHook(EVENT_SYSTEM_FOREGROUND, ...)` automatic profile matching by `.exe` basename and window title substring.

- **Schema v3 JSON & Migration**
  - Crash-safe atomic **`workspace.v3.json`** persistence (`.tmp -> ReplaceFileW -> .bak`), single-profile and single-rule JSON export/import, and automatic one-way migration from legacy `v1/v2` `.bin` banks (`profiles*.bin`, `sequences*.bin`, `triggers*.bin`, `remaps*.bin`, `settings.bin`) with `.bak` backups preserved.
  - **Imported Command Approval Gate:** Imported sequences or rules containing `LaunchProgram` or `RunCommand` actions are marked untrusted and pause for explicit user approval before execution.

---

## Requirements

- **OS:** Windows 10 / 11 (`x64`)
- **Toolchain:** Visual Studio 2022 / 2026 Build Tools with **MSVC** (C++23) & CMake `>= 3.24` *(non-MSVC compilers and non-x64 targets are rejected by `CMakeLists.txt`)*
- **Windows SDK / GameInput:** Windows SDK (`d3d11`, `dxgi`, `d2d1`, `dwrite`, `d3dcompiler`, `comdlg32`, `avrt`, `dwmapi`, `wtsapi32`, `setupapi`, etc.) + Microsoft `GameInput` headers/libraries
- **.NET SDK (Optional, Cold-Path Only):** `.NET 10.0` (`net10.0-windows10.0.26100.0`) for building the optional out-of-process `MaskProvisioner` target (`MaskHidProvisioner.exe`). `MaskEngine.exe` itself has **zero** compile, link, or runtime dependency on `.NET`.
- **Permissions:** Standard user mode runs the full UI, `--self-test`, `Simulate Only` dry-run mode, and `--bench` loopback; running as **Administrator** enables live UMDF2 virtual HID hardware provisioning via `MaskHidProvisioner.exe`.

---

## Build, Self-Test & Benchmark

Configure and build Release (`x64`):

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --clean-first
```

Verify all 21 subsystem, SIMD equivalence, transport, sensing, gamepad, and migration self-tests (`--self-test`):

```powershell
.\build\Release\MaskEngine.exe --self-test | Out-String
```

Run the native C++23 input-to-output latency and sustained batched throughput benchmark (`--bench`):

```powershell
.\build\Release\MaskEngine.exe --bench | Out-String
```

Launch the desktop application (or start minimized to tray with `--minimized`):

```powershell
.\build\Release\MaskEngine.exe
```

*(Tip: Run `MaskEngine.exe` as Administrator to provision and drive live virtual mouse, keyboard, and gamepad output through HIDMaestro's UMDF2 driver.)*

---

## Safety Controls

- **Global Panic Chord:** `L-Ctrl + R-Ctrl + Esc` immediately pauses automation, tears down active remap hooks, aborts running rule chains/sequences, and releases all virtual keys, buttons, and axes to neutral.
- **Pause & Stop-All Hotkeys:** Configurable in `Settings -> Safety & Hotkeys` (default Pause: `F8`).
- **Protected Safety Keys:** Remap rules cannot block `Esc`, `Ctrl`, or configured Pause/Stop-All safety hotkeys.
- **Configurable Watchdog:** `Watchdog` monitors engine heartbeats every `25 ms` (configurable `100..5000 ms` stall threshold, default `400 ms`), handles crashes/console/session-lock events, and resets virtual hardware to neutral.
- **Untrusted Imported Command Gate:** Imported JSON rules/sequences containing `LaunchProgram` or `RunCommand` steps pause and require explicit user confirmation via prompt before executing.

---

## Architecture

See [ARCHITECTURE.md](ARCHITECTURE.md) for detailed documentation covering the `mask::app::App` coordinator, Zero-CLR Native C++23 UMDF2 transport, Schema v3 `RuleWorkspace` -> `RuleCompiler` -> `CompiledRuleSnapshot` pipeline, threading topology, isolated AVX2/SSE2 kernels, vision/audio sensing, gamepad translation, D3D11/D2D1.1/HLSL Cosmic UI, and verified repository layout.

---

## License & Third-Party Notices

**Copyright (c) 2026 endrusmah. All Rights Reserved.**

This project is proprietary software owned exclusively by **endrusmah**.

- **No Selling or Commercial Use**
- **No Modification or Derivative Works**
- **No Copying or Use in Other Projects**
- **No Redistribution**

See the full terms in [LICENSE](LICENSE). Bundled and transitive third-party components (**HIDMaestro v2.1.0** under `MIT`, **usbip-win2 v0.9.8.1** under `BSD-2-Clause`, and **DsHidMini** under `BSD-3-Clause`) remain subject to their respective licenses; see [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
