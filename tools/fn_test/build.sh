set -e
export DARWIN_SDK=$HOME/hk/sdks/iPhoneOS16.5.sdk; source ~/hk/hakios-xnu-kernel/darwin/userland/env.sh
D=/mnt/c/Users/AJ/AppData/Local/Temp/claude/s/036041041620/scratchpad/fntest
$DYN -fobjc-arc -framework Foundation -framework Metal -o $D/fn_test $D/fn_test.m
pac_strip $D/fn_test
ls -la $D/fn_test
