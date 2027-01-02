#!/usr/bin/env bash
# Package a Linux x86_64 release executable as AppImage, .deb, and .rpm.
#
#   scripts/package-linux.sh <executable> <output-dir>
#
# Reads SWITCHBLADE_VERSION (default: VERSION) and SWITCHBLADE_BUILD_CHANNEL
# (default: local). Writes into <output-dir>:
#   switchblade-<version>-linux-x64.AppImage
#   switchblade-<version>-linux-x64.deb
#   switchblade-<version>-linux-x64.rpm
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=scripts/toolchain.sh
. "$ROOT/scripts/toolchain.sh"
if [ ! -x "$BLOOD" ] && [ ! -f "$BLOOD" ]; then
  echo "package-linux.sh: missing compiler ($BLOOD). Run ./scripts/install-toolchain.sh." >&2
  exit 1
fi
ensure_std_store
exec env SB_ROOT="$ROOT" "$BLOOD" run "$ROOT/tools/package_linux.blood" -- "$@"
