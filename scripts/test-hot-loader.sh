#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/hot-loader.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
CC="${CC:-clang}"
LINK=(-dynamiclib -Wl,-undefined,dynamic_lookup)
HOST=(-Wl,-export_dynamic)
if [ "$(uname -s)" != Darwin ]; then
  LINK=(-shared -fPIC)
  HOST=(-Wl,--export-dynamic -ldl)
fi
for gen in 1 2 3; do
  "$CC" -Wall -Wextra -Werror "${LINK[@]}" -DHOT_TEST_GENERATION="$gen" "$ROOT/tests/hot_image.c" -o "$TMP/$gen.dylib"
done
"$CC" -Wall -Wextra -Werror "${LINK[@]}" -DHOT_TEST_GENERATION=4 -DHOT_TEST_INCOMPLETE "$ROOT/tests/hot_image.c" -o "$TMP/bad.dylib"
"$CC" -Wall -Wextra -Werror -x c "$ROOT/libs/switchblade_host/mac/hot_mac.m" "$ROOT/tests/hot_loader.c" "${HOST[@]}" -o "$TMP/loader"
"$TMP/loader" "$TMP/1.dylib" "$TMP/2.dylib" "$TMP/bad.dylib" "$TMP/3.dylib"