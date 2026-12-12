import sys,struct
src=open('/mnt/c/Users/AJ/AppData/Local/Temp/claude/s/036041041620/scratchpad/dscdis.py').read().split("code=rd(start,n)")[0]
d=sys.argv[1]; addrs=sys.argv[2:]; sys.argv=['x',d,'0','0']; exec(src)
for a in addrs:
    v=struct.unpack('<Q',rd(int(a,16),8))[0]
    t=v&0xfffffffff
    c=[t, t+0x180000000]
    out=[]
    for x in c:
        b=rd(x,8)
        if b: 
            p=struct.unpack('<Q',b)[0]&0xfffffffff
            out.append('%x -> ptr %x str %r / %r'%(x,p,cstr(p+0x180000000)[:60] if rd(p+0x180000000,1) else '',cstr(p)[:60] if rd(p,1) else ''))
    print(a,hex(v),out)
