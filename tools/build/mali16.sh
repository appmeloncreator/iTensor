# GPU acceleration test image: Ken-u's driver (kmali=7: self-tests, then the service) + MaliMetal as HakiosMetal (metal=1)
set -e
S=/mnt/c/Users/AJ/AppData/Local/Temp/claude/s/909500125058/scratchpad
bash $S/hkkern.sh 2>&1 | grep -E "^exit|error:" | head
cd ~/hk/hakios-xnu-kernel
export PATH=~/hk/hostdeps/bin:/usr/lib/llvm-20/bin:$PATH DARWIN_SDK=~/hk/sdks/iPhoneOS16.5.sdk IOS=~/hk/ios27 VAR_SAVE_SECS=900 VAR_SAVE_ONCE= MKAPFS=/usr/sbin/mkapfs BOARD=caiman
bash darwin/userland/root26-darwin.sh 2>&1 | grep -E "rror|Metal plug-in|mkapfs" | tail -6
ls -l ~/hk/ios27/root26-darwin-tree/lib/HakiosMetal.bundle/
WRITES="zbatt=1 hfs_dp=1 ufs_write=1 var_store=1 var_hfs=1 var_save_ms=150000 kmali=7 kmali_delay=0 fb_again=0 fb_queue=1 panel_hz=120 fb_hz=120 usbnet=1 msgbuf=1048576" SUFFIX=-metal bash $S/mkflash-metal.sh userdata 2>&1 | grep -E "boot-args|img"
D="/mnt/c/Users/AJ/AppData/Local/Claude-Data/claude_pzs8sxrjxfjjc/scratch-workspaces/9322b978-c326-4a73-8c6f-8a5aa44d1b98/ca9532c0-6a26-486f-9036-58ebad2cfe31/scratch-2026-12-05-804071/work/flashed"
h=$(sha256sum ~/hk/out/caiman-hakios-flash-userdata-metal.img | cut -c1-8 | tr a-f A-F)
cp ~/hk/out/caiman-hakios-flash-userdata-metal.img "$D/boot_b-gpu-metal-$h.img"; echo "boot_b-gpu-metal-$h.img"
