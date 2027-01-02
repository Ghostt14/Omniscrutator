#!/usr/bin/env bash
# Build libs/switchblade_host/.build/mac/libsb_translate.a for macOS.
# Uses translate_mac.swift on macOS SDK 26+ (Swift 6.2+) and falls back to a tiny
# C stub returning unavailable on older SDKs.
set -euo pipefail

if [ "$(uname -s)" != "Darwin" ]; then
  exit 0
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$ROOT/libs/switchblade_host/mac/translate_mac.swift"
OUT_DIR="$ROOT/libs/switchblade_host/.build/mac"
LIB="$OUT_DIR/libsb_translate.a"
STAMP="$OUT_DIR/.translate-stamp"
MIN_MACOS="${MACOSX_DEPLOYMENT_TARGET:-15.0}"
ARCH="$(uname -m)"
if [ "$ARCH" != "arm64" ] && [ "$ARCH" != "x86_64" ]; then
  ARCH="arm64"
fi

SDK_VER="$(xcrun --sdk macosx --show-sdk-version 2>/dev/null || echo 0)"
SDK_MAJOR="${SDK_VER%%.*}"
case "$SDK_MAJOR" in
  ''|*[!0-9]*) SDK_MAJOR=0 ;;
esac

MODE="stub"
if [ "$SDK_MAJOR" -ge 26 ] && xcrun --find swiftc >/dev/null 2>&1; then
  MODE="swift"
fi

KEY="${MODE}:${ARCH}:${MIN_MACOS}:${SDK_VER}"
if [ -f "$LIB" ] && [ -f "$STAMP" ] && [ "$(cat "$STAMP")" = "$KEY" ] && [ ! "$SRC" -nt "$LIB" ] && [ ! "$0" -nt "$LIB" ]; then
  exit 0
fi

mkdir -p "$OUT_DIR"
TMP_DIR="$(mktemp -d "$OUT_DIR/.tmp.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

if [ "$MODE" = "swift" ]; then
  xcrun swiftc -Osize -emit-object -parse-as-library \
    -target "${ARCH}-apple-macos${MIN_MACOS}" \
    -module-name sb_translate \
    "$SRC" -o "$TMP_DIR/translate_mac.o"
else
  cat > "$TMP_DIR/translate_stub.c" <<'C'
#include <stdint.h>
typedef void (*sb_apple_translate_done_fn)(uint64_t, uint32_t, const uint8_t *, uint64_t);
uint64_t sb_apple_translate_available(void) { return 0u; }
void sb_apple_translate_cancel(void) {}
void sb_apple_translate_start(
    uint64_t epoch,
    const uint8_t *src, uint64_t src_len,
    const uint8_t *dst, uint64_t dst_len,
    const uint8_t *text, uint64_t text_len,
    sb_apple_translate_done_fn done) {
    (void)src; (void)src_len; (void)dst; (void)dst_len; (void)text; (void)text_len;
    if (done) done(epoch, 3u, 0, 0u);
}
C
  xcrun clang -std=c23 -O2 -Wall -Wextra -Werror \
    -mmacosx-version-min="$MIN_MACOS" \
    -c "$TMP_DIR/translate_stub.c" -o "$TMP_DIR/translate_mac.o"
fi

rm -f "$TMP_DIR/libsb_translate.a"
xcrun ar rcs "$TMP_DIR/libsb_translate.a" "$TMP_DIR/translate_mac.o"
mv -f "$TMP_DIR/libsb_translate.a" "$LIB"
printf '%s\n' "$KEY" > "$STAMP"
