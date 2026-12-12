set -e
K=~/hk/hakios-xnu-kernel; O=~/hk/out; mkdir -p $O
args=$(python3 $K/tools/defconfig.py phone_first)
echo "boot-args: -v $args"
python3 $K/arch/arm64/boot/mkpayload.py -o $O/payload.bin kernel=$HOME/hk/xnu-12377-hakios/BUILD/obj/mach.development.bcm2837 --cmdline "-v $args"
python3 ~/hk/caiman/tools/mkcaiman.py -u ~/hk/u-boot/build-caiman/u-boot.bin -l $K/arch/arm64/boot/loader.efi -p $O/payload.bin \
  --avbtool ~/cw/caiman-xnu/tools/third_party/avbtool.py -o $O/caiman-hakios-first.img
python3 ~/cw/caiman-xnu/tools/third_party/avbtool.py info_image --image $O/caiman-hakios-first.img | head -8
sha256sum $O/caiman-hakios-first.img
