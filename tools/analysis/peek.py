#!/usr/bin/env python3
"""Symbolize addresses in a split dyld shared cache (iOS 16+ layout), exported and local-in-table symbols.

    dsc_sym.py CACHE_DIR [--anchor SYMBOL=ADDR] ADDR...

With --anchor, the slide is ADDR minus the unslid address of SYMBOL (e.g. __pthread_kill=0x247e741f4)."""
import glob, os, struct, sys, bisect

d = sys.argv[1]
args = sys.argv[2:]
anchor = None
if args and args[0] == '--anchor':
    anchor = args[1]
    args = args[2:]

files = sorted(glob.glob(os.path.join(d, 'dyld_shared_cache_arm64e*')))
files = [f for f in files if not f.endswith('.map') and not f.endswith('.symbols') and not f.endswith('.atlas')]
maps = []  # (vmaddr, size, fh, fileoff)
handles = {}
main = None
for f in files:
    fh = open(f, 'rb')
    hdr = fh.read(0x200)
    if not hdr.startswith(b'dyld_v1'):
        continue
    handles[f] = fh
    moff, mcnt = struct.unpack_from('<II', hdr, 16)
    fh.seek(moff)
    for i in range(mcnt):
        addr, size, foff, _mx, _ip = struct.unpack('<QQQII', fh.read(32))
        maps.append((addr, size, fh, foff))
    if os.path.basename(f) == 'dyld_shared_cache_arm64e':
        main = (fh, hdr)
maps.sort(key=lambda m: m[0])
starts = [m[0] for m in maps]


def read(addr, n):
    i = bisect.bisect_right(starts, addr) - 1
    if i < 0:
        return None
    a, size, fh, foff = maps[i]
    if addr >= a + size:
        return None
    fh.seek(foff + addr - a)
    return fh.read(n)



import string
for a in args:
    addr=int(a,16); b=read(addr,64)
    print(hex(addr), b.hex())
    for i in range(0,48,8):
        p=struct.unpack_from('<Q',b,i)[0] & 0xfffffffff
        c=read(p,80) if p>0x180000000 else None
        if c: print('  +%d -> %x %r'%(i,p,c[:80]))
