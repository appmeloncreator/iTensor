# usage: mkflash.sh PART  -- boot image for Darwin 27.2 with its system image on the flash partition PART
set -e
PART=${1:?partition}
K=~/hk/hakios-xnu-kernel; O=~/hk/out; IOS=~/hk/ios27; mkdir -p $O
cd $K
arch/arm64/boot/build.sh >/dev/null
ls -l arch/arm64/boot/loader.efi
args=$(python3 tools/defconfig.py phone_first | sed 's/ systrace=1//; s/\bmetal=0\b/metal=1/; s/\bcpus=1\b/cpus=7 bootcpu=7/; s/\bbuttons=0\b/buttons=1 buttons_zuma=1/; s/\btouchscreen=0\b/touchscreen=1 touch_zuma=1/; s/\bbacklight=0\b/backlight=2 bl_backend=hook/')
args="$args launchd_unsecure_cache=1 ufs=2 ${WRITES-ufs_write=1 var_store=1} root_apfs=ufs_$PART $(python3 tools/identity.py caiman | head -1)"
echo "boot-args: $args"
printf 'caiman\0' > $O/board.txt
python3 arch/arm64/boot/mkpayload.py -o $O/payload-flash-$PART.bin \
  kernel=$HOME/hk/xnu-12377-hakios/BUILD/obj/mach.development.bcm2837 board=$O/board.txt \
  resident=$IOS/flashboot.apfs ramdisk=$IOS/root26-darwin.apfs --cmdline "$args"
python3 ~/hk/caiman/tools/mkcaiman.py -u ~/hk/u-boot/build-caiman/u-boot.bin -l arch/arm64/boot/loader.efi \
  -p $O/payload-flash-$PART.bin --avbtool ~/cw/caiman-xnu/tools/third_party/avbtool.py -o $O/caiman-hakios-flash-$PART${SUFFIX:-}.img
sha256sum $O/caiman-hakios-flash-$PART${SUFFIX:-}.img
