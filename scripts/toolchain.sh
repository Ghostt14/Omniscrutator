# Keep the compiler beside the sealed standard library from the same release.
BLOOD_TAG="0.0.28"
BLOOD_COMMIT="c3b7430d145ebedb7248e0b92a86780d14c8c211"
BLOOD_MACOS_TAR_SHA256="67037f4b13d6e8eacfd9f320dac2a02f9f6fe393263bed06d02ba281db2d9ee1"
BLOOD_LINUX_TAR_SHA256="6722f48ec0407017595c0539682077132385607710f1657e3766884a6483365b"
BLOOD_LINUX_ARM64_TAR_SHA256="657610f36a2c0b04148a651f2f1308f58ef304e11f2991a4b7e0ad2207db1bce"
BLOOD_WINDOWS_ZIP_SHA256="096ab95093b94792736121437f43f5eed7a240d14030196c126db79dd1f6aa0b"
BLOOD_MACOS_SHA256="b08e3888f5d24aa9f7974c3585361fc6866b51a3793bbb1fc89dbab342969eef"
BLOOD_LINUX_SHA256="988ce52183d0709b86602a9cc49d8a83282b25a636c196c384806868568cba10"
BLOOD_LINUX_ARM64_SHA256="352096ddb14ad462c8464e39ce1c2222098fda6a1f8b16ab679fafea10199853"
BLOOD_WINDOWS_SHA256="e2a1d678905cff4d0b4b49f8431a51142958643cea372db82a0faef96617b911"

_sb_has_std_store() {
  local bdir store
  bdir="$(dirname "$1")"
  if [ -f "$bdir/std-store/sysroot.k2" ]; then
    store="$bdir/std-store"
  else
    store="$bdir/../share/blood/std-store"
  fi
  [ -f "$store/sysroot.k2" ] && [ -d "$store/k2-std" ]
}

_sb_sha256_matches() {
  local file expected actual
  file="$1"
  expected="$2"
  [ -n "$expected" ] || return 1
  if command -v sha256sum >/dev/null 2>&1; then
    actual="$(sha256sum "$file" 2>/dev/null | cut -d' ' -f1)" || return 1
  elif command -v shasum >/dev/null 2>&1; then
    actual="$(shasum -a 256 "$file" 2>/dev/null | cut -d' ' -f1)" || return 1
  else
    return 1
  fi
  [ "$actual" = "$expected" ]
}

_sb_resolve_blood() {
  local rel expected local_bin dir cand
  case "$(uname -s)/$(uname -m)" in
    Darwin/arm64)                              rel="blood";         expected="$BLOOD_MACOS_SHA256" ;;
    Linux/x86_64)                              rel="blood";         expected="$BLOOD_LINUX_SHA256" ;;
    Linux/aarch64|Linux/arm64)                 rel="blood";         expected="$BLOOD_LINUX_ARM64_SHA256" ;;
    MINGW*/x86_64|MSYS*/x86_64|CYGWIN*/x86_64) rel="bin/blood.exe"; expected="$BLOOD_WINDOWS_SHA256" ;;
    MINGW*|MSYS*|CYGWIN*)                      rel="bin/blood.exe"; expected="" ;;
    *)                                         rel="blood";         expected="" ;;
  esac
  local_bin="$ROOT/.toolchain/$BLOOD_TAG/$rel"
  if [ -x "$local_bin" ] || { [ "$rel" = "bin/blood.exe" ] && [ -f "$local_bin" ]; }; then
    BLOOD="$local_bin"
    return 0
  fi
  # Reuse a shared `blood toolchain install` copy only when its std-store and pinned SHA-256 match.
  if [ -n "${HOME:-}" ] && [ -n "$expected" ]; then
    for dir in "$HOME/.blood/toolchains/v$BLOOD_TAG" "$HOME/.blood/toolchains/$BLOOD_TAG"; do
      cand="$dir/$rel"
      if { [ -x "$cand" ] || { [ "$rel" = "bin/blood.exe" ] && [ -f "$cand" ]; }; } \
        && _sb_has_std_store "$cand" \
        && _sb_sha256_matches "$cand" "$expected"; then
        BLOOD="$cand"
        return 0
      fi
    done
  fi
  BLOOD="$local_bin"
}

if [ -n "${SWITCHBLADE_BLOOD:-}" ]; then
  BLOOD="$SWITCHBLADE_BLOOD"
else
  _sb_resolve_blood
fi

ensure_std_store() {
  local bdir store
  bdir="$(dirname "$BLOOD")"
  if [ -n "${BLOOD_STD_STORE:-}" ]; then
    store="$BLOOD_STD_STORE"
  elif [ -f "$bdir/std-store/sysroot.k2" ]; then
    store="$bdir/std-store"
  else
    store="$bdir/../share/blood/std-store"
  fi
  if [ ! -f "$store/sysroot.k2" ] || [ ! -d "$store/k2-std" ]; then
    echo "Missing Blood $BLOOD_TAG std-store. Run ./scripts/install-toolchain.sh." >&2
    return 1
  fi
  if [ -e "$ROOT/std/package.blood" ]; then
    echo "An old std/ package would shadow the pinned std-store. Move std/ aside before building." >&2
    return 1
  fi
  export BLOOD_STD_STORE="$store"
}

# Blood 0.0.28 invokes bare `tar` to inspect and unpack .zip FFI archives on
# Windows, expecting System32's bsdtar. Under Git Bash, /usr/bin/tar (GNU tar)
# comes first on PATH and rejects .zip files. Prepend System32 only for the
# compiler invocation so caller shell scripts keep GNU find and sort.
run_blood() {
  case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*)
      local sys32="/c/Windows/System32"
      if [ -n "${SYSTEMROOT:-}" ] && command -v cygpath >/dev/null 2>&1; then
        sys32="$(cygpath -u "$SYSTEMROOT")/System32"
      fi
      if [ -f "$sys32/tar.exe" ]; then
        PATH="$sys32:$PATH" "$BLOOD" "$@"
        return
      fi
      ;;
  esac
  "$BLOOD" "$@"
}
