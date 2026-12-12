import sys
src=open('/mnt/c/Users/AJ/AppData/Local/Temp/claude/s/036041041620/scratchpad/dscdis.py').read().split("code=rd(start,n)")[0]
d=sys.argv[1]; stubs=sys.argv[2:]
sys.argv=['x',d,'0','0']; exec(src)
import struct
def adrp(i,pc):
    immlo=(i>>29)&3; immhi=(i>>5)&0x7ffff; imm=(immhi<<2)|immlo
    if imm&(1<<20): imm-=1<<21
    return (pc&~0xfff)+(imm<<12)
for t in stubs:
    a=int(t,16); w=struct.unpack('<2I',rd(a,8))
    s=adrp(w[0],a)+((w[1]>>10)&0xfff)
    print(t,cstr(s))
