#!/usr/bin/env bash
# Isolated Switchblade dev loop: restart on edits, or hot reload with a watch-capable compiler.
# --no-dylib retains the full-binary restart loop:
# - Isolates state/config/socket under $SWITCHBLADE_HOME (default ~/.switchblade-dev)
# - Builds & signs `Switchblade Dev.app` (`com.anomaly.switchblade.dev`, `Opt+Space`, `--pin-dev`)
# - Watches `src/` and `libs/`:
#   * `.blood` edits -> sync during `blood build` + `SIGTERM` + 0 ms state-restoring relaunch
#   * `.metal` edits -> 0 ms render-hitch off-thread Metal shader reload (no process restart)
#   * `.m`/`.c`/`.h` edits -> fast `--dev` rebuild + state-restoring relaunch
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/scripts/toolchain.sh"
cd "$ROOT"

UNSIGNED="${SWITCHBLADE_UNSIGNED:-0}"
NO_DYLIB=0
EXTRA_ARGS=()
while [ $# -gt 0 ]; do
  case "$1" in
    --unsigned) UNSIGNED=1; shift ;;
    --no-dylib) NO_DYLIB=1; shift ;;
    -h|--help)
      cat <<'EOF'
usage: scripts/dev.sh [--unsigned] [--no-dylib] [extra switchblade-dev args...]

Environment:
  SWITCHBLADE_HOME      Isolated dev state root (default: ~/.switchblade-dev)
  SWITCHBLADE_UNSIGNED  Set to 1 to skip codesigning
  SWITCHBLADE_HOT_BLOOD Optional compiler with the resident watch command

Uses the process-restart loop unless the selected compiler supports resident reload.
EOF
      exit 0
      ;;
    *) EXTRA_ARGS+=("$1"); shift ;;
  esac
done

export SWITCHBLADE_HOME="${SWITCHBLADE_HOME:-$HOME/.switchblade-dev}"
mkdir -p "$SWITCHBLADE_HOME/config" "$SWITCHBLADE_HOME/share" "$SWITCHBLADE_HOME/cache"
chmod 0700 "$SWITCHBLADE_HOME" "$SWITCHBLADE_HOME/share" 2>/dev/null || true

# Seed isolated 0600 copies of prod visual/quicklink prefs (and migrate legacy prod symlinks) before either launch path.
for seed_file in glass.tsv overrides.tsv quicklinks.tsv; do
  prod_cfg="$HOME/.config/switchblade/$seed_file"
  dev_cfg="$SWITCHBLADE_HOME/config/$seed_file"
  is_legacy_link=0
  if [ -L "$dev_cfg" ] && [ "$(readlink "$dev_cfg")" = "$prod_cfg" ]; then
    is_legacy_link=1
  fi
  if [ -f "$prod_cfg" ] && { [ "$is_legacy_link" = 1 ] || { [ ! -e "$dev_cfg" ] && [ ! -L "$dev_cfg" ]; }; }; then
    tmp_cfg="$(mktemp "$SWITCHBLADE_HOME/config/.seed.XXXXXX")"
    if cp "$prod_cfg" "$tmp_cfg" && chmod 0600 "$tmp_cfg" && mv -f "$tmp_cfg" "$dev_cfg"; then
      :
    else
      rm -f "$tmp_cfg"
    fi
  fi
done

# Optional dev/ hot package uses an isolated hot-store so the release workspace stays self-contained.
if [ "$NO_DYLIB" != 1 ] && [ -x "${SWITCHBLADE_HOT_BLOOD:-$BLOOD}" ] && "${SWITCHBLADE_HOT_BLOOD:-$BLOOD}" --help-all | grep -E '(^|[[:space:]])watch[[:space:]]' >/dev/null; then
  export SWITCHBLADE_HOT_BLOOD="${SWITCHBLADE_HOT_BLOOD:-$BLOOD}" SWITCHBLADE_UNSIGNED="$UNSIGNED"
  ensure_std_store
  exec "$BLOOD" run "$ROOT/tools/hot_dev.blood" -- ${EXTRA_ARGS[@]+"${EXTRA_ARGS[@]}"}
fi
ensure_std_store

DB="$ROOT/.blood/store"
APP="$ROOT/.build/Switchblade Dev.app"
BIN="$APP/Contents/MacOS/switchblade-dev"
SOCK="$SWITCHBLADE_HOME/control.sock"
SESSION_TSV="$SWITCHBLADE_HOME/dev-session.tsv"

BUILD_FLAGS=(--dev)
if [ "$UNSIGNED" = "1" ]; then
  BUILD_FLAGS+=(--unsigned)
fi

echo "[dev] SWITCHBLADE_HOME=$SWITCHBLADE_HOME"
"$ROOT/scripts/build.sh" "${BUILD_FLAGS[@]}"

# Resolve fast signing identity once for inner-loop .blood rebuilds.
SIGN_ID=""
if [ "$UNSIGNED" != "1" ]; then
  if [ -n "${SWITCHBLADE_CODESIGN_ID:-}" ]; then
    SIGN_ID="$SWITCHBLADE_CODESIGN_ID"
  else
    ANOMALY_DEV="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Apple Development:.*\(5NZ4Q7NXJ4\)/ {print $2; exit}')"
    if [ -n "$ANOMALY_DEV" ]; then
      SIGN_ID="$ANOMALY_DEV"
    elif security find-identity -v -p codesigning 2>/dev/null | grep -Fq '"Switchblade Local Dev"'; then
      SIGN_ID="Switchblade Local Dev"
    fi
  fi
fi

now_ms() {
  echo $(( $(date +%s) * 1000 ))
}

APP_PID=""
WATCH_PID=""

launch_dev_app() {
  "$BIN" \
    --dev \
    --hotkey opt+space \
    --pin-dev \
    --dev-session "$SESSION_TSV" \
    --shader-dir "$ROOT/libs/ui/mac" \
    ${EXTRA_ARGS[@]+"${EXTRA_ARGS[@]}"} &
  APP_PID=$!
}

stop_dev_app() {
  if [ -n "$APP_PID" ] && kill -0 "$APP_PID" 2>/dev/null; then
    kill -TERM "$APP_PID" 2>/dev/null || true
    wait "$APP_PID" 2>/dev/null || true
  fi
  APP_PID=""
}

cleanup() {
  if [ -n "$WATCH_PID" ] && kill -0 "$WATCH_PID" 2>/dev/null; then
    kill -TERM "$WATCH_PID" 2>/dev/null || true
  fi
  stop_dev_app
}
trap cleanup EXIT INT TERM

launch_dev_app
echo "[dev] launched Switchblade Dev (pid=$APP_PID, hotkey=Opt+Space, pin=on, Toggle=⌘⇧P)"

watch_changes() {
  "$BLOOD" run "$ROOT/tools/dev_watch.blood" -- "$ROOT"
}

while IFS= read -r batch_line; do
  [ -n "$batch_line" ] || continue
  BLOOD_CHANGED=()
  METAL_CHANGED=()
  NATIVE_CHANGED=()

  IFS=$'\t' read -r -a BATCH_PATHS <<< "$batch_line"
  for rel in "${BATCH_PATHS[@]}"; do
    case "$rel" in
      */package.blood|package.blood) continue ;;
      *.blood) [ -f "$rel" ] && BLOOD_CHANGED+=("$rel") ;;
      *.metal) METAL_CHANGED+=("$rel") ;;
      *.m|*.c|*.h) NATIVE_CHANGED+=("$rel") ;;
    esac
  done

  if [ "${#NATIVE_CHANGED[@]}" -gt 0 ]; then
    echo "[dev] native change (${NATIVE_CHANGED[*]}) -> rebuilding bundle..."
    t0="$(now_ms)"
    if "$ROOT/scripts/build.sh" "${BUILD_FLAGS[@]}" --fast; then
      t1="$(now_ms)"
      stop_dev_app
      launch_dev_app
      t2="$(now_ms)"
      echo "[dev] native reload ok: build_ms=$((t1 - t0)) restart_ms=$((t2 - t1)) pid=$APP_PID"
    else
      echo "[dev] native build failed; keeping running instance alive (pid=$APP_PID)" >&2
    fi
  elif [ "${#BLOOD_CHANGED[@]}" -gt 0 ]; then
    t0="$(now_ms)"
    if "$BLOOD" --db "$DB" check; then
      t1="$(now_ms)"
      if "$BLOOD" --db "$DB" build switchblade.main -o "$BIN.stage"; then
        rm -f "$BIN.stage.publish.lock"
        mv -f "$BIN.stage" "$BIN"
        if [ "$UNSIGNED" != "1" ] && [ -n "$SIGN_ID" ]; then
          codesign --force --deep --timestamp=none --entitlements "$ROOT/assets/Switchblade.entitlements" --sign "$SIGN_ID" --identifier "com.anomaly.switchblade.dev" "$APP" >/dev/null 2>&1 || true
        fi
        t2="$(now_ms)"
        stop_dev_app
        launch_dev_app
        t3="$(now_ms)"
        echo "[dev] blood reload (${#BLOOD_CHANGED[@]} file): check_ms=$((t1 - t0)) build_ms=$((t2 - t1)) restart_ms=$((t3 - t2)) pid=$APP_PID"
      else
        echo "[dev] blood build failed; keeping running instance alive (pid=$APP_PID)" >&2
      fi
    else
      echo "[dev] blood check refused (${BLOOD_CHANGED[*]}); keeping running instance alive (pid=$APP_PID)" >&2
    fi
  elif [ "${#METAL_CHANGED[@]}" -gt 0 ]; then
    t0="$(now_ms)"
    if [ -S "$SOCK" ]; then
      "$BIN" ctl --socket "$SOCK" reload-shaders --dir "$ROOT/libs/ui/mac" >/dev/null 2>&1 || true
    fi
    t1="$(now_ms)"
    echo "[dev] shader reload queued (${METAL_CHANGED[*]}): trigger_ms=$((t1 - t0)) (0 ms restart)"
  fi
done < <(watch_changes)