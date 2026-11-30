# Building from Source — NFS: Porsche Unleashed (iOS & iPadOS)

## 1. Prerequisites (macOS)

- Apple Silicon or Intel Mac with **Xcode** (iOS SDK) and Command Line Tools installed.
- Homebrew packages:

```bash
brew install gh python sdl3 capstone
```

## 2. Clone Repositories Using GitHub CLI (`gh`)

```bash
gh repo clone Wahadinho/NFS-Porsche-Unleashed-Native-iOS-Port
cd NFS-Porsche-Unleashed-Native-iOS-Port
gh repo clone libsdl-org/SDL /tmp/SDL -- --depth 1 --branch release-3.4.20
```

## 3. Generate Static Recompilation C Sources

1. Place your retail PC game files inside `Game/` (`Porsche.exe`, `nfs5.exe`, `NFS5.dll`, `Drivers/`, `FEData/`, `GameData/`, `SaveData/`).
2. Set up the Python environment and run the lifter pipeline:

```bash
python3 -m venv tools/venv
tools/venv/bin/pip install pefile capstone
./recomp/build.sh
rm -rf build/obj_nfs5 && cp -R build/obj build/obj_nfs5
cat << 'EOF' > build/obj_nfs5/patch_check.c
#include <stdint.h>
const uint8_t NFS5_PATCH_BLOB[1] = {0};
const unsigned NFS5_PATCH_BLOB_SIZE = 0;
EOF
clang -O2 -c build/obj_nfs5/patch_check.c -o build/obj_nfs5/patch_check.o
./recomp/build_nfs5.sh
```

## 4. Build SDL3 for iOS (`iphoneos`)

```bash
mkdir -p build/ios
xcodebuild archive \
  -project /tmp/SDL/Xcode/SDL/SDL.xcodeproj \
  -scheme SDL3 \
  -configuration Release \
  -destination "generic/platform=iOS" \
  -archivePath /tmp/SDL/build/SDL3-iOS.xcarchive \
  SKIP_INSTALL=NO BUILD_LIBRARY_FOR_DISTRIBUTION=YES IPHONEOS_DEPLOYMENT_TARGET=15.0
cp -R /tmp/SDL/build/SDL3-iOS.xcarchive/Products/Library/Frameworks/SDL3.framework build/ios/
```

## 5. Compile & Package Lite and Full `.ipa` Archives

```bash
chmod +x build_ios.sh
./build_ios.sh
```

Outputs in `build/ios/`:
- `NFSPorsche_iOS_Lite.ipa` (~12 MB — copy `Game/` to `Files -> NFS: PU -> game`)
- `NFSPorsche_iOS_Full.ipa` (~200 MB — self-contained bundle)
