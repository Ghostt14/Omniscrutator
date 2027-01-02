#!/bin/sh
# Renders the Homebrew cask anomalyco/tap/switchblade
# (anomalyco/homebrew-tap, Casks/switchblade.rb) from
# packaging/homebrew/switchblade.rb, without secrets. The Release workflow's
# Homebrew job pushes it with .github/release/push-homebrew.sh.
#
#   release-homebrew.sh render <version> <dmg-url> <dmg-sha256> <appimage-url> <appimage-sha256> <out>
#
# The URLs are the release service's macos-arm64-dmg and linux-x64-appimage
# files.
set -eu

root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
usage() {
  echo "Usage: $0 render <version> <dmg-url> <dmg-sha256> <appimage-url> <appimage-sha256> <out>" >&2
  exit 1
}

case "${1:-}" in
  render)
    [ $# -eq 7 ] || usage
    version=$2 dmg_url=$3 dmg_sha256=$4 appimage_url=$5 appimage_sha256=$6 out=$7
    printf '%s\n' "$version" | grep -Eq '^[0-9]+\.[0-9]+\.[0-9]+(-(beta|dev)\.[0-9]+)?$'
    printf '%s\n' "$dmg_sha256" | grep -Eq '^[0-9a-f]{64}$'
    printf '%s\n' "$appimage_sha256" | grep -Eq '^[0-9a-f]{64}$'
    expected_dmg_url="https://anoma.ly/release/switchblade/files/$dmg_sha256/Switchblade-$version-macos-arm64.dmg"
    if [ "$dmg_url" != "$expected_dmg_url" ]; then
      echo "Unexpected DMG URL: $dmg_url (expected $expected_dmg_url)" >&2
      exit 1
    fi
    expected_appimage_url="https://anoma.ly/release/switchblade/files/$appimage_sha256/switchblade-$version-linux-x64.AppImage"
    if [ "$appimage_url" != "$expected_appimage_url" ]; then
      echo "Unexpected AppImage URL: $appimage_url (expected $expected_appimage_url)" >&2
      exit 1
    fi
    # Interpolate #{version} in the filenames so Homebrew audits them as versioned.
    cask_dmg_url="https://anoma.ly/release/switchblade/files/$dmg_sha256/Switchblade-#{version}-macos-arm64.dmg"
    cask_appimage_url="https://anoma.ly/release/switchblade/files/$appimage_sha256/switchblade-#{version}-linux-x64.AppImage"
    sed \
      -e "s|@VERSION@|$version|" \
      -e "s|@MACOS_SHA256@|$dmg_sha256|" \
      -e "s|@MACOS_URL@|$cask_dmg_url|" \
      -e "s|@LINUX_SHA256@|$appimage_sha256|" \
      -e "s|@LINUX_URL@|$cask_appimage_url|" \
      "$root/packaging/homebrew/switchblade.rb" > "$out"
    if grep -q '@[A-Z0-9_]*@' "$out"; then
      echo "The cask has an unfilled placeholder." >&2
      exit 1
    fi
    echo "$out"
    ;;
  *) usage ;;
esac
