#!/usr/bin/env bash
# Download, SHA256-verify, and extract the pinned Blood toolchain archive from
# the public anomalyco/blood GitHub release into a versioned directory with its std-store.
#
# Usage:
#   scripts/install-toolchain.sh [macos-arm64|linux-x86_64|linux-arm64|windows-x86_64] [--dest ROOT_DIR] [--tarball FILE]
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/scripts/toolchain.sh"

ARCH=""
DEST_ROOT="$ROOT"
LOCAL_TARBALL=""

while [ $# -gt 0 ]; do
  case "$1" in
    macos-arm64|linux-x86_64|linux-arm64|windows-x86_64)
      ARCH="$1"
      shift
      ;;
    --dest)
      [ $# -ge 2 ] || { echo "install-toolchain.sh: --dest requires a directory" >&2; exit 2; }
      DEST_ROOT="$2"
      shift 2
      ;;
    --tarball)
      [ $# -ge 2 ] || { echo "install-toolchain.sh: --tarball requires a file" >&2; exit 2; }
      LOCAL_TARBALL="$2"
      shift 2
      ;;
    *)
      echo "usage: scripts/install-toolchain.sh [macos-arm64|linux-x86_64|linux-arm64|windows-x86_64] [--dest DIR] [--tarball FILE]" >&2
      exit 2
      ;;
  esac
done

if [ -z "$ARCH" ]; then
  case "$(uname -s)/$(uname -m)" in
    Darwin/arm64) ARCH="macos-arm64" ;;
    Linux/x86_64) ARCH="linux-x86_64" ;;
    Linux/aarch64|Linux/arm64) ARCH="linux-arm64" ;;
    MINGW*/x86_64|MSYS*/x86_64|CYGWIN*/x86_64) ARCH="windows-x86_64" ;;
    *)
      echo "install-toolchain.sh: unsupported host $(uname -s)/$(uname -m); specify macos-arm64, linux-x86_64, linux-arm64, or windows-x86_64" >&2
      exit 2
      ;;
  esac
fi

case "$ARCH" in
  macos-arm64)
    EXPECTED_SHA256="$BLOOD_MACOS_TAR_SHA256"
    TAR_NAME="blood-$BLOOD_TAG-$ARCH.tar.gz"
    ;;
  linux-x86_64)
    EXPECTED_SHA256="$BLOOD_LINUX_TAR_SHA256"
    TAR_NAME="blood-$BLOOD_TAG-$ARCH.tar.gz"
    ;;
  linux-arm64)
    EXPECTED_SHA256="$BLOOD_LINUX_ARM64_TAR_SHA256"
    TAR_NAME="blood-$BLOOD_TAG-$ARCH.tar.gz"
    ;;
  windows-x86_64)
    EXPECTED_SHA256="$BLOOD_WINDOWS_ZIP_SHA256"
    TAR_NAME="blood-$BLOOD_TAG-$ARCH.zip"
    ;;
esac

TAR_URL="https://github.com/anomalyco/blood/releases/download/v$BLOOD_TAG/$TAR_NAME"
TMP_BASE="${RUNNER_TEMP:-${TMPDIR:-${TEMP:-/tmp}}}"
mkdir -p "$TMP_BASE"
TMP_DL="$(mktemp -d "$TMP_BASE/switchblade-tc.XXXXXX")"
trap 'rm -rf "$TMP_DL"' EXIT

TAR_PATH="$TMP_DL/$TAR_NAME"
if [ -n "$LOCAL_TARBALL" ]; then
  cp "$LOCAL_TARBALL" "$TAR_PATH"
else
  curl -fsSL --retry 3 --retry-delay 2 "$TAR_URL" -o "$TAR_PATH"
fi

if [ "$(uname -s)" = "Darwin" ]; then
  printf '%s  %s\n' "$EXPECTED_SHA256" "$TAR_PATH" | shasum -a 256 -c -
else
  printf '%s  %s\n' "$EXPECTED_SHA256" "$TAR_PATH" | sha256sum -c -
fi

TC_DIR="$DEST_ROOT/.toolchain/$BLOOD_TAG"
# The sealed store is read-only. Reinstalling the same version must not
# extract over it or leave files from a previous store in the new one.
mkdir -p "$DEST_ROOT/.toolchain"
stage="$(mktemp -d "$DEST_ROOT/.toolchain/.install.XXXXXX")"
cleanup() {
  chmod -R u+w "$stage" 2>/dev/null || true
  rm -rf "$stage" "$TMP_DL"
}
trap cleanup EXIT
mkdir "$stage/current"
if [ "$ARCH" = "windows-x86_64" ]; then
  if command -v unzip >/dev/null 2>&1; then
    unzip -qo "$TAR_PATH" -d "$stage/current"
  elif [ -x "/c/Windows/System32/tar.exe" ]; then
    /c/Windows/System32/tar.exe -xf "$(cygpath -w "$TAR_PATH")" -C "$(cygpath -w "$stage/current")"
  else
    tar -xf "$TAR_PATH" -C "$stage/current"
  fi
  if [ ! -f "$stage/current/bin/blood.exe" ]; then
    echo "install-toolchain.sh: expected bin/blood.exe in $TAR_NAME" >&2
    exit 1
  fi
  BLOOD_STD_STORE="$stage/current/share/blood/std-store" ensure_std_store
else
  tar -xzf "$TAR_PATH" -C "$stage/current" blood std-store LICENSE UNICODE-LICENSE.txt
  chmod +x "$stage/current/blood"
  BLOOD_STD_STORE="$stage/current/std-store" ensure_std_store
fi
if [ -e "$TC_DIR" ]; then mv "$TC_DIR" "$stage/previous"; fi
if ! mv "$stage/current" "$TC_DIR"; then
  if [ -e "$stage/previous" ]; then mv "$stage/previous" "$TC_DIR"; fi
  exit 1
fi
