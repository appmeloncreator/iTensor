# blx.py CACHE IMAGE TARGET...: BL/B calls to the targets within the image's __text
import sys,struct
src=open('/mnt/c/Users/AJ/AppData/Local/Temp/claude/s/036041041620/scratchpad/xref.py').read().split("ca,cs=secs['__cstring']")[0]
args=sys.argv[3:]; sys.argv=sys.argv[:3]; exec(src)
tg={int(t,16) for t in args}
ta,ts=secs['__text']; td=rd(ta,ts)
for i in range(0,ts,4):
    w=struct.unpack_from('<I',td,i)[0]
    if (w&0x7c000000)==0x14000000:
        imm=w&0x3ffffff
        if imm&(1<<25): imm-=1<<26
        t=ta+i+imm*4
        if t in tg: print(hex(ta+i),'->',hex(t),'bl' if w>>31 else 'b')
