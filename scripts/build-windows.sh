#!/usr/bin/env bash
# Build native Windows 11 x64 Switchblade (switchblade.exe + switchblade.com CLI shim + icons).
#
# Usage:
#   scripts/build-windows.sh [--release] [--fast|--skip-tests] [-o OUT_EXE]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

RELEASE_MODE=0
FAST_MODE=0
OUT="$ROOT/.build/win/switchblade.exe"
while [ $# -gt 0 ]; do
  case "$1" in
    --release) RELEASE_MODE=1; shift ;;
    --fast|--skip-tests) FAST_MODE=1; shift ;;
    -o)
      [ $# -ge 2 ] || { echo "usage: scripts/build-windows.sh [--release] [--fast] [-o OUT_EXE]" >&2; exit 2; }
      OUT="$2"
      shift 2
      ;;
    *)
      echo "usage: scripts/build-windows.sh [--release] [--fast] [-o OUT_EXE]" >&2
      exit 2
      ;;
  esac
done

if command -v cygpath >/dev/null 2>&1; then
  OUT="$(cygpath -u "$OUT")"
fi

. "$ROOT/scripts/toolchain.sh"
if [ ! -f "$BLOOD" ]; then
  echo "build-windows.sh: missing Windows Blood compiler ($BLOOD). Run ./scripts/install-toolchain.sh windows-x86_64." >&2
  exit 1
fi
ensure_std_store || { echo "build-windows.sh: stdlib setup failed." >&2; exit 1; }

# Blood defaults to x86-64-v3 (AVX2/BMI) on x86_64; target x86-64-v2 so older
# CPUs (such as Ivy Bridge) do not crash with 0xc000001d, while keeping BLOOD_CPU overridable.
case "$(uname -m)" in
  x86_64|amd64) export BLOOD_CPU="${BLOOD_CPU:-x86-64-v2}" ;;
esac

if [ -z "${BLOOD_CC:-}" ]; then
  if command -v clang >/dev/null 2>&1; then
    BLOOD_CC="$(command -v clang)"
    if command -v cygpath >/dev/null 2>&1; then
      BLOOD_CC="$(cygpath -w "$BLOOD_CC")"
    fi
  elif [ -f "/c/Program Files/LLVM/bin/clang.exe" ]; then
    BLOOD_CC="C:\\Program Files\\LLVM\\bin\\clang.exe"
  else
    echo "build-windows.sh: clang not found; set BLOOD_CC or install LLVM." >&2
    exit 1
  fi
fi
export BLOOD_CC
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-1700000000}"

# Keep BLOOD_CACHE_DIR outside the checkout on Windows.
if [ -z "${BLOOD_CACHE_DIR:-}" ]; then
  TMP_BASE="${RUNNER_TEMP:-${TEMP:-${TMP:-/tmp}}}"
  export BLOOD_CACHE_DIR="$TMP_BASE/switchblade-blood-cache"
fi
mkdir -p "$BLOOD_CACHE_DIR"

DB="${BLOOD_DB:-$ROOT/.blood/store}"

if [ "$FAST_MODE" != "1" ]; then
  "$ROOT/scripts/style-lint.sh"
  sh "$ROOT/libs/ui/win/build-dxil.sh" --check
fi

DEFAULT_VER="0.1.0"
if [ -f "$ROOT/VERSION" ]; then
  DEFAULT_VER="$(tr -d '[:space:]' < "$ROOT/VERSION")"
fi
BUNDLE_VER="${SWITCHBLADE_VERSION:-$DEFAULT_VER}"
BUNDLE_CHANNEL="${SWITCHBLADE_BUILD_CHANNEL:-local}"
"$ROOT/scripts/write-build-info.sh" "$BUNDLE_VER" "$BUNDLE_CHANNEL"

SHIM_TMP=""
PKG_BACKUP=""
cleanup() {
  if [ -n "$PKG_BACKUP" ] && [ -f "$PKG_BACKUP" ]; then
    cp -f "$PKG_BACKUP" "$ROOT/src/package.blood"
    rm -f "$PKG_BACKUP"
  fi
  if [ -n "$SHIM_TMP" ]; then
    rm -rf "$SHIM_TMP"
  fi
}
trap cleanup EXIT

# Blood stamps switchblade.exe's PE VERSIONINFO from src/package.blood's `version`.
# In --release builds, temporarily sync it to VER_CORE (X.Y.Z) so switchblade.exe
# matches switchblade.com, then restore src/package.blood on exit.
VER_CORE="${BUNDLE_VER%%[-+]*}"
if [ "$RELEASE_MODE" = "1" ] && [[ "$VER_CORE" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
  PKG_FILE="$ROOT/src/package.blood"
  PKG_VER="$(sed -n 's/^[[:space:]]*version:[[:space:]]*"\([^"]*\)".*/\1/p' "$PKG_FILE" | head -n 1)"
  if [ -n "$PKG_VER" ] && [ "$PKG_VER" != "$VER_CORE" ]; then
    PKG_BACKUP="$(mktemp)"
    cp -f "$PKG_FILE" "$PKG_BACKUP"
    sed "s/^\([[:space:]]*version:[[:space:]]*\)\"[^\"]*\"/\1\"$VER_CORE\"/" "$PKG_BACKUP" > "$PKG_FILE"
  fi
fi

# Evict cached FFI C objects when native Windows host sources or shared headers change.
DB_U="$DB"
if command -v cygpath >/dev/null 2>&1; then
  DB_U="$(cygpath -u "$DB")"
fi
C_STAMP="$DB_U/objs/.c-stamp-win"
if [ -d "$DB_U/objs" ]; then
  if [ ! -f "$C_STAMP" ] || [ -n "$(
    {
      find "$ROOT/libs/ui/win" "$ROOT/libs/switchblade_host/win" -type f \( -name '*.c' -o -name '*.h' -o -name '*.inc' \) -newer "$C_STAMP" -print -quit
      find "$ROOT/libs/ui" -maxdepth 1 -type f -name '*.h' -newer "$C_STAMP" -print -quit
      find "$ROOT/libs/ui/mac" "$ROOT/libs/switchblade_host/mac" -type f -name '*.h' -newer "$C_STAMP" -print -quit
      find "$ROOT/assets/icons" -maxdepth 1 -type f -name '*.png' -newer "$C_STAMP" -print -quit
    } 2>/dev/null
  )" ]; then
    rm -f "$DB_U/objs/"c*.o "$DB_U/objs/"c*.obj
  fi
fi

if [ -z "${SWITCHBLADE_RUN_TESTS:-}" ]; then
  case "${CI:-}:${GITHUB_ACTIONS:-}" in
    *true*) SWITCHBLADE_RUN_TESTS=1 ;;
    *) SWITCHBLADE_RUN_TESTS=0 ;;
  esac
fi
if [ "$FAST_MODE" != "1" ] && [ "$SWITCHBLADE_RUN_TESTS" = "1" ]; then
  "$ROOT/scripts/test-win-host.sh"
  "$ROOT/scripts/test.sh"
fi

OUT_DIR="$(dirname "$OUT")"
mkdir -p "$OUT_DIR"
BUILD_FLAGS=()
if [ "$RELEASE_MODE" = "0" ] && [ "${SWITCHBLADE_DEV_BUILD:-0}" = "1" ]; then
  BUILD_FLAGS+=(--dev)
fi
run_blood --db "$DB" build "${BUILD_FLAGS[@]}" switchblade.main -o "$OUT"
if [ -d "$DB_U/objs" ]; then touch "$C_STAMP"; fi
rm -f "$OUT.publish.lock"

# Build the console-subsystem companion shim (.com) beside the /SUBSYSTEM:WINDOWS .exe
# so terminals get stdout/stderr, stdin, Ctrl+C, and exact exit codes.
case "$OUT" in
  *.[eE][xX][eE]) OUT_COM="${OUT%.*}.com" ;;
  *) OUT_COM="$OUT.com" ;;
esac

BLOOD_CC_U="$BLOOD_CC"
if command -v cygpath >/dev/null 2>&1; then
  BLOOD_CC_U="$(cygpath -u "$BLOOD_CC")"
fi
LLVM_RC=""
if [ -x "$(dirname "$BLOOD_CC_U")/llvm-rc.exe" ]; then
  LLVM_RC="$(dirname "$BLOOD_CC_U")/llvm-rc.exe"
elif command -v llvm-rc >/dev/null 2>&1; then
  LLVM_RC="$(command -v llvm-rc)"
fi

SHIM_RES_ARGS=()
if [ -n "$LLVM_RC" ] && [ -f "$ROOT/src/switchblade.ico" ]; then
  SHIM_TMP="$(mktemp -d)"
  IFS='.' read -r V_MAJ V_MIN V_PAT _ <<< "$VER_CORE"
  case "${V_MAJ:-}" in ''|*[!0-9]*) V_MAJ=0 ;; esac
  case "${V_MIN:-}" in ''|*[!0-9]*) V_MIN=0 ;; esac
  case "${V_PAT:-}" in ''|*[!0-9]*) V_PAT=0 ;; esac
  cat > "$SHIM_TMP/cli_shim.rc" <<RC
1 ICON "switchblade.ico"
1 VERSIONINFO
FILEVERSION $V_MAJ,$V_MIN,$V_PAT,0
PRODUCTVERSION $V_MAJ,$V_MIN,$V_PAT,0
FILEFLAGSMASK 0x3fL
FILEFLAGS 0x0L
FILEOS 0x40004L
FILETYPE 0x1L
FILESUBTYPE 0x0L
BEGIN
  BLOCK "StringFileInfo"
  BEGIN
    BLOCK "040904B0"
    BEGIN
      VALUE "CompanyName", "Anomaly"
      VALUE "FileDescription", "Switchblade"
      VALUE "FileVersion", "$BUNDLE_VER"
      VALUE "InternalName", "switchblade"
      VALUE "LegalCopyright", "Copyright (c) 2026 Anomaly"
      VALUE "OriginalFilename", "switchblade.com"
      VALUE "ProductName", "Switchblade"
      VALUE "ProductVersion", "$BUNDLE_VER"
    END
  END
  BLOCK "VarFileInfo"
  BEGIN
    VALUE "Translation", 0x0409, 1200
  END
END
RC
  "$LLVM_RC" -no-preprocess -I "$ROOT/src" -fo "$SHIM_TMP/cli_shim.res" "$SHIM_TMP/cli_shim.rc"
  SHIM_RES_ARGS=("$SHIM_TMP/cli_shim.res")
else
  echo "build-windows.sh: warning: llvm-rc not found; building switchblade.com without embedded icon/VERSIONINFO." >&2
fi

"$BLOOD_CC" -std=c11 -O2 -DWIN32_LEAN_AND_MEAN -DNOMINMAX -DUNICODE -D_UNICODE \
  -D_CRT_SECURE_NO_WARNINGS -Wall -Wextra -Werror -fuse-ld=lld -fms-runtime-lib=static \
  -Wl,-Brepro "$ROOT/tools/win/cli_shim.c" "${SHIM_RES_ARGS[@]}" -o "$OUT_COM"

# Stage bundled app icons beside switchblade.exe for App Icon Studio and the tray icon.
if [ -d "$ROOT/assets/icons" ]; then
  mkdir -p "$OUT_DIR/icons"
  for ic in "$ROOT/assets/icons/"*.png; do
    [ -f "$ic" ] && cp -f "$ic" "$OUT_DIR/icons/$(basename "$ic")"
  done
fi

find_vcruntime_redist() {
  local vswhere="" vs_path="" candidate=""
  for vswhere in \
    "/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe" \
    "/c/Program Files/Microsoft Visual Studio/Installer/vswhere.exe"; do
    if [ -x "$vswhere" ]; then
      candidate="$("$vswhere" -latest -products '*' -find 'VC/Redist/MSVC/*/x64/Microsoft.VC*.CRT/vcruntime140.dll' 2>/dev/null | tr -d '\r' | sort -V | tail -n 1 || true)"
      if [ -n "$candidate" ]; then
        if command -v cygpath >/dev/null 2>&1; then
          candidate="$(cygpath -u "$candidate")"
        fi
        if [ -f "$candidate" ]; then
          printf '%s\n' "$candidate"
          return 0
        fi
      fi
    fi
  done
  candidate="$(
    for vs_path in \
      "/c/Program Files/Microsoft Visual Studio"/*/*/VC/Redist/MSVC/*/x64/Microsoft.VC*.CRT/vcruntime140.dll \
      "/c/Program Files (x86)/Microsoft Visual Studio"/*/*/VC/Redist/MSVC/*/x64/Microsoft.VC*.CRT/vcruntime140.dll; do
      [ -f "$vs_path" ] && printf '%s\n' "$vs_path"
    done | sort -V | tail -n 1
  )"
  if [ -n "$candidate" ] && [ -f "$candidate" ]; then
    printf '%s\n' "$candidate"
    return 0
  fi
  return 1
}

# Bundle app-local x64 vcruntime140.dll from the MSVC Redist when packaging a release.
# (switchblade.exe imports VCRUNTIME140.dll only, not vcruntime140_1.dll.)
if [ "$RELEASE_MODE" = "1" ]; then
  if VCRUNTIME_DLL="$(find_vcruntime_redist)"; then
    cp -f "$VCRUNTIME_DLL" "$OUT_DIR/vcruntime140.dll"
  else
    echo "build-windows.sh: warning: MSVC x64 redist vcruntime140.dll not found; skipping app-local copy." >&2
  fi
fi

if [ "$FAST_MODE" != "1" ]; then
  BUILT_VER="$("$OUT_COM" --version | tr -d '\r')"
  if [ "$BUILT_VER" != "switchblade $BUNDLE_VER ($BUNDLE_CHANNEL)" ]; then
    echo "build-windows.sh: version mismatch: binary reports '$BUILT_VER', expected 'switchblade $BUNDLE_VER ($BUNDLE_CHANNEL)'" >&2
    exit 1
  fi
fi
ls -lh "$OUT" "$OUT_COM"
