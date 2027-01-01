# Mask v3.0 Architecture

Mask v3.0 is a native Windows x64 C++23 desktop application for deterministic mouse, keyboard, and
gamepad automation. Users compose flows (`Trigger -> Logic -> Actions`) in a monochrome node-graph
editor. Each edit compiles into an immutable runtime program executed by real-time engine threads,
and all synthetic input leaves the process through the native HIDMaestro v2.1.0 virtual-HID
shared-memory transport (never `mouse_event` or `keybd_event`). The one exception is the experimental,
off-by-default setting "Send input through Windows" and key nodes whose "Send with" is Windows, which use
`SendInput` (`hid/windows_input`).

---

## 1. Design Pillars

1. **Unified Monochrome Swiss Instrument UI (Obsidian / Paper)**
   - Two grayscale palettes defined in `include/ui/theme_monochrome.hpp`: **Obsidian** (default dark,
     `#000000` canvas) and **Paper** (inverted light, `#F5F5F5` canvas).
   - **Single Color Island**: everything in the application is strictly grayscale except live
     screen-color previews (`ColorSwatch`, `15x15` `ColorLoupe`, ROI thumbnails), which render true
     RGB framed by a `1px` `inkPrimary` border.
   - Crisp geometry: `1px` pixel-snapped strokes (`+0.5` DIP), `4px` control radii, `8px` node card
     radii, `0px` pane edges, zero drop shadows, zero glows, zero legacy Cosmic shaders.
   - **Collapsible three-pane shell**: 48px top bar, left node list (`240px <-> 40px` rail),
     center infinite dot-grid canvas with a toolbar, right settings pane (`310px <-> 40px` rail) and a
     28px status bar. Panes collapse by themselves in narrow windows; `F11` hides both.
   - **Deterministic Motion & 0% Idle CPU**: `ui::MotionSystem` steps damped springs with fixed
     `1/480 s` substeps (`Full` springs, `Reduced` 100ms linear, `Off` snap). The Win32 animation
     timer runs only while the window is focused, not minimized, and `MotionSystem::NeedsFrame()` or
     active live preview/telemetry/caret requires redraw. On minimize or tray hide, `GpuCanvas::TrimGpu()`
     (`IDXGIDevice3::Trim()`) and working-set trimming run.
   - Plain-English workspace copy: engineering jargon and diagnostics appear only inside the collapsed
     `Settings -> Diagnostics` section and CLI flags (`--self-test`, `--bench`).

2. **Immutable Snapshot Compilation & Lock-Free Hot Path**
   - Real-time engine threads never allocate on the heap, never acquire blocking mutexes, and never
     perform file/registry/UI I/O.
   - UI -> Engine communication uses atomic generation-swapped `CompiledRuleSnapshot` buffers and
     cache-aligned lock-free queues/atomics in `include/core/core_contracts.hpp`.
   - Engine -> UI execution feedback uses relaxed atomic counters/timestamps in
     `include/core/graph_telemetry.hpp` to trigger node header white flashes (`160ms`), wire pulse
     pills (`140ms`), and `>60Hz` marching-ant current animations.

3. **100% Native Virtual-HID Output (Zero `.NET` on Hot Path)**
   - `MaskEngine.exe` links only native Win32/DirectX/GameInput system libraries -- zero `.NET`,
     `hostfxr`, `mscoree`, or `coreclr` runtime dependency.
   - Synthetic input is written directly by C++23 code in `src/hid/native_hid_*.cpp` into the
     verified `#pragma pack(push, 1)` HIDMaestro v2.1.0 UMDF2 shared-memory IPC layout using
     seqlock synchronization (`SharedInput`, `SharedAck`, `SharedSignal`, `SharedOutput`,
     `SharedVersion`).
   - The optional out-of-process `MaskHidProvisioner.exe` (`src/hid/provisioner/`) runs strictly on
     the **cold path** when elevated hardware provisioning/teardown is required.

4. **Defense-in-Depth Safety**
   - Panic chord (`L-Ctrl + R-Ctrl + Esc`) and engine heartbeat stall detection live on the
     dedicated `Watchdog` thread (`src/core/watchdog.cpp`).
   - Protected Pause (`F8`) and Stop-All hotkeys cannot be remapped or suppressed.
   - Session lock (`WTS_SESSION_LOCK`) pauses automation when configured.
   - Imported JSON flows containing `Launch App` or `Run Command` nodes are flagged `untrusted`
     until explicitly confirmed by the user (`MessageBoxW` trust gate + hatched hazard badge), with
     a second approval gate at runtime inside `ComplexSequenceEngine`.

---

## 2. Domain Folder Layout

All source files live in mirrored domain folders under `include/<domain>/` and `src/<domain>/`.
`CMakeLists.txt` recursively globs `src/*.cpp` (`CONFIGURE_DEPENDS`, excluding `src/hid/provisioner/`)
with `/W4 /WX /permissive- /utf-8` and C++23 enforced. See `docs/FILE_MAP.md` for a one-line map
of every file.

| Domain | Responsibility |
| --- | --- |
| `app/` | `App` coordinator, Win32 window/tray lifecycle, command routing, graph-to-engine wiring, engine coordinator thread, CLI `--self-test` / `--bench`. |
| `core/` | Lock-free contracts (`EngineSharedState`, queues, `MacroConfig`), `GraphTelemetry`, `TimingEngine` (TSC + `Pro Audio` MMCSS + EcoQoS disable), and `Watchdog`. |
| `engine/` | `RuleWorkspace`/`RuleProfile` v3 model, `RuleCompiler`, immutable `CompiledRuleSnapshot`, `MacroRuntime` (SSE2 + isolated AVX2 TU), `MacroRecorder`, `ParallelRuleScheduler`, 3-lane `ParallelOutputHub`, and `ComplexSequenceEngine`. |
| `graph/` | Plain `GraphData`, append-only `node_catalog`, undo/redo `GraphDocument`, layered `graph_layout`, `graph_compiler` (`GraphData -> RuleProfile`), `"mask.graph"` v3 JSON, atomic `graph_store` (`bank_01..03.bin`), and `json_lite`. |
| `hid/` | Native C++23 HIDMaestro v2.1.0 shared-memory seqlock transport (`NativeHidTransport`), `HIDMaestroHost` bridge, and cold-path out-of-process .NET `provisioner/`. |
| `input/` | Microsoft GameInput reading pipeline, virtual-echo filtering, Raw Input correlation, multi-device `RemapEngine`, bidirectional `GamepadEngine`, and `SetWinEventHook` `AppSwitcher`. |
| `persist/` | `AppModel` workspace wrapper, binary `AppSettings` (v1/v2 -> v3 migration, startup/Task Scheduler), legacy `profile_json`, and Schema v3 `profile_json_v3`. |
| `sensing/` | Pure Ring-3 `PixelTriggerEngine` (DXGI Desktop Duplication + atomic 1x1 path + GDI fallback; RGB/HSV/CIELAB/SAD), WASAPI loopback `AudioTriggerEngine`, and capture-excluded `15x15` `GlobalEyedropperOverlay`. |
| `ui/` | D3D11/DXGI Flip-Model + Direct2D 1.1 + DirectWrite `GpuCanvas`, monochrome theme & `MotionSystem`, `ui_kernel`, `widgets*`, three-pane `shell_*`, node-graph `canvas_*`, `inspector_*`, `settings_modal`, and `radial_overlay`. |

---

## 3. System Topology & Data Flow

```mermaid
flowchart LR
    subgraph UI["UI Thread (Idle = 0% CPU)"]
        Shell["shell_* (Palette / TopBar / Inspector)"]
        Canvas["canvas_* (Dot-Grid Graph + Wires)"]
        Doc["GraphDocument (Undo/Redo, bank_01..03.bin)"]
        GComp["GraphCompiler (GraphData -> RuleProfile)"]
        RComp["RuleCompiler (Flat Immutable Snapshot)"]
        Gpu["GpuCanvas (D3D11 Flip-Model + D2D 1.1 / DWrite)"]
    end

    subgraph Sync["Lock-Free Boundary"]
        Snap["CompiledSnapshotHolder (Atomic Gen Swap)"]
        Queues["Core Lock-Free Queues + EngineSharedState"]
        Telem["GraphTelemetry (Relaxed Atomics)"]
    end

    subgraph Sensing["Ring-3 Sensing Workers (Off Hot Path)"]
        Pix["PixelTriggerEngine (DXGI DD / GDI, RGB/HSV/Lab/SAD)"]
        Aud["AudioTriggerEngine (WASAPI Loopback)"]
    end

    subgraph Input["Input Sources & Hook Thread"]
        GI["InputPipeline (GameInput + Echo Filter)"]
        Raw["RemapEngine (Raw Input + LL Hooks)"]
        Pad["GamepadEngine (GameInput Bidirectional)"]
    end

    subgraph RT["Real-Time Engine Threads"]
        Coord["Engine Coordinator (MMCSS Pro Audio)"]
        Sched["ParallelRuleScheduler (Parked Worker Pool)"]
        Seq["ComplexSequenceEngine (Multi-Step + Approval Gate)"]
        Hub["ParallelOutputHub (3 Lanes: Mouse / KB / Gamepad)"]
    end

    subgraph Safety["Safety Fail-Safe"]
        WD["Watchdog Thread (Panic Chord + Heartbeat)"]
    end

    subgraph HID["Native Virtual-HID Transport"]
        SHM["NativeHidTransport (C++23 Seqlock IPC)"]
        Drv["HIDMaestro v2.1.0 UMDF2 Driver"]
        Prov["MaskHidProvisioner.exe (Cold Path Only)"]
    end

    Shell --> Doc
    Canvas --> Doc
    Doc --> GComp --> RComp --> Snap
    Shell --> Gpu
    Canvas --> Gpu
    Telem --> Canvas

    GI --> Queues
    Raw --> Queues
    Pad --> Queues
    Pix --> Queues
    Aud --> Queues

    Snap --> Coord
    Snap --> Sched
    Queues --> Coord
    Coord --> Sched
    Sched --> Telem
    Sched --> Seq
    Seq --> Hub
    Sched --> Hub
    Hub --> SHM --> Drv
    Prov -. "Elevated Setup/Teardown" .-> Drv

    WD -->|"SafeStop / Neutral Release"| Hub
    WD -->|"Emergency Teardown"| SHM
```

---

## 4. Compilation & Execution Pipeline

1. **Graph Authoring & Persistence (`src/graph/`)**
   - Every bank (`bank_01.bin` .. `bank_03.bin`) is backed by a `GraphDocument` with snapshot-based
     undo/redo, merge coalescing, clipboard JSON fragments, and layered auto-layout.
   - `node_catalog.cpp` is the single append-only source of truth for every node kind's ports,
     parameter keys, defaults, and inline previews.
   - Saves write `<path>.tmp`, flush to disk, and atomically swap via `ReplaceFileW` keeping `.bak`.
     Legacy rule-profile banks migrate one-way via `graph_store_legacy.cpp`.

2. **Two-Stage Compilation (`GraphDocument -> RuleProfile -> CompiledRuleSnapshot`)**
   - Stage 1 (`GraphCompiler`, `src/graph/graph_compiler*.cpp`): walks each enabled trigger node
     (plus any parallel trigger wires) and linearizes branches (`IfCheck`/`ElseBranch`/`EndIf` with
     join continuations) into `mask::rules::RuleChain`s inside a `RuleProfile`, producing inline
     diagnostics and a `nodeTelemetrySlot` index table.
   - Stage 2 (`RuleCompiler`, `src/engine/rule_compiler.cpp`): flattens the resolved `RuleProfile`
     (Global Base + Active Profile + layers `0..31`) into contiguous, cache-aligned arrays with zero
     pointers or heap indirections, published atomically via `CompiledSnapshotHolder`.

3. **Scheduling & Timing (`src/core/timing_engine.cpp`, `src/engine/parallel_rule_scheduler*.cpp`)**
   - `TimingEngine` calibrates TSC frequency, disables Windows EcoQoS/power throttling on real-time
     threads, boosts critical threads via `AvSetMmThreadCharacteristicsW(L"Pro Audio")`, and uses
     adaptive wait-then-spin deadline pacing.
   - `ParallelRuleScheduler` drains input/sensing queues at tick boundaries, evaluates composite
     triggers, SOCD, chords, tap-hold, multi-tap, and dynamic timers, and dispatches rule chains to
     a parked real-time worker pool with zero allocations.
   - The legacy/fallback 64-slot deadline engine and template-SAD kernels live in `MacroRuntime`
     with CPUID runtime dispatch between baseline SSE2 (`macro_runtime.cpp`) and an isolated
     `/arch:AVX2` translation unit (`macro_runtime_avx2.cpp`).

4. **3-Lane Parallel Output Hub (`src/engine/parallel_output_*.cpp`)**
   - Dedicated Mouse, Keyboard, and Gamepad lane threads drain lock-free FIFOs independently so slow
     or bursty traffic on one device class never stalls another.
   - A 64-worker priority-tiered ownership bitmask compositor (`Low`, `Normal`, `High`, `Realtime`)
     resolves overlapping holds and preemption cleanly and supports instant neutral release.
   - Rule workers keep their real-time priority while asleep; raising it after a trigger arrived
     doubled the delay of the first click after a pause. With no rules, or paused, the engine only
     ticks every 40 ms for the watchdog; input, stop and panic wake it at once.

5. **Native HIDMaestro v2.1.0 Shared-Memory Transport (`src/hid/`)**
   - `NativeHidTransport` encodes verified wire reports and writes them into the UMDF2 driver's
     shared-memory input region using an odd/even seqlock (`seqNo`, skipping `0 -> 2`), pairing
     with `SharedAck` delivery acknowledgements and release-on-exit fail-safe slots.
   - **Registration before speed.** The shared section holds one frame, so a new one is written only
     after the driver took the last (`WaitForRoomLocked`). A refusal is `SubmitResult::Busy`: the lane
     thread keeps the item and tries again. Only a stop/panic release may replace an undelivered frame.
   - A driver that joins the multi-frame queue (`hid/hid_ring_contract.hpp`, `native_hid_ring.cpp`) takes up to
     63 waiting frames instead of one; a stop still goes out next. No released driver does so yet: the driver's
     half is a patch in `third_party/hidmaestro_ring/`, and without it nothing changes.
   - Behind the driver, Windows' own mouse/keyboard queue (about 100 entries) drops overflow silently.
     Raw Input reports from Mask's own device feed the `EdgeLedger`; at most 32 edges are in flight.
     Without reports the transport falls back to a fixed pace, which cannot detect a loss.
   - Edges are never resent: a late confirmation would turn that into a double click. They are counted
     as lost, and a late report takes the loss back.
   - A press and its release enter a lane together or not at all. A full lane returns
     `HubSubmit::Full`; the last 512 entries are kept for releases. Workers retry, the coordinator
     counts the press as rejected. A seventh ordinary key is refused, never swapped in.
   - Stop/panic moves the lane's `discardBefore` mark: queued items are dropped and every wait ends.
   - Holds are kept when the device stalls: a release waits until the press has been down, as Windows
     saw it, for as long as the rule asked. Only a report later than usual moves the release, so an
    ordinary report delay does not slow a repeating key. Frame-safe mode adds a minimum hold and gap.
   - A toggled flow ends at the next press of its trigger; "stop when released" does not apply to it. A
     flow stopped half way lets go of keys its "press" steps left down; one that finishes keeps them.
   - An endless loop pass that only checked something naps 500 us, so it cannot take a whole core.
   - `InputPipeline` stamps virtual-echo tokens so synthetic outputs are never re-consumed as
     physical user input.

---

## 5. Threading & Priority Model

| Thread | Ownership | Scheduling / Notes |
| --- | --- | --- |
| UI / Main Win32 thread | `src/app/app_window*.cpp`, `src/ui/*` | Event-driven; animation timer runs only while focused, visible, and animating/live; `TrimGpu()` on minimize/tray. |
| Engine Coordinator | `src/app/app_engine_threads.cpp` | `BoostThreadToProAudio()`: `Pro Audio` MMCSS, `THREAD_PRIORITY_TIME_CRITICAL`; syncs snapshots, ticks scheduler, pumps heartbeat. |
| Rule Scheduler Workers | `src/engine/parallel_rule_scheduler_worker.cpp` | Parked pool awakened for concurrent flows; zero allocations, `TimingEngine` phase-locked waits. |
| Output Hub Lanes (x3) | `src/engine/parallel_output_hub.cpp` | Dedicated Mouse, Keyboard, and Gamepad drain threads using `TimingEngine` / `Pro Audio` precision pacing. |
| Input / Hook Thread | `src/input/remap_devices.cpp`, `input_pipeline.cpp` | Dedicated Raw Input + LL hook message pump; protects Pause (`F8`), Stop-All, and panic chord detection. |
| Pixel Vision Worker | `src/sensing/pixel_trigger_worker.cpp` | Off-hot-path; `Pro Audio` MMCSS (fallback `Games`); DXGI DD 32x32 staging + atomic 1x1 path + GDI fallback. |
| Audio Loopback Worker | `src/sensing/audio_trigger_engine.cpp` | Off-hot-path COM MTA thread capturing system audio via WASAPI loopback for peak/band triggers. |
| Complex Sequence Worker | `src/engine/complex_sequence_worker.cpp` | Off-hot-path runner for multi-step workflows, `Launch App`, `Run Command`, and second-stage runtime approvals. |
| Safety Watchdog | `src/core/watchdog.cpp` | `THREAD_PRIORITY_HIGHEST`; polls panic chord flag and heartbeat timeout (`100..5000 ms`); owns SEH/console fail-safe handlers. |

---

## 6. Pure Ring-3 Sensing

Mask performs zero process memory reading and zero DLL injection:

- **Vision (`PixelTriggerEngine`, `src/sensing/pixel_trigger_*.cpp`)**
  - Uses standard DXGI Desktop Duplication (`ID3D11Device` + `IDXGIOutputDuplication`) into a
    reusable `32x32` `D3D11_USAGE_STAGING` texture (plus an atomic `1x1` path for single-pixel
    probes) with zero per-frame heap allocations.
  - Gracefully falls back to a cached `32x32` GDI `DIBSection` + `BitBlt` ROI capture when Desktop
    Duplication is unavailable.
  - Supports **RGB**, **HSV** (circular hue wrap + independent H/S/V tolerances), **CIELAB**
    (precomputed sRGB -> Linear -> XYZ -> Lab LUT Delta-E), and **16x16 / 32x32 grayscale
    Template-SAD** (CPUID-dispatched AVX2 or SSE2).
  - Publishes a live `15x15` seqlock preview consumed by the node card thumbnail and inspector
    `ColorLoupe` (the Single Color Island).
- **Audio (`AudioTriggerEngine`, `src/sensing/audio_trigger_engine.cpp`)**
  - Captures system render audio via WASAPI loopback on a dedicated COM MTA worker thread to drive
    peak and frequency-band trigger nodes without blocking the engine.

---

## 7. Safety & Trust Gates

- **Emergency Panic Chord (`L-Ctrl + R-Ctrl + Esc`)**: triggers `Watchdog::SafeStop`, immediately
  pauses automation, flushes queues, releases every synthetic key/button/gamepad state via both
  `ParallelOutputHub::ReleaseActiveHubNeutral()` and `HIDMaestroHost::ReleaseAllNeutralHardware()`,
  and tears down virtual devices on fatal crash/exit.
- **Heartbeat Stall Detection**: if `heartbeatCounter` stops advancing for `watchdogTimeoutMs`
  (clamped to `100..5000 ms`), the watchdog executes `SafeStop(EngineStall)`.
- **Protected Hotkeys**: Pause (`F8`) and Stop-All cannot be suppressed or remapped.
- **Session Lock**: `WTSRegisterSessionNotification` listens for `WTS_SESSION_LOCK` and pauses
  active automation when `stopOnSessionLock` is enabled.
- **Untrusted Import Gate**: importing a JSON graph containing `Launch App` or `Run Command` nodes
  marks those nodes `untrusted` (hatched hazard badge in canvas and inspector) until confirmed by
  the user through `MessageBoxW`. Execution also passes through a runtime approval gate in
  `ComplexSequenceEngine`.
- **No Forbidden Input APIs**: `mouse_event` and `keybd_event` are forbidden everywhere in the
  repository, and `SendInput` everywhere except `hid/windows_input`.
- **Experimental Windows input (`WindowsInput`)**: when the setting is on, `NativeHidTransport` sends mouse
  and keyboard lane items through `SendInput` instead of the virtual devices, with or without administrator
  rights. All changes of one report go in one call. A refused call is retried with only what is left, then
  counted as lost. Stop, panic, teardown and switching paths release whatever it holds. Windows gives no sign
  when it drops input meant for an app running as administrator, so that loss cannot be counted.
  A key node can also choose for itself ("Send with", `KeySend` on `KeyAction`), whatever the setting says. The
  hub settles the way when the key goes down and keeps it until the key is up (`sendOf_`). Keys that go through
  Windows have their own lane and thread, so a stalled virtual keyboard never delays them and each keyboard's
  reports hold only its own keys; order between the two is not guaranteed, and the graph compiler warns when
  two nodes press one key different ways. With "Send in batches" on, queued changes that are due at the same
  moment share one `SendInput` call (up to 8 reports), still as separate events in order; off, every change is
  its own call. Windows confirms none of these, so the delivery counts show arrival as unknown once one is sent.
  `SendInput` was chosen by measurement on 2026-12-29 (F24, 1 to 40 changes per call): a listening app saw a
  single change after about 75 us, against 98 us for `InjectKeyboardInput`, which also refused 40 per call.

---

## 8. Verification & Diagnostics

- Build (Release x64, `/W4 /WX /permissive- /utf-8`):
  ```powershell
  $cm = "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
  & $cm -S . -B build -G "Visual Studio 18 2026" -A x64
  & $cm --build build --config Release
  ```
- Offline self-test suite (zero virtual hardware mutation required):
  ```powershell
  Start-Process build\Release\MaskEngine.exe -ArgumentList '--self-test' -RedirectStandardOutput st.txt -NoNewWindow -Wait; Get-Content st.txt
  ```
- Built-in self-tests verify timing/watchdog, SIMD equivalence (AVX2 == SSE2), `RuleCompiler`,
  `MacroRuntime`, `ParallelRuleScheduler`, `ParallelOutputHub`, `NativeHidTransport` wire layouts
  and seqlock probe, `ComplexSequenceEngine`, `RemapEngine`, `GamepadEngine`, `PixelTriggerEngine`,
  `GraphDocument`, `GraphStore`, `GraphCompiler`, `profile_json_v3`, inspector commands, and canvas
  geometry/routing/hit-corridors.
