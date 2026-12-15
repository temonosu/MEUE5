#!/bin/sh
# Builds VFXTool.app (double-click / Dock launch) from the GUI binary of a build directory.
# usage: tools/make_macos_app.sh [BUILD_DIR] [OUT_DIR]
#   BUILD_DIR defaults to build, OUT_DIR to BUILD_DIR. The binary is self-contained (recipes and
#   built-in assets are embedded), so the bundle holds just the executable, Info.plist and the icon.
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${1:-"$ROOT/build"}
OUT=${2:-"$BUILD"}
BIN="$BUILD/vfxtool"
ICON_PNG="$ROOT/resources/AppIcon.png"
APP="$OUT/VFXTool.app"

[ "$(uname)" = Darwin ] || { echo "make_macos_app: macOS only" >&2; exit 1; }
[ -x "$BIN" ] || { echo "make_macos_app: $BIN not found; build the GUI first (cmake --build \"$BUILD\" --target vfxtool)" >&2; exit 1; }

VERSION=$("$BIN" --version 2>/dev/null | awk '{print $NF}')
[ -n "$VERSION" ] || VERSION=0.0.0

rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
cp "$BIN" "$APP/Contents/MacOS/vfxtool"

# Icon: 1024 px PNG -> .icns with the system tools (sips, iconutil).
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
SET="$TMP/AppIcon.iconset"
mkdir -p "$SET"
for s in 16 32 128 256 512; do
    sips -z $s $s "$ICON_PNG" --out "$SET/icon_${s}x${s}.png" >/dev/null
    d=$((s * 2))
    sips -z $d $d "$ICON_PNG" --out "$SET/icon_${s}x${s}@2x.png" >/dev/null
done
iconutil -c icns "$SET" -o "$APP/Contents/Resources/AppIcon.icns"

cat > "$APP/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleName</key><string>VFXTool</string>
    <key>CFBundleDisplayName</key><string>VFXTool</string>
    <key>CFBundleIdentifier</key><string>com.vfxtool.app</string>
    <key>CFBundleExecutable</key><string>vfxtool</string>
    <key>CFBundleIconFile</key><string>AppIcon</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>$VERSION</string>
    <key>CFBundleVersion</key><string>$VERSION</string>
    <key>LSMinimumSystemVersion</key><string>12.0</string>
    <key>NSHighResolutionCapable</key><true/>
    <key>NSSupportsAutomaticGraphicsSwitching</key><true/>
</dict>
</plist>
EOF

# Ad-hoc signature so Gatekeeper accepts the locally built bundle on Apple silicon.
codesign --force --deep --sign - "$APP" >/dev/null 2>&1 || true
echo "$APP"
