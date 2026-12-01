# Omniscrutator

A Raycast-style front end for voidtools' Everything search tool. Still
phase 1 (layout + interaction skeleton, running against a fake in-memory
dataset) -- cross-verified against a real Windows cross-compile target
throughout, not just "compiles on Linux and hoped for the best".

## This pass: the "nothing appears, process dies after ~3s" bug + visual style

**Root cause, most likely:** `eframe::run_native` was returning an `Err`
(renderer/adapter init failing) a few seconds into startup, and because
the exe has no console (`windows_subsystem = "windows"`, needed to stop
the empty cmd window), that error had nowhere to go -- not even a
terminal. Silent failure, silent exit. Two fixes:

1. **Renderer fallback.** Both `wgpu` (DirectX) and `glow` (OpenGL) are
   now compiled in. Startup tries `wgpu` first; if that `Err`s for any
   reason, it retries with `glow` instead of just giving up. One of the
   two should work on close to any Windows machine.
2. **Real error logging, not just panics.** The old crash log only caught
   Rust panics. Startup failures from `run_native` returning `Err` are a
   different thing and weren't being logged at all -- that's almost
   certainly what actually happened last time. Both renderer attempts now
   log to `omniscrutator_crash.log` next to the exe on failure. **If the
   window still doesn't appear, that file will say which renderer(s)
   failed and why** -- please send me its contents if so, since that's
   the one piece of information I can't get without a Windows machine of
   my own to test on.

**Verified:** cross-compiled for `x86_64-pc-windows-gnu` (mingw-w64
linker) with both renderer features enabled -- compiles and links clean,
`.exe` still reports as `PE32+ executable (GUI)` (no console). I can't
verify the fallback actually *triggers and recovers* on your specific
hardware from here, only that the logic and linking are correct.

## Visual style pass
No more bare default-egui gray. Added, and actually looked at under Xvfb
each time (not just assumed to look right from the code):
- A consistent indigo accent color used for selection, focus, section
  headings, and the math-result readout.
- Colored type badges (`EXE`/`DOC`/`IMG`/`VID`/`DIR`/`FILE`) instead of
  plain bracketed text, each a small rounded, tinted chip.
- Results are spaced-out rounded cards instead of edge-to-edge flat rows;
  the selected row gets an accent-tinted fill *and* border, not just fill.
- Settings page reorganized into labeled sections (Result priority /
  Shortcuts / Search) with accent underlines, plus a grid layout for the
  hotkey fields instead of a loose vertical stack.
- The top drag-strip now shows the app name in accent color and a red
  "x" close button, with a subtle underline separating it from the
  content below.

This is still hand-drawn (no icon fonts, no images) on purpose -- it's
meant to look deliberate rather than default, while staying cheap to
render. Real icons/fonts are still a later pass if wanted.

## Everything else from before (unchanged, still true)
- Borderless, transparent window; best-effort Acrylic/Mica backdrop on
  Windows 11 via direct `DwmSetWindowAttribute`.
- Web search hands off to the OS default browser via `ShellExecuteW`
  (same mechanism as the Windows Run box), with the detected browser name
  shown in the UI. Registry read (`UserChoice`) + FFI verified via the
  Windows cross-compile; the actual browser handoff isn't runtime-tested
  since I don't have Windows to click it on.
- `settings::PriorityKind` is a free-form, drag-reorderable list (grip to
  drag, `x` to remove, `+` to add Images/Videos/Documents presets or a
  custom extension group, `>` to expand/edit a group's extensions
  inline). Drag-reorder, remove, and expand were all click-tested with
  simulated mouse events, not just read over -- a real bug was caught and
  fixed this way earlier (wrapping the whole row in `dnd_drag_source` was
  swallowing clicks meant for its own buttons; fixed by making only the
  small `::` grip draggable).

## CI
`.github/workflows/build.yml`: `cargo check`+`cargo test` on Ubuntu for
fast feedback, plus a real `cargo build --release` on `windows-latest`
uploading `omniscrutator.exe` as a build artifact. Both via
`dtolnay/rust-toolchain@stable`.

## What's here
- `src/main.rs` -- window setup, console suppression, dual-renderer
  fallback, crash/error logging.
- `src/app.rs` -- the UI: search bar, result cards, math/command row
  injection, settings panel with the drag-reorderable priority list, and
  the glass/accent visual theme.
- `src/mathexpr.rs` -- hand-rolled arithmetic evaluator, with unit tests.
- `src/everything.rs` -- `EverythingBackend` trait + `MockBackend` (used
  everywhere for now) + the stubbed `EverythingIpcBackend`
  (`#[cfg(windows)]`, `TODO`s for the real IPC/FFI into Everything64.dll).
- `src/settings.rs` -- settings struct, `PriorityKind` list, saved as
  `omniscrutator_settings.json` next to the exe.
- `src/winplat.rs` -- Windows-only glue: default-browser search handoff,
  default-browser-name detection, Acrylic/Mica backdrop. No-ops on
  non-Windows so the rest of the app doesn't need its own
  `#[cfg(windows)]` branches.

## Building locally
```
cargo build              # debug
cargo build --release    # optimized
cargo test                 # math-evaluator unit tests
cargo run
```
Needs a current Rust (1.80+); any `rustup`-installed toolchain works fine.

## If the window still doesn't appear on your machine
Check `omniscrutator_crash.log` next to the exe (same folder) -- it did
not exist before this pass for the "silent Err, not a panic" case, so if
you saw nothing there last time, that's expected; this pass adds it.
Please paste its contents back to me if the problem persists; that's the
fastest way to pin down the actual cause instead of guessing further.

## Known rough edges (expected at this stage)
- Acrylic/Mica is Windows-11-only; Windows 10 falls back to egui's own
  translucent fills (still glass-ish, no live blur-behind).
- Activating a file still just reports what it *would* do in the status
  bar -- `ShellExecuteW` isn't wired up for opening files yet (only for
  the web-search handoff so far).
- The window-wide right-click-to-open-Settings is an interim stand-in for
  "right-click the tray icon" -- there's no tray icon yet.

## Next steps (in order)
1. Confirm the renderer fallback actually fixes the blank-window issue on
   your machine (or tell me what `omniscrutator_crash.log` says if not).
2. Wire up `EverythingIpcBackend` for real.
3. Global hotkey + real tray icon with its own right-click menu.
4. `ShellExecuteW` on Enter for opening files; real icons.
5. The RAM-reduction split noted in earlier passes.
