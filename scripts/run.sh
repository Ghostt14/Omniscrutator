#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
APP="$ROOT/.build/Switchblade.app"
if [ ! -d "$APP" ]; then
  echo "scripts/run.sh: $APP not built yet; run ./scripts/build.sh first" >&2
  exit 1
fi
if [ "${SWITCHBLADE_ALLOW_UNSIGNED_RUN:-0}" != "1" ]; then
  CODESIGN_INFO="$(codesign -dv "$APP" 2>&1 || true)"
  if grep -Fq "Signature=adhoc" <<< "$CODESIGN_INFO"; then
    IDENTITIES="$(security find-identity -v -p codesigning 2>/dev/null || true)"
    if grep -Eq 'Developer ID Application:|Apple Development:|Switchblade Local Dev' <<< "$IDENTITIES"; then
      echo "scripts/run.sh: refusing to launch ad-hoc unsigned Switchblade.app (breaks macOS TCC grants and re-prompts for Downloads/Accessibility every rebuild). Run ./scripts/build.sh (without --unsigned) first, or set SWITCHBLADE_ALLOW_UNSIGNED_RUN=1." >&2
      exit 1
    fi
  fi
fi
pkill -x switchblade 2>/dev/null || true
sleep 0.25
# Register bundle with LaunchServices and launch via `open` so macOS TCC attributes
# Calendar, Camera and Accessibility prompts to Switchblade.app rather than the parent shell.
/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f "$APP" >/dev/null 2>&1 || true
open -n -a "$APP" --args "$@"
