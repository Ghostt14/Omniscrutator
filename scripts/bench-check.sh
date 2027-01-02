#!/bin/sh
# Continuous performance & binary-size check for Switchblade (`--bench-json`).
#   ./scripts/bench-check.sh [--update] [--vs OTHER_BIN] [--bin BIN] [--baseline FILE]
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
# shellcheck source=scripts/toolchain.sh
. "$ROOT/scripts/toolchain.sh"
if [ ! -x "$BLOOD" ]; then
  echo "bench-check.sh: missing compiler ($BLOOD). Run ./scripts/bootstrap.sh first." >&2
  exit 1
fi
ensure_std_store
exec env SB_ROOT="$ROOT" SB_BLOOD_TAG="$BLOOD_TAG" SB_BLOOD_COMMIT="$BLOOD_COMMIT" \
  "$BLOOD" run "$ROOT/tools/bench_check.blood" -- "$@"
