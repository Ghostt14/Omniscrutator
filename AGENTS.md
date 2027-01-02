# Switchblade

A native launcher for macOS arm64, Linux x86_64 and Windows 11 x64, written in **Blood**. `scripts/toolchain.sh` pins the compiler. [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) maps the code: read it before moving things between packages.

## Commands

```sh
./scripts/bootstrap.sh                   # macOS, once: pinned compiler, std-store and signing certificate
./scripts/build.sh                       # lint, build and sign .build/Switchblade.app
./scripts/run.sh                         # launch it
./scripts/dev.sh                         # isolated dev app that restarts on edits (docs/hot-reload.md)
./scripts/test.sh [file]                 # Blood tests: src, libs/ui* and libs/plugin*
./scripts/store.sh callers <sym>         # ask the compiler: also show, tests, status, dead, lint
./scripts/build-linux.sh                 # Linux
./scripts/build-windows.sh               # Windows, from Git Bash
./scripts/build-plugin.sh plugins/uuid   # one WebAssembly plugin (needs wasm-ld)
```

- Prefer `store.sh callers`, `tests` and `show` to `grep`.
- `check`, `build` and `test` pick up source edits by themselves.
- The compiler and its `std-store` ship together. Move any old top-level `std/` aside before building.
- [docs/SIMULATION.md](docs/SIMULATION.md) covers replaying a failed interaction test.
- `test.sh` doesn't run every native macOS test. After changing one of these areas, run `scripts/test-storage.sh`, `scripts/test-launcher-import.sh`, or the command at the top of `tests/ax_selection_mac.m` or `tests/open_dialog.m`.

## Inspect the UI offscreen

**Never** use screen automation (`screencapture`, `cliclick`, `osascript` keystrokes, `xdotool`) or summon a real window to check the UI. Run a headless daemon, which opens no window and takes no focus:

```sh
SOCK="/tmp/sb-$$.sock"
./.build/switchblade --demo --headless-daemon --socket "$SOCK" &
./.build/switchblade ctl --socket "$SOCK" inspect                 # UI tree, exact rects and layout audit
./.build/switchblade ctl --socket "$SOCK" mode timers             # switch view
./.build/switchblade ctl --socket "$SOCK" search "safari"         # ranked results as JSON
./.build/switchblade ctl --socket "$SOCK" run "Toggle Dock Icon"  # run a command
./.build/switchblade ctl --socket "$SOCK" screenshot /tmp/sb.png  # 1500x920 PNG
./.build/switchblade ctl --socket "$SOCK" reload-shaders
./.build/switchblade ctl --socket "$SOCK" logs --limit 20
./.build/switchblade ctl --socket "$SOCK" quit
```

One-shot checks:

```sh
./.build/switchblade --demo --headless-mode timers --headless-render /tmp/timers.png
./.build/switchblade --demo --headless-mode settings --settings-tab clipboard --headless-render /tmp/settings.png
./.build/switchblade --demo --motion-trace   # 120 Hz spring and scroll audit
./.build/switchblade --doctor                # Linux: platform, icon and catalog diagnostics
```

`--settings-page` opens a Settings sub-view: `ignored-apps`, `ignored-patterns` or `hyperkey`, or `hotkeys-conflict` with `--settings-tab hotkeys`.

## Privacy

- Use `--demo` for every screenshot and proof. Never commit real clipboard data, personal paths or other private data.
- Keep the password-manager skips, retention limits and `0600` file permissions.

## Writing Blood

Follow the [Blood style guide](https://github.com/anomalyco/blood/blob/HEAD/docs/style.md). Review `blood lint --fix` diffs before keeping them, and don't run `blood rewrite --pass flip-visibility`. In this repo:

- **Literals:** let integers infer their type. Compare bytes with `'a'`, not `97`, use named `KEY_*` constants for keycodes, and write SWAR masks as named hex (`0x7f7f_7f7f_7f7f_7f7f`).
- **Standard library first:** `std.num.min/max/clamp`, `std.Vec.insert_top_k`, `std.Vec.sort_by`, `std.enc.*`, `std.text.is_ascii_*`, `std.text.find_sub_in`.
- **Variants and options:** `let x = opt ?? return .None`, `.Some(x)` where the type is known, and explicit error types in `catch` arms. Give optional parameters an options struct with defaults: `f(a, field1: v1)`.
- **Ownership:** parameters borrow by default. Use `move` to pass ownership, `@derive(Copy)` for small scalar types and `.clone()` for a second owner.
- **Services:** compose with `pub layer Name = { ... }`. Declare narrow `needs { Http }` on leaves and `needs { AppServices }` on orchestrators. `AppLive` and `AppDemo` are provided once in `src/main.blood` (and `dev/`), and `AppTest` in tests. Never provide `.Live` inline in `src/`.
- **Platform calls:** only `src/host/*_service.blood`, `src/host/host_surface.blood`, `src/ui/ui_helpers.blood` and the `main`/`bench` roots may need `ui.WindowHost` or `switchblade_host.DesktopHost`.
- **State:** `st.redacts_private()` gates private data and `st.is_live()` separates live from demo. Use `std.sys.Clock.now()` for monotonic time, not `std.perf.now_ns()`, outside tests and `src/bench*.blood`.
- **Layout:** use the `Rect` helpers (`inset`, `offset`, `split_left` and so on). Hit-testing reads the same rect that draws.
- **Design:** colors come from `src/ui/theme.blood`; spacing, radii and type from `src/ui/design.blood`; shared components from `src/views/view_primitives.blood`.
- **ABI:** `@repr(C, nopad)` with `@derive(abi.C, abi.Metal)`, never manual byte packing.
- **Hot paths:** put `@budget(max_heap_allocs: 0)` on per-frame color, quad and layout code.
- **Tooling:** write repo tools in Blood as `tools/*.blood`, never Python. `tools/web/` builds the launcher on the website.
- **Vendored code:** don't edit `libs/bwasm/` (see `libs/bwasm/VENDORED.md`). `libs/ui/` has its own [AGENTS.md](libs/ui/AGENTS.md).

`./scripts/style-lint.sh` enforces many of these rules, plus a limit of 800 lines per source file.

## Blood feedback

Switchblade is also a proving ground for the language. `test.sh` records failures and timings in `.blood/feedback.jsonl`, which isn't committed. Log a confusing refusal, compiler bug, run over 5 seconds or awkward pattern before working around it:

```sh
./scripts/blood-feedback.sh log refusal 0 "what Blood refused"   # or: slow <ms>, ergonomics 0
./scripts/blood-feedback.sh audit                                # at the end of a session
```

File real problems as issues labeled `blood-feedback`, with the Blood version, exact command, timing or refusal count, and a minimal repro.

## Changelog

Release notes live in `changelog/<version>.md`; the 8 newest are embedded in the app for What's New.

- Write for users, not contributors: say what changed for them, not how it was coded.
- Leave out internal function, type and file names, OS API constants, cache version numbers and `(#1234)` PR or issue tags.
- Keep each bullet to one short sentence, with no semicolon-chained walls of text. Skip internal-only chores, refactors and CI or packaging tweaks unless users notice them.
- Keep `summary:` in frontmatter to one short plain sentence for GitHub Releases.
- Group entries under `## New`, `## Improved` and `## Fixed`. Put OS-specific items under `### macOS`, `### Windows` or `### Linux` (exact titles, after shared bullets) so What's New hides other platforms automatically.
- Regenerate `src/updater/changelog_data.blood` by running `./scripts/build.sh` (which invokes `tools/gen_changelog.blood`).

## Before a PR

Open PRs against `dev`. Never push to `dev` or `production`, and never merge without being asked.

1. `./scripts/test.sh` passes.
2. `./scripts/build.sh` finishes with no lint, Clang or Metal warnings.
3. `./scripts/store.sh dead` and `./scripts/store.sh lint` report nothing.
4. `./.build/switchblade --demo --motion-trace` passes.
5. Changes to `libs/plugin/`, `plugins/wasm/` or an example plugin: rebuild the affected plugins with `./scripts/build-plugin.sh`.
