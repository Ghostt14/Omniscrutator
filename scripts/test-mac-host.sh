#!/usr/bin/env bash
# Compile and run standalone headless Objective-C unit tests for libs/switchblade_host/mac/ and libs/ui/mac/.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

# shellcheck source=scripts/toolchain.sh
. "$ROOT/scripts/toolchain.sh"
if [ ! -x "$BLOOD" ] && [ ! -f "$BLOOD" ]; then
  echo "test-mac-host.sh: missing compiler ($BLOOD). Run ./scripts/install-toolchain.sh." >&2
  exit 1
fi
ensure_std_store
exec "$BLOOD" run tools/test_host.blood -- mac "$@"
