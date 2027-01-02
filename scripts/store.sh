#!/usr/bin/env bash
# Blood synchronizes sources on demand. Keep the same cache for the CLI and builds.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
. "$ROOT/scripts/toolchain.sh"
ensure_std_store
DB="${BLOOD_DB:-$ROOT/.blood/store}"
b() { "$BLOOD" --db "$DB" "$@"; }

verb="${1:-help}"
if [ "$#" -gt 0 ]; then shift; fi
case "$verb" in
  dead) b lint --dead --entry switchblade.main src/ libs/switchblade_host/ "$@" ;;
  callers) b show --callers "$@" ;;
  tests) b test --list "$@" ;;
  edit) b check "$@" ;;
  status) b --version; b map --deps "$@" ;;
  test) if [ "$#" -eq 0 ]; then exec scripts/test.sh; else b test "$@"; fi ;;
  lint) if [ "$#" -eq 0 ]; then b lint src libs/switchblade_host libs/plugin libs/plugin-host; else b lint "$@"; fi ;;
  -h|--help|help) b --help ;;
  *) b "$verb" "$@" ;;
esac
