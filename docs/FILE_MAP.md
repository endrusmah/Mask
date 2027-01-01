# File Map

One-line ownership map for every source and header file under `include/` and `src/` (excluding
`src/hid/provisioner/bin/` and `src/hid/provisioner/obj/`), grouped by domain folder.

---

## `app/` -- Application Coordinator, Window Lifecycle, Commands, CLI

### `include/app/`
- `app.hpp` -- Declares `mask::app::App`, `LaunchOptions`, owned runtime subsystems, thread lifecycle, and window/UI coordination state.

### `src/app/`
- `main.cpp` -- `wWinMain` entry point; parses CLI flags (`--self-test`, `--bench`, `--relaunched`, `--minimized`), attaches UTF-8 console when needed, and launches `App::Run`.
- `app_window.cpp` -- Win32 window creation, DWM chrome, session-lock notifications, idle-gated animation timer, paint loop, and minimize/tray GPU trimming.
- `app_window_input.cpp` -- Window mouse/wheel/keyboard/drag/DPI message handlers forwarding input into the shell, canvas, widgets, and shortcut dispatcher.
- `app_dev_state.cpp` -- Hidden `--ui-state` option that opens a given screen for screenshots (see the header comment for tokens).
- `app_commands.cpp` -- Top-level UI command dispatcher (`CmdKind`), `EditorServices` adapter, Settings/Inspector command routing, file dialogs, and trust-gate confirmations.
- `app_graph_ops.cpp` -- Node-graph bank load/save/import/export, legacy migration, undo/redo/clipboard edits, eyedropper apply, and `CompileGraph -> PublishSnapshot`.
- `app_engine_threads.cpp` -- Engine coordinator thread (`Pro Audio` MMCSS), `ParallelOutputHub`/`ParallelRuleScheduler` wiring, monitor bounds refresh, and startup pacing self-test.
- `app_settings_io.cpp` -- Persistent settings synchronization, startup/elevation helpers, and data-folder/profile I/O orchestration.
- `app_tray.cpp` -- System tray icon registration, context menu, balloon notifications, and show/hide-to-tray transitions.
- `app_handoff_selftest.cpp` -- Real engine thread against input threads that borrow its pass: nothing waits for the idle timeout, sticks, or is lost.
- `app_delivery_probe.cpp` -- `--probe-delivery`: times each step from Mask's write to an app seeing the key on the real virtual devices (administrator; F24 and one-step mouse moves only). `--probe-delivery-sim` checks it offline.
- `app_selftest.cpp` -- Offline `--self-test` suite runner and `--bench` CLI harness covering all subsystems, graph modules, inspector, and canvas.

---

## `core/` -- Real-Time Contracts, Telemetry, Timing, Safety Watchdog

### `include/core/`
- `core_contracts.hpp` -- Cache-aligned lock-free data contracts, SPSC/MPMC queues, `MacroConfig` (320 B ABI), `EngineSharedState`, and `AuxActionKind`.
- `delivery_stats.hpp` -- `DeliveryStats` (sent / confirmed / lost / rejected per lane) and `RegistrationMode` (every click counts / frame-safe).
- `graph_telemetry.hpp` -- Lock-free per-node execution telemetry counters and timestamps written by engine threads and read by the UI for flashes and wire pulses.
- `timing_engine.hpp` -- High-precision TSC calibration, `Pro Audio` MMCSS boost, EcoQoS disable, hybrid wait-then-spin scheduler, and jitter statistics.
- `handoff_test_hook.hpp` -- Named points where threads hand work over; a test build (`-DMASK_HANDOFF_HOOKS=ON`) can delay them, others compile them away.
- `watchdog.hpp` -- Safety watchdog interface: heartbeat stall detection, panic chord (`L-Ctrl + R-Ctrl + Esc`) handling, SEH/console fail-safe recovery, and self-test.

### `src/core/`
- `timing_engine.cpp` -- Implements `TimingEngine` TSC calibration, spin-policy tuning, `AvSetMmThreadCharacteristicsW(L"Pro Audio")`, power-throttling opt-out, and wait loops.
- `watchdog.cpp` -- Implements `Watchdog` thread, safe-stop release of all held virtual HID state, SEH/console emergency handlers, and `RunWatchdogSelfTest`.

---

## `engine/` -- Rule Model, Compiler, SIMD Runtime, Scheduler, Output Hub, Sequences

### `include/engine/`
- `rule_model.hpp` -- Schema v3 composable rule model: `RuleWorkspace`, `RuleProfile`, 32 layers, `RuleChain`, `TriggerNode`, `ConditionNode`, `ActionNode`, and helpers.
- `rule_compiler.hpp` -- Compiles resolved `RuleProfile` into immutable, flat, cache-aligned `CompiledRuleSnapshot` with atomic generation swap (`CompiledSnapshotHolder`).
- `macro_runtime.hpp` -- Legacy 64-slot deadline engine and compiled-rule runtime plus CPUID-gated SSE2/AVX2 deadline-mask and 16x16/32x32 template-SAD declarations.
- `macro_recorder.hpp` -- Thread-safe live keyboard/mouse transition recorder and post-capture `ActionNode` quantization/trimming tools.
- `parallel_rule_scheduler.hpp` -- Multi-worker parallel rule scheduler executing compiled chains, composite triggers, dynamic timers, and Bezier paths with no hot-path allocations.
- `parallel_output_hub.hpp` -- 3-lane output hub (Mouse / Keyboard / Gamepad) with dedicated output threads, 64-worker priority-tiered ownership bitmask compositor, and preemption.
- `handoff_probe.hpp` -- Tools for the handoff self-tests: a device that records every edge, a way to freeze one thread, and random pauses.
- `simulated_driver_gate.hpp` -- How the real driver's worker sleeps and is woken, for the registration rig and the simulated delivery probe.
- `registration_rig.hpp` -- Entry points of the simulated slow-device tests and the registration benchmark.
- `complex_sequence_engine.hpp` -- Multi-step sequence runner (up to 16 concurrent x 128 steps) and off-hot-path bridge executor (`LaunchProgram`, `RunCommand`, approval gate).

### `src/engine/`
- `rule_model.cpp` -- `RuleWorkspace`/`RuleProfile` methods, starter templates, sanitization, and string/ID/VK conversion helpers.
- `rule_model_internal.hpp` -- Private shared includes and low-level helpers for `rule_model.cpp` and `rule_model_legacy.cpp`.
- `rule_model_legacy.cpp` -- One-way migration of legacy binary `.bin`/`.bak` files into `RuleWorkspace` v3.
- `rule_compiler.cpp` -- Lowers `RuleProfile` layers, triggers, conditions, actions, and Screen ROI descriptors into flat immutable `CompiledRuleSnapshot` arrays.
- `macro_recorder.cpp` -- Implements live input recording state machine, event buffering, and post-capture `ActionNode` editing helpers.
- `macro_runtime.cpp` -- `MacroRuntime` core: SSE2 template-SAD kernels with CPUID dispatch, lifecycle, legacy 64-slot deadline loop, aux releases, and PRNG/jitter math.
- `macro_runtime_avx2.cpp` -- Isolated `/arch:AVX2` translation unit providing CPUID-gated AVX2 deadline-mask and 16x16/32x32 template-SAD kernels.
- `macro_runtime_internal.hpp` -- Private baseline-SSE2 helpers shared across `macro_runtime*.cpp` (no AVX2 instructions).
- `macro_runtime_chains.cpp` -- Compiled chain instance stepping (loops, if/else, waits, Bezier pointer paths), concurrency policies, gamepad output, and bridge/telemetry feeds.
- `macro_runtime_routing.cpp` -- Snapshot binding, shared runtime state (layers, vars, cooldowns, conditions), and input routing (one-shot layers, SOCD, chords, tap-hold, multi-tap).
- `macro_runtime_selftest.cpp` -- Offline `--self-test` checks verifying AVX2 == SSE2 equivalence and Schema v3 runtime semantics.
- `parallel_output_hub.cpp` -- `ParallelOutputHub` lifecycle, Mouse/Keyboard/Gamepad lane drain threads, neutral release paths, and direct/flush entry points.
- `parallel_output_internal.hpp` -- Private FIFO pair marker and bit helpers shared across `parallel_output_*.cpp`.
- `parallel_output_setters.cpp` -- Hot-path lane push/notify, keyboard/gamepad batch builders, and per-device setters (keys, mouse delta/lock/absolute, swap, gamepad mixing).
- `parallel_output_selftest.cpp` -- Offline self-test for the 3 lanes, compositor ownership, preemption, and mouse lock.
- `handoff_probe.cpp` -- The recording device and thread-pausing tools behind the handoff self-tests.
- `handoff_selftest.cpp` -- First press sent before the worker wakes, early release, and reports sent by the queueing thread: each reaches the device exactly once.
- `registration_rig.cpp` -- Simulated driver + 100-entry Windows input queue with slow, stalled and deaf variants; proves every edge arrives or is counted, and that the old policy lost some.
- `parallel_rule_scheduler.cpp` -- Scheduler lifecycle, snapshot binding, live state queries, PRNG/jitter math, shared layer/var/cooldown state, and condition evaluation.
- `parallel_rule_scheduler_internal.hpp` -- Private helpers shared across `parallel_rule_scheduler*.cpp`.
- `parallel_rule_scheduler_routing.cpp` -- Coordinator tick entry points, input queue draining, dynamic timers, and routing primitives (one-shot layers, SOCD, chords, tap-hold).
- `parallel_rule_scheduler_dispatch.cpp` -- Standard key/button trigger matching, composite Hold/Toggle + condition and AlwaysActive edge checks, concurrency policies, and worker launch.
- `parallel_rule_scheduler_worker.cpp` -- Parked real-time worker pool, phase-locked waits, compiled action interpreter (`ExecuteRuleOnWorker` / Bezier), and worker cancellation.
- `parallel_rule_scheduler_aux.cpp` -- Gamepad contributions, aux timed releases, legacy 64-slot arena fallback, runtime bridge commands, and inspector/telemetry publishing.
- `parallel_rule_scheduler_selftest.cpp` -- Offline self-test for the worker pool, composite Hold+ROI triggers, re-trigger policies, and jitter invariants.
- `rule_lookup_selftest.cpp` -- Offline self-test for the rule lookup tables: same rules, same firing order as a plain scan.
- `complex_sequence_engine.cpp` -- Control surface: lifecycle, callbacks, compiled snapshot/bridge intake, command approval gate, config updates, and `sequences.bin` I/O.
- `complex_sequence_internal.hpp` -- Private approval-decision codes, config sanitization, and legacy `sequences.bin` payload shared across `complex_sequence_*.cpp`.
- `complex_sequence_worker.cpp` -- Background worker thread: trigger cache, held-key bookkeeping, async Launch App / Run Command execution, conditions, and step dispatch.
- `complex_sequence_selftest.cpp` -- Offline self-tests for sequence control flow, command approval gate, and `sequences.bin` migration.

---

## `graph/` -- Node Graph Model, Catalog, Undo/Redo, Layout, Compiler, Persistence

### `include/graph/`
- `graph_types.hpp` -- Plain data model for a Mask v3 node graph (`GraphData`, `GraphNode`, `GraphLink`, `GraphViewState`, IDs).
- `node_catalog.hpp` -- Single source of truth for every node kind's ports, parameters, defaults, named param indices, and inline preview descriptors.
- `graph_document.hpp` -- Editable `GraphDocument` wrapping `GraphData` with snapshot-based undo/redo, merge coalescing, clipboard fragments, groups, and sanitization.
- `graph_compiler.hpp` -- Public entry point converting `GraphDocument` / `GraphData` into `RuleProfile` plus diagnostics and `nodeTelemetrySlot` map.
- `graph_layout.hpp` -- Layered left-to-right auto-layout entry point shared by `GraphDocument::AutoLayout` and legacy rule-profile migration.
- `graph_templates.hpp` -- Ready-made example flows (`FlowTemplates`, `MakeTemplateGraph`).
- `graph_json.hpp` -- Shared `"mask.graph"` v3 JSON schema serializer/parser for nodes, links, and bank settings (files and clipboard).
- `graph_store.hpp` -- Crash-safe binary bank persistence (`bank_01.bin`..`bank_03.bin`, `.tmp -> ReplaceFileW -> .bak`), JSON import/export with trust gate, and legacy import.
- `json_lite.hpp` -- Minimal, dependency-free UTF-8 JSON DOM, bounds-checked reader, and writer used by graph persistence and clipboard.

### `src/graph/`
- `node_catalog.cpp` -- Append-only node descriptor table defining ports, parameter metadata, defaults, and preview types for all node kinds.
- `node_format.cpp` -- Plain-English card titles, summaries, and formatted parameter text in sentence case.
- `graph_document.cpp` -- Implements `GraphDocument` edits, connection rules, cascading deletes, snapshot undo/redo, clipboard, auto-layout hook, and sanitization.
- `graph_document_selftest.cpp` -- Headless self-test for edits, port rules, undo/redo, merge coalescing, groups, view-state isolation, clipboard trust, and sanitization.
- `graph_compiler.cpp` -- Graph compiler entry point: turns each enabled trigger node (and parallel trigger wires) into a `RuleChain` in the output `RuleProfile`.
- `graph_compiler_internal.hpp` -- Private link/port index, condition builders, and body-emitter state shared across `graph_compiler*.cpp`.
- `graph_compiler_emit.cpp` -- Flow body linearizer: walks triggers into `RuleChain` actions, turning branches into `IfCheck`/`ElseBranch`/`EndIf` with join continuations.
- `graph_compiler_selftest.cpp` -- Headless self-test building representative graphs, verifying emitted `RuleChain`s, diagnostics, telemetry slots, and `RuleCompiler` output.
- `graph_layout.cpp` -- Layered flow auto-layout algorithm placing triggers and reachable nodes cleanly left-to-right.
- `graph_templates.cpp` -- Builds the ready-made flows: autoclicker, key remap, click on a color, repeat a key.
- `graph_json.cpp` -- JSON mapping of graph nodes, links, and bank settings for `"mask.graph"` v3 files and clipboard fragments.
- `graph_store.cpp` -- Atomic binary bank save/load (`.tmp` + flush + `ReplaceFileW` + `.bak`) and JSON import/export enforcing the untrusted-command flag.
- `graph_store_legacy.cpp` -- One-way migration converting a legacy rule-chain `RuleProfile` into a laid-out node graph.
- `graph_store_selftest.cpp` -- Headless self-test for JSON v3 round-trip, `.bak` fallback, import trust gate, malformed input rejection, and legacy migration.
- `json_lite.cpp` -- Implements dependency-free UTF-8 JSON reader/writer with safe nesting and size limits for untrusted input.

---

## `hid/` -- Native HIDMaestro v2.1.0 Shared-Memory Transport & Cold-Path Provisioner

### `include/hid/`
- `native_hid_transport.hpp` -- Verified `#pragma pack(1)` HIDMaestro v2.1.0 shared-memory IPC layout (`SharedInput`, `SharedAck`, `SharedSignal`, `SharedOutput`, `SharedVersion`) and native C++23 transport API.
- `windows_input.hpp` -- `WindowsInput`: the "send through Windows" path (a setting, or one key node's choice), the only user of `SendInput`.
- `edge_ledger.hpp` -- `EdgeLedger`: matches edges sent with edges Windows reports back.
- `hidmaestro_bridge.hpp` -- Native host facade (`HIDMaestroHost`), VK-to-HIDMaestro keycode mapping, and mouse/keyboard/gamepad constants (zero `.NET` on hot path).
- `hid_ring_contract.hpp` -- Shared-memory layout and ordering rules of the multi-frame queue; plain C, compiled by Mask and the driver.
- `hid_ring_writer.hpp` -- Mask's writer for that queue and what it remembers about each frame on its way.

### `src/hid/`
- `native_hid_transport.cpp` -- Lifecycle: singleton, spin locks, elevation/driver checks, shared-memory slot attach, cold-path provisioner handshake, and teardown.
- `native_hid_internal.hpp` -- Private lock guards and delivery-tag helpers shared across `native_hid_*.cpp`.
- `native_hid_delivery.cpp` -- When the next frame may be written: driver ACK, Windows confirmation, pacing, edge counting, `QueryDeliveryStats`.
- `windows_input.cpp` -- `WindowsInput` implementation, scan-code table and self-test.
- `edge_ledger.cpp` -- `EdgeLedger` implementation and self-test.
- `native_hid_output.cpp` -- Hot-path seqlock frame writer, verified wire encoders, per-device/batch submit paths, neutral release, LED refresh, and telemetry.
- `native_hid_selftest.cpp` -- Offline self-tests for seqlock delivery probe, binary wire layouts, and simulate-only mode.
- `hidmaestro_bridge.cpp` -- Implements `HIDMaestroHost::Instance()` singleton routing directly to `NativeHidTransport`.
- `provisioner/Mask.HIDMaestroProvisioner.csproj` -- Cold-path .NET project building the out-of-process `MaskHidProvisioner.exe` helper (never linked into `MaskEngine.exe`).
- `provisioner/Program.cs` -- Elevated cold-path UMDF2 virtual device provisioner speaking a JSON handshake with `NativeHidTransport` only during hardware setup/teardown.

---
- `hid_ring_writer.cpp` -- Makes the queue's section, publishes frames, starts and ends sessions.
- `native_hid_ring.cpp` -- The transport over the queue: moving in and out of it, room, stops, and the books for every frame.
- `hid_ring_reader_build.cpp` -- Compiles the driver's reader from `third_party/hidmaestro_ring/` for the tests.
- `hid_ring_selftest.cpp` -- Tests, stress run and benchmark (`--bench-ring`) of the queue.
- `ring_sim_driver.hpp` -- Simulated driver and HID class around the real reader code. Tests only.

### `third_party/hidmaestro_ring/`
- `hm_ring_reader.h`, `hm_ring_reader.c` -- The driver's half of the multi-frame queue, portable C.
- `hidmaestro-2.1.0-frame-ring.patch` -- The change to HIDMaestro 2.1.0 that uses it. Not built or installed.
- `README.md` -- What it changes, building, signing, risks.

## `input/` -- Physical Input Pipeline, Remapping, Gamepad, Per-App Auto-Switch

### `include/input/`
- `input_pipeline.hpp` -- Microsoft GameInput reading pipeline, virtual-echo filtering, Raw Input listener, and `InputDispatcher` output bridge.
- `remap_engine.hpp` -- Multi-keyboard/multi-mouse/multi-monitor remapping engine, 0..31 layer/unlock state, Raw Input correlation, and unified hook pipeline.
- `gamepad_engine.hpp` -- Bidirectional Gamepad <-> KBM engine (GameInput polling, radial deadzones, stick/gyro mapping, 64-byte virtual gamepad compositor).
- `app_switcher.hpp` -- Per-app profile auto-switching (`SetWinEventHook`) and running-window picker (`EnumWindows`) for `RuleWorkspace` profiles.

### `src/input/`
- `input_pipeline.cpp` -- GameInput reading callback, per-device state/inventory, virtual-device echo filtering, and background Raw Input listener thread.
- `input_pipeline_internal.hpp` -- Private bit helper shared by `input_pipeline.cpp` and `input_dispatcher.cpp`.
- `input_dispatcher.cpp` -- Converts engine key/mouse/gamepad transitions into `OutputBatchItem`s for `ParallelOutputHub` with echo tokens and inspector events.
- `remap_engine.cpp` -- Lifecycle, monitor/nickname tables, rule and compiled snapshot configuration, layer queries, and legacy `remaps.bin` persistence.
- `remap_internal.hpp` -- Private helpers and legacy `remaps.bin` payload shared across `remap_*.cpp`.
- `remap_devices.cpp` -- Raw Input device identity/registry, physical-device transitions, suppression masks, and hook/Raw Input message thread.
- `remap_dispatch.cpp` -- Low-level hook hot path: rule and compiled-rule matching, device correlation, hold tracking, and action dispatch (protects Pause/Stop-All).
- `input_pipeline_selftest.cpp` -- Offline self-test for GameInput readings: made-up mice whose every button edge must be queued exactly once.
- `remap_selftest.cpp` -- Offline self-tests for layer suppression/transitions and `remaps.bin` migration.
- `gamepad_engine.cpp` -- GameInput gamepad polling, stick/trigger/gyro-to-KBM mapping, and virtual gamepad 64-byte HID frame compositor.
- `gamepad_selftest.cpp` -- Offline self-test for deadzones, stick-to-WASD, gyro, dual-stage triggers, and virtual gamepad report packing.
- `app_switcher.cpp` -- Implements `SetWinEventHook` foreground window monitoring and `EnumWindows` picker for per-app switching.

---

## `persist/` -- App Model, Settings, Legacy & v3 Workspace JSON Persistence

### `include/persist/`
- `app_model.hpp` -- `mask::app::AppModel` wrapping `RuleWorkspace`, effective `RuleProfile`, `CompiledRuleSnapshot` holder, and UI-side domain state.
- `app_settings.hpp` -- Persistent settings structs (v1/v2 -> v3 migration), Windows Run-key startup registration, and optional highest-privilege Task Scheduler helper.
- `profile_json.hpp` -- Legacy zero-dependency UTF-8 JSON profile bank serializer/parser with untrusted command import flagging.
- `profile_json_v3.hpp` -- Schema v3 JSON serializer/parser for `workspace.v3.json`, single-profile export/import, and single-rule snippets.

### `src/persist/`
- `app_model.cpp` -- Implements `AppModel` workspace/profile management, effective profile resolution, snapshot compilation, and migration glue.
- `app_settings.cpp` -- Implements atomic settings load/save, v1/v2 -> v3 binary migration, startup Run-key/Task Scheduler helpers, and setting sync.
- `profile_json.cpp` -- Legacy profile bank JSON serialization, atomic file export, and round-trip self-test.
- `profile_json_internal.hpp` -- Private JSON limits, VK helpers, UTF-8/UTF-16 conversion, and file I/O helpers shared by `profile_json*.cpp`.
- `profile_json_parse.cpp` -- Legacy profile bank JSON reader, object parsers, deserialization, and file import.
- `profile_json_v3.cpp` -- Schema v3 JSON public API: workspace/profile/rule (de)serialization, atomic UTF-8 file I/O, and v1/v2 -> v3 profile upgrade.
- `profile_json_v3_internal.hpp` -- Private RFC 8259 `JsonReader`, writer primitives, enum<->string tables, and shared parsers for `profile_json_v3*.cpp`.
- `profile_json_v3_parse.cpp` -- Schema v3 JSON reader for `ConditionNode`, `ActionNode`, `RuleChain`, layers, and `RuleProfile`.
- `profile_json_v3_write.cpp` -- Schema v3 locale-independent JSON writer for `ConditionNode`, `ActionNode`, `RuleChain`, and `RuleProfile`.
- `profile_json_v3_selftest.cpp` -- Offline self-tests for v3 JSON round-trip, workspace overrides, `.bak` fallback, and legacy migration.

---

## `sensing/` -- Pure Ring-3 Vision, Audio Loopback, Capture-Excluded Eyedropper

### `include/sensing/`
- `pixel_trigger_engine.hpp` -- Ring-3 screen/pixel color & grayscale template trigger engine (DXGI Desktop Duplication + GDI fallback; RGB/HSV/CIELAB/SAD; 15x15 preview).
- `audio_trigger_engine.hpp` -- Ring-3 WASAPI loopback audio peak and frequency-band trigger engine running on a non-hot-path worker thread.
- `eyedropper_overlay.hpp` -- Global capture-excluded `15x15` layered eyedropper HUD overlay (`GlobalEyedropperOverlay`) for live pixel picking.

### `src/sensing/`
- `pixel_trigger_engine.cpp` -- Public API: lifecycle, config/preview control, monitor enumeration, one-shot sampling, multi-zone `ScreenRoi` evaluation, and `triggers.bin` I/O.
- `pixel_trigger_internal.hpp` -- Private capture interfaces, `VisionAnalyzer` types, and shared state for `pixel_trigger_*.cpp`.
- `pixel_trigger_capture.cpp` -- DXGI Desktop Duplication (`D3D11_USAGE_STAGING` 32x32 + atomic 1x1 path) and cached GDI `DIBSection` fallback capture loops.
- `pixel_trigger_avx2.cpp` -- AVX2 versions of the headless pixel checks, used when the CPU has AVX2, and their self-test against the ordinary ones.
- `pixel_trigger_vision.cpp` -- Precomputed sRGB->Linear->XYZ->Lab LUTs, RGB/HSV/CIELAB Delta-E math, and `VisionAnalyzer` pixel/template loops.
- `pixel_trigger_worker.cpp` -- Worker thread (`Pro Audio` / `Games` MMCSS fallback), tick scheduling, ROI evaluation, aux action dispatch, and 15x15 seqlock preview publishing.
- `pixel_trigger_selftest.cpp` -- Offline vision self-tests and `--self-test` benchmark for `PixelTriggerEngine`.
- `audio_trigger_engine.cpp` -- COM MTA worker thread capturing system loopback audio via WASAPI for peak and frequency-band triggers.
- `eyedropper_overlay.cpp` -- Implements floating topmost capture-excluded `15x15` magnifier HUD and click/Esc picking flow.

---

## `ui/` -- Monochrome Swiss Instrument Renderer, Shell, Node Canvas, Inspector, Widgets

### `include/ui/`
- `theme_monochrome.hpp` -- Dark and light grayscale design tokens, Single Color Island contract, geometry metrics, and hazard thresholds.
- `ui_motion.hpp` -- Deterministic `Spring` (fixed 1/480 s substeps) and `MotionSystem` keyed springs/fades supporting Full/Reduced/Off quality and 0% idle `NeedsFrame()`.
- `ui_kernel.hpp` -- UI kernel: `CmdKind`, `Hit` / `HitList`, `TextEditState`, `DropdownState`, `EditorServices`, and read-only per-frame `UiFrame` / `ViewCtx`.
- `ui_gpu_renderer.hpp` -- `GpuCanvas` (Direct3D 11 + DXGI Flip-Model + Direct2D 1.1 + DirectWrite) monochrome rendering API, `UiFont` formats, and `TrimGpu()`.
- `widgets.hpp` -- Reusable monochrome widgets: `Icon`s, `DrawNodeGlyph`, buttons, fields, segmented controls, sliders, `HazardBanner`, `ColorSwatch`, `ColorLoupe`, `PulseWave`, and `TimingBar`.
- `shell_view.hpp` -- Three-pane shell state (`ShellState`, `Popover`), layout, chrome (top bar, palette, canvas toolbar, inspector pane, status bar), and overlays.
- `canvas_view.hpp` -- Interactive node-graph canvas state (`CanvasState`), `CanvasAction`, camera sync/fit, Quick-Add popover, input handlers, and `RunCanvasSelfTest`.
- `inspector_view.hpp` -- Context inspector entry points (Node / Link / Bank modes), Settings modal entry points, and `RunInspectorSelfTest`.
- `radial_overlay.hpp` -- Lightweight Direct2D 1.1 layered radial menu overlay (`UpdateLayeredWindow`, non-activating topmost tool window).

### `src/ui/`
- `ui_gpu_renderer.cpp` -- D3D11/DXGI flip-model swapchain (WARP fallback, one queued frame via the latency waitable), occlusion check, device-lost recovery, `TrimGpu()`.
- `gpu_canvas_mono.cpp` -- DirectWrite `UiFont` type scale with cached layouts/widths, `TextEx`/`MeasureTextEx`, pixel snapping, dot grid, `FillHatch`, dashed rects, `StrokeOrthoPath`.
- `widgets.cpp` -- Widget controls: `Button`, `IconButton`, `Segmented`, `Slider`, `NumberField`, `TextField`, `SearchField`, `KeyCapture`, `Toggle`, `Dropdown`, `HazardBanner`.
- `widgets_internal.hpp` -- Private shared helpers for `widgets.cpp`, `widgets_icons.cpp`, and `widgets_visuals.cpp`.
- `widgets_icons.cpp` -- `Icon` and node glyphs: Windows symbol font where a glyph exists, small vector drawings for the rest.
- `widgets_visuals.cpp` -- Inline micro-visualizations and Single Color Island widgets: `ColorSwatch`, `ColorLoupe` (15x15 true RGB), `PulseWave`, and log-scale `TimingBar`.
- `shell_internal.hpp` -- Private helpers shared across `shell_*.cpp`: panel constants, top bar layout, status wording, scroll thumb.
- `shell_layout.cpp` -- `ComputeShellLayout` (panes collapse to rails when the window is narrow) and `RenderShellChrome`.
- `shell_topbar.cpp` -- Top bar: File menu button, profile tabs, status pill, Run / Pause / Stop, emergency stop, settings, window buttons.
- `shell_statusbar.cpp` -- Bottom status bar: state sentence, registered/lost input counts, emergency stop keys, grid and zoom controls.
- `shell_palette.cpp` -- Node list (icon + name, description as tooltip), search, collapsible groups, and the narrow icon rail.
- `shell_inspector.cpp` -- Canvas toolbar (add, problems, undo/redo, tidy, fit, hide panels) and the settings pane on the right.
- `shell_overlays.cpp` -- Menus, status details, shortcuts dialog, toast, drag preview, focus ring, tooltips, Settings modal host, and top-most dropdown.
- `canvas_internal.hpp` -- Private camera, port-layout, routing, and drawing helpers shared across `canvas_*.cpp`.
- `canvas_view.cpp` -- `RenderCanvas`, camera sync/fit (never above 100%), telemetry tracker, dot grid, empty-canvas help with ready-made flows, `RunCanvasSelfTest`.
- `canvas_nodes.cpp` -- Node card renderer: glyph tile + full name, selection, live flash, warnings, labelled ports, inline previews, simplified cards when zoomed out.
- `canvas_wires.cpp` -- Orthogonal Manhattan wire routing (6px rounded elbows, loop clearance), 10px hit corridor, inline pill badges, traveling pulse, and >60Hz marching ants.
- `canvas_input.cpp` -- Mouse/wheel/keyboard handlers, node/port/link hit testing, 18px magnetic wire snap, palette spawning, marquee selection, and Quick-Add node popover.
- `inspector_internal.hpp` -- Private layout/command helpers shared across `inspector_*.cpp` and `settings_modal.cpp`.
- `inspector_view.cpp` -- Context inspector entry points: title formatting, mode dispatch, and command routing.
- `inspector_layout.cpp` -- Shared inspector/settings layout helpers: row flow, wrapped text, adaptive choice rows, slider+number pairs, and stable dropdown option storage.
- `inspector_node.cpp` -- Node inspector mode: header, diagnostics, hazard/trust gates, live `ColorLoupe`, catalog-driven parameters, timing preview, and `Node*` commands.
- `inspector_link.cpp` -- Connection/wire inspector mode and `Link*` command handler.
- `inspector_profile.cpp` -- Profile/bank inspector mode (empty selection) and `Bank*` command handler.
- `inspector_selftest.cpp` -- Headless self-test for inspector/settings command handlers and `InspectorTitle`.
- `settings_modal.cpp` -- Settings modal (General, Appearance, Performance, Safety and hotkeys, Devices) with scrolling; engineering details only in the collapsed Diagnostics section.
- `radial_overlay.cpp` -- Implements the Direct2D/DirectWrite layered radial menu overlay (`DIBSection` + `UpdateLayeredWindow`).
