#!/usr/bin/env bash
# Generates headless Retina PNGs for every major Switchblade UI state + annotated HTML contact sheet.
# Usage: ./scripts/snap-states.sh [out_dir]
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=scripts/toolchain.sh
. "$ROOT/scripts/toolchain.sh"
if [ ! -x "$BLOOD" ] && [ ! -f "$BLOOD" ]; then
  echo "snap-states.sh: missing compiler ($BLOOD). Run ./scripts/bootstrap.sh first." >&2
  exit 1
fi
ensure_std_store
exec env SB_ROOT="$ROOT" SB_BLOOD="$BLOOD" "$BLOOD" run "$ROOT/tools/snap_states.blood" -- "$@"
