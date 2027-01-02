# Editing Switchblade

Run `./scripts/dev.sh` for an isolated development build. Blood rebuilds
and restarts the app on Blood edits. The dev session restores the query,
selection and mode. Metal shader edits reload in the running app.

## Optional resident host

The pinned compiler has no `watch` command. To try resident reload, set
`SWITCHBLADE_HOT_BLOOD` to a compatible compiler with `watch --dylib` and its
matching `std-store`. Use `--no-dylib` to force the restart loop.

```sh
export SWITCHBLADE_HOT_BLOOD=/path/to/watch-capable/blood
./scripts/dev.sh
./.build/switchblade-dev reload
./.build/switchblade-dev reload /path/to/unique-generation.dylib
```

The explicit-path form reads `<path>.state-abi.json`. A successful reload response
is a barrier: the new generation has rendered before a subsequent `inspect` or
`screenshot` request runs. Release binaries return a useful error for `reload`.

## The hot-reload workspace is separate from release builds

The runner loads the checkout itself (`dev` is a `workspace.blood` member, because Blood
refuses symlinked package directories) into its own store, `.blood/hot-store`. The release
store `.blood/store`, build scripts and release entry remain separate.

`dev/` contains the permanent host and four exported generation functions.
`src/main.blood` exposes the same boot, one-frame and shutdown functions used by
the regular executable. Views and feature modules remain ordinary Blood.

The host is staged outside the `.app` directory before signing so compiler publication
locks cannot enter `Contents/MacOS`. Signing requires a persistent Developer
ID or development identity, unless `--unsigned` (or `SWITCHBLADE_UNSIGNED=1` for
`scripts/hot-build.sh`) is set.

## New code receives old state only when its layout matches

A generation owns a `std.hot` box containing `LauncherState` and an opaque
scratch-view handle. Each borrow immediately defers `box_put`. Scratch view state
is dropped by the **old** image before the new image constructs its replacement.
The persistent state box is neither copied nor reinitialized on a matching hash.

When `StateAbiHash` changes, the host invokes the old image's session export and
shutdown functions, drops the old boxes, then initializes the new image against
the existing native panel and control socket. The saved mode, query, selection
and geometry restore through the regular session code.

Keep the `HotState` wrapper and exported C signatures stable while a host runs.
The dev runner treats changes to those declarations, the permanent host,
package manifests, and native `.m`/`.c`/`.h` files as host rebuilds. A failed host
build keeps the existing process alive and pauses dylib publication until a
source edit lets the host rebuild succeed. Standalone
watcher integrations must restart their host for those protocol changes too.

The loader unlinks each unique library immediately after `dlopen`. It never
calls `dlclose`: older state may still reference an older image's string data.
Native icon-ready and post-pass callbacks belong to the permanent executable;
Blood dylibs omit native sources.

## Image preparation happens before the main-thread commit

Initial loading is synchronous. Later `dlopen(RTLD_NOW | RTLD_LOCAL)` and symbol
resolution run on a preparation thread while the old generation keeps ticking.
An atomic release/acquire handoff publishes the prepared image. Only the main
frame thread switches active/previous pointers or calls Blood exports.

This separation matters: loading the full signed application image takes much
longer than assigning its four function pointers. `swap_us` measures the
main-thread commit; `load_us` measures background image preparation.
`preparation_ticks` counts old-generation ticks during preparation. The loop uses
an 8 ms native poll budget; these measurements are not a display cadence audit.

The watcher preserves its last-good `current` on compile errors. The runner
copies watcher events to `current.status`; errors reach the live toast and
`switchblade-dev logs` without replacing the working image. Metal shader reload continues
through the existing independent off-thread path.

## Testing a watch-capable toolchain

Build the isolated host, then run the proof **in a disposable worktree**:

```sh
SWITCHBLADE_UNSIGNED=1 ./scripts/hot-build.sh
blood run tools/hot_proof.blood
./scripts/test-hot-loader.sh
blood run tools/hot_runner.blood
```

The proof uses macOS `sips` and `shasum` for PNG digests, along with `--headless-daemon --demo
--synthetic-catalog`, a 40,000-entry synthetic file index, scratch sockets and a
scratch session file. Five unique setting-label edits each compile one shard.
It checks the same PID and state handle, mode/query/selection, semantic labels,
changed Retina PNG pixels outside the toast, and no loaded dylib files left on
disk. It also exercises an explicit-path reload, syntax-error survival, and
a state-schema change with session restoration.

Source edits restore on exit (both success and failure); the successful proof also restores the
watcher's store head. Scratch files are removed. Results are written to
`.build/hot-proof.json`. Frame timing ends at receipt of the headless presentation
report, not physical display scanout.
