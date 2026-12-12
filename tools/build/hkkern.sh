cd ~/hk/hakios-xnu-kernel
export C_INCLUDE_PATH=$HOME/hk/hostdeps/root/usr/include LIBRARY_PATH=$HOME/hk/hostdeps/root/usr/lib/x86_64-linux-gnu
export XNU_CLANG_DIR=/usr/lib/llvm-20/bin DARWIN_SDK=$HOME/hk/sdks/iPhoneOS16.5.sdk
time kernel/build.sh > ~/hk/kernel-build.log 2>&1
echo "exit $?"
tail -25 ~/hk/kernel-build.log
find .. -maxdepth 6 -path '*BUILD/obj*' -name 'mach.development*' -newer ~/hk/sdks 2>/dev/null | head
