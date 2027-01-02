#!/usr/bin/env bash
# publish-github-release.sh <dist>: mirrors a stable release's macOS, Linux and Windows
# artifacts to its GitHub release, byte for byte, with notes from
# changelog/<version>.md, and makes it GitHub's Latest. Release runs it last,
# for stable only, after tag-release.sh tagged v<version> at the release commit.
#
# Environment: SWITCHBLADE_VERSION, SHA, SWITCHBLADE_RELEASE_TAG,
# GITHUB_REPOSITORY, GH_TOKEN.
. "$(dirname "$0")/lib.sh"

dist=$1
version=$SWITCHBLADE_VERSION
tag=$SWITCHBLADE_RELEASE_TAG
repo=$GITHUB_REPOSITORY
[[ "$version" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || die "Only a stable X.Y.Z release goes to GitHub, not $version."
[ "$tag" = "v$version" ] || die "The release tag is $tag, not v$version."
[ "$(gh api "repos/$repo/git/ref/tags/$tag" --jq .object.sha)" = "$SHA" ] || die "Tag $tag does not name $SHA."

temporary=$(mktemp -d)
trap 'rm -rf "$temporary"' EXIT
bash "$(dirname "$0")/release-notes.sh" "$version" > "$temporary/notes.md"
if ! gh release view "$tag" -R "$repo" --json name > /dev/null 2>&1; then
  gh release create "$tag" -R "$repo" --verify-tag --title "$tag" \
    --notes-file "$temporary/notes.md" --latest=true
fi
gh release view "$tag" -R "$repo" --json assets > "$temporary/release.json"
for name in \
  "Switchblade-$version-macos-arm64.zip" \
  "Switchblade-$version-macos-arm64.zip.sha256" \
  "Switchblade-$version-macos-arm64.dmg" \
  "Switchblade-$version-macos-arm64.dmg.sha256" \
  "switchblade-$version-linux-x64" \
  "switchblade-$version-linux-x64.AppImage" \
  "switchblade-$version-linux-x64.deb" \
  "switchblade-$version-linux-x64.rpm" \
  "Switchblade-$version-windows-x64.exe" \
  "Switchblade-$version-windows-x64.exe.sha256" \
  "Switchblade-$version-windows-x64-setup.exe" \
  "Switchblade-$version-windows-x64-setup.exe.sha256" \
  "Switchblade-$version-windows-x64.zip" \
  "Switchblade-$version-windows-x64.zip.sha256"
do
  [ -f "$dist/$name" ] || die "Missing $dist/$name."
  if ! jq -e --arg name "$name" '.assets | any(.name == $name)' "$temporary/release.json" > /dev/null; then
    gh release upload "$tag" "$dist/$name" -R "$repo"
  fi
  gh release download "$tag" -R "$repo" --pattern "$name" --dir "$temporary/mirror" --clobber
  cmp -s "$dist/$name" "$temporary/mirror/$name" || die "GitHub's $name differs from the release bytes."
done
echo "https://github.com/$repo/releases/tag/$tag" >> "$GITHUB_STEP_SUMMARY"
