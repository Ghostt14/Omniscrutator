#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
bin=$(mktemp "${TMPDIR:-/tmp}/launcher-import-test.XXXXXXXX")
trap 'rm -f "$bin"' EXIT
xcrun clang -std=c23 -Wall -Wextra -Werror -fobjc-arc -Ilibs/switchblade_host/mac \
  tests/launcher_import.m libs/switchblade_host/mac/launcher_import.m \
  -framework Cocoa -framework UniformTypeIdentifiers -o "$bin"
"$bin"
