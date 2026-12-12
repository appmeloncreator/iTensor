#!/bin/bash
# PanVK for iOS (MaliMetal's build-mesa-ios.sh) linked with chained fixups, then MaliMetal's plug-in named as
# HakiOS's Metal plug-in (HakiosMetal.bundle / HakiosMetalDevice), both made loadable in iOS 27's arm64e processes the
# way darwin/userland/env.sh does it (arm64 + fixup chains, CPU subtype arm64e, pacstrip, ldid). Output in $OBJ.
set -e
M=~/hk/mm; MM=$M/MaliMetal; B=$M/mesa-build
K=~/hk/hakios-xnu-kernel; OBJ=~/hk/ios27/obj
SDK=~/hk/sdks/iPhoneOS16.5.sdk; A=/usr/lib/llvm-20/bin
step=${1:-all}

if [ "$step" = all ] || [ "$step" = mesa ]; then
  sed -e "s|'-Wl,-adhoc_codesign',|'-Wl,-adhoc_codesign', '-Wl,-fixup_chains',|" -e "s|/usr/bin/pkg-config|$M/venv/bin/pkg-config|" $MM/mesa-build/build-mesa-ios.sh > $MM/mesa-build/build-mesa-ios-hakios.sh
  grep -q fixup_chains $MM/mesa-build/build-mesa-ios-hakios.sh
  (cd $MM/mesa-build && J=16 bash $MM/mesa-build/build-mesa-ios-hakios.sh > $B/mesa-ios.log 2>&1); tail -3 $B/mesa-ios.log
  ls -l $B/build/mesa-ios/src/panfrost/vulkan/libvulkan_panfrost.dylib
fi

if [ "$step" = all ] || [ "$step" = plugin ]; then
  BR=$M/bridge-out/target/aarch64-apple-ios/release/libnative_metal_bridge.a
  ICD=$B/build/mesa-ios/src/panfrost/vulkan/libvulkan_panfrost.dylib
  out=$M/plugin-out; rm -rf $out; mkdir -p $out
  $A/clang-20 -target arm64-apple-ios17.0 -isysroot $SDK -O2 -g0 -std=c++17 -fobjc-arc -Wno-deprecated-declarations \
    -Wno-unused-parameter -Wno-unused-variable -Wno-unused-function -Wno-unused-but-set-variable \
    -DNativeMaliMetalDevice=HakiosMetalDevice \
    -I$MM/metal-plugin/frontend -I$M/Mali -bundle -fuse-ld=lld -B$A -Wl,-fixup_chains -Wl,-dead_strip \
    -x objective-c++ $MM/metal-plugin/NativeMaliMetalPlugin.mm $MM/metal-plugin/frontend/NativeBridgeMetalFrontend.mm -x none $BR \
    -lobjc -lc++ -framework Foundation -framework Metal -framework IOSurface -framework ImageIO -framework CoreGraphics \
    -o $out/HakiosMetal 2> >(grep -v "directory not found" >&2)
  cp $ICD $out/libvulkan_panfrost.dylib
  python3 - $out/Info.plist <<'PY'
import plistlib, sys
open(sys.argv[1], 'wb').write(plistlib.dumps(dict(CFBundleIdentifier='com.hakios.MaliMetal', CFBundleExecutable='HakiosMetal',
    CFBundlePackageType='BNDL', CFBundleVersion='1', CFBundleShortVersionString='1', NSPrincipalClass='HakiosMetalDevice',
    MinimumOSVersion='16.0'), fmt=plistlib.FMT_XML))
PY
  # arm64e for iOS 27's processes (env.sh pac_strip with DARWIN_LLD=1), then signed ad hoc
  for f in $out/HakiosMetal $out/libvulkan_panfrost.dylib; do
    python3 -c '
import struct, sys
f = open(sys.argv[1], "r+b"); h = f.read(12)
if struct.unpack("<III", h) == (0xfeedfacf, 0x0100000c, 0):
	f.seek(8); f.write(struct.pack("<I", 0x80000002))' $f
    $K/arch/arm64/tools/pacstrip macho $f $f.strip > /dev/null && mv $f.strip $f
    ~/hk/hostdeps/bin/ldid -S $f
  done
  cp $out/HakiosMetal $OBJ/HakiosMetal; cp $out/libvulkan_panfrost.dylib $OBJ/libvulkan_panfrost.dylib; cp $out/Info.plist $OBJ/HakiosMetal.plist
  ls -l $out; file $out/HakiosMetal | cut -c1-120
fi
