#!/usr/bin/env bash
# Style lint: the house rules every switchblade source file owes the next reader.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

# shellcheck source=scripts/toolchain.sh
. "$ROOT/scripts/toolchain.sh"
if [ ! -x "$BLOOD" ] && [ ! -f "$BLOOD" ]; then
  echo "style-lint.sh: missing compiler ($BLOOD). Run ./scripts/install-toolchain.sh." >&2
  exit 1
fi
ensure_std_store
exec "$BLOOD" run tools/style_lint.blood -- "$@"
