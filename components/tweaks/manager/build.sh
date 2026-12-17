#!/bin/bash
# The package org.hakios.tweaks: iOS 27's uicache, a restart in place of sbreload, and the Tweaks application.
# build.sh OUT.deb ; LDID: a ldid that writes version-1 DER entitlements (Procursus' 2.1.5 or later), or else
# postinst signs with the phone's own.
set -e
HERE=$(cd "$(dirname "$(readlink -f "$0")")" && pwd); OUT=$(readlink -f "$1"); T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
. "${IOS_REPO:-$HOME/hk/hakios-xnu-kernel}/darwin/userland/env.sh" > /dev/null 2>&1
L=${HOSTLDID:-$HOME/hk/hostdeps/bin/ldid}; P=$T/p/var/jb; A=$P/Applications/Tweaks.app; E=$P/usr/share/hakios-tweaks
mkdir -p "$A" "$E" "$P/usr/libexec/hakios" "$T/p/DEBIAN"
cc() { $DYN -Wno-undeclared-selector "$@"; }
cc -fobjc-arc -framework Foundation -framework Security -lobjc -o "$P/usr/libexec/hakios/uicache" "$HERE/uicache.m"
cc -fobjc-arc -framework Foundation -framework UIKit -framework CoreGraphics -F"$DARWIN_SDK/System/Library/PrivateFrameworks" -framework Preferences -lobjc -o "$A/Tweaks" "$HERE/tweaks_app.m"
cc -o "$A/tweakctl" "$HERE/tweakctl.c"
for f in "$P/usr/libexec/hakios/uicache" "$A/Tweaks" "$A/tweakctl"; do pac_strip "$f"; "$L" -S "$f"; done
printf '#!/var/jb/bin/sh\n# SpringBoard and backboardd cannot be restarted by themselves on this port (the screen stays black): the system is.\nexec /hakios/bin/hkreboot normal\n' > "$P/usr/libexec/hakios/sbreload"
cp "$HERE/uicache.ent" "$HERE/tweaks_app.ent" "$E/"
python3 "$HERE/icon.py" "$A"
cat > "$A/Info.plist" <<'P'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleIdentifier</key><string>org.hakios.tweaks</string>
<key>CFBundleExecutable</key><string>Tweaks</string>
<key>CFBundleName</key><string>Tweaks</string>
<key>CFBundleDisplayName</key><string>Tweaks</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
<key>CFBundleShortVersionString</key><string>1.0</string>
<key>CFBundleVersion</key><string>1</string>
<key>CFBundleSupportedPlatforms</key><array><string>iPhoneOS</string></array>
<key>CFBundleIcons</key><dict><key>CFBundlePrimaryIcon</key><dict><key>CFBundleIconFiles</key><array><string>AppIcon60x60</string></array></dict></dict>
<key>LSRequiresIPhoneOS</key><true/>
<key>MinimumOSVersion</key><string>16.0</string>
<key>DTPlatformName</key><string>iphoneos</string>
<key>UIDeviceFamily</key><array><integer>1</integer></array>
<key>UILaunchScreen</key><dict/>
<key>UIRequiredDeviceCapabilities</key><array><string>arm64</string></array>
<key>UISupportedInterfaceOrientations</key><array><string>UIInterfaceOrientationPortrait</string></array>
</dict></plist>
P
cat > "$T/p/DEBIAN/control" <<'P'
Package: org.hakios.tweaks
Name: Tweaks
Version: 1.2
Architecture: iphoneos-arm64
Section: System
Maintainer: HakiOS
Depends: uikittools, ldid
Description: Installed apps on the Home Screen, tweak settings and switches for HakiOS on iOS 27
P
cat > "$T/p/DEBIAN/preinst" <<'P'
#!/var/jb/bin/sh
set -e
for f in uicache sbreload; do
	dpkg-divert --quiet --package org.hakios.tweaks --divert /var/jb/usr/bin/$f.procursus --rename --add /var/jb/usr/bin/$f
done
P
cat > "$T/p/DEBIAN/postinst" <<'P'
#!/var/jb/bin/sh
set -e
H=/var/jb/usr/libexec/hakios; E=/var/jb/usr/share/hakios-tweaks; A=/var/jb/Applications/Tweaks.app
ldid -S$E/uicache.ent $H/uicache
ldid -S$E/tweaks_app.ent $A/Tweaks
chmod 755 $H/uicache $H/sbreload
chown 0:0 $A/tweakctl; chmod 4755 $A/tweakctl
for f in uicache sbreload; do ln -sf ../libexec/hakios/$f /var/jb/usr/bin/$f; done
/var/jb/usr/bin/uicache -a || true
P
cat > "$T/p/DEBIAN/postrm" <<'P'
#!/var/jb/bin/sh
set -e
[ "$1" = remove ] || exit 0
for f in uicache sbreload; do
	rm -f /var/jb/usr/bin/$f
	dpkg-divert --quiet --package org.hakios.tweaks --rename --remove /var/jb/usr/bin/$f
done
P
cat > "$T/p/DEBIAN/prerm" <<'P'
#!/var/jb/bin/sh
[ "$1" = remove ] && /var/jb/usr/bin/uicache -u /var/jb/Applications/Tweaks.app
exit 0
P
chmod 755 "$T"/p/DEBIAN/p* "$P/usr/libexec/hakios/"* "$A/Tweaks"; chmod 4755 "$A/tweakctl"
dpkg-deb --root-owner-group -Zxz -b "$T/p" "$OUT"
