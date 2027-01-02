#!/bin/sh
# Local Blood friction & timing tracker for Switchblade contributors and agents.
#   scripts/blood-feedback.sh <log|audit|clear|help> [ARGS]
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=scripts/toolchain.sh
. "$ROOT/scripts/toolchain.sh"
if [ ! -x "$BLOOD" ]; then
  [ "${1:-}" = "log" ] && exit 0
  echo "blood-feedback.sh: missing compiler ($BLOOD). Run ./scripts/bootstrap.sh first." >&2
  exit 1
fi
if [ "${1:-}" = "log" ]; then
  ensure_std_store >/dev/null 2>&1 || exit 0
else
  ensure_std_store
fi
exec env SB_ROOT="$ROOT" "$BLOOD" run "$ROOT/tools/feedback.blood" -- "$@"
