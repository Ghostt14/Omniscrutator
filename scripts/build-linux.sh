#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

RELEASE_MODE=0
OUT="$ROOT/.build/switchblade"
while [ $# -gt 0 ]; do
  case "$1" in
    --release) RELEASE_MODE=1; shift ;;
    -o)
      [ $# -ge 2 ] || { echo "usage: scripts/build-linux.sh [--release] [-o OUT]" >&2; exit 2; }
      OUT="$2"
      shift 2
      ;;
    *)
      echo "usage: scripts/build-linux.sh [--release] [-o OUT]" >&2
      exit 2
      ;;
  esac
done

. "$ROOT/scripts/toolchain.sh"
if [ ! -x "$BLOOD" ]; then
  echo "build-linux.sh: missing Linux Blood compiler ($BLOOD). Run ./scripts/install-toolchain.sh." >&2
  exit 1
fi
ensure_std_store || { echo "build-linux.sh: stdlib setup failed." >&2; exit 1; }

# Blood defaults to x86-64-v3 (AVX2/BMI) on x86_64; target x86-64-v2 so older
# CPUs (such as Ivy Bridge) do not SIGILL, while keeping BLOOD_CPU overridable.
if [ "$(uname -s)" = "Linux" ] && [ "$(uname -m)" = "x86_64" ]; then
  export BLOOD_CPU="${BLOOD_CPU:-x86-64-v2}"
fi

"$ROOT/scripts/style-lint.sh"

DEFAULT_VER="0.1.0"
if [ -f "$ROOT/VERSION" ]; then
  DEFAULT_VER="$(tr -d '[:space:]' < "$ROOT/VERSION")"
fi
BUNDLE_VER="${SWITCHBLADE_VERSION:-$DEFAULT_VER}"
BUNDLE_CHANNEL="${SWITCHBLADE_BUILD_CHANNEL:-local}"

# Keep src/build_info.blood stamped from the same single source of truth as the macOS build.
"$ROOT/scripts/write-build-info.sh" "$BUNDLE_VER" "$BUNDLE_CHANNEL"

WGPU_PREFIX="${WGPU_NATIVE_PREFIX:-/usr/local}"
if [ ! -f "$WGPU_PREFIX/include/webgpu/webgpu.h" ] && [ -f "$HOME/.local/wgpu-native/include/webgpu/webgpu.h" ]; then
  WGPU_PREFIX="$HOME/.local/wgpu-native"
fi
host_libs="$ROOT/libs/ui/.build/linux"
WGPU_NATIVE_PREFIX="$WGPU_PREFIX" bash "$ROOT/libs/gui2/linux/build.sh" "$host_libs"
# Blood resolves the package's lib_dirs independently of Clang's include
# paths. Stage only the static archive, even when the SDK ships a .so too.
if [ ! -f "$WGPU_PREFIX/lib/libwgpu_native.a" ]; then
  echo "Missing $WGPU_PREFIX/lib/libwgpu_native.a; set WGPU_NATIVE_PREFIX to the wgpu-native SDK." >&2
  exit 1
fi
ln -sfn "$(realpath "$WGPU_PREFIX/lib/libwgpu_native.a")" "$host_libs/libwgpu_native.a"

DB="${BLOOD_DB:-$ROOT/.blood/store}"

# GitHub Actions exports CI=true; gate CI packages on the full suite after libgui2linux.a is built.
if [ -z "${SWITCHBLADE_RUN_TESTS:-}" ]; then
  case "${CI:-}:${GITHUB_ACTIONS:-}" in
    *true*) SWITCHBLADE_RUN_TESTS=1 ;;
    *) SWITCHBLADE_RUN_TESTS=0 ;;
  esac
fi
if [ "$SWITCHBLADE_RUN_TESTS" = "1" ]; then
  # Bare GitHub Actions ubuntu-24.04 runners only pull mesa-vulkan-drivers later via the .deb
  # Recommends check; ensure a software Vulkan ICD (lavapipe) is present for headless wgpu tests.
  if [ "${GITHUB_ACTIONS:-}" = "true" ] && [ -z "${VK_ICD_FILENAMES:-}${VK_DRIVER_FILES:-}" ] && \
     ! compgen -G '/usr/share/vulkan/icd.d/*.json' >/dev/null && \
     command -v apt-get >/dev/null 2>&1 && sudo -n true 2>/dev/null; then
    sudo -n apt-get install -y --no-install-recommends mesa-vulkan-drivers
  fi
  TESTS=()
  while IFS= read -r f; do
    TESTS+=("$f")
  done < <(find src -name '*_tests.blood' -type f | sort)
  TESTS+=(libs/ui{,_*}/*_tests.blood libs/plugin{,-*}/*_tests.blood)
  "$BLOOD" --db "$DB" test "${TESTS[@]}"
  "$ROOT/scripts/test-linux-host.sh"
fi

mkdir -p "$(dirname "$OUT")"
"$BLOOD" --db "$DB" build switchblade.main -o "$OUT"
rm -f "$OUT.publish.lock"
if [ "$RELEASE_MODE" = "1" ] && command -v strip >/dev/null 2>&1; then
  strip "$OUT"
fi
chmod 0755 "$OUT"

BUILT_VER="$("$OUT" --version)"
if [ "$BUILT_VER" != "switchblade $BUNDLE_VER ($BUNDLE_CHANNEL)" ]; then
  echo "build-linux.sh: version mismatch: binary reports '$BUILT_VER', expected 'switchblade $BUNDLE_VER ($BUNDLE_CHANNEL)'" >&2
  exit 1
fi
"$OUT" --help >/dev/null
ls -lh "$OUT"
