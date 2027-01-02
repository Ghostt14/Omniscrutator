#!/usr/bin/env bash
# Import a matched engine, controls, kernels and ABI without replacing the launcher hosts.
# BLOOD_ROOT=/path/to/blood scripts/sync-ui.sh [REF]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BLOOD_ROOT="${BLOOD_ROOT:-${BLOOD2_ROOT:-}}"
# UI is pinned independently of the compiler in scripts/toolchain.sh.
PIN="b486fbebcea9812275b8c372e6f373eb31a5d8ef"
check=0
if [[ "${1:-}" == --check ]]; then check=1; shift; fi
REF="${1:-$PIN}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
packages=(ui_authority ui_doc ui_handoff ui_render_plan ui_kit)
if [[ "$check" == 1 && "$REF" == --upstream ]]; then
  # Support checking an upstream working tree, including uncommitted engine changes.
  mkdir "$TMP/pkg"
  for name in ui abi "${packages[@]}"; do
    rsync -a "${2%/}/../$name/" "$TMP/pkg/$name/"
  done
else
  if [[ -z "$BLOOD_ROOT" ]]; then
    echo "sync-ui: set BLOOD_ROOT to an upstream Blood checkout (or pass --check --upstream DIR)" >&2
    exit 1
  fi
  if [[ ! -d "$BLOOD_ROOT" ]]; then
    echo "sync-ui: BLOOD_ROOT is not a directory: $BLOOD_ROOT" >&2
    exit 1
  fi
  git -C "$BLOOD_ROOT" archive "$REF" pkg/ui pkg/abi "${packages[@]/#/pkg/}" | tar -x -C "$TMP"
fi
UP="$TMP/pkg/ui"
# Paths in batch globs and fixtures are relative to the importing workspace.
# shellcheck source=scripts/toolchain.sh
. "$ROOT/scripts/toolchain.sh"
if [ ! -x "$BLOOD" ] && [ ! -f "$BLOOD" ]; then
  echo "sync-ui: missing compiler ($BLOOD). Run ./scripts/install-toolchain.sh." >&2
  exit 1
fi
ensure_std_store
"$BLOOD" run "$ROOT/tools/sync_ui.blood" -- "$TMP/pkg"


# The launcher has its own gui2 Linux host and pins libs/ui/win from upstream pkg/ui/win.
# Keep custom Metal sources, their compiled library and platform-specific test contracts together.
owned=(package.blood msl_embed.blood msl_embed_tests.blood AGENTS.md uses
       mac/ui_abi.h mac/shortcut_mac.h mac/shaders.metallib mac/shaders_metallib.inc switchblade_mark.h switchblade_icons.h)
merged=(mac/metal_mac.m mac/shell_mac.m mac/shaders.metal.inc mac/smoke_mac.m
        window_host_tests.blood gpu_abi_tests.blood mac_shell_tests.blood
        build-shaders.sh canvas_tests.blood engine_layout_tests.blood field_offsets_tests.blood
        frame_buffers_phase1_tests.blood round21_field_tests.blood round21_metal_tests.blood rounded_clip_tests.blood)
exclude=(--exclude /.build/ --exclude /linux/ --exclude /linux_shell_tests.blood --exclude /win/ --exclude /win_shell_tests.blood)
for f in "${owned[@]}" "${merged[@]}"; do exclude+=(--exclude "/$f"); done

sync_package() {
  local name="$1"
  shift
  local flags=(-ac --delete)
  if [[ "$check" == 1 ]]; then flags+=(--dry-run --itemize-changes); fi
  # The archive and path rewrites change mtimes. Report content, mode and file-set drift.
  rsync "${flags[@]}" "$@" "$TMP/pkg/$name/" "$ROOT/libs/$name/" | \
    sed -E "/^\\.[fd]\\.\\.[tT]\\.+ /d; s#^#$name/#"
}

for file in "${merged[@]}"; do
  if [[ ! -f "$UP/$file" || ! -f "$ROOT/libs/ui/$file" ]]; then
    echo "sync-ui: missing merged file $file; reconcile the host before importing" >&2
    exit 1
  fi
done
sync_package ui "${exclude[@]}"
for name in "${packages[@]}"; do sync_package "$name"; done
sync_package abi --exclude /package.blood --exclude '/*_tests.blood'

if [[ "$check" == 0 && "$REF" != "$PIN" ]]; then
  for file in "${merged[@]}"; do
    mkdir -p "$ROOT/.build/sync-ui/$(dirname "$file")"
    cp "$UP/$file" "$ROOT/.build/sync-ui/$file"
  done
  echo "sync-ui: merge .build/sync-ui/ files against $PIN, rebuild the Metal library, then update PIN"
fi
