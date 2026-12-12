import struct, sys, glob
d=sys.argv[1]; want=sys.argv[2:]
f=[x for x in glob.glob(d+'/dyld_shared_cache_arm64e*.symbols')][0]
fh=open(f,'rb'); h=fh.read(0x200)
off,size=struct.unpack_from('<QQ',h,0x48)
fh.seek(off); info=fh.read(24)
nlo,nlc,so,ss,eo,ec=struct.unpack('<6I',info)
fh.seek(off+nlo); nl=fh.read(16*nlc)
fh.seek(off+so); st=fh.read(ss)
for i in range(nlc):
    sx,t,sec,desc,v=struct.unpack_from('<IBBHQ',nl,16*i)
    e=st.find(b'\0',sx); n=st[sx:e].decode('latin-1')
    if any(w in n for w in want): print(hex(v),t,n)
