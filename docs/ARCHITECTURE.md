# Switchblade architecture

Switchblade is a launcher written in Blood (pinned in `scripts/toolchain.sh`), drawn by its
own GPU renderer (`libs/ui`) over desktop OS services (`libs/switchblade_host`). Domain logic and
view encoding are pure Blood; every platform call goes through 20 swappable Blood services composed
into `pub layer AppServices` in `src/host/app_services.blood` (`AppLive` for live runs, `AppDemo`
for `--demo`/`--headless`, and `AppTest` in `src/simulation/`). Raw `ui.WindowHost` and
`switchblade_host.DesktopHost` extern services live solely inside `src/host/*_service.blood`,
`src/host/host_surface.blood`, `src/ui/ui_helpers.blood`, and the `main`/`bench` process roots.

## 1. Workspace and module map

`workspace.blood` declares three member groups: `libs/*`, `src`, and `dev` (the `switchblade_hot`
hot-reload host, built by `scripts/hot-build.sh` from its own `.blood/hot-store`). The root
`package.blood` (`switchblade-workspace`) designates `switchblade.main` as the program root while
`dev` depends on `switchblade`. `plugins/` and `tools/` sit outside `workspace.blood`.

Everything in `src/**/*.blood` (grouped into plain domain subfolders with no child `package.blood`)
is one namespace, `switchblade` (`src/package.blood`), depending on `ui`, `ui_kit`,
`switchblade_host`, `plugin`, and `plugin.host`. A definition can move between files without
touching its callers. Free functions and constants are explicitly marked `pub` (package-exported) or
`priv` (namespace-internal). `src/package.blood` splits `*_tests.blood` into a `.Leaf` batch so test
edits do not invalidate main batches.

| Layer | Paths | Owns |
|---|---|---|
| Entry, loop, lifecycle | `src/main.blood`, `src/main_state.blood`, `src/boot.blood`, `src/cli_args.blood`, `src/platform.blood`, `src/logs.blood`, `src/dev_session.blood`, `src/app/` | `CliOptions`, `LauncherState` and its six sub-states, CLI parsing and `--help`, first-run/onboarding boot, `app_present`, `app_dispatch_event`, `app_run`, mode switches, focus/summon handling, toasts, quit tracking, modal cards, shutdown |
| Diagnostics | `src/bench.blood`, `src/bench_screens.blood`, `src/ui/motion_audit.blood`, `src/ui/motion_scenarios.blood`, `src/ui/motion_pin_drag.blood`, `src/devtools/` | `--bench`, `--explain`, the `--motion-trace` engine and its seven 120 Hz scenarios (`popover_open`, `popover_close`, `mode_switch`, `scroll_down`, `pin_reorder`, `pin_drag`, `storage_scan`), and the dev inspector |
| Input | `src/input/` | Keys, text editing, list and grid stepping, scroll math, copy chords, Tab and ⌘K action builders, pointer clicks, custom global shortcuts, hotkey recorder, and Hyperkey |
| Design and views | `src/ui/`, `src/views/` | Spatial tokens and type scale (`design.blood`), semantic color tokens (`theme.blood`, `theme_tables.blood`, `palette.blood`), glass presets (`glass.blood`), GPU encoders and `HostEventKind`/`HostMenuEvent` mapping (`ui_helpers.blood`), Slab bridge, UI snapshots, shared chrome/components, ⌘K popover, and Root/mode renderers |
| Search and core features | `src/search/`, `src/clipboard/`, `src/calc/`, `src/emoji/`, `src/quicklinks/`, `src/snippets/`, `src/settings/`, `src/migration/` | Indexing, ranking, aliases, fallbacks, frecency, overrides, `row_flip.blood`; clipboard history (`SWITCHBLADE_CLIP_V2`), rich clips, Paste Deck, screenshots; calculator, units, color, date/time; emoji catalog, combos, semantic search; quicklinks, snippets, templates; Settings tabs, onboarding, App Icon 3D Studio; launcher import |
| Live and secondary modes | `src/audio/`, `src/calendar/`, `src/camera/`, `src/confetti/`, `src/contacts/`, `src/dictionary/`, `src/gif/`, `src/link_preview/`, `src/menus/`, `src/speedtest/`, `src/storage/`, `src/system/`, `src/tabs/`, `src/timers/`, `src/translator/`, `src/weather/`, `src/widgets/`, `src/windows/` | Per-feature pure domain models, `app_*.blood` handlers, and `view_*.blood` renderers |
| Extensions and plugins | `src/extensions/`, `src/plugins/` | `schema = 1` and `schema = 2` manifest parsing, registry, built-in packs, icon catalog, `switchblade ext` CLI, Script Commands; active WASM plugin sessions, input, views, inline Root search, and widget strip cards |
| Control and updates | `src/control/`, `src/updater/` | Control socket commands, `config`/`import`/`ai-model` handlers, `switchblade://` deep links, stdio MCP JSON-RPC, release protocol, and updater |
| Effect boundary | `src/host/` | `app_services.blood` (`AppServices`, `AppLive`, `AppDemo`) composing 19 desktop services (`Http`, `Clipboard`, `Windows`, `Apps`, `Store`, `Notify`, `TextMeasure`, `Shell`, `Input`, `Calendar`, `Contacts`, `Tabs`, `Devices`, `System`, `Lookup`, `Extensions`, `Updater`, `Panel`, `ControlSocket`) plus `plugin.host.Entropy`, alongside `*_service.blood` and `host_*.blood` wrappers |
| Tests and simulation | `src/**/*_tests.blood`, `src/simulation/` | Unit tests per area; `main_tests.blood` pins CLI parsing; `abi_tests.blood` pins the C/Metal ABI and event/menu codes; `abi_native_tests.blood` compiles and runs the macOS security harness; `src/simulation/` holds `AppTest` and end-to-end simulation suites |
| Repo tools | `tools/*.blood` | Standalone zero-FFI Blood scripts (`gen_icons`, `gen_changelog`, `bench_check`, `build_plugin`, `build_shaders`, `feedback`, `dev_watch`, `snap_sheet`, `style_lint`, `sync_ui`, `hot_dev`, `hot_proof`, `hot_runner`), invoked with `blood run`. `tools/web/` compiles the launcher to WebAssembly for the website |

`LauncherState` (`src/main.blood`) keeps its core spine fields (platform, index, mode, query,
selection, rows, scroll) and groups the rest into six domain sub-states defined in
`src/main_state.blood`: `rt` (`HostRuntimeState`), `panel` (`PanelSessionState`), `overlay`
(`OverlayState`), `input` (`SearchInputState`), `catalog` (`CatalogRuntimeState`), and `live`
(`LiveWidgetsState`, including `plugin` and `plugin_root`).

Keep headers for input and navigation: Back (including Dictionary history), the
Clipboard / Paste Deck switch, Weather units, translation languages, and Settings
tabs. Counts and status text are informational. Put secondary commands in the
footer’s Actions menu (⌘K), with the same shortcuts as the view, including ⌘R
to refresh. Keep placeholders in sentence case, preserving names and acronyms.

Three rules keep the views from drifting apart:

- **One component per pattern.** A view builds its header with `view_emit_mode_header` and
  `view_emit_header_pill`, its footer with `view_emit_footer`, its selection with
  `view_emit_selection_surface`, and its empty state with `view_emit_empty_state`. Add a parameter
  to the component before drawing a variant by hand.
- **A click target is the rect its control draws.** Each clickable control has a `*_rect()` function
  (or a `const` rect) that its renderer draws and its `hit_test_*` passes to `hit_test_rect` with a
  forgiving margin.
- **Sizes come from `src/ui/design.blood`.** Measure text with `view_text_w(text, TYPE_*, weight)`
  at the size and weight it is drawn with; use `RULE_W` for rims and hairlines.

### UI runtime (`libs/ui/` and companion packages)

`libs/ui/` is the platform-neutral UI runtime, vendored from upstream `pkg/ui`:

- `gpu_abi.blood` + `slab.blood`: the `@repr(C, nopad)` ABI structs (`QuadInst`, `TextRun`,
  `IconRun`, `ImageInst`, `StrokeInst`, `GlyphInst`, `HostEvent`, `GlassKnobs`) and the frame
  encoders. `libs/ui/mac/ui_types.h`, `ui_types.metal.inc`, and `shaders_msl.h` are derived from it
  and checked in (`gpu_abi_tests.blood` and `abi_tests.blood` fail if they drift).
- `host_abi.blood` + `shell_core.blood`: `ui.WindowHost`, the cross-platform `blood_ui_*` host
  ABI (`libs/ui/mac/shell_mac.m`, `metal_mac.m`, `shaders.metal.inc` on macOS;
  `libs/gui2/linux/` on Linux; `libs/ui/win/` on Windows).
- `motion.blood`, `spring.blood`, `slab_layout.blood`, `slab_motion.blood`: springs, tracks, rects,
  and lists.

The UI revision in `scripts/sync-ui.sh` pins the engine, `libs/ui_kit`, `libs/ui_authority`,
`libs/ui_doc`, `libs/ui_handoff`, `libs/ui_render_plan`, and `libs/abi` together. The compiler has
its own pin in `scripts/toolchain.sh`. Timers uses the kit's rolling wheel for the seconds tick,
keeping punctuation and the clock's leading zeros in place. The Slab bridge interns hover styles so
changing one control cannot restyle a sibling.

Storage renders its chart as a retained `ui.slab.App` inside the launcher. `StorageMotion`
projects the same sectors for painting and hit testing. `StoragePlot` splits them across
canvases at the stroke limit and reuses the frame buffers. The folder list supplies the
accessible rows. Metal and wgpu use the same sector corner and gutter calculation. The Metal host
also handles the scroll blur bands. A `ClipRect` carries both the bounds and corner radii. Text and
icons each append two slots: the ink bounds and the original viewport. A shaped run cannot refer to
a slot appended by another run.

`scripts/check-ui-sync.sh` compares the imported files with that revision. The launcher keeps
its platform hosts, shortcut handling, and platform-specific tests. On a new revision,
`scripts/sync-ui.sh REF` stages the upstream copies of the merged files under `.build/sync-ui/`.
Reconcile them against the previous UI revision, rebuild the library with
`sh libs/ui/mac/build-metallib.sh` on macOS, and advance the pin. `libs/gui2/linux/` is
the sole Linux host.

### WebAssembly plugin stack (`libs/plugin`, `libs/plugin-host`, `libs/bwasm`, `plugins/`)

Sandboxed `schema = 2` plugins run inside the launcher with no JIT and no WebView (see
[PLUGINS.md](PLUGINS.md)):

- `libs/plugin/` (package `plugin`, `caps: []`): zero-dependency ABI v1 contract, CBOR encoder and
  decoder, typed capability services (`Http`, `Clipboard`, `Store`, `Secrets`, `Notify`, `Shell`,
  `Timer`, `Budget`), view builders, and URL/string sanitization policy.
- `libs/plugin-host/` (package `plugin.host`, `caps: []`): pure-Blood, zero-FFI host wrapping
  `bwasm` and `plugin` — module validation (`validate_wasm`), `PluginInstance` lifecycle, fuel and
  memory limits, host-call dispatch (blocked during `start`, `__wasm_call_ctors`, and `plugin_view`),
  scoped KV storage, timers, and the `Entropy` service wired in `AppServices`.
- `libs/bwasm/` (package `bwasm`, `caps: []`): vendored pure-Blood WebAssembly 2.0 interpreter core
  (decode, validate, fuel-metered execution, SIMD, linear memory).
- `plugins/` (outside `workspace.blood`): `plugins/wasm/` (package `plugin.wasm`, guest-side
  `plugin.wasm.Live` layer bridging `std.sys.Random`, `std.sys.Clock`, `std.Log`, and `plugin.*`
  services over the four `env` imports) plus four example plugins (`coin-flip`, `uuid`, `hackernews`,
  `github`). `scripts/build-plugin.sh` stages `libs/plugin`, `plugins/wasm`, the guest, and a
  generated entry shim into a temporary workspace and compiles `wasm32-unknown-unknown`.

### Desktop OS host (`libs/switchblade_host/`)

`libs/switchblade_host/` owns Switchblade's desktop OS services:

- `host.blood`: `extern service DesktopHost`, the `switchblade_mac_*` desktop operations. The ABI
  tests compare each operation to the native prototype.
- `mac/`: focused domain modules — `desktop*_mac.m` (panel lifecycle, chrome/menu bar, clipboard,
  dispatch/lifecycle, AX paste-back, texture slots), `sys*_mac.m` (processes, app catalog,
  media/OCR, schedule/TCC), `http_mac.m` (shared async HTTP/SSE transport and off-thread image
  decode backing rates, link previews, weather, stocks, and translate fallback in Blood),
  plus tabs, audio, Bluetooth, contacts, scripts, extensions, storage, uninstall, windows,
  Hyperkey, update, ctl, dictionary, notifications, knobs, camera, thumbnails, watch, hot reload,
  and emoji semantics (NLEmbedding), all behind `switchblade_abi.h`.
- `win/`: Windows C implementations of the desktop OS operations (paired with `libs/ui/win/`).
- Search Menu Items warms on Root selection or hover. The host resolves the app again on entry
  before reusing a recent walk. The target reply and `MENU_ITEMS_V1` header share a trailing walk
  ID so a late result cannot replace a newer refresh. Only explicit activation can press a leaf.
  Actions → Refresh Menu Items or ⌘R forces a new walk.
- On macOS the first visible frame and later summons share the cursor display’s visible
  work area. `panel_placement.h` puts 40% of the space left by the scaled 460 pt panel
  above it, capped at 22% of the work area on tall displays. A compact panel keeps that
  same top edge as results change. Dragged and restored positions take priority on that display.
- Root draws a 2 pt dot under running app icons from each result’s cached catalog flag. On macOS,
  the NSWorkspace launch and termination observers publish `MENU_RUNNING_APPS_CHANGED` after
  updating the snapshot. Ordinary rows update in place; lifecycle queries rebuild their target list.
  Individual Root Quit and Force Quit commands check for exit on the event loop
  (`src/app/app_quit.blood`). On macOS the host retains the original running instances, so a
  relaunch can keep its dot. The footer waits 250 ms before showing progress, times out after eight
  seconds, and gives up its slot when the user edits the query, hides the panel, or gets another
  toast.
- The macOS catalog scans `/System/Library/CoreServices/Finder.app` before the Applications
  roots on startup and refresh. This keeps Finder's launch path stable across symlinks without
  indexing the other CoreServices helpers. Its exact title outranks command keywords in Root.
- `summon_keys_mac.m` over `summon_keys_core.h`: summon key capture. An active HID event tap on its
  own thread holds the keys typed right after the summon hotkey and hands them to the panel once it
  is key (or back to the system, in order, if it never gets there), so a slow summon never sends
  them to the app the user came from. The platform-free core is tested by
  `scripts/test-summon-keys.sh` (plain, ASan+UBSan, TSan), which `src/app/summon_keys_tests.blood`
  runs.
- `host_sec_tests.m` (with `host_sec_catalog_tests.m`, `host_sec_perm_tests.m`, `host_sec_speedtest_tests.m`, and
  `host_sec_uninstall_tests.m`): an executable C/ObjC security suite compiled and run by
  `src/host/abi_native_tests.blood` with `xcrun clang -fobjc-arc -Wall -Wextra -Werror`, covering
  updater zip/tree bounds, link-preview SSRF gates, detached-script env scrubbing, OCR worker
  bounds, uninstall safety, and image bombs.

## 2. The platform seam

The seam has two halves:

1. **Window and GPU surface (`libs/ui`):** `ui_types.h` + `blood_ui_*` (plus macOS-only
   `blood_mac_*` hooks in `libs/ui/mac/ui_abi.h` for Metal + CoreText + NSPanel;
   `libs/gui2/linux/` on Wayland/XCB + wgpu Vulkan + HarfBuzz/FreeType; `libs/ui/win/` on
   Win32 + D3D12 + DirectWrite + UIA).
2. **Desktop OS services (`libs/switchblade_host`):** `host.blood` + `switchblade_abi.h`
   (`switchblade_mac_*` implemented under `libs/switchblade_host/mac/` on macOS,
   `libs/gui2/linux/os_linux*.c` on Linux, and `libs/switchblade_host/win/` on Windows).
   `HostEvent.a` on a Menu event is a `SWITCHBLADE_MENU_*` code mapped to `HostMenuEvent`; on a
   Tick it is a `SWITCHBLADE_TICK_*` reason.

| Tier | Ops | macOS | Linux |
|---|---|---|---|
| 1. Surface and input | `open`, `poll`, `present_with_icons`, `measure_text`, `register_hotkey`, `set_visible`, `close` | NSPanel, Metal, CoreText, Carbon hotkey | Wayland/XCB + wgpu (Vulkan), HarfBuzz/FreeType, X11 / GlobalShortcuts portal hotkey |
| 2. Desktop OS | `scan_apps`, `running_apps`, `open_app_url`, `*_clipboard*`, `list_processes`, `kill_process`, `quicklook`, `tz_offset_s`, `scan_scripts`, `run_script`, `script_read`, `watch_*` | NSWorkspace, NSPasteboard, libproc, Quick Look, NSTask, FSEvents | XDG `.desktop` files, `wl-clipboard`/`xclip`, `/proc`, `xdg-open`, `fork`/`exec`, `inotify` |
| 3. Optional hardware and services | `camera_*`, `schedule_*`, `set_glass_*`, `toggle_knobs`, `ax_*`, `pick_color`, `tabs_*` | AVFoundation, EventKit, Liquid Glass, Accessibility, NSColorSampler, AppleEvents | Graceful `0` ("unavailable") fallbacks where unsupported |
| 4. Cross-platform HTTP and POSIX | `oc_*`, `weather_*`, `stock_*`, `link_preview_*`, `dict_*`, `ctl_*`, `write_private_file`, `unlink_file` | NSURLSession, DictionaryServices, Unix domain socket, POSIX | POSIX sockets/curl, Wiktionary/Datamuse, Unix domain socket, POSIX |

## 3. Shader seam: scroll-edge fade and parity

On macOS, `libs/ui/mac/shaders.metal.inc` renders scroll-edge blur and fade bands through
`scroll_depth`, `scroll_filter`, and `fs_scroll_vertical` (backed by `scroll_tex` in
`libs/ui/mac/metal_mac.m`). Keep the layout, audit, and platform shaders in sync:

- `src/input/scroll.blood`: `SCROLL_FADE_TOP` (22 pt) and `SCROLL_FADE_BOT` (14 pt) drive the
  Blood-side scroll viewport layout.
- `libs/ui/audit.blood`: `audit_has_scroll_feather` flags a vertical scroll-viewport clip at least
  260 pt wide whose bottom sits between `viewport.bottom() - 96` and `viewport.bottom() - 16`.
- `libs/gui2/linux/shaders.wgsl`: the Linux renderer draws the same Storage arcs and rounded clips
  as Metal. The frame's clips precede text and icon clips. Regenerate the embedded header with
  `sh libs/ui/build-shaders.sh --write-wgsl`. Run `sh libs/ui/build-shaders.sh --check` to verify
  the host bindings and generated files (and validate WGSL when Naga is available).
- `libs/ui/win/shaders.hlsl`: the Windows D3D12 shader, compiled into `shaders_dxil.inc` via
  `libs/ui/win/build-dxil.sh`.

If a change needs a new per-instance field, update `gpu_abi.blood`, the derived `ui_types.h` /
`ui_types.metal.inc` / `shaders_msl.h`, the Metal shader, the WGSL header, and the HLSL shader,
then re-run `gpu_abi_tests.blood` and `abi_tests.blood`.

## 4. Checking a change

[AGENTS.md](../AGENTS.md) lists the commands and the checks to run before a pull request. Beyond those:

- Blood synchronizes workspace sources on check, build and test. `scripts/store.sh` shares the
  `.blood/store` cache with the build, while the hot-reload host uses `.blood/hot-store`.
- `build.sh` and `build-linux.sh` run the full test suite when `CI=true`, or when
  `SWITCHBLADE_RUN_TESTS=1`. The Linux build runs it right after `libgui2linux.a`.
- `./scripts/check-ui-sync.sh` guards against a resurrected `libs/ui/linux` and reports drift from
  upstream `pkg/ui`.
