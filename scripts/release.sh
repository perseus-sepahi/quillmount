#!/bin/bash
# Builds the direct-download edition: dist/Quillmount.app signed with the
# Developer ID certificate (hardened runtime, secure timestamp), notarized and
# stapled, then packaged as macOS/Direct/Quillmount.dmg, itself signed,
# notarized and stapled.
#
# Notarization uses the keychain profile "notary" (xcrun notarytool
# store-credentials); no password is read or stored by this script.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
APP="$ROOT/dist/Quillmount.app"
OUT="$ROOT/macOS/Direct"
DMG="$OUT/Quillmount.dmg"
IDENTITY="Developer ID Application: MOHAMMADREZA SEPAHI (ZY74XX7D42)"
PROFILE="${NOTARY_PROFILE:-notary}"
WORK="$ROOT/build/release"

make -C "$ROOT"
"$ROOT/scripts/build-app.sh"
rm -rf "$WORK"; mkdir -p "$WORK" "$OUT"

sign() { codesign --force --options runtime --timestamp --sign "$IDENTITY" "$@"; }
for f in "$APP/Contents/Helpers/"*; do sign "$f"; done
sign "$APP"
codesign --verify --strict --deep --verbose=2 "$APP"

echo "notarizing the app..."
ditto -c -k --keepParent "$APP" "$WORK/Quillmount.zip"
xcrun notarytool submit "$WORK/Quillmount.zip" --keychain-profile "$PROFILE" --wait
xcrun stapler staple "$APP"

echo "building the disk image..."
STAGE="$WORK/dmg"; mkdir -p "$STAGE"
ditto "$APP" "$STAGE/Quillmount.app"
ln -s /Applications "$STAGE/Applications"
rm -f "$DMG"
hdiutil create -volname "Quillmount" -srcfolder "$STAGE" -fs HFS+ -format UDZO -ov "$DMG" >/dev/null
codesign --force --timestamp --sign "$IDENTITY" "$DMG"
xcrun notarytool submit "$DMG" --keychain-profile "$PROFILE" --wait
xcrun stapler staple "$DMG"

spctl -a -vv -t open --context context:primary-signature "$DMG"
spctl -a -vv "$APP"
shasum -a 256 "$DMG" | tee "$OUT/Quillmount.dmg.sha256"
