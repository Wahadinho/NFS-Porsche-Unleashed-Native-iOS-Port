#!/bin/sh
# Package build/nfspu as "NFS Porsche.app" (in build/).
#   make_app.sh               the bundle links to the game folder (Resources/game -> NFS PU/...)
#   make_app.sh --metal       "NFS Porsche (Metal).app": the same, rendering with Metal (NFS_RENDERER=metal)
#   make_app.sh --standalone  the game files are copied inside: one self-contained app to move to
#                             another Mac (Apple silicon). Saves then live in
#                             ~/Library/Application Support/NFS Porsche (seeded from the bundled SaveData).
# The game files are EA's: an app with them inside is for personal use only, never distribute it.
set -e
cd "$(dirname "$0")/../.."
STANDALONE=0; METAL=0
for a in "$@"; do case "$a" in --standalone) STANDALONE=1;; --metal) METAL=1;; esac; done
NAME="NFS Porsche"; ID=local.nfspu.native; ENV=""
if [ $METAL = 1 ]; then
  NAME="NFS Porsche (Metal)"; ID=local.nfspu.native.metal
  ENV="<key>LSEnvironment</key><dict><key>NFS_RENDERER</key><string>metal</string></dict>"
fi
APP="build/$NAME.app"
GAME="$(cd "NFS PU/Need For Speed - Porsche Unleashed" && pwd)"
rm -rf "$APP"; mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources" "$APP/Contents/Frameworks"
cp build/nfspu "$APP/Contents/MacOS/nfspu"
SDL="$(brew --prefix sdl3)/lib/libSDL3.0.dylib"
cp "$SDL" "$APP/Contents/Frameworks/"
install_name_tool -change "$SDL" @rpath/libSDL3.0.dylib "$APP/Contents/MacOS/nfspu"
install_name_tool -add_rpath @executable_path/../Frameworks "$APP/Contents/MacOS/nfspu" 2>/dev/null || true
install_name_tool -id @rpath/libSDL3.0.dylib "$APP/Contents/Frameworks/libSDL3.0.dylib"
if [ $STANDALONE = 1 ]; then
  ditto "$GAME" "$APP/Contents/Resources/game"
else
  ln -s "$GAME" "$APP/Contents/Resources/game"
fi
# icon
ICONSET=build/AppIcon.iconset; rm -rf "$ICONSET"; mkdir -p "$ICONSET"
# your own picture (build/icon_source/icon.png, square) wins over the generated tachometer
SRC=build/icon_source/icon.png
if [ ! -f "$SRC" ]; then [ -f build/icon_1024.png ] || tools/venv/bin/python tools/app/make_icon.py build/icon_1024.png; SRC=build/icon_1024.png; fi
for s in 16 32 128 256 512; do
  sips -z $s $s "$SRC" --out "$ICONSET/icon_${s}x${s}.png" >/dev/null
  d=$((s * 2)); sips -z $d $d "$SRC" --out "$ICONSET/icon_${s}x${s}@2x.png" >/dev/null
done
iconutil -c icns "$ICONSET" -o "$APP/Contents/Resources/AppIcon.icns"
cat > "$APP/Contents/Info.plist" <<P
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleName</key><string>$NAME</string>
  <key>CFBundleDisplayName</key><string>$NAME</string>
  <key>CFBundleIdentifier</key><string>$ID</string>
  $ENV
  <key>CFBundleExecutable</key><string>nfspu</string>
  <key>CFBundleIconFile</key><string>AppIcon</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>0.7</string>
  <key>CFBundleVersion</key><string>$(git rev-parse --short HEAD)</string>
  <key>LSMinimumSystemVersion</key><string>14.0</string>
  <key>NSHighResolutionCapable</key><true/>
  <key>LSApplicationCategoryType</key><string>public.app-category.racing-games</string>
  <key>GCSupportsControllerUserInteraction</key><true/>
</dict></plist>
P
codesign --force --deep --sign - "$APP" >/dev/null 2>&1 || true
echo "built $APP ($(du -sh "$APP" | cut -f1))"
