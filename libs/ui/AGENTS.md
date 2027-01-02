# libs/ui — retained UI frame engine (`ui.slab`): layout, motion, accessibility, theming

## Package rules & checks
- **Stage headless first:** prove frames by stepping into `ui.slab.FakeShell` and replaying a `ui.slab.Tape` (`libs/ui/tape.blood`, `libs/ui/slab_tests.blood`, `libs/ui/tape_tests.blood`) with no terminal or window; keep `@budget(max_heap_allocs: 0)` on warm frames.
- **Targeted tests:** `./scripts/test.sh libs/ui/slab_tests.blood libs/ui/slab_layout_tests.blood libs/ui/slab_motion_tests.blood libs/ui/a11y_tests.blood`.
- **Motion & theme:** retarget mid-flight springs from current `(x, v)` (`ui.motion`); read colors from `ui.Theme` / `ui.Tone`.
- **macOS host (`libs/ui/mac/`):** run `./scripts/test.sh libs/ui/mac_smoke_tests.blood` (`clang -fobjc-arc -Wall -Wextra -Werror` + headless Metal `smoke_mac.m`). Derived `ui_types.h`, `ui_types.metal.inc`, and `shaders_msl.h` must match `libs/ui/gpu_abi_tests.blood`; verify shader outputs with `sh libs/ui/build-shaders.sh --check` and `sh libs/ui/mac/build-metallib.sh --check`.
- **Upstream sync:** `./scripts/sync-ui.sh` imports `libs/ui`, `libs/abi`, and `libs/ui_{authority,doc,handoff,render_plan,kit}` from upstream `anomalyco/blood` while keeping launcher-owned and merged host files. Check drift with `./scripts/check-ui-sync.sh`. (Linux uses `libs/gui2/linux/`, not `libs/ui/linux/`.)

## Key files
- `slab.blood`, `slab_layout.blood`, `slab_motion.blood`, `step.blood`, `a11y.blood`, `fenwick.blood` — 4-phase engine, layout kernel, motion tracks, window step, accessibility tree, virtual list index.
- `tape.blood` — headless `OutlineText`, `FakeShell`, and `Tape` replay harness.
- `motion.blood`, `spring.blood` — canonical `Spring` / `Pose` / `Segment` model.
- `gpu_abi.blood`, `gpu_encode.blood`, `shell_core.blood`, `window_shell.blood` — `@repr(C, nopad)` GPU ABI structs, frame encoder, shared `HostEvent` decoder, and `ui.WindowShell` over `ui.WindowHost` (`QUAD_FROST` backdrop blur, `QUAD_GLASS*` surfaces, `ImageId` textures).
- `canvas.blood` — 2D vector strokes (`ui.StrokeInst`) and `Drift`.
