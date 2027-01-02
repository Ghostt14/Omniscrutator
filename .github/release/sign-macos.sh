#!/usr/bin/env bash
# sign-macos.sh <unsigned Switchblade.app zip> <entitlements> <out dir>: signs
# Switchblade.app with the Developer ID identity (hardened runtime, secure
# timestamp, Switchblade's entitlements on the app), notarizes and staples it,
# and writes the two macOS release targets from the stapled app:
#   Switchblade-<version>-macos-arm64.zip  (root Switchblade.app, for the updater)
#   Switchblade-<version>-macos-arm64.dmg  (signed, notarized, stapled, with /Applications link)
# each with its .sha256. The app is data here: it is never launched.
#
# Environment: SWITCHBLADE_VERSION, SWITCHBLADE_SIGNING_IDENTITY,
# SWITCHBLADE_KEYCHAIN, SWITCHBLADE_NOTARY_KEY, SWITCHBLADE_NOTARY_KEY_ID,
# SWITCHBLADE_NOTARY_ISSUER (macos-credentials.sh).
. "$(dirname "$0")/lib.sh"

input=$1
entitlements=$2
out=$3
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$out"
zip_name="Switchblade-$SWITCHBLADE_VERSION-macos-arm64.zip"
dmg_name="Switchblade-$SWITCHBLADE_VERSION-macos-arm64.dmg"

/usr/bin/ditto -x -k "$input" "$work/unpacked"
app="$work/unpacked/Switchblade.app"
if [ ! -d "$app" ] || [ "$(find "$work/unpacked" -mindepth 1 -maxdepth 1 | wc -l | tr -d ' ')" != 1 ]; then
  die "The macOS build must hold exactly Switchblade.app."
fi
plist="$app/Contents/Info.plist"
[ "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$plist")" = anomaly.switchblade ] ||
  die "Switchblade.app has the wrong bundle identifier."
[ "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$plist")" = "$SWITCHBLADE_VERSION" ] ||
  die "Switchblade.app is not version $SWITCHBLADE_VERSION."

# The bundle holds one Mach-O, the app's own executable; anything else would
# ship unsigned or unnoticed.
found=$(cd "$app" && find . -type f -exec sh -c 'file -b "$1" | grep -q Mach-O && printf "%s\n" "${1#./}"' _ {} \;)
[ "$found" = Contents/MacOS/switchblade ] || die "Unexpected code in Switchblade.app: $(echo "$found" | tr '\n' ' ')"
[ "$(lipo -archs "$app/Contents/MacOS/switchblade")" = arm64 ] || die "switchblade is not an arm64 binary."

notarize() { # <path> <label>
  local target=$1 label=$2 json="$work/notary-$2.json" status id
  xcrun notarytool submit "$target" --key "$SWITCHBLADE_NOTARY_KEY" --key-id "$SWITCHBLADE_NOTARY_KEY_ID" \
    --issuer "$SWITCHBLADE_NOTARY_ISSUER" --wait --timeout 45m --output-format json > "$json" || true
  cat "$json"
  status=$(jq -r '.status // empty' "$json" 2>/dev/null || true)
  if [ "$status" != Accepted ]; then
    id=$(jq -r '.id // empty' "$json" 2>/dev/null || true)
    if [ -n "$id" ]; then
      xcrun notarytool log "$id" --key "$SWITCHBLADE_NOTARY_KEY" --key-id "$SWITCHBLADE_NOTARY_KEY_ID" --issuer "$SWITCHBLADE_NOTARY_ISSUER" || true
    fi
    die "Notarization of $label ended with status '${status:-unknown}'."
  fi
}

codesign --force --timestamp --options runtime --keychain "$SWITCHBLADE_KEYCHAIN" \
  --entitlements "$entitlements" --sign "$SWITCHBLADE_SIGNING_IDENTITY" "$app"
codesign --verify --deep --strict --verbose=2 "$app"

# Notarize the app first so its ticket is stapled inside both the updater zip and the DMG.
/usr/bin/ditto -c -k --sequesterRsrc --keepParent "$app" "$work/notarize.zip"
notarize "$work/notarize.zip" "app"
xcrun stapler staple "$app"
xcrun stapler validate "$app"

rm -f "$out/$zip_name" "$out/$zip_name.sha256" "$out/$dmg_name" "$out/$dmg_name.sha256"
/usr/bin/ditto -c -k --sequesterRsrc --keepParent "$app" "$out/$zip_name"
(cd "$out" && shasum -a 256 "$zip_name" > "$zip_name.sha256")

mkdir "$work/staging"
/usr/bin/ditto "$app" "$work/staging/Switchblade.app"
ln -s /Applications "$work/staging/Applications"
# hdiutil on hosted runners intermittently fails (Resource busy).
for attempt in 1 2 3 4 5; do
  hdiutil create -fs APFS -format ULFO -volname Switchblade -srcfolder "$work/staging" "$out/$dmg_name" && break
  [ "$attempt" -lt 5 ] || die "hdiutil create failed after 5 attempts."
  echo "hdiutil create failed (attempt $attempt); retrying" >&2
  rm -f "$out/$dmg_name"
  sleep 10
done
codesign --force --timestamp --keychain "$SWITCHBLADE_KEYCHAIN" --sign "$SWITCHBLADE_SIGNING_IDENTITY" "$out/$dmg_name"
notarize "$out/$dmg_name" "dmg"
xcrun stapler staple "$out/$dmg_name"
xcrun stapler validate "$out/$dmg_name"
(cd "$out" && shasum -a 256 "$dmg_name" > "$dmg_name.sha256")

ls -l "$out"
