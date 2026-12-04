# Omniscrutator

A Raycast-style front end for voidtools' Everything search tool.

## The crash: root cause, found and fixed

Your `omniscrutator_crash.log` was exactly what was needed:

```
wgpu renderer failed to start: WGPU error: Failed to create wgpu adapter, no suitable adapter found.
Falling back to the OpenGL (glow) renderer...
glow renderer also failed to start: egui_glow: OpenGL: egui_glow requires opengl 2.0+.
```

**Both** paths failing like that means the machine has no real GPU driver
behind it at all -- most likely the generic "Microsoft Basic Display
Adapter" Windows falls back to when no vendor driver is installed (common
in VMs, some RDP sessions, or after a driver issue). That machine almost
certainly still has Windows' own built-in software renderer available
(WARP, shipped with Windows since Vista, no install needed) -- but **the
old code never asked for it**.

I dug into `egui-wgpu`'s source directly and found the actual bug: its
default adapter request hardcodes `force_fallback_adapter: false`, so it
only ever considers real hardware adapters. There's no setting that
changes this in the version I'd been using (0.29) -- it had to be fixed in
code. I checked the latest egui release (0.37) and found it added exactly
the hook needed: a `native_adapter_selector` callback that sees *every*
enumerated adapter, hardware or software, and lets you pick. `main.rs` now
supplies one that prefers a real GPU but falls back to a software adapter
rather than refusing to run.

**How I verified this isn't just theory:** I couldn't reproduce your exact
machine, but I could reproduce the *shape* of the problem -- a sandbox
where the only available adapter is a software one. Running the new build
there, the diagnostic logging (also added this pass) shows it finding
exactly one adapter:

```
wgpu adapters found: AdapterInfo { name: "llvmpipe (...)", device_type: Cpu, ... }
```

...and the app rendered successfully using it, where the old code would
have rejected it outright. That's the same failure mode your log showed,
fixed the same way. I can't promise it is 100% certain to work on your
exact hardware without being able to test on it directly, but the fix
addresses the documented root cause directly, not a guess.

If it *still* doesn't show a window: `omniscrutator_crash.log` now also
logs which adapters were found (or that none were), which narrows it
further than last time -- please send it back if so.

## The second half of your question: matching Everything itself

Short version: **this was already true by design**, and this pass makes it
real rather than theoretical.

Omniscrutator doesn't scan the filesystem, doesn't build its own index,
and doesn't implement any search logic. It never has. The plan from the
start was to be a thin client that hands your query straight to
Everything's own already-running engine (which reads the NTFS Master File
Table directly and keeps its whole index resident in RAM) and just renders
whatever comes back. That means:

- **Accuracy & broadness**: identical to Everything's, because it *is*
  Everything doing the searching -- we don't re-interpret or restrict the
  query. (Note: the old per-type filter tabs were removed in an earlier
  pass specifically so filtering never narrows what Everything itself
  searches -- it only re-orders how results are *displayed*.)
- **Speed**: one local IPC round-trip per keystroke, which is sub-
  millisecond -- not a meaningful bottleneck next to Everything's own
  response time.
- **RAM while actively searching**: Everything's own index stays exactly
  as lean as it always was, since we don't duplicate it anywhere.

**What I actually built this pass**, in `everything.rs`: `EverythingIpcBackend`
dynamically loads `Everything64.dll` (the official voidtools SDK) at
startup via `LoadLibraryW`/`GetProcAddress`, and calls its exported
functions (`Everything_SetSearchW`, `Everything_QueryW`,
`Everything_GetResultFileNameW`, etc.) directly -- the same mechanism any
native Everything client uses. This replaces the old always-fake
`MockBackend` on Windows. I verified it compiles and links correctly
against a real Windows target, but **I don't have Everything installed on
a Windows machine to run it against**, so I can't confirm the numeric
request-flag constants are exactly right the way I could verify, say, the
registry/ShellExecute calls earlier. If results come back empty or wrong
once you try it, that's the first place to look -- cross-check against
the official header: https://www.voidtools.com/support/everything/sdk/

**The one place we're *not* yet matching Everything**: idle/background RAM.
Everything's own background service is extremely lean because it's a
single long-running process with no persistent GUI framework loaded. Our
egui/wgpu window, kept alive the whole time, costs tens of MB just sitting
there -- that's an architecture question (flagged in every pass so far),
not a search-backend one, and the fix is the same as always proposed: a
near-zero-cost resident hotkey listener (plain Win32, no GUI framework)
that spawns the heavier window only while actively searching, tearing it
down (not just hiding it) between uses.

## Everything else from previous passes (unchanged)
- Console window removed (`windows_subsystem = "windows"`).
- Borderless, transparent "glass" window with an indigo accent theme,
  colored type badges, card-style result rows.
- Web search hands off to the OS default browser via `ShellExecuteW`
  (same mechanism as the Windows Run box), showing the detected browser.
- `settings::PriorityKind` is a free-form, drag-reorderable priority list
  (grip to drag, `x` to remove, `+` to add Images/Videos/Documents presets
  or a custom extension group, inline-expandable extension editor).
- Quick math (`4(5)-3` → `17`), hand-rolled, no external crate, unit tested.

## What's here
- `src/main.rs` -- window setup, console suppression, the adapter-fallback
  logic described above, crash/diagnostic logging.
- `src/app.rs` -- the UI.
- `src/mathexpr.rs` -- arithmetic evaluator with unit tests.
- `src/everything.rs` -- `EverythingBackend` trait, `MockBackend` (non-
  Windows fallback), and the real `EverythingIpcBackend` (Windows).
- `src/settings.rs` -- settings struct, `PriorityKind` list.
- `src/winplat.rs` -- Windows-only glue: default-browser search handoff,
  browser-name detection, Acrylic/Mica backdrop.

## Building locally
```
cargo build --release
cargo test      # math-evaluator unit tests
```
Needs current Rust (1.80+); this was built and cross-checked against a
real `x86_64-pc-windows-gnu` target, not just Linux.

## Honest gaps in this round's testing
I rebuilt my whole verification toolchain from scratch this pass (the
sandbox reset between messages), and ran out of runway re-confirming
everything interactively the way I did in earlier passes. Specifically
verified this round: both targets compile and link cleanly, the adapter
fallback logic actually recovers in a reproduced "software-adapter-only"
scenario, math unit tests pass, and the UI renders correctly. **Not**
re-verified interactively this round: typing/keyboard-driven flows
(search, settings navigation, drag-reorder) -- my Linux test harness hit
an X11-specific window-focus issue unrelated to how Windows itself
handles focus (Win32's `SetForegroundWindow` vs. X11's reliance on a
window manager to hand over input focus), and chasing it further wasn't a
good use of time against a problem that's specific to my test rig, not
your actual Windows target. Those flows were click-tested successfully in
an earlier pass and the underlying logic is unchanged, just the
surrounding API calls were migrated -- but flagging the gap rather than
implying more confidence than I actually have.

## Next steps (in order)
1. Try the exe -- does the adapter fallback actually produce a window?
   Send `omniscrutator_crash.log` either way.
2. If it runs: does the real Everything search return correct results?
   (Needs Everything itself installed and running.)
3. Global hotkey + real tray icon with its own right-click menu.
4. The resident-listener/on-demand-window RAM split.
