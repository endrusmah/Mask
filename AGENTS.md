# Handover guide for future agents and contributors

Read this first, then `docs/FILE_MAP.md` (one line per file) and `ARCHITECTURE.md` (threads, data flow).

## What Mask is

A Windows x64 C++23 desktop app that automates mouse/keyboard input. The user builds **flows** in a
monochrome node-graph editor (trigger -> logic -> actions). The graph is compiled into an immutable
runtime program executed by real-time engine threads, and all synthetic input is emitted through the
native HIDMaestro v2.1.0 virtual-HID shared-memory transport (`SendInput` only where the user picks it: one off-by-default setting, or a key node's "Send with").

## Build and verify

CMake is not on PATH on the dev machine; use the one bundled with Visual Studio:

```powershell
$cm = "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
& $cm -S . -B build -G "Visual Studio 18 2026" -A x64
& $cm --build build --config Release
```

```powershell
Start-Process build\Release\MaskEngine.exe -ArgumentList '--self-test' -RedirectStandardOutput st.txt -NoNewWindow -Wait; Get-Content st.txt
```

Every check must pass. The build is `/W4 /WX /permissive-`: warnings are errors.
`src/**/*.cpp` is globbed, so new or split files need no CMake edit (keep basenames unique).

Look at the UI without touching real data: `--data-dir <path>` keeps settings and profiles in that folder, and
`--ui-state <tokens>` opens a screen (tokens are listed in `src/app/app_dev_state.cpp`):

```powershell
build\Release\MaskEngine.exe --data-dir C:\temp\mask --ui-state "dpi:96,size:1600x900,demo,node:0,paper"
```

## Rules that must never break

1. **Native HID output only.** Synthetic input goes through `hid/native_hid_transport` via the output
   queue. No `mouse_event` or `keybd_event` anywhere. One named exception, asked for by the owner:
   `hid/windows_input` calls `SendInput` for the experimental, off-by-default setting "Send input through
   Windows" and for key nodes whose "Send with" is Windows. Neither is ever the default. `SendInput` stays
   out of every other file.
2. **Panic chord** L-Ctrl + R-Ctrl + Esc lives on the watchdog thread (`core/watchdog`) and must always
   stop everything, release all virtual HID state and tear down hooks. Pause (F8) and Stop-All hotkeys
   are protected from remapping/suppression.
3. **Trust gate.** Launch App / Run Command nodes imported from a file are `untrusted` until the user
   confirms them (MessageBoxW + hazard badge); the runtime approval message is a second gate.
4. **Idle = 0% CPU.** The window renders only while `ui::MotionSystem::NeedsFrame()` or input/telemetry
   says so, never while unfocused or minimized; `TrimGpu()` and working-set trim on minimize/tray.
5. **Real-time threads never allocate or block.** UI -> engine communication is the compiled snapshot
   (atomic generation swap) and lock-free queues/atomics in `core/core_contracts.hpp`.
6. **Atomic persistence.** Every save writes `.tmp`, flushes, swaps, and keeps `.bak`.
7. **No silent loss.** Never overwrite an undelivered frame, merge two edges, or drop a press without
   counting it (`NativeHidTransport::CountLost` / `CountRejected`). Never resend an unconfirmed edge.
   Prove changes here with `src/engine/registration_rig.cpp`, which also runs the old, lossy policy.

## How the pieces fit (edit the right layer)

| You want to... | Edit |
| --- | --- |
| Add a node kind or parameter | `src/graph/node_catalog.cpp` (append only; keys are persisted) + named indices in `include/graph/node_catalog.hpp`, then teach `graph_compiler` to emit it. The palette, inspector, save/load pick it up automatically. |
| Change what a node does at runtime | `src/graph/graph_compiler*.cpp` (graph -> RuleProfile) and, if the runtime lacks the primitive, `engine/rule_model` + `engine/rule_compiler` + the runtime/scheduler. |
| Change look and feel | `include/ui/theme_monochrome.hpp` (tokens), `src/ui/widgets*.cpp` (controls), `src/ui/canvas_*.cpp` (graph canvas), `src/ui/shell_*.cpp` (panels/top bar), `src/ui/inspector_*.cpp`. |
| Add an animation | Use `ui::MotionSystem` (`Animate`, `Fade`, `Flash`, `RequestFrames`) so Full/Reduced/Off and idle gating keep working. Never start a free-running timer. |
| Add a UI command | Add a `CmdKind` in `include/ui/ui_kernel.hpp`, push a `Hit` with it from the view, handle it in the App dispatcher (or `HandleInspectorCmd` / `HandleSettingsCmd`). |
| Change save format | `src/graph/graph_store*.cpp`; bump nothing silently, keep old banks loadable. |

## Conventions

- UI copy is plain English. No engineering jargon in the workspace (no "AVX2", "MMCSS", "HIDMaestro",
  "UMDF2", latency numbers...). Diagnostics live only in the collapsed Settings -> Diagnostics section
  and in the `--self-test` / `--bench` CLI flags.
- Sentence case everywhere. UI font for text, mono (`UiFont::Mono*`) only for values and key names. Real text uses
  `inkPrimary`/`inkSecondary`/`inkMuted`; `inkDisabled` is for disabled controls only.
- Everything is grayscale except live screen-color previews (the "single color island").
- 1px strokes are pixel-snapped (`GpuCanvas::SnapCoord`), radii 4px controls / 8px nodes / 0px panes,
  no shadows or glows.
- One file = one responsibility; keep files under ~60 KB by splitting into `<module>_<part>.cpp` with a
  private `<module>_internal.hpp` next to them.
- Every file starts with a short comment saying what it owns.
