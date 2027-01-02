#!/usr/bin/env bash
# Check the same normalized package set that sync-ui imports. Optional --upstream /path/to/pkg/ui.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
case "${1:-}" in
  -h|--help) echo "usage: scripts/check-ui-sync.sh [--upstream DIR]"; exit 0 ;;
  --upstream) [[ $# == 2 && -d "$2" ]] || { echo "Expected a pkg/ui directory" >&2; exit 2; } ;;
  "") ;;
  *) echo "usage: scripts/check-ui-sync.sh [--upstream DIR]" >&2; exit 2 ;;
esac
for dead in libs/ui/linux libs/ui/linux_shell_tests.blood; do
  if [[ -e "$dead" ]]; then
    echo "check-ui-sync: $dead duplicates the gui2 Linux host" >&2
    exit 1
  fi
done
if [[ -f libs/ui/win/build-dxil.sh ]]; then
  sh libs/ui/win/build-dxil.sh --check
fi
sh libs/ui/build-shaders.sh --check
BLOOD_ROOT="${BLOOD_ROOT:-${BLOOD2_ROOT:-}}"
if [[ $# == 0 && ( -z "$BLOOD_ROOT" || ! -d "$BLOOD_ROOT" ) ]]; then
  echo "check-ui-sync: no upstream checkout (set BLOOD_ROOT); checked local hosts and shaders only"
  exit 0
fi
changes="$(scripts/sync-ui.sh --check "$@")"
if [[ -n "$changes" ]]; then
  printf 'check-ui-sync: upstream differences:\n%s\n' "$changes"
  exit 1
fi
echo "check-ui-sync: UI packages and ABI match apart from launcher-owned files"
