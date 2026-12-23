#!/bin/zsh
# Builds dist/Install Game Fixes.app (and a .zip of it): the DoomVK shim (self-tested first), the stub the
# game apps run, and the installer. Needs Xcode's command line tools. Open the app once to install.
set -e
cd "${0:A:h}"
MVK=mvk-1.4.2  # upstream MoltenVK 1.4.2: libMoltenVK.dylib from github.com/KhronosGroup/MoltenVK/releases
[[ -f $MVK/libMoltenVK.dylib ]] || { echo "put MoltenVK 1.4.2's libMoltenVK.dylib (macOS, dynamic) in $MVK/"; exit 1; }
[[ -d Vulkan-Headers ]] || git clone --depth 1 https://github.com/KhronosGroup/Vulkan-Headers
# The shim finds MoltenVK through @rpath = its own folder, so it works next to either MoltenVK.
VERSION=1.8
export MACOSX_DEPLOYMENT_TARGET=13.0  # else clang builds for this Mac's macOS only
FLAGS=(-arch x86_64 -Wall -IVulkan-Headers/include -DREAL_MVK='"@rpath/libMoltenVK.dylib"' -DDOOMVK_VERSION="\"$VERSION\"")
# metalfx.m: MetalFX upscaling (DOOMVK_METALFX=1)
MFX=(metalfx.m -fobjc-arc -framework Metal -framework MetalFX -framework QuartzCore -framework AppKit -framework Foundation)

clang $FLAGS -DDOOMVK_TEST doomvk.c $MFX -o selftest -Wl,-rpath,"$PWD/$MVK"
arch -x86_64 ./selftest | tail -1 && rm selftest

APP="dist/Install Game Fixes.app"
R="$APP/Contents/Resources"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$R"
clang $FLAGS -O2 -dynamiclib doomvk.c $MFX -o "$R/libDoomVK.dylib" -install_name @rpath/libDoomVK.dylib \
  -Wl,-reexport_library,"$MVK/libMoltenVK.dylib" -Wl,-rpath,@loader_path
cp "$MVK/libMoltenVK.dylib" installer/play.zsh doom.env detroit.env "$R/"
clang -O2 -Wall -arch arm64 -arch x86_64 installer/stub.c -o "$R/stub"
for a in arm64 x86_64; do
  swiftc -O -target $a-apple-macos13 installer/Installer.swift -o "dist/installer-$a"
done
"dist/installer-$(uname -m)" --self-test
lipo -create dist/installer-arm64 dist/installer-x86_64 -output "$APP/Contents/MacOS/Install Game Fixes"
rm dist/installer-arm64 dist/installer-x86_64
cat > "$APP/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleName</key><string>Install Game Fixes</string>
  <key>CFBundleIdentifier</key><string>local.doomvk.installer</string>
  <key>CFBundleExecutable</key><string>Install Game Fixes</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>$VERSION</string>
  <key>LSMinimumSystemVersion</key><string>13.0</string>
</dict></plist>
EOF
codesign -s - --force --deep "$APP"
rm -f "dist/Install Game Fixes.zip"
ditto -c -k --keepParent "$APP" "dist/Install Game Fixes.zip"
echo "built $APP"
