# Omniscrutator

A Raycast-style front end for voidtools' Everything search tool. Still
phase 1 (layout + interaction skeleton, running against a fake in-memory
dataset) -- but now cross-verified against a real Windows cross-compile
target, not just "compiles on Linux and hoped for the best".

## This pass's changes (and how each was verified)

**1. "Shows a cmd window, nothing appears" -- fixed, two ways:**
- `#![windows_subsystem = "windows"]` in `main.rs` removes the console
  window entirely (a plain `cargo build` on Windows defaults to a
  console-subsystem binary, which is what you saw). **Verified**: the
  cross-compiled `.exe` now reports as `PE32+ executable (GUI)`, not
  console, via `file omniscrutator.exe`.
- Switched the render backend from `glow` (OpenGL) to `wgpu` (DirectX on
  Windows). OpenGL driver support varies a lot more across Windows
  machines than DirectX 11/12 does -- this was the most likely cause of
  "window never appears" (GL context creation failing silently). No way
  to prove this fixes it on *your* machine from here, but it's the right
  default for reliability.
- Since the console is gone, a crash would otherwise be completely
  silent. `main.rs` now writes any panic to `omniscrutator_crash.log`
  next to the exe -- if the window still doesn't show, that file should
  say why.

**2. Glass UI:** borderless, transparent window (`with_decorations(false)`,
`with_transparent(true)`) with translucent panel fills for the frosted
look even without OS compositor support. On Windows 11 specifically,
`winplat::enable_acrylic_backdrop` makes one best-effort `DwmSetWindowAttribute`
call (Mica/Acrylic backdrop type) right after window creation -- silently
does nothing on Windows 10 or elsewhere. Since there's no OS title bar
anymore, a thin strip at the top is a manual drag handle
(`ViewportCommand::StartDrag`) with a small "x" to close.
**Verified**: built and ran under Xvfb (no compositor there, so true
see-through can't be shown, but the translucent panel fills, borderless
window, and custom drag-strip/close-button all render and work without
crashing -- screenshots included).

**3. Web search uses the real OS default, not a hardcoded URL:** removed
the old "Web search URL" setting entirely. `winplat::open_default_browser_search`
hands the raw query text to `ShellExecuteW` the same way Windows' own Run
box does -- when text isn't a valid file/URL, Windows' shell opens *the
user's actual default browser* and searches with *that browser's own
default search engine*. `winplat::default_browser_name` reads the
registry's `UserChoice` key to show which browser was detected (e.g. "Will
open in Google Chrome") so you can see what it picked.
**Verified by cross-compiling for Windows** (`x86_64-pc-windows-gnu`,
via `mingw-w64` as the linker) -- the `ShellExecuteW` and registry
(`RegOpenKeyExW`/`RegQueryValueExW`) calls compile and link cleanly
against real Win32 import libraries. I don't have a Windows machine to
click-test this on, so the FFI correctness is verified but the runtime
behavior isn't -- flagging that honestly.

**4. Priority list is now a real reorderable list, not a fixed 5-tab set:**
`settings::PriorityKind` is a free-form `Vec` the user builds: drag any
row by its `::` grip to reorder, `x` to remove, "+ Add category" for
presets (Images/Videos/Documents) or a custom name + extension list, and
each extension-based row has a `>` toggle that expands an inline editable
extensions field. Built-ins are Math, Exact text match, Apps (.exe-type),
Files, Folders -- all removable/reorderable like anything else.
**Verified by actually clicking it** under Xvfb with `xdotool`: removing a
row, expanding the extensions editor, adding a preset, and a real
mouse-down/move/up drag that reordered "Folders" from last to first all
worked -- screenshots of each included. (First attempt had a real bug here:
wrapping the *whole row* in `dnd_drag_source` silently ate clicks meant for
its own "x"/">" buttons, since it layers a full-rect drag-sense on top.
Fixed by making only the small grip draggable.)

## CI
`.github/workflows/build.yml`: a `cargo check`+`cargo test` job on
Ubuntu for fast feedback, plus a real `cargo build --release` on
`windows-latest` uploading `omniscrutator.exe` as a build artifact. Both
use `dtolnay/rust-toolchain@stable`.

## What's here
- `src/main.rs` -- window setup, console suppression, panic log.
- `src/app.rs` -- the UI: search bar, result list, math/command row
  injection, settings panel with the drag-reorderable priority list.
- `src/mathexpr.rs` -- hand-rolled arithmetic evaluator, with unit tests.
- `src/everything.rs` -- `EverythingBackend` trait + `MockBackend` (used
  everywhere for now) + the stubbed `EverythingIpcBackend`
  (`#[cfg(windows)]`, `TODO`s for the real IPC/FFI into Everything64.dll).
- `src/settings.rs` -- settings struct, `PriorityKind` list, saved as
  `omniscrutator_settings.json` next to the exe.
- `src/winplat.rs` -- all the Windows-only glue: default-browser search
  handoff, default-browser-name detection, Acrylic/Mica backdrop. Stubbed
  to no-ops on non-Windows so the rest of the app doesn't need its own
  `#[cfg(windows)]` branches.

## Building locally
```
cargo build              # debug
cargo build --release    # optimized
cargo test                 # math-evaluator unit tests
cargo run
```
Needs a current Rust (1.80+); any `rustup`-installed toolchain works fine.

## Known rough edges (expected at this stage)
- No real icons yet -- text placeholders (`[FILE]`/`[DIR]`/`[=]`/`[>]`),
  since egui's default font has no emoji glyphs.
- Acrylic/Mica is Windows-11-only; Windows 10 falls back to egui's own
  translucent fills only (still glass-ish, just no live blur-behind).
- Activating a file still just reports what it *would* do in the status
  bar -- no `ShellExecuteW` wired up for opening files yet (only for the
  web-search handoff so far).
- The window-wide right-click-to-open-Settings is an interim stand-in for
  "right-click the tray icon" -- there's no tray icon yet.
- Expanded-row state (`expanded_rows`) is keyed by list index, so it can
  point at the wrong row immediately after a drag-reorder in the same
  frame -- cosmetic, self-corrects on the next interaction.

## Next steps (in order)
1. Wire up `EverythingIpcBackend` for real.
2. Global hotkey + real tray icon with its own right-click menu (replacing
   the window-wide right-click interim).
3. `ShellExecuteW` on Enter for opening files; real icons.
4. The RAM-reduction split noted in earlier passes: tiny resident
   hotkey-listener (no GUI framework) that spawns/tears down the egui
   window on demand, rather than keeping it alive at all times.
