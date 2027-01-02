#!/bin/sh
# Build a Switchblade WebAssembly plugin in an isolated staged workspace.
#   scripts/build-plugin.sh <plugin-dir> [-o <output.wasm>] [--dev]
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=scripts/toolchain.sh
. "$ROOT/scripts/toolchain.sh"
if [ ! -x "$BLOOD" ]; then
  echo "build-plugin.sh: missing compiler ($BLOOD). Run ./scripts/bootstrap.sh first." >&2
  exit 1
fi
ensure_std_store || { echo "build-plugin.sh: stdlib setup failed." >&2; exit 1; }
exec env SB_ROOT="$ROOT" SB_BLOOD="$BLOOD" "$BLOOD" run "$ROOT/tools/build_plugin.blood" -- "$@"
