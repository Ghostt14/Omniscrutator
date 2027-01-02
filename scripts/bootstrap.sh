#!/usr/bin/env bash
# One-time teammate bootstrap for Switchblade on macOS arm64:
#   1. Verifies Xcode Command Line Tools
#   2. Installs the pinned Blood compiler and sealed std-store
#   3. Creates a persistent local code-signing cert ("Switchblade Local Dev") if no Apple cert is present
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

. "$ROOT/scripts/toolchain.sh"

if [ "$(uname -s)" != "Darwin" ] || [ "$(uname -m)" != "arm64" ]; then
  echo "bootstrap.sh: currently targets macOS arm64 (detected $(uname -s)/$(uname -m))" >&2
  exit 1
fi

if ! xcode-select -p >/dev/null 2>&1; then
  echo "bootstrap.sh: Xcode Command Line Tools required. Run: xcode-select --install" >&2
  exit 1
fi

mkdir -p "$ROOT/.toolchain"

# Install the pinned archive once, including its matching standard library.
if [ -n "${SWITCHBLADE_TOOLCHAIN_TARBALL:-}" ]; then
  "$ROOT/scripts/install-toolchain.sh" macos-arm64 --tarball "$SWITCHBLADE_TOOLCHAIN_TARBALL"
elif [ ! -x "$BLOOD" ] || ! ensure_std_store 2>/dev/null; then
  "$ROOT/scripts/install-toolchain.sh" macos-arm64
fi
ensure_std_store

# 2. Persistent local codesigning cert (never ad-hoc, so Accessibility/Camera/Calendar permissions stick)
if [ -n "${SWITCHBLADE_CODESIGN_ID:-}" ] || grep -Eq '(5NZ4Q7NXJ4|"Switchblade Local Dev")' < <(security find-identity -v -p codesigning 2>/dev/null); then
  echo "bootstrap.sh: persistent codesign identity already present in Keychain."
else
  echo "bootstrap.sh: creating persistent self-signed code-signing cert 'Switchblade Local Dev' in login Keychain..."
  TMP_CERT="$(mktemp -d)"
  trap 'rm -rf "$TMP_CERT"' EXIT
  cat > "$TMP_CERT/ext.cnf" <<'CNF'
[req]
distinguished_name = dn
x509_extensions = v3_codesign
prompt = no
[dn]
CN = Switchblade Local Dev
[v3_codesign]
keyUsage = critical, digitalSignature
extendedKeyUsage = critical, codeSigning
basicConstraints = critical, CA:false
CNF
  openssl req -x509 -newkey rsa:2048 -nodes -days 3650 \
    -keyout "$TMP_CERT/key.pem" -out "$TMP_CERT/cert.pem" \
    -config "$TMP_CERT/ext.cnf" >/dev/null 2>&1
  PKCS12_FLAGS=(-export)
  if grep -q -- '-legacy' < <(openssl pkcs12 -help 2>&1); then PKCS12_FLAGS+=(-legacy); fi
  openssl pkcs12 "${PKCS12_FLAGS[@]}" -passout pass:switchblade \
    -inkey "$TMP_CERT/key.pem" -in "$TMP_CERT/cert.pem" \
    -out "$TMP_CERT/cert.p12" >/dev/null 2>&1
  security import "$TMP_CERT/cert.p12" -k "$HOME/Library/Keychains/login.keychain-db" \
    -P switchblade -T /usr/bin/codesign >/dev/null
  echo "bootstrap.sh: imported 'Switchblade Local Dev' into login Keychain."
  echo "  Open Keychain Access -> 'Switchblade Local Dev' -> Trust -> Code Signing: Always Trust (one-time)."
fi

echo "bootstrap.sh: ready! Run ./scripts/build.sh && ./scripts/run.sh"
