#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
bin=$(mktemp "${TMPDIR:-/tmp}/storage-test.XXXXXXXX")
trap 'rm -f "$bin"' EXIT
xcrun clang -Wall -Wextra -Werror -fobjc-arc -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
  tests/storage_scan.m libs/switchblade_host/mac/storage_mac.m -framework Cocoa -o "$bin"
"$bin"
