# xref.py CACHE IMAGEPATH STRING... : find the strings (cstrings/CFStrings) in the image and adrp+add/ldr references in its text
import sys,struct,re
src=open('/mnt/c/Users/AJ/AppData/Local/Temp/claude/s/036041041620/scratchpad/dscdis.py').read().split("code=rd(start,n)")[0]
d,img=sys.argv[1],sys.argv[2]; targets=sys.argv[3:]
sys.argv=['x',d,'0','0']; exec(src)
import glob
f=sorted(glob.glob(d+'/dyld_shared_cache_arm64e'))[0]; h=open(f,'rb').read(0x300)
off,cnt=struct.unpack_from('<II',h,0x1c0); fh=open(f,'rb'); base=None
for i in range(cnt):
    fh.seek(off+i*32); a,m,ino,po,_=struct.unpack('<QQQII',fh.read(32)); fh.seek(po)
    if fh.read(200).split(b'\0')[0].decode()==img: base=a
hdr=rd(base,0x8000); ncmds=struct.unpack_from('<I',hdr,16)[0]; p=32; secs={}
for _ in range(ncmds):
    cmd,sz=struct.unpack_from('<II',hdr,p)
    if cmd==0x19:
        ns=struct.unpack_from('<I',hdr,p+64)[0]
        for j in range(ns):
            q=p+72+j*80; sn=hdr[q:q+16].split(b'\0')[0].decode(); addr,size=struct.unpack_from('<QQ',hdr,q+32); secs[sn]=(addr,size)
    p+=sz
print({k:hex(v[0]) for k,v in secs.items() if k in('__text','__cstring','__cfstring')})
ca,cs=secs['__cstring']; cdata=rd(ca,cs); want={}
for t in targets:
    for m in re.finditer(re.escape(t.encode())+b'\0',cdata):
        if m.start()==0 or cdata[m.start()-1]==0: want[ca+m.start()]=t
# CFStrings pointing to them (ptr at +16, may be chained-fixup encoded: low 36 bits as offset? try both)
if '__cfstring' in secs:
    fa,fs=secs['__cfstring']; fd=rd(fa,fs)
    for i in range(0,fs,32):
        ptr=struct.unpack_from('<Q',fd,i+16)[0]; v=ptr&0xfffffffff
        for cand in (ptr, v, v+0x180000000):
            if cand in want: want[fa+i]='CF:'+want[cand]
print({hex(k):v for k,v in want.items()})
ta,ts=secs['__text']; td=rd(ta,ts)
for i in range(0,ts-4,4):
    w=struct.unpack_from('<I',td,i)[0]
    if (w&0x9f000000)!=0x90000000: continue
    pc=ta+i; immlo=(w>>29)&3; immhi=(w>>5)&0x7ffff; imm=(immhi<<2)|immlo
    if imm&(1<<20): imm-=1<<21
    pg=(pc&~0xfff)+(imm<<12); rd_=w&31
    for k in range(1,4):
        w2=struct.unpack_from('<I',td,i+4*k)[0]
        if (w2&0xffc00000)==0x91000000 and ((w2>>5)&31)==rd_:
            t=pg+((w2>>10)&0xfff)
            if t in want: print(hex(pc),want[t])
            break
