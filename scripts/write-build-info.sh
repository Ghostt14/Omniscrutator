#!/usr/bin/env bash
# Stamp src/build_info.blood from SWITCHBLADE_VERSION / SWITCHBLADE_BUILD_CHANNEL / SWITCHBLADE_URL_SCHEME.
# Shared by scripts/build.sh, scripts/build-linux.sh, and scripts/build-windows.sh so all platforms write
# identical bytes; with no argument and no matching environment variable set, it leaves the file alone.
set -euo pipefail

if [ -z "${1:-${SWITCHBLADE_VERSION:-}}" ] \
  && [ -z "${2:-${SWITCHBLADE_BUILD_CHANNEL:-}}" ] \
  && [ -z "${3:-${SWITCHBLADE_URL_SCHEME:-}}" ]; then
  exit 0
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

# shellcheck source=scripts/toolchain.sh
. "$ROOT/scripts/toolchain.sh"
if [ ! -x "$BLOOD" ] && [ ! -f "$BLOOD" ]; then
  echo "write-build-info.sh: missing compiler ($BLOOD). Run ./scripts/install-toolchain.sh." >&2
  exit 1
fi
ensure_std_store

SB_BLOOD="$BLOOD"
if command -v cygpath >/dev/null 2>&1; then
  SB_BLOOD="$(cygpath -w "$BLOOD")"
fi
exec env SB_BLOOD="$SB_BLOOD" "$BLOOD" run tools/write_build_info.blood -- "$@"
