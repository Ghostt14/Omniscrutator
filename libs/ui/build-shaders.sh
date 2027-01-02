#!/bin/sh
# Validate the actual shader bindings used by each Switchblade host.
set -eu
UI_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$UI_DIR/../.." && pwd)"

mode="${1:---check}"
case "$mode" in
    --check|--write-wgsl) ;;
    *) echo "usage: $0 [--check|--write-wgsl]" >&2; exit 2 ;;
esac

# shellcheck source=scripts/toolchain.sh
. "$ROOT/scripts/toolchain.sh"
if [ ! -x "$BLOOD" ] && [ ! -f "$BLOOD" ]; then
    echo "build-shaders.sh: missing compiler ($BLOOD). Run ./scripts/install-toolchain.sh." >&2
    exit 1
fi
ensure_std_store
cd "$UI_DIR"
exec "$BLOOD" run ../../tools/build_shaders.blood -- "$mode"
