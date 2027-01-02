#!/usr/bin/env bash
# plan.sh: decides what this run builds and where it publishes, from the event,
# the ref and the v* tags alone, and writes the plan to $GITHUB_OUTPUT.
#
#   dev    a push to dev (or a dispatch from dev): <next>-dev.<run number> on
#          the release service's dev channel, where <next> is the patch after
#          the latest vX.Y.Z tag (VERSION's version before the first tag).
#   check  a dispatch from dev: the same build, signed and verified, published
#          nowhere; its last job pushes and deletes a throwaway tag.
#   stable a dispatch from dev: the latest vX.Y.Z tag bumped by BUMP (patch,
#          minor or major), or VERSION's version for the first release, on
#          the stable channel. Needs changelog/<version>.md. Tags never start a
#          release; tag-release.sh tags v<version> only after it published.
#
# A run releases the commit it runs on: SHA (the checked-out commit) must be
# GITHUB_SHA, so every job can check out github.sha.
#
# Environment: EVENT, REF_NAME, CHANNEL, BUMP, SHA, GITHUB_SHA, GITHUB_RUN_NUMBER,
# GITHUB_REPOSITORY, GH_TOKEN, and VERSION and changelog/ of the commit.
. "$(dirname "$0")/lib.sh"

[ -n "$SHA" ] && [ "$SHA" = "${GITHUB_SHA:-}" ] || die "The checked-out commit $SHA is not this run's commit ${GITHUB_SHA:-}."
[ "$REF_NAME" = dev ] || die "Releases run from dev, not $REF_NAME."

semver='^[0-9]+\.[0-9]+\.[0-9]+$'
[ -f VERSION ] || die "Missing VERSION file."
base=$(tr -d '[:space:]' < VERSION)
[[ "$base" =~ $semver ]] || die "VERSION must look like 1.2.3, not '$base'."
latest=$(gh api "repos/$GITHUB_REPOSITORY/git/matching-refs/tags/v" --paginate --jq '.[].ref' |
  sed -n 's|^refs/tags/v||p' | grep -E "$semver" | sort -t. -k1,1n -k2,2n -k3,3n | tail -1 || true)

bump() { # <version> <patch|minor|major>
  local major minor patch
  IFS=. read -r major minor patch <<< "$1"
  case "$2" in
    patch) echo "$major.$minor.$((patch + 1))" ;;
    minor) echo "$major.$((minor + 1)).0" ;;
    major) echo "$((major + 1)).0.0" ;;
    *) die "Unknown bump $2." ;;
  esac
}

tag=""
case "$CHANNEL" in
  stable)
    [ "$EVENT" = workflow_dispatch ] || die "Stable releases are dispatched."
    if [ -n "$latest" ]; then version=$(bump "$latest" "${BUMP:-patch}"); else version=$base; fi
    tag="v$version"
    refs=$(gh api "repos/$GITHUB_REPOSITORY/git/matching-refs/tags/$tag" --jq '.[].ref')
    if grep -Fxq "refs/tags/$tag" <<< "$refs"; then die "Switchblade $version is already tagged $tag."; fi
    [ -n "$(bash "$(dirname "$0")/release-notes.sh" "$version" | tr -d '[:space:]')" ] ||
      die "Add release notes at changelog/$version.md first."
    release_channel=stable
    notes="https://github.com/$GITHUB_REPOSITORY/releases/tag/$tag"
    ;;
  dev | check)
    if [ -n "$latest" ]; then next=$(bump "$latest" patch); else next=$base; fi
    version="$next-dev.$GITHUB_RUN_NUMBER"
    release_channel=dev
    notes="https://github.com/$GITHUB_REPOSITORY/commit/$SHA"
    if [ "$CHANNEL" = check ]; then tag="v0.0.0-test-$GITHUB_RUN_NUMBER"; fi
    ;;
  *) die "Unknown channel $CHANNEL." ;;
esac
{
  echo "version=$version"
  echo "channel=$CHANNEL"
  echo "release-channel=$release_channel"
  echo "build-number=$GITHUB_RUN_NUMBER"
  echo "service=https://anoma.ly/release"
  echo "tag=$tag"
  echo "notes-url=$notes"
} >> "$GITHUB_OUTPUT"
echo "Releasing Switchblade $version ($CHANNEL) from $SHA; latest tag: ${latest:-none}." >> "$GITHUB_STEP_SUMMARY"
