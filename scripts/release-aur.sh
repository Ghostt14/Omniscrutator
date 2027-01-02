#!/bin/sh
# Stages and tests the AUR package switchblade-bin from a release's Linux x64
# executable, without secrets. Runs on Arch (CI uses the archlinux:base-devel
# container). The Release workflow's AUR job pushes the staged files with
# .github/release/push-aur.sh, which holds the AUR key.
#
#   release-aur.sh stage <version> <x64 executable> <x64 url> <dir>
#   release-aur.sh test  <dir>    # makepkg and check the built archive
#
# The package downloads the executable from the release service's linux-x64
# file URL, so stage only after the release is published there.
set -eu

root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
package=switchblade-bin
# AUR rejects git blobs larger than 250 KiB (256000 bytes).
max_blob_bytes=256000
usage() {
  echo "Usage: $0 stage <version> <x64 executable> <x64 url> <dir> | test <dir>" >&2
  exit 1
}
[ $# -ge 1 ] || usage
mode=$1
shift

sha256_of() {
  if command -v sha256sum > /dev/null 2>&1; then
    sha256sum < "$1" | awk '{ print $1 }'
  else
    shasum -a 256 < "$1" | awk '{ print $1 }'
  fi
}

case "$mode" in
  stage)
    [ $# -eq 4 ] || usage
    version=$1 x64=$2 x64_url=$3 dir=$4
    printf '%s\n' "$version" | grep -Eq '^[0-9]+\.[0-9]+\.[0-9]+(-beta\.[0-9]+)?$'
    test "$(head -c 4 "$x64" | od -An -tx1 | tr -d ' \n')" = 7f454c46
    x64_sha=$(sha256_of "$x64")
    expected_url="https://anoma.ly/release/switchblade/files/$x64_sha/switchblade-$version-linux-x64"
    if [ "$x64_url" != "$expected_url" ]; then
      echo "Unexpected linux-x64 URL: $x64_url (expected $expected_url)" >&2
      exit 1
    fi
    # pkgver may not contain hyphens: 0.2.0-beta.1 is 0.2.0_beta.1.
    pkgver=$(printf '%s' "$version" | tr - _)
    mkdir -p "$dir"
    cp "$root/packaging/aur/switchblade.desktop" "$dir/switchblade.desktop"
    cp "$root/LICENSE" "$dir/LICENSE"
    cp "$root/libs/bwasm/LICENSE" "$dir/LICENSE.bwasm"
    cp "$root/assets/icons/vamp.png" "$dir/switchblade-512.png"
    cp "$root/assets/AppIcon-1024.png" "$dir/switchblade-1024.png"
    # makepkg uses a source already present under its file name, so `test`
    # downloads nothing.
    cp "$x64" "$dir/switchblade-$pkgver-linux-x64"
    sed -e "s/@VERSION@/$pkgver/" \
      -e "s#@URL_X64@#$x64_url#" \
      -e "s/@SHA256_X64@/$x64_sha/" \
      -e "s/@DESKTOP_SHA256@/$(sha256_of "$dir/switchblade.desktop")/" \
      -e "s/@LICENSE_SHA256@/$(sha256_of "$dir/LICENSE")/" \
      -e "s/@BWASM_LICENSE_SHA256@/$(sha256_of "$dir/LICENSE.bwasm")/" \
      -e "s/@ICON_512_SHA256@/$(sha256_of "$dir/switchblade-512.png")/" \
      -e "s/@ICON_1024_SHA256@/$(sha256_of "$dir/switchblade-1024.png")/" \
      "$root/packaging/aur/PKGBUILD" > "$dir/PKGBUILD"
    if grep -q '@[A-Z0-9_]*@' "$dir/PKGBUILD"; then
      echo "PKGBUILD has an unfilled placeholder." >&2
      exit 1
    fi
    (cd "$dir" && makepkg --printsrcinfo > .SRCINFO)
    for file in PKGBUILD .SRCINFO switchblade.desktop LICENSE LICENSE.bwasm \
      switchblade-512.png switchblade-1024.png; do
      size=$(wc -c < "$dir/$file" | tr -d ' ')
      if [ "$size" -gt "$max_blob_bytes" ]; then
        echo "$file is $size bytes, exceeding AUR's $max_blob_bytes-byte limit." >&2
        exit 1
      fi
    done
    echo "$dir"
    ;;
  test)
    [ $# -eq 1 ] || usage
    dir=$1
    (cd "$dir" && makepkg --force --nodeps --noconfirm)
    built=$(cd "$dir" && makepkg --packagelist)
    test -f "$built"
    for entry in \
      usr/bin/switchblade \
      usr/share/applications/switchblade.desktop \
      usr/share/icons/hicolor/512x512/apps/switchblade.png \
      usr/share/icons/hicolor/512x512@2/apps/switchblade.png \
      usr/share/icons/hicolor/1024x1024/apps/switchblade.png \
      "usr/share/licenses/$package/LICENSE" \
      "usr/share/licenses/$package/LICENSE.bwasm"; do
      bsdtar -tf "$built" | grep -qx "$entry"
    done
    echo "$built"
    ;;
  *) usage ;;
esac
