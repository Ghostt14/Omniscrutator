#!/bin/sh
# Renders the multi-file WinGet manifest for Anomaly.Switchblade
# (microsoft/winget-pkgs, manifests/a/Anomaly/Switchblade/<version>/) from
# packaging/winget/, without secrets.
#
#   release-winget.sh render <version> <setup-url> <sha256> <release-date> <out-dir>
#
# The setup URL is the release service's windows-x64-setup file. InstallerType
# inno uses WinGet's built-in silent switches (/SP- /VERYSILENT
# /SUPPRESSMSGBOXES /NORESTART), so the template omits InstallerSwitches.
set -eu

root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
nl='
'

usage() {
  echo "Usage: $0 render <version> <setup-url> <sha256> <release-date> <out-dir>" >&2
  exit 1
}

is_single_line() {
  case $1 in
    *"$nl"*) return 1 ;;
  esac
  return 0
}

valid_date() {
  is_single_line "$1" || return 1
  printf '%s\n' "$1" | LC_ALL=C grep -Eq '^[0-9]{4}-[0-9]{2}-[0-9]{2}$' || return 1
  year=${1%%-*}
  rest=${1#*-}
  month=${rest%%-*}
  day=${rest#*-}
  # Strip leading zeros so POSIX sh arithmetic never reads 08 or 09 as octal.
  y=${year#0}; y=${y#0}; y=${y#0}
  m=${month#0}
  d=${day#0}
  [ "$y" -ge 1 ] && [ "$m" -ge 1 ] && [ "$m" -le 12 ] || return 1
  case $m in
    1|3|5|7|8|10|12) max_day=31 ;;
    4|6|9|11) max_day=30 ;;
    2)
      if [ $((y % 400)) -eq 0 ] || { [ $((y % 4)) -eq 0 ] && [ $((y % 100)) -ne 0 ]; }; then
        max_day=29
      else
        max_day=28
      fi
      ;;
  esac
  [ "$d" -ge 1 ] && [ "$d" -le "$max_day" ]
}

case "${1:-}" in
  render)
    [ $# -eq 6 ] || usage
    version=$2 url=$3 sha256=$4 release_date=$5 out_dir=$6

    if ! is_single_line "$version" || \
      ! printf '%s\n' "$version" | LC_ALL=C grep -Eq '^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$'; then
      echo "Invalid version: $version (expected stable semver X.Y.Z)" >&2
      exit 1
    fi
    if ! is_single_line "$sha256" || \
      ! printf '%s\n' "$sha256" | LC_ALL=C grep -Eq '^[0-9a-f]{64}$'; then
      echo "Invalid SHA-256: $sha256 (expected 64 lowercase hex characters)" >&2
      exit 1
    fi
    expected_url="https://anoma.ly/release/switchblade/files/$sha256/Switchblade-$version-windows-x64-setup.exe"
    if [ "$url" != "$expected_url" ]; then
      echo "Unexpected setup URL: $url (expected $expected_url)" >&2
      exit 1
    fi
    if ! valid_date "$release_date"; then
      echo "Invalid release date: $release_date (expected YYYY-MM-DD)" >&2
      exit 1
    fi
    if [ -z "$out_dir" ]; then
      echo "Output directory must not be empty." >&2
      exit 1
    fi

    # WinGet expects uppercase 64-hex InstallerSha256; the release URL stays lowercase.
    sha256_upper=$(printf '%s' "$sha256" | LC_ALL=C tr 'a-f' 'A-F')

    mkdir -p "$out_dir"
    for name in \
      Anomaly.Switchblade.yaml \
      Anomaly.Switchblade.locale.en-US.yaml \
      Anomaly.Switchblade.installer.yaml; do
      dest="$out_dir/$name"
      sed \
        -e "s|@VERSION@|$version|g" \
        -e "s|@URL@|$url|g" \
        -e "s|@SHA256_UPPER@|$sha256_upper|g" \
        -e "s|@RELEASE_DATE@|$release_date|g" \
        "$root/packaging/winget/$name" > "$dest"
      if LC_ALL=C grep -q '@[A-Z0-9_]*@' "$dest"; then
        rm -f "$dest"
        echo "$name has an unfilled placeholder." >&2
        exit 1
      fi
    done
    echo "$out_dir"
    ;;
  *) usage ;;
esac
