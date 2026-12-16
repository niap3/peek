#!/usr/bin/env bash
# Builds mac/Peek.app as a standalone native macOS 13+ app bundle using swiftc
# (Apple Command Line Tools; no Xcode project required).
# Pass --universal to build a fat arm64 + x86_64 binary.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
APP="$HERE/Peek.app"
UNIVERSAL=0
if [ "${1:-}" = "--universal" ]; then
  UNIVERSAL=1
fi

rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"

cp "$HERE/Info.plist" "$APP/Contents/Info.plist"
if [ -f "$ROOT/assets/peek.icns" ]; then
  cp "$ROOT/assets/peek.icns" "$APP/Contents/Resources/AppIcon.icns"
elif [ -f "$ROOT/assets/icon.png" ] && command -v sips >/dev/null && command -v iconutil >/dev/null; then
  ICONSET="$(mktemp -d)/AppIcon.iconset"
  mkdir -p "$ICONSET"
  for s in 16 32 128 256 512; do
    sips -z $s $s "$ROOT/assets/icon.png" --out "$ICONSET/icon_${s}x${s}.png" >/dev/null
    s2=$((s * 2))
    sips -z $s2 $s2 "$ROOT/assets/icon.png" --out "$ICONSET/icon_${s}x${s}@2x.png" >/dev/null
  done
  iconutil -c icns "$ICONSET" -o "$APP/Contents/Resources/AppIcon.icns"
  rm -rf "$(dirname "$ICONSET")"
fi

FRAMEWORKS=(
  -framework AppKit
  -framework AVFoundation
  -framework Carbon
  -framework CoreGraphics
  -framework CoreMedia
  -framework QuartzCore
  -framework ScreenCaptureKit
)

if [ "$UNIVERSAL" -eq 1 ]; then
  TMPDIR_BIN="$(mktemp -d)"
  swiftc -O -whole-module-optimization -target arm64-apple-macos13.0 "${FRAMEWORKS[@]}" -o "$TMPDIR_BIN/Peek-arm64" "$HERE/main.swift"
  swiftc -O -whole-module-optimization -target x86_64-apple-macos13.0 "${FRAMEWORKS[@]}" -o "$TMPDIR_BIN/Peek-x86_64" "$HERE/main.swift"
  lipo -create "$TMPDIR_BIN/Peek-arm64" "$TMPDIR_BIN/Peek-x86_64" -output "$APP/Contents/MacOS/Peek"
  rm -rf "$TMPDIR_BIN"
else
  swiftc -O -whole-module-optimization -target "$(uname -m)-apple-macos13.0" "${FRAMEWORKS[@]}" -o "$APP/Contents/MacOS/Peek" "$HERE/main.swift"
fi

codesign --force --deep --sign - "$APP" 2>/dev/null || true
echo "Built $APP"
