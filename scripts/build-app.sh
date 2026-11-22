#!/bin/bash
# Builds dist/Quillmount.app: the SwiftUI menu bar app with the engine, the
# ntfsprogs tools and the helper scripts inside, ad-hoc signed.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
APP="$ROOT/dist/Quillmount.app"
TMP="$ROOT/build/app"
rm -rf "$APP" "$TMP"; mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources" "$APP/Contents/Helpers" "$TMP"

swiftc -O -target arm64-apple-macos13.0 -parse-as-library \
	-o "$APP/Contents/MacOS/Quillmount" "$ROOT"/app/Sources/*.swift

# Icon: 1024 px master -> every size macOS wants -> AppIcon.icns
swift "$ROOT/app/Tools/MakeAppIcon.swift" "$TMP/icon-1024.png"
SET="$TMP/AppIcon.iconset"; mkdir -p "$SET"
for s in 16 32 128 256 512; do
	sips -z $s $s "$TMP/icon-1024.png" --out "$SET/icon_${s}x${s}.png" >/dev/null
	sips -z $((s * 2)) $((s * 2)) "$TMP/icon-1024.png" --out "$SET/icon_${s}x${s}@2x.png" >/dev/null
done
iconutil -c icns "$SET" -o "$APP/Contents/Resources/AppIcon.icns"

cp "$ROOT/app/Info.plist" "$APP/Contents/Info.plist"
cp "$ROOT/build/quillmount" "$APP/Contents/Helpers/"
for t in mkntfs ntfsfix ntfslabel ntfsinfo; do cp "$ROOT/vendor/ntfs-3g/ntfsprogs/$t" "$APP/Contents/Helpers/"; done
cp "$ROOT/scripts/install-daemon.sh" "$ROOT/scripts/uninstall-daemon.sh" "$APP/Contents/Resources/"
chmod +x "$APP/Contents/Resources/"*.sh

for f in "$APP/Contents/Helpers/"*; do codesign -s - -f "$f" 2>/dev/null; done
codesign -s - -f --deep "$APP" 2>/dev/null
touch "$APP"
echo "built: $APP"
