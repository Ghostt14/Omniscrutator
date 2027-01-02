#!/bin/bash
# Publishes Switchblade's macOS, Linux and Windows release artifacts to
# Anomaly's release service (https://github.com/anomalyco/release,
# docs/publishing.md), using curl and the workflow's GitHub OIDC token. Runs
# only in the Release workflow's publish jobs, which have `id-token: write` and
# the `release` environment that registry/switchblade.json requires, from dev.
#
#   release-service.sh publish <dir> <notes-url>     # upload every target, then the release
#   release-service.sh distribution <kind> <version> # a package manager now serves <version>
#
# <dir> holds:
#   Switchblade-$SWITCHBLADE_VERSION-macos-arm64.zip       (macos-arm64, updater)
#   Switchblade-$SWITCHBLADE_VERSION-macos-arm64.dmg       (macos-arm64-dmg)
#   switchblade-$SWITCHBLADE_VERSION-linux-x64             (linux-x64, updater)
#   switchblade-$SWITCHBLADE_VERSION-linux-x64.AppImage    (linux-x64-appimage)
#   switchblade-$SWITCHBLADE_VERSION-linux-x64.deb         (linux-x64-deb)
#   switchblade-$SWITCHBLADE_VERSION-linux-x64.rpm         (linux-x64-rpm)
#   Switchblade-$SWITCHBLADE_VERSION-windows-x64.exe       (windows-x64, updater)
#   Switchblade-$SWITCHBLADE_VERSION-windows-x64-setup.exe (windows-x64-setup)
#   Switchblade-$SWITCHBLADE_VERSION-windows-x64.zip       (windows-x64-zip)
# RELEASE is the service
# origin, SWITCHBLADE_RELEASE_CHANNEL the channel (default stable). Publishing
# the channel's current version again succeeds only when the service already has
# exactly these files, so a rerun is safe. Writes <dir>/manifest.json after
# checking that the service serves the same bytes.
set -euo pipefail

: "${RELEASE:?Set RELEASE to the release service origin}"
: "${SWITCHBLADE_VERSION:?Set SWITCHBLADE_VERSION}"
channel=${SWITCHBLADE_RELEASE_CHANNEL:-stable}
app=switchblade
artifact=desktop
# The package managers that mirror Switchblade, each as the service lists it.
distributions='[
  {"kind": "aur", "package": "switchblade-bin", "command": "yay -Syu switchblade-bin"},
  {"kind": "brew", "cask": "anomalyco/tap/switchblade", "command": "brew upgrade --cask anomalyco/tap/switchblade"}
]'
# One request stays under Cloudflare's 100 MB limit; bigger files go in parts.
single_limit=$((95 * 1024 * 1024))
part_size=90m

case "$RELEASE" in
  https://anoma.ly/release | https://dev.anoma.ly/release) ;;
  *)
    echo "RELEASE must be https://anoma.ly/release or https://dev.anoma.ly/release." >&2
    exit 1
    ;;
esac
for command in curl jq sha256sum split; do
  command -v "$command" > /dev/null 2>&1 || {
    echo "Publishing requires $command." >&2
    exit 1
  }
done
: "${ACTIONS_ID_TOKEN_REQUEST_URL:?Run in a GitHub Actions job with id-token: write}"
: "${ACTIONS_ID_TOKEN_REQUEST_TOKEN:?Run in a GitHub Actions job with id-token: write}"

temporary=$(mktemp -d)
trap 'rm -rf "$temporary"' EXIT HUP INT TERM

# The token stays in a curl config file, never in argv or the log.
token_config="$temporary/token.curl"
(
  umask 077
  token=$(curl -fsS -H "Authorization: Bearer $ACTIONS_ID_TOKEN_REQUEST_TOKEN" \
    "$ACTIONS_ID_TOKEN_REQUEST_URL&audience=$RELEASE" | jq -er .value)
  printf 'header = "Authorization: Bearer %s"\n' "$token" > "$token_config"
)

# request <curl arguments>: an authenticated request; prints the body and sets
# $status.
request() {
  status=$(curl -sS --config "$token_config" --retry 3 --retry-all-errors \
    -o "$temporary/response" -w '%{http_code}' "$@") || {
    echo "Request to the release service failed: $*" >&2
    exit 1
  }
  cat "$temporary/response"
}

# refused: explains the answers that mean the service won't take Switchblade.
refused() {
  case "$status" in
    404)
      echo "The release service doesn't know '$app'. Switchblade needs registry/$app.json in anomalyco/release, deployed, before it can publish." >&2
      ;;
    403)
      echo "The release service refused this workflow. registry/$app.json must allow repository ${GITHUB_REPOSITORY:-?}, workflow .github/workflows/release.yml, ref ${GITHUB_REF:-?} and environment release." >&2
      ;;
  esac
  echo "The release service answered $status: $(cat "$temporary/response")" >&2
  exit 1
}

# api <curl arguments>: a request that must succeed.
api() {
  request "$@"
  case "$status" in
    2??) ;;
    *) refused ;;
  esac
}

sha256_of() {
  sha256sum < "$1" | awk '{ print $1 }'
}

# upload <file>: stores the file under its own name, refused unless the service
# computes the same SHA-256.
upload() {
  local file=$1 name sha256 size upload_id part chunk
  name=$(basename "$file")
  sha256=$(sha256_of "$file")
  size=$(wc -c < "$file" | tr -d ' ')
  if [[ "$size" -le "$single_limit" ]]; then
    api -X PUT -H "x-checksum-sha256: $sha256" --data-binary @"$file" \
      "$RELEASE/$app/files/$name" > /dev/null
  else
    upload_id=$(api -X POST "$RELEASE/$app/files/$name?uploads" | jq -er .upload)
    rm -rf "$temporary/parts"
    mkdir "$temporary/parts"
    split -b "$part_size" "$file" "$temporary/parts/part."
    part=1
    for chunk in "$temporary"/parts/part.*; do
      api -X PUT --data-binary @"$chunk" \
        "$RELEASE/$app/files/$name?upload=$upload_id&part=$part" > /dev/null
      part=$((part + 1))
    done
    api -X POST -H "x-checksum-sha256: $sha256" \
      "$RELEASE/$app/files/$name?upload=$upload_id" > /dev/null
  fi
  echo "Uploaded $name ($size bytes, $sha256)." >&2
}

publish() {
  local dir=$1 notes_url=$2 manifest_url target name file sha256 entry url
  manifest_url="$RELEASE/$app/$artifact/$channel.json"
  local -A files=(
    [macos-arm64]="Switchblade-$SWITCHBLADE_VERSION-macos-arm64.zip"
    [macos-arm64-dmg]="Switchblade-$SWITCHBLADE_VERSION-macos-arm64.dmg"
    [linux-x64]="switchblade-$SWITCHBLADE_VERSION-linux-x64"
    [linux-x64-appimage]="switchblade-$SWITCHBLADE_VERSION-linux-x64.AppImage"
    [linux-x64-deb]="switchblade-$SWITCHBLADE_VERSION-linux-x64.deb"
    [linux-x64-rpm]="switchblade-$SWITCHBLADE_VERSION-linux-x64.rpm"
    [windows-x64]="Switchblade-$SWITCHBLADE_VERSION-windows-x64.exe"
    [windows-x64-setup]="Switchblade-$SWITCHBLADE_VERSION-windows-x64-setup.exe"
    [windows-x64-zip]="Switchblade-$SWITCHBLADE_VERSION-windows-x64.zip"
  )
  local -A hashes=()
  local targets='{}'
  for target in "${!files[@]}"; do
    name=${files[$target]}
    file="$dir/$name"
    [[ -f "$file" ]] || {
      echo "Missing $file." >&2
      exit 1
    }
    sha256=$(sha256_of "$file")
    hashes[$target]=$sha256
    upload "$file"
    targets=$(jq -c --arg target "$target" --arg file "$name" --arg sha256 "$sha256" \
      '. + {($target): {file: $file, sha256: $sha256}}' <<< "$targets")
  done
  jq -n \
    --arg channel "$channel" \
    --arg version "$SWITCHBLADE_VERSION" \
    --arg notes_url "$notes_url" \
    --argjson targets "$targets" \
    --argjson distributions "$distributions" \
    '{channel: $channel, version: $version, notes_url: $notes_url, targets: $targets,
      distributions: ([{kind: "direct"}] + $distributions)}' > "$temporary/release.json"
  request -H 'content-type: application/json' --data-binary @"$temporary/release.json" \
    "$RELEASE/$app/$artifact/releases" > "$dir/manifest.json"
  case "$status" in
    2??) ;;
    400)
      # A rerun: the channel already has this version; the checks below
      # require it to be exactly these files.
      grep -Fq "$SWITCHBLADE_VERSION is already the current release" "$dir/manifest.json" || refused
      echo "$channel already has $SWITCHBLADE_VERSION; checking that it is these files." >&2
      curl -fsS "$manifest_url" -o "$dir/manifest.json"
      ;;
    *) refused ;;
  esac

  # The service must serve exactly these bytes at the URLs it published.
  test "$(jq -r '"\(.app) \(.artifact) \(.channel) \(.release.version)"' "$dir/manifest.json")" \
    = "$app $artifact $channel $SWITCHBLADE_VERSION"
  for target in "${!files[@]}"; do
    name=${files[$target]}
    file="$dir/$name"
    sha256=${hashes[$target]}
    entry=$(jq -c --arg target "$target" '.release.targets[$target]' "$dir/manifest.json")
    test "$(jq -r .sha256 <<< "$entry")" = "$sha256"
    test "$(jq -r .size <<< "$entry")" = "$(wc -c < "$file" | tr -d ' ')"
    # Target URLs are absolute paths on the service's origin.
    url=$(jq -r .url <<< "$entry")
    [[ "$url" == "/release/$app/files/$sha256/$name" ]] || {
      echo "The service published $url for $name." >&2
      exit 1
    }
    url="${RELEASE%/release}$url"
    curl -fsS --retry 3 "$url" -o "$temporary/served"
    test "$(sha256_of "$temporary/served")" = "$sha256"
    echo "Published $target: $url" >&2
  done
  curl -fsS "$manifest_url" | jq -e --arg version "$SWITCHBLADE_VERSION" '.release.version == $version' > /dev/null
  echo "Published Switchblade $SWITCHBLADE_VERSION to $manifest_url." >&2
}

distribution() {
  # The whole entry, so recording a version never drops its command.
  local kind=$1 version=$2 entry
  entry=$(printf '%s' "$distributions" | jq -ec --arg kind "$kind" --arg version "$version" \
    'map(select(.kind == $kind))[0] // error("unknown distribution \($kind)") | . + {version: $version}')
  api -H 'content-type: application/json' --data-binary "$entry" \
    "$RELEASE/$app/$artifact/$channel/distribution" > "$temporary/distribution.json"
  jq -e --argjson entry "$entry" \
    '.release.distributions | any(.kind == $entry.kind and .version == $entry.version)' \
    "$temporary/distribution.json" > /dev/null || {
    echo "The release service did not record $entry." >&2
    exit 1
  }
  echo "Recorded $kind $version on $app/$artifact/$channel." >&2
}

case "${1:-}" in
  publish)
    [[ $# -eq 3 ]] || {
      echo "Usage: $0 publish <dir> <notes-url>" >&2
      exit 1
    }
    publish "$2" "$3"
    ;;
  distribution)
    [[ $# -eq 3 ]] || {
      echo "Usage: $0 distribution <kind> <version>" >&2
      exit 1
    }
    distribution "$2" "$3"
    ;;
  *)
    echo "Usage: $0 publish <dir> <notes-url> | distribution <kind> <version>" >&2
    exit 1
    ;;
esac
