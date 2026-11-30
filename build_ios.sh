#!/bin/sh
set -e
cd "$(dirname "$0")"

SDK=$(xcrun --sdk iphoneos --show-sdk-path)
CC="xcrun --sdk iphoneos clang"
ARCH="-arch arm64 -miphoneos-version-min=15.0 -isysroot $SDK -fPIE"
CFLAGS="$ARCH -O2 -frounding-math -ffp-contract=off -Wall -Wno-unused-label -Wno-unused-variable -Wno-unused-function"

echo "== [1/5] Compiling recompiled game C code for iOS arm64 (A12+)..."
rm -rf build/ios/obj_nfs5 build/ios/obj_nfs5dll build/ios/obj_glide build/ios/rt
mkdir -p build/ios/obj_nfs5 build/ios/obj_nfs5dll build/ios/obj_glide build/ios/rt

compile_set() {
  src="$1"; dst="$2"; n=0
  for f in "$src"/*.c; do
    $CC $CFLAGS -c -I recomp/include -I "$src" -o "$dst/$(basename "$f" .c).o" "$f" &
    n=$((n + 1)); [ $((n % 12)) = 0 ] && wait
  done
  wait
}

compile_set build/gen_nfs5 build/ios/obj_nfs5
compile_set build/gen_nfs5dll build/ios/obj_nfs5dll
compile_set build/gen_glide build/ios/obj_glide

echo "== [2/5] Compiling iOS runtime + Liquid Glass Touch Controls..."
for f in runtime/*.c; do
  case "$(basename "$f")" in gl.c|glide_gl.c) continue ;; esac
  $CC $CFLAGS -c -I recomp/include -I runtime -I build/ios/stubs -F build/ios \
      -o "build/ios/rt/$(basename "$f" .c).o" "$f" &
done
for f in runtime/*.m; do
  $CC $ARCH -O2 -fobjc-arc -Wall -Wno-unused-function -Wno-unused-variable -c \
      -I runtime -F build/ios \
      -o "build/ios/rt/$(basename "$f" .m)_m.o" "$f" &
done
wait

echo "== [3/5] Building App Bundle, Icons & Info.plist..."
APP="build/ios/NFS Porsche Unleashed.app"
rm -rf "$APP" && mkdir -p "$APP/Frameworks"

$CC $ARCH -Wl,-pie -o "$APP/NFSPorsche" \
  build/ios/rt/*.o build/ios/obj_nfs5/*.o build/ios/obj_glide/*.o build/ios/obj_nfs5dll/*.o \
  -F build/ios -framework SDL3 \
  -framework Metal -framework QuartzCore -framework Foundation -framework UIKit \
  -framework CoreFoundation -framework CoreText -framework CoreGraphics \
  -framework AudioToolbox -framework CoreAudio -framework AVFoundation \
  -framework GameController -framework CoreHaptics -framework CoreMotion \
  -lobjc -Wl,-rpath,@executable_path/Frameworks

cp -R build/ios/SDL3.framework "$APP/Frameworks/"

if [ -f logo.png ]; then
  sips -z 120 120 logo.png --out "$APP/AppIcon60x60@2x.png" >/dev/null
  sips -z 180 180 logo.png --out "$APP/AppIcon60x60@3x.png" >/dev/null
  sips -z 152 152 logo.png --out "$APP/AppIcon76x76@2x~ipad.png" >/dev/null
  sips -z 167 167 logo.png --out "$APP/AppIcon83.5x83.5@2x~ipad.png" >/dev/null
fi

cat << 'PLIST' > "$APP/Info.plist"
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://apple.com">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key><string>en</string>
    <key>CFBundleExecutable</key><string>NFSPorsche</string>
    <key>CFBundleIdentifier</key><string>://vrkutak.com.nfspu</string>
    <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
    <key>CFBundleName</key><string>NFSPU</string>
    <key>CFBundleDisplayName</key><string>NFS: PU</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>1.0</string>
    <key>CFBundleVersion</key><string>1</string>
    <key>LSRequiresIPhoneOS</key><true/>
    <key>LSApplicationCategoryType</key><string>public.app-category.racing-games</string>
    <key>MinimumOSVersion</key><string>15.0</string>
    <key>UIFileSharingEnabled</key><true/>
    <key>LSSupportsOpeningDocumentsInPlace</key><true/>
    <key>UIStatusBarHidden</key><true/>
    <key>UIViewControllerBasedStatusBarAppearance</key><false/>
    <key>UIRequiresFullScreen</key><true/>
    <key>CFBundleIcons</key><dict><key>CFBundlePrimaryIcon</key><dict><key>CFBundleIconFiles</key><array><string>AppIcon60x60</string></array></dict></dict>
    <key>CFBundleIcons~ipad</key><dict><key>CFBundlePrimaryIcon</key><dict><key>CFBundleIconFiles</key><array><string>AppIcon60x60</string><string>AppIcon76x76</string><string>AppIcon83.5x83.5</string></array></dict></dict>
    <key>UIDeviceFamily</key><array><integer>1</integer><integer>2</integer></array>
    <key>UIRequiredDeviceCapabilities</key><array><string>arm64</string><string>metal</string></array>
    <key>UISupportedInterfaceOrientations</key><array><string>UIInterfaceOrientationLandscapeLeft</string><string>UIInterfaceOrientationLandscapeRight</string></array>
    <key>UISupportedInterfaceOrientations~ipad</key><array><string>UIInterfaceOrientationLandscapeLeft</string><string>UIInterfaceOrientationLandscapeRight</string></array>
</dict>
</plist>
PLIST

echo "== [4/5] Signing & Packaging Lite IPA..."
codesign -f -s - "$APP/Frameworks/SDL3.framework/SDL3"
codesign -f -s - "$APP/Frameworks/SDL3.framework"
codesign -f -s - "$APP/NFSPorsche"
codesign -f -s - "$APP"

rm -rf build/ios/Payload && mkdir -p build/ios/Payload
cp -R "$APP" build/ios/Payload/
(cd build/ios && rm -f NFSPorsche_iOS_Lite.ipa && zip -qry NFSPorsche_iOS_Lite.ipa Payload)

echo "== [5/5] Copying Game Assets (lowercase) & Packaging Full IPA..."
mkdir -p "build/ios/Payload/NFS Porsche Unleashed.app/game"
rsync -a --exclude='*.hlp' --exclude='*.GID' --exclude='*.jpg' --exclude='*.7z' Game/ "build/ios/Payload/NFS Porsche Unleashed.app/game/"
python3 -c '
import os
root = "build/ios/Payload/NFS Porsche Unleashed.app/game"
for dp, dn, fn in os.walk(root, topdown=False):
    for name in fn + dn:
        s = os.path.join(dp, name)
        d = os.path.join(dp, name.lower())
        if s != d: os.rename(s, d)
'
codesign -f -s - "build/ios/Payload/NFS Porsche Unleashed.app"
(cd build/ios && rm -f NFSPorsche_iOS_Full.ipa && zip -qry NFSPorsche_iOS_Full.ipa Payload)
rm -rf build/ios/Payload

ls -lh build/ios/NFSPorsche_iOS_Lite.ipa build/ios/NFSPorsche_iOS_Full.ipa
