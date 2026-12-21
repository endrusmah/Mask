# Mask Engine Architecture

Mask v3 is a pure user-mode (**Ring-3**) Windows x64 C++23 deterministic input automation, composable Rule Chain orchestration, multi-device/layer remapping, perceptual vision & audio sensing, and virtual HID suite powered by **Microsoft GameInput**, **Direct3D 11 / Direct2D 1.1 / DirectWrite**, and **HIDMaestro v2.1.0** UMDF2 virtual hardware — with **zero `.NET` / CoreCLR dependencies in `MaskEngine.exe`**.

---

## 1. Design Principles

1. **Zero-CLR Native C++23 UMDF2 Output (Zero `SendInput`):** `MaskEngine.exe` links only native Win32 and MSVC CRT libraries (`0` `hostfxr`, `mscoree`, or `coreclr` imports, and `0` `SendInput`/`mouse_event`/`keybd_event` calls). Synthetic mouse, keyboard, and gamepad frames enqueue lock-free `64`-byte `OutputBatchItem` packets into `EngineSharedState::outputBatchQueue`, drained by the **MMCSS `"Pro Audio"`** `OutputThreadMain` into `NativeHidTransport::SubmitBatch` (`include/native_hid_transport.hpp`, `src/native_hid_transport.cpp`), which writes directly into `Global\HIDMaestroInput<N>` lock-free seqlocks + `SetEvent` handoffs. When running elevated, cold-path virtual driver installation/provisioning is handled out-of-process by `MaskHidProvisioner.exe` (`src/provisioner/`), tied to the parent via `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`.
2. **Schema v3 Immutable Compilation & Zero-Allocation Hot Path:** Authoring edits mutate `mask::rules::RuleWorkspace` (`include/rule_model.hpp`), which `RuleCompiler` (`include/rule_compiler.hpp`, `src/rule_compiler.cpp`) compiles into an immutable, cache-aligned `CompiledRuleSnapshot` swapped atomically at tick boundaries via `CompiledSnapshotHolder::PublishSnapshot`. Real-time threads never allocate on the heap or take blocking mutexes; they communicate via 64-byte cache-line-aligned lock-free **SPSC** (`SPSCQueue`), Vyukov **MPSC** (`MPSCQueue`), and seqlock snapshots (`EngineSharedState`, `InspectorEventRing<256>`).
3. **Zero Ring-0 / Hook-by-Default Input Monitoring:** Physical keyboard, mouse, and gamepad/motion inputs are ingested through Microsoft **GameInput** (`include/input_pipeline.hpp`, `src/input_pipeline.cpp`, `include/gamepad_engine.hpp`, `src/gamepad_engine.cpp`) and Win32 Raw Input (`GetRawInputDeviceList` in `src/remap_engine.cpp`). `RemapHookPipeline` (`WH_KEYBOARD_LL` / `WH_MOUSE_LL`) stays uninstalled unless enabled rules require hook suppression or active layers define a non-identity `LayerMouseCurve`.
4. **Isolated SIMD & Hardened MSVC x64 Build:** `CMakeLists.txt` enforces MSVC-only Windows x64 C++23 (`/W4 /WX`, default `/fp:precise`, `/GS` enabled). `/arch:AVX2` codegen is strictly isolated to `src/macro_runtime_avx2.cpp` (deadline scan + `16x16` / `32x32` Template SAD), while all remaining translation units compile cleanly without AVX2 and `src/macro_runtime.cpp` provides portable SSE2 fallbacks selected via runtime `__cpuid`.
5. **Perceptual Ring-3 Vision & Zero-Idle Audio Sensing:** `PixelTriggerEngine` (`include/pixel_trigger_engine.hpp`, `src/pixel_trigger_engine.cpp`) samples ROIs strictly via Windows DXGI Desktop Duplication (`32x32` staging texture) with a cached `32x32` GDI `DIBSection` fallback across RGB, HSV (circular hue wrap), CIELAB Delta-E, and `16x16`/`32x32` Template SAD. `AudioTriggerEngine` (`include/audio_trigger_engine.hpp`, `src/audio_trigger_engine.cpp`) captures WASAPI loopback 4-band RMS dBFS and parks at `0%` CPU when no audio condition or meter preview is active.
6. **Modular `mask::app::App` Ownership (Zero Globals):** `include/app.hpp` defines `mask::app::App`, which owns every subsystem, worker thread, `CompiledSnapshotHolder`, and `SRWLOCK`-guarded approval mailbox, routing all UI commands through an O(1) `UiAction` dispatch table (`App::DispatchTable()` in `src/app_commands.cpp`).
7. **Borderless Cosmic Nebula D3D11 + Direct2D 1.1 GPU UI:** `GpuCanvas` (`include/ui_gpu_renderer.hpp`, `src/ui_gpu_renderer.cpp`) composites Direct2D 1.1 + DirectWrite over a DXGI Flip-Model (`DXGI_SWAP_EFFECT_FLIP_DISCARD`) swapchain with an embedded HLSL Cosmic Nebula & Starfield shader. Animations run only while focused and active (`0%` background CPU), and `TrimGpu()` (`IDXGIDevice3::Trim()`) + working-set trim drop resource usage on minimize or tray hide.
8. **Hardware Fail-Safe & Untrusted Import Gate:** `Watchdog` (`include/watchdog.hpp`, `src/watchdog.cpp`) enforces `L-Ctrl + R-Ctrl + Esc`, configurable `100..5000 ms` stall detection (default `400 ms`), crash/console/session-lock neutralization, and full neutral HID release. Imported JSON rules/sequences with `LaunchProgram` or `RunCommand` actions require explicit `WM_APP_APPROVE_IMPORTED_CMD` user approval before executing.

---

## 2. System Topology & Threading Model

```mermaid
flowchart TB
    subgraph Input["Input Acquisition & Switching (Pure User-Mode)"]
        GI["GameInput & Motion Thread\n(input_pipeline.hpp/.cpp, gamepad_engine.hpp/.cpp,\napp_engine_threads.cpp)\nPer-device APP_LOCAL_DEVICE_ID + Virtual VID/PID echo filter"]
        RMHOOK["On-Demand RemapHookPipeline & AppSwitcher\n(remap_engine.hpp/.cpp, app_switcher.hpp/.cpp)\nRaw Input + WH_KEYBOARD_LL/WH_MOUSE_LL +\nLayerMouseCurve + EVENT_SYSTEM_FOREGROUND"]
    end

    subgraph Control["UI, Compilation & Persistence Thread (Win32 / D3D11 / D2D1.1)"]
        APP["mask::app::App Coordinator\n(app.hpp, main.cpp, app_window.cpp, app_commands.cpp,\napp_tray.cpp, app_settings_io.cpp, radial_overlay.hpp/.cpp)"]
        UI["UiRenderer, GpuCanvas & UiAnimator\n(app_view.hpp/.cpp, app_view_canvas.cpp,\napp_view_popovers.cpp, app_view_keymap.cpp,\napp_view_settings.cpp, ui_gpu_renderer.cpp, ui_anim.cpp)"]
        CFG["AppModel, RuleCompiler & JSON v3\n(app_model.hpp/.cpp, rule_model.hpp/.cpp,\nrule_compiler.hpp/.cpp, profile_json_v3.hpp/.cpp,\nprofile_json.hpp/.cpp, app_settings.hpp/.cpp)\nworkspace.v3.json + v1/v2->v3 .bin migration"]
    end

    subgraph Shared["Lock-Free Contracts (core_contracts.hpp, alignas 64)"]
        ES["EngineSharedState\nheartbeats, watchedVkBits, physicalKeyState[256],\nvirtualEchoDown/Up[256], audioPeakDbX100[4],\ninspectorRing<256>, compiledSnapshotGen"]
        SNAP["CompiledSnapshotHolder\nImmutable CompiledRuleSnapshot + ScreenRoi bitmask"]
        Q_IN["MPSCQueue<InputTriggerEvent, 4096>\nSPSCQueue<MacroConfig, 256>"]
        Q_AUX["MPSCQueue<AuxOutputCommand, 1024>"]
        Q_OUT["SPSCQueue<OutputBatchItem, 4096> (64B packets)"]
    end

    subgraph Workers["Real-Time Execution & Auxiliary Engines"]
        RT["EngineThreadMain & MacroRuntime\n(app_engine_threads.cpp, timing_engine.hpp/.cpp,\nmacro_runtime.hpp/.cpp, macro_runtime_avx2.cpp)\nQMK Tap-Hold/Multi-Tap/Chord/SOCD, 32 Layers,\nBezier PointerDelta, Vars/Cooldowns, AVX2/SSE2"]
        PX["PixelTriggerEngine Thread\n(pixel_trigger_engine.hpp/.cpp)\nDXGI Duplication 32x32 / GDI, RGB/HSV/CIELAB/SAD"]
        AU["AudioTriggerEngine Thread\n(audio_trigger_engine.hpp/.cpp)\nWASAPI Loopback 4-Band Biquad RMS (0% idle)"]
        SQ["ComplexSequenceEngine Thread\n(complex_sequence_engine.hpp/.cpp)\nBridge Commands + Legacy Sequences + Approval Gate"]
        WD["Watchdog Safety Thread\n(watchdog.hpp/.cpp)\nPanic Chord, 100..5000ms Stall, ReleaseAllNeutral"]
    end

    subgraph Output["MMCSS Native Output & UMDF2 Hardware (Zero CLR)"]
        OUT["OutputThreadMain (MMCSS 'Pro Audio')\n(app_engine_threads.cpp, hidmaestro_bridge.hpp/.cpp)"]
        NHT["NativeHidTransport (C++23)\n(native_hid_transport.hpp/.cpp)\nGlobal\\HIDMaestroInput<N> Lock-Free Seqlock + SetEvent"]
        HM["HIDMaestro UMDF2 Virtual Hardware\n(Cold-path MaskHidProvisioner.exe in src/provisioner/\nvia JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE)"]
    end

    GI --> Q_IN
    GI --> RMHOOK
    RMHOOK --> Q_AUX
    APP <--> UI
    APP <--> CFG
    CFG -->|"PublishSnapshot()"| SNAP
    APP --> SQ
    APP --> PX
    APP --> AU
    APP --> RMHOOK
    SNAP --> RT
    SNAP --> PX
    SNAP --> AU
    SNAP --> RMHOOK
    Q_IN --> RT
    Q_AUX --> RT
    RT <--> ES
    RT -->|"Enqueue + FlushBatchWake()"| Q_OUT
    RT -->|"RuntimeBridgeCommand"| SQ
    SQ --> Q_AUX
    SQ -.->|"WM_APP_APPROVE_IMPORTED_CMD"| APP
    PX --> SNAP
    PX --> ES
    AU --> ES
    Q_OUT --> OUT
    WD <--> ES
    WD -->|"ReleaseAllNeutralHardware /\nEmergencyTeardownHardware"| NHT
    OUT --> NHT
    NHT -->|"Seqlock Shared Memory"| HM
```

---

## 3. Core Subsystems

### 3.1 Lock-Free Memory Contracts & Typed UI Actions (`include/core_contracts.hpp`, `include/ui_actions.hpp`)
- **64-Byte Cache-Line Isolation:** Producers/consumers, `EngineSharedState`, and `InspectorEventRing<256>` align to `kCacheLineSize` (`64` bytes) to eliminate false sharing.
- **Lock-Free Queues & Contracts:**
  - `MPSCQueue<InputTriggerEvent, 4096>`: Multi-producer physical input transitions pushed into `EngineThreadMain`.
  - `SPSCQueue<MacroConfig, 256>`: Legacy slot updates preserved for `--self-test` compatibility.
  - `MPSCQueue<AuxOutputCommand, 1024>`: `32`-byte commands funneling `RemapEngine` and `ComplexSequenceEngine` actions into `MacroRuntime::ProcessPendingQueues`.
  - `SPSCQueue<OutputBatchItem, 4096>`: **`64`-byte** `alignas(8)` trivially-copyable batch packets (`OutputBatchKind::Mouse = 0`, `Keyboard = 1`, `Gamepad = 2`, `simulatedFlag`, `enqueueTsc`, `benchToken`, `gpButtons`/`gpLt`/`gpRt`/`gpLx..gpRy`, `ruleIndex`).
  - `InspectorEventRing<256>`: Lock-free seqlock ring recording physical, matched, suppressed, and simulated events for the `200 px` Live Event Inspector Drawer.
- **Unrestricted Timing:** `kMinimumPulseFloorNs = 0ULL`; `ClampPressNs` and `ClampReleaseNs` preserve `0 ms` and `<0.05 ms` values untouched.
- **Typed UI Actions (`include/ui_actions.hpp`):** Strongly-typed `ActionKind` + `UiAction` routing all hit-regions and keyboard/mouse interactions cleanly to `App::DispatchTable()`.

### 3.2 Schema v3 Workspace, Compiler & Live Recorder (`include/rule_model.hpp`, `include/rule_compiler.hpp`, `include/macro_recorder.hpp`)
- **`RuleWorkspace` & `RuleProfile` (`include/rule_model.hpp`, `src/rule_model.cpp`):**
  - Supports `globalBase` inheritance, unlimited named `RuleProfile`s with `AutoSwitchConfig` (`.exe` + window title), `DeviceNickname` registry, up to `32` named `LayerDef`s (`0..31`) each with `MouseCurveConfig` and `GamepadProfileConfig`, `RadialMenuConfig`, and `5` Quick-Start Templates (`CreateRuleFromTemplate`).
  - Each `RuleChain` composes `TriggerNode` (`Key`, `MouseButton`, `Wheel`, `Chord`, `TapHold`, `MultiTap`, `SocdPair`, `LayerEnter`, `GamepadButton`, `GamepadAxis`, `OnProfileLoad`, `ManualOnly`) -> `ConditionGroup` (up to `4` nodes: `ScreenRoi`, `AudioPeak`, `StateCheck`, `RandomChance` with `AND`/`OR`/`NOT`) -> unbounded `ActionNode` pipeline (`KeyAction`, `RepeatOutput`, `PointerDelta`, `Wait`, `LoopStart`/`LoopEnd`, `IfCheck`/`ElseBranch`/`EndIf`, `LayerAction`, `SetVar`, `CooldownCheck`, `GamepadOutput`, `TriggerChain`, `LaunchProgram`, `RunCommand`, `RadialMenu`, `Beep`).
- **`RuleCompiler` & `CompiledSnapshotHolder` (`include/rule_compiler.hpp`, `src/rule_compiler.cpp`):**
  - Compiles `RuleProfile` / `RuleWorkspace` into a flat, trivially-copyable, immutable `CompiledRuleSnapshot` with pre-resolved loop/branch jump targets, `ScreenRoi` & `Template16x16`/`Template32x32` tables, `varNameToSlot` (`0..63`), `cooldownNameToSlot` (`0..31`), `watchedVkMask[4]`, `suppressedVkMask[4]`, and `remapWatchedVkMask[4]`.
  - `CompiledSnapshotHolder` swaps generations atomically at tick boundaries (`PublishSnapshot`, `AcquireSnapshot`) and maintains lock-free `ScreenRoi` match bits (`PublishScreenRoiStates`, `IsScreenRoiMatched`).
- **`MacroRecorder` (`include/macro_recorder.hpp`, `src/macro_recorder.cpp`):**
  - Thread-safe (`SRWLOCK` + atomic) live recorder producing `ActionNode` chains (`KeyAction`, mouse buttons, `PointerDelta` `Scroll`, coalesced `RelativeBezier` trajectories, and `Wait`s), with post-capture `QuantizeTimings`, `StripMicroPauses`, and `ScalePlaybackSpeed` (`0.25x..4.0x`).

### 3.3 Deterministic Timing, Runtime & Isolated AVX2 (`include/timing_engine.hpp`, `include/macro_runtime.hpp`, `src/macro_runtime.cpp`, `src/macro_runtime_avx2.cpp`)
- **`TimingEngine`:** Calibrates `__rdtscp()` against `QueryPerformanceCounter()` with Q32.32 `_umul128` fixed-point arithmetic, pairs `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` with bounded spin tails (`Auto`, `MaxPrecision`, `Eco`), and boosts `EngineThreadMain` + `OutputThreadMain` to MMCSS `"Pro Audio"` + `THREAD_PRIORITY_TIME_CRITICAL`.
- **`MacroRuntime`:**
  - Executes both legacy 64-slot `MacroArenaSoA` and Schema v3 `CompiledRuleSnapshot` chains with zero hot-path allocations.
  - Evaluates **QMK/Kanata** `TapHold` (`tappingTermMs`, `permissiveHold`, `holdOnOtherKey`), `MultiTap` (`Tap`/`DoubleTap`/`TripleTap`/`TapThenHold`), `Chord` (`chordWindowMs` suppression + single-key fallback), `Socd` (`LastInput`/`FirstInput`/`Neutral`/`AbsolutePrimary`), 32-layer stack (`MO`/`TG`/`OSL`/`Set`), priority tie-breaking (`Low..Realtime`), concurrency policies (`Ignore`/`Restart`/`Queue`/`Cancel`/`Parallel` up to 32 active instances), 8-level nested loops, `IfCheck`/`ElseBranch`/`EndIf`, `vars[64]`, `cooldownExpireTsc[32]`, de Casteljau Bezier `PointerDelta` curves with fractional remainder accumulator & per-axis variance, and `Exact`/`Uniform`/`Gaussian` (12-term Irwin-Hall `xorshift64*`) jitter.
  - Emits off-hot-path `RuntimeBridgeCommand`s (`LaunchProgram`, `RunCommand`, `Beep`, `RadialMenu`) to `ComplexSequenceEngine` and pushes `InspectorEvent` records into `EngineSharedState::inspectorRing`.
- **Strictly Isolated `/arch:AVX2` TU (`src/macro_runtime_avx2.cpp`):** Contains `EvaluateExpiredMaskAvx2Bmi2Impl`, `ComputeTemplateSad16x16Avx2`, and `ComputeTemplateSad32x32Avx2` (`_mm256_sad_epu8`), dispatched via runtime `__cpuid` with bit-exact SSE2 fallbacks (`_mm_sad_epu8`) in `src/macro_runtime.cpp`.

### 3.4 Zero-CLR Native C++23 UMDF2 Transport & Cold-Path Provisioner (`include/native_hid_transport.hpp`, `src/native_hid_transport.cpp`, `include/hidmaestro_bridge.hpp`, `src/hidmaestro_bridge.cpp`, `src/provisioner/`)
- **`NativeHidTransport`:** Pure native C++23 client implementing the `HIDMaestro.Core.dll` v2.1.0 shared-memory binary layout (`HIDMaestroSharedInput` 362B, `HIDMaestroSharedAck` 688B, `HIDMaestroSharedSignal` 256B, `HIDMaestroSharedOutput` 16904B, `HIDMaestroSharedVersion` 64B) across `Global\HIDMaestroInput<N>`, `Global\HIDMaestroInputEvent<N>`, `Global\HIDMaestroSignal<N>`, `Global\HIDMaestroInputAck<N>`, and `Global\HIDMaestroOutput<N>`.
  - Writes seqlock frames (`SeqNo` odd -> payload copy -> release fence -> `SeqNo` even -> signal handoff / `SetEvent`), handles Mouse (`logitech-g502-hero` etc.), 6-KRO Keyboard (`keychron-q6` etc.), and Gamepad (`xbox-360-wired`, `xbox-series-xs`, `dualsense`) reports, supports `Simulate-Only` dry-run mode and `InitializeLoopbackBench()`, and provides `SubmitBatch(const OutputBatchItem*, count, dryRun, simulateOnly)`.
- **`HIDMaestroHost` (`include/hidmaestro_bridge.hpp`, `src/hidmaestro_bridge.cpp`):** Native C++23 facade delegating directly to `NativeHidTransport::Instance()` (plus `VkToHMKey` USB HID Usage Page `0x07` translation).
- **`MaskHidProvisioner.exe` (`src/provisioner/Mask.HIDMaestroProvisioner.csproj`, `src/provisioner/Program.cs`):** Optional `.NET 10` cold-path elevated helper launched out-of-process under a `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` Job Object only when Administrator hardware provisioning is requested. Controlled via single-line JSON stdout and `stdin` commands (`swap`, `teardown`, `teardown-all`). *(Legacy `src/bridge/` files remain unreferenced by `MaskEngine` in `CMakeLists.txt`.)*

### 3.5 Perceptual Vision & Audio Sensing (`include/pixel_trigger_engine.hpp`, `src/pixel_trigger_engine.cpp`, `include/audio_trigger_engine.hpp`, `src/audio_trigger_engine.cpp`)
- **`PixelTriggerEngine`:**
  - Each active display lazily initializes DXGI Desktop Duplication on the adapter owning that display. Readback uses a mapped system surface when available, otherwise a staging atlas of 64 individual pixels or 32 regions up to 32�32. Identical requests share a readback. The GDI fallback combines consecutive rectangles that fit one 32�32 DIB on one monitor.
  - Compiled RGB AnyPixel rules cache their per-channel bounds per snapshot. The SSE2 test checks the center first and then four pixels per comparison. Clean regions can reuse a settled decision. Preview, pending reactions, persistence in progress, changed coordinates and ColorChange baselines retain their evaluation path.
  - The coordinator can rearm a single zero-duration, zero-cooldown screen tap immediately in MaxPrecision while its condition stays true. It checks pause, suppression, layer, application, condition and output backlog on subsequent ticks. Ignore concurrency keeps rising-edge behavior. A zero-duration tap on an unheld key reserves both queue entries under the producer guard. One release store publishes the pair. The consumer sends both frames under the same transport guard with separate sequence numbers. Timed pulses continue to use the timing engine.
  - Evaluates **`Rgb`** (per-channel tolerances), **`Hsv`** (LUT sRGB->HSV with circular hue wrap `min(|dH|, 360 - |dH|)`), **`CieLab`** (precomputed 13 KB sRGB->Linear->XYZ->Lab LUT + Delta-E), and **`TemplateSad`** (`16x16` / `32x32` grayscale crops via `ComputeTemplateSad16x16`/`32x32`), with `Fixed` / `ScreenCenter` / `CursorRelative` anchors, `persistenceFrames` debounce, and `AND`/`OR`/`NOT` group evaluation.
- **`AudioTriggerEngine`:**
  - Captures system audio via WASAPI Loopback (`IAudioClient` + `AUDCLNT_STREAMFLAGS_LOOPBACK`, IEEE Float32 + PCM 16/24/32-bit), computing 4-band RMS dBFS (`Full`, `Low <250 Hz`, `Mid 250–4000 Hz`, `High >4000 Hz` cascaded 2nd-order Butterworth IIR biquads), publishing `audioPeakDbX100[0..3]` to `EngineSharedState`, checking `persistenceMs` hysteresis, and parking at `0%` CPU when unused.

### 3.6 Input, Gamepad, Remap, Sequences, AppSwitcher, RadialOverlay & Watchdog
- **`InputDispatcher` & GameInput (`include/input_pipeline.hpp`, `src/input_pipeline.cpp`):** Reads 16 physical `IGameInput` device slots (`APP_LOCAL_DEVICE_ID`), filters active virtual VID/PID echoes, translates `OutputBatchItem` frames, stamps virtual echo tokens when `!simulateOnly`, and records `OnPhysicalInputForInspector` events.
- **`GamepadEngine` (`include/gamepad_engine.hpp`, `src/gamepad_engine.cpp`):** Polls `GameInputKindGamepad` and optional `GameInputKindMotion` gyro data, providing Stick-to-WASD + outer-ring sprint, Stick/Gyro-to-Mouse with inner/outer deadzones & gamma, Dual-Stage analog triggers, and KBM-to-Virtual-Gamepad `64`-byte `OutputBatchItem::MakeGamepad` frame generation.
- **`RemapEngine` & `RemapHookPipeline` (`include/remap_engine.hpp`, `src/remap_engine.cpp`):** Enumerates Raw Input devices (`GetRawInputDeviceList`), evaluates Schema v3 & legacy remap rules, gates `WH_KEYBOARD_LL` / `WH_MOUSE_LL` strictly to active hook needs or non-identity `LayerMouseCurve`, applies per-layer mouse curves with sub-pixel residual accumulation, and protects safety keys (`VK_ESCAPE`, `VK_CONTROL`, pause/stop-all).
- **`ComplexSequenceEngine` (`include/complex_sequence_engine.hpp`, `src/complex_sequence_engine.cpp`):** Executes off-hot-path `RuntimeBridgeCommand`s (`LaunchProgram`, `RunCommand`) and legacy sequences, parking on `wakeEvent_` at `0%` CPU and enforcing `CommandApprovalFn` -> `WM_APP_APPROVE_IMPORTED_CMD` fail-closed approval for untrusted imports.
- **`AppSwitcher` (`include/app_switcher.hpp`, `src/app_switcher.cpp`):** Uses `SetWinEventHook(EVENT_SYSTEM_FOREGROUND, ...)` on the UI thread (`QueryFullProcessImageNameW` + `GetWindowTextW`) to auto-switch active profiles by `.exe` / window title, plus `EnumerateRunningApps` (`DWMWA_CLOAKED` filter).
- **`RadialOverlay` (`include/radial_overlay.hpp`, `src/radial_overlay.cpp`):** Renders a `WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT` radial wheel via `ID2D1DCRenderTarget` + DirectWrite onto a 32-bit premultiplied BGRA `DIBSection` and `UpdateLayeredWindow`, staying hidden at `0%` idle CPU when inactive.
- **`Watchdog` (`include/watchdog.hpp`, `src/watchdog.cpp`):** Samples heartbeats every `25 ms` with configurable `100..5000 ms` stall timeout (default `400 ms`), monitors `L-Ctrl + R-Ctrl + Esc`, installs SEH crash and console handlers, and invokes native `ReleaseAllNeutralHardware()` / `EmergencyTeardownHardware(false)`.

### 3.7 Application Coordinator, Persistence & Cosmic Rule Chain UI
- **Coordinator & Entry (`include/app.hpp`, `src/main.cpp`, `src/app_window.cpp`, `src/app_commands.cpp`, `src/app_tray.cpp`, `src/app_settings_io.cpp`, `src/app_engine_threads.cpp`, `src/app_selftest.cpp`):**
  - `main.cpp` parses `--self-test`, `--bench`, `--relaunch`, `--minimized`, sets Per-Monitor V2 DPI awareness, enforces single-instance mutex, and heap-allocates `mask::app::App`.
  - `app_engine_threads.cpp` drives `GameInputThreadMain`, `EngineThreadMain`, and MMCSS `"Pro Audio"` `OutputThreadMain`.
  - `app_selftest.cpp` runs all **25** `--self-test` checks and the `--bench` loopback benchmark. See README.md for results.
  - Each native report publishes a local 64-bit tag before the stable shared sequence. The two highest bits identify mouse, keyboard or gamepad. The next 30 bits track attachments and wraps within that transport instance. The low 32 bits match the HIDMaestro sequence. The HID payload layout stays unchanged. Telemetry samples the latest tag and delivered sequence independently, so a concurrent write may separate the two samples.
- **Persistence & Migrations (`include/app_model.hpp`, `src/app_model.cpp`, `include/app_settings.hpp`, `src/app_settings.cpp`, `include/profile_json_v3.hpp`, `src/profile_json_v3.cpp`, `include/profile_json.hpp`, `src/profile_json.cpp`):**
  - Atomic `.tmp -> ReplaceFileW -> .bak` storage for `workspace.v3.json` alongside legacy v1/v2/v3 `.bin` -> v3 migration (`profiles*.bin`, `sequences*.bin`, `triggers*.bin`, `remaps*.bin`, `settings.bin` with `.bak` preservation) and UTF-8 JSON export/import with `untrustedImport` flagging.
- **Modular Cosmic D3D11 / D2D1.1 / HLSL UI (`include/ui_gpu_renderer.hpp`, `src/ui_gpu_renderer.cpp`, `include/ui_anim.hpp`, `src/ui_anim.cpp`, `include/app_view*.hpp`, `src/app_view*.cpp`):**
  - `app_view.cpp` & `app_view_canvas.cpp`: `4-band` borderless Cosmic Nebula chrome, `48 px` collapsed & `#38BDF8 -> #A855F7` expanded Rule Cards, `TRIGGER -> CONDITION -> ACTIONS` pipeline, `15x15` ROI loupe, Pulse Waveform Oscilloscope, Pointer Offset Curve graph, Bottom Modifier Strip, `Simulate Only` toggle, and sliding `200 px` Live Event Inspector Drawer.
  - `app_view_keymap.cpp`: Visual 104-key ANSI Keyboard & Virtual Mouse **Keymap Grid** with `0..15+` layer selector, safety-key lock icons, live press glow, and Selected-Key Inspector.
  - `app_view_popovers.cpp`: All `17` anchored popovers, `TemplatePicker`, context menus, recorder post-capture tools, and `780 x 520` `PopOutSequence` Studio.
  - `app_view_settings.cpp`: Centered `760 x 540` 5-tab Settings Modal (`Engine & HID Hardware`, `Devices & Layers`, `Safety & Hotkeys`, `Appearance & Shader`, `Profiles, Import & Security`).
  - *(Note: `src/app_view_editors.cpp` remains on disk as an uncompiled legacy artifact excluded from `MaskEngine` in `CMakeLists.txt`.)*

---

## 4. Verified Repository Layout

```text
Mask/
├── CMakeLists.txt                   # MSVC-only x64 C++23 build, isolated AVX2 TU, /GS, MaskProvisioner
├── README.md                        # Overview, measured --bench/--self-test, features, build & safety
├── ARCHITECTURE.md                  # System architecture, concurrency topology & verified module map
├── LICENSE                          # Exclusive proprietary license (endrusmah)
├── THIRD-PARTY-NOTICES.md           # Attributions for HIDMaestro (MIT), usbip-win2, DsHidMini
├── .gitignore                       # Excludes build/, bin/obj/, backups, temp .obj & *.bin files
├── assets/
│   └── mask.ico                     # Multi-resolution application icon (16..256 px)
├── lib/
│   └── HIDMaestro.Core.dll          # HIDMaestro v2.1.0 runtime (used by optional MaskHidProvisioner.exe)
├── resources/
│   ├── mask.rc                      # Win32 icon & VS_VERSION_INFO resource script
│   └── resource.h                   # Resource ID & version resource macros
├── include/
│   ├── app.hpp                      # mask::app::App coordinator (owns all Schema v3 subsystems)
│   ├── app_model.hpp                # AppModel, RuleWorkspace, effectiveProfile & v3/legacy storage
│   ├── app_settings.hpp             # AppSettings (v1/v2->v3), power/spin modes, watchdogTimeoutMs
│   ├── app_switcher.hpp             # EVENT_SYSTEM_FOREGROUND per-app profile auto-switcher
│   ├── app_view.hpp                 # Cosmic theme tokens, UiHitRegion, UiFrameState, UiRenderer
│   ├── app_view_keymap.hpp          # Keymap Grid sub-view interface (RenderKeymapGrid)
│   ├── app_view_popovers.hpp        # Popovers, context menus & PopOutSequence studio interface
│   ├── app_view_settings.hpp        # 5-tab Settings Modal interface (RenderSettingsModal)
│   ├── audio_trigger_engine.hpp     # WASAPI Loopback 4-band RMS dBFS trigger (0% idle CPU)
│   ├── complex_sequence_engine.hpp  # Bridge command executor, legacy sequences & approval gate
│   ├── core_contracts.hpp           # SPSC/MPSC queues, 64B OutputBatchItem, InspectorEventRing
│   ├── gamepad_engine.hpp           # GameInput Gamepad/Motion <-> KBM & 64B virtual gamepad frames
│   ├── hidmaestro_bridge.hpp        # Native C++23 HIDMaestroHost facade & VK -> HID Usage lookup
│   ├── input_pipeline.hpp           # GameInput multi-device acquisition & batched InputDispatcher
│   ├── macro_recorder.hpp           # Live MacroRecorder + Quantize / StripMicroPauses / SpeedScale
│   ├── macro_runtime.hpp            # MacroArenaSoA, Schema v3 QMK/Kanata runtime & AVX2/SSE2 SAD API
│   ├── native_hid_transport.hpp     # Zero-CLR NativeHidTransport seqlock client & provisioner host
│   ├── pixel_trigger_engine.hpp     # DXGI/GDI ROI sensing (RGB/HSV/CIELAB/SAD) & 15x15 loupe
│   ├── profile_json.hpp             # Legacy UTF-8 JSON v2 profile parser/serializer & upgrade test
│   ├── profile_json_v3.hpp          # Schema v3 workspace.v3.json, single-profile & single-rule JSON
│   ├── radial_overlay.hpp           # Per-pixel alpha D2D Radial Menu Overlay (UpdateLayeredWindow)
│   ├── remap_engine.hpp             # Multi-device/layer remapper, Raw Input, curves & hook pipeline
│   ├── rule_compiler.hpp            # RuleCompiler -> CompiledRuleSnapshot & CompiledSnapshotHolder
│   ├── rule_model.hpp               # Schema v3 RuleWorkspace, RuleProfile, RuleChain & 5 templates
│   ├── timing_engine.hpp            # TSC calibration, High-Res Waitable Timer & MMCSS Pro Audio
│   ├── ui_actions.hpp               # Strongly-typed ActionKind enum & UiAction payload
│   ├── ui_anim.hpp                  # SpringValue / SmoothValue animator & 5 cosmic palettes
│   ├── ui_gpu_renderer.hpp          # GpuCanvas (D3D11 Flip-Model, D2D1.1, DWrite, TrimGpu)
│   └── watchdog.hpp                 # Configurable stall monitor, panic chord & neutral HID release
└── src/
    ├── main.cpp                     # Slim CLI/GUI entry point, mutex, DPI awareness & heap App
    ├── app_window.cpp               # Borderless Win32 loop, timers, eyedropper & approval UI
    ├── app_commands.cpp             # Single O(1) UiAction DispatchTable & JSON file dialogs
    ├── app_tray.cpp                 # Win11 DWM chrome, DPI icons, tray lifecycle & 5s trim
    ├── app_settings_io.cpp          # Engine/model sync, snapshot publish, OutputWorker & relaunch
    ├── app_engine_threads.cpp       # EngineThreadMain, MMCSS OutputThreadMain & GameInput thread
    ├── app_selftest.cpp             # 25-check --self-test & native --bench verification harnesses
    ├── app_model.cpp                # workspace.v3.json persistence, starter rules & v1/v2 migration
    ├── app_settings.cpp             # Settings sanitization, atomic v1/v2->v3 migration & Run-key
    ├── app_switcher.cpp             # Foreground window hook, .exe/title scoring & running app list
    ├── app_view.cpp                 # Cosmic chrome, 4-band layout & shared D2D drawing helpers
    ├── app_view_canvas.cpp          # Rule Chain cards, oscilloscope, ROI loupe & Inspector drawer
    ├── app_view_keymap.cpp          # Visual 104-key ANSI Keyboard & Virtual Mouse Keymap Grid
    ├── app_view_popovers.cpp        # 17 popovers, context menus & 780x520 PopOutSequence Studio
    ├── app_view_settings.cpp        # Centered 760x540 5-tab Settings Modal
    ├── app_view_editors.cpp         # Uncompiled legacy v2 editor view (excluded from CMakeLists.txt)
    ├── audio_trigger_engine.cpp     # WASAPI Loopback biquad RMS meters & persistence gating
    ├── complex_sequence_engine.cpp  # Off-hot-path bridge commands, legacy sequences & trust gate
    ├── gamepad_engine.cpp           # Stick-to-WASD, Stick/Gyro-to-Mouse, Dual-Stage & KBM->Gamepad
    ├── hidmaestro_bridge.cpp        # Native C++23 HIDMaestroHost wrapper delegating to NativeHidTransport
    ├── input_pipeline.cpp           # GameInput callbacks, echo suppression & 64B OutputBatchItem
    ├── macro_recorder.cpp           # Live capture, Bezier coalescing, Quantize/Strip/Scale tools
    ├── macro_runtime.cpp            # Schema v3 QMK/Kanata runtime, Bezier curves & SSE2 fallbacks
    ├── macro_runtime_avx2.cpp       # Isolated /arch:AVX2 + BMI2 deadline scan & 16x16/32x32 SAD TU
    ├── native_hid_transport.cpp     # Lock-free Global\HIDMaestroInput<N> seqlock & Job-bound launcher
    ├── pixel_trigger_engine.cpp     # DXGI/GDI ROI sampling, RGB/HSV/CIELAB/SAD & persistence debounce
    ├── profile_json.cpp             # Legacy JSON v2 parser/serializer & v2->v3 upgrade helpers
    ├── profile_json_v3.cpp          # Schema v3 JSON parser/serializer & full-bank .bin migration
    ├── radial_overlay.cpp           # ID2D1DCRenderTarget + UpdateLayeredWindow radial menu wheel
    ├── remap_engine.cpp             # Raw Input inventory, LayerMouseCurve & on-demand hook pipeline
    ├── rule_compiler.cpp            # Compiles RuleProfile/Workspace into flat CompiledRuleSnapshot
    ├── rule_model.cpp               # Schema v3 RuleWorkspace defaults, helpers & 5 Quick-Start Templates
    ├── timing_engine.cpp            # TSC/QPC calibration, hybrid sleep-spin & MMCSS Pro Audio
    ├── ui_anim.cpp                  # Spring/smooth stepping, ripple physics & focus-gated idle logic
    ├── ui_gpu_renderer.cpp          # Embedded kCosmicNebulaHlsl shader, D3D11/D2D1.1 rendering
    ├── watchdog.cpp                 # Configurable stall monitor, panic chord & neutral HID teardown
    ├── provisioner/
    │   ├── Mask.HIDMaestroProvisioner.csproj
    │   └── Program.cs               # Optional .NET 10 cold-path elevated UMDF2 provisioner EXE
    └── bridge/
        ├── Mask.HIDMaestroBridge.csproj
        └── HIDMaestroBridge.cs      # Legacy v2 bridge reference (unlinked by MaskEngine)
```
