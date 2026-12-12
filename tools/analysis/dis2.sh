S=/mnt/c/Users/AJ/AppData/Local/Temp/claude/s/036041041620/scratchpad; D=~/hk/ios27/dyld
for a in "$@"; do echo "==== $a"; python3 $S/dscdis.py $D ${a%:*} ${a#*:}; done
