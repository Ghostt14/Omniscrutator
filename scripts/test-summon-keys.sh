#!/usr/bin/env bash
# Runs tests/summon_keys_core_test.c against libs/switchblade_host/mac/summon_keys_core.h three
# times: plain -O2, under AddressSanitizer + UndefinedBehaviorSanitizer, and under ThreadSanitizer.
# Pure C, no AppKit: runs on macOS and Linux.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/summon-keys.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
CC="${CC:-clang}"
SRC="$ROOT/tests/summon_keys_core_test.c"
WARN=(-std=c11 -Wall -Wextra -Werror -Wshadow -Wconversion -Wno-sign-conversion)

"$CC" "${WARN[@]}" -O2 -pthread "$SRC" -o "$TMP/plain"
"$TMP/plain"
if [[ "$(uname -s)" == Darwin ]]; then
  "$CC" -fobjc-arc -Wall -Wextra -Werror -I"$ROOT/libs/switchblade_host/mac" -I"$ROOT/libs/ui/mac" \
    -framework Cocoa -framework IOKit "$ROOT/tests/hyperkey_mac_test.m" -o "$TMP/hyperkey"
  "$TMP/hyperkey"
  "$CC" -fobjc-arc -Wall -Wextra -Werror -I"$ROOT/libs/switchblade_host/mac" -I"$ROOT/libs/ui/mac" \
    -framework Cocoa -framework Carbon -framework ApplicationServices "$ROOT/tests/ax_access_mac_test.m" -o "$TMP/ax-access"
  "$TMP/ax-access"
fi
"$CC" "${WARN[@]}" -O1 -g -pthread -fsanitize=address,undefined -fno-sanitize-recover=all "$SRC" -o "$TMP/asan"
"$TMP/asan"
"$CC" "${WARN[@]}" -O1 -g -pthread -fsanitize=thread "$SRC" -o "$TMP/tsan"
"$TMP/tsan"
