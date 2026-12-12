set -eo pipefail
export PATH=~/hk/hostdeps/bin:$PATH
export DARWIN_SDK=~/hk/sdks/iPhoneOS16.5.sdk
export IOS=~/hk/ios27
cd ~/hk/hakios-xnu-kernel
step() { echo; echo "===== $* ($(date +%T))"; }


step pacstrip the shared cache
[ -x arch/arm64/tools/pacstrip ] || cc -O2 -o arch/arm64/tools/pacstrip arch/arm64/tools/pacstrip.c -lcrypto
mkdir -p $IOS/dyld-strip
[ -f $IOS/dyld-strip/dyld_shared_cache_arm64e ] || arch/arm64/tools/pacstrip cache $IOS/dyld-strip $IOS/dyld/dyld_shared_cache_arm64e{,.[0-9]*} 2>&1 | tail -5

step fips26
python3 darwin/tools/fips26.py $IOS/dyld-strip \
    AE2C707EB9149A03BA76C9B332CA5C2FBF758191271C221E28EACA40D8065C18 \
    F0BBB5196E13FC74FEF80014965B915B0882AD557535BCAA07E34BA4959771D1 2>&1 | tail -5

step inj26
bash darwin/userland/inj26.sh 2>&1 | tail -15

step root26-darwin
bash darwin/userland/root26-darwin.sh 2>&1 | tail -15

step mkimage26
LAUNCHDAEMONS=$IOS/jobs26 WORK=$IOS/image-tree-prune \
    python3 darwin/tools/mkimage26.py --prune $IOS/system27.apfs 2>&1 | tail -15

step done
ls -la $IOS/*.apfs
