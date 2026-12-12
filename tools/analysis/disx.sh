# disx.sh ADDR LEN: disassemble with bl targets resolved to selector-stub names
S=/mnt/c/Users/AJ/AppData/Local/Temp/claude/s/036041041620/scratchpad; D=~/hk/ios27/dyld
python3 $S/dscdis.py $D $1 $2 > /tmp/dx.txt
T=$(grep -oE ' bl #-?[0-9]+' /tmp/dx.txt | wc -l)
python3 - <<'PY'
import re,subprocess
L=open('/tmp/dx.txt').read().splitlines(); tg={}
for l in L:
    m=re.match(r'([0-9a-f]+): b?l? ?.*?\b(bl|b) #(-?\d+)',l)
    if m: tg[l]=int(m.group(1),16)+int(m.group(3))
ts=sorted(set(tg.values()))
out=subprocess.run(['python3','/mnt/c/Users/AJ/AppData/Local/Temp/claude/s/036041041620/scratchpad/stub2.py','/home/melono/hk/ios27/dyld']+['%x'%t for t in ts],capture_output=True,text=True).stdout
nm={}
for o in out.splitlines():
    p=o.split(' ',1)
    if len(p)==2 and p[1].strip(): nm[int(p[0],16)]=p[1].strip()
for l in L:
    print(l+('   ; '+nm[tg[l]] if l in tg and tg[l] in nm else ''))
PY
