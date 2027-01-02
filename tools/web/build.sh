#!/usr/bin/env bash
# Builds the launcher in the site's hero into site/assets/app/. The result is committed, because the
# site deploys as plain files. Run it after a change to src/ that the page should show.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$here/../.." && pwd)"
. "$ROOT/scripts/toolchain.sh"
. "$ROOT/scripts/web-host.sh"
ensure_std_store
out="$ROOT/site/assets/app"
build_web_host "$here" site_web "$out/switchblade.wasm" --opt z --lto full
cp "$ROOT/libs/gui2/linux/shaders.wgsl" "$here/panel.wgsl" "$out/"