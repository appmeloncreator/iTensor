import glob, os, struct, sys, subprocess, re
d=sys.argv[1]; start=int(sys.argv[2],16); n=int(sys.argv[3],16)
maps=[]
for f in sorted(glob.glob(os.path.join(d,'dyld_shared_cache_arm64e*'))):
    if f.endswith(('.map','.symbols','.atlas')): continue
    fh=open(f,'rb'); hdr=fh.read(0x200)
    if not hdr.startswith(b'dyld_v1'): continue
    moff,mcnt=struct.unpack_from('<II',hdr,16); fh.seek(moff)
    for i in range(mcnt):
        a,s,o,_,_=struct.unpack('<QQQII',fh.read(32)); maps.append((a,s,f,o))
def rd(addr,size):
    for a,s,f,o in maps:
        if a<=addr<a+s:
            with open(f,'rb') as fh: fh.seek(o+addr-a); return fh.read(size)
    return None
def cstr(addr):
    b=rd(addr,300) or b''
    return b.split(b'\0')[0].decode('latin1')
code=rd(start,n)
lines=[]
for i in range(0,len(code),4):
    w=code[i:i+4]
    asm=subprocess.run(['llvm-mc-18','--disassemble','-triple=arm64e','-mattr=+v8.5a,+pauth'],input=' '.join('0x%02x'%x for x in w),capture_output=True,text=True).stdout.strip().splitlines()
    ins=[l.strip() for l in asm if l.strip() and not l.strip().startswith('.')]
    t=ins[0] if ins else '?'
    lines.append('%x: 00 00 00 00 %s'%(start+i,t.replace('\t',' ',1)))
out='\n'.join(lines)
page={}
for line in out.splitlines():
    m=re.match(r'\s*([0-9a-f]+):\s+(?:[0-9a-f]{2} ){4}\s*(\S+)\s*(.*)',line)
    if not m: continue
    pc=int(m.group(1),16); op=m.group(2); args=m.group(3)
    extra=''
    r=re.match(r'(x\d+), #?(0x[0-9a-f]+|\d+)',args)
    if op=='adrp' and r: page[r.group(1)]=int(r.group(2),0) if int(r.group(2),0)>0x100000 else (pc&~0xfff)+(int(r.group(2),0)<<12)
    r2=re.match(r'(x\d+), (x\d+), #(0x[0-9a-f]+|\d+)',args)
    if op=='add' and r2 and r2.group(2) in page:
        t=page[r2.group(2)]+int(r2.group(3),0); s=cstr(t)
        if len(s)>3 and all(32<=ord(c)<127 for c in s[:40]): extra='   ; "%s"'%s[:200]
    print('%x: %s %s%s'%(pc,op,args,extra))
