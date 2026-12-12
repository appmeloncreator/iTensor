#!/usr/bin/env python3
"""Symbolize addresses in a split dyld shared cache (iOS 16+ layout), exported and local-in-table symbols.

    dsc_sym.py CACHE_DIR [--anchor SYMBOL=ADDR] ADDR...

With --anchor, the slide is ADDR minus the unslid address of SYMBOL (e.g. __pthread_kill=0x247e741f4)."""
import glob, os, struct, sys, bisect

d = sys.argv[1]
args = sys.argv[3:]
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


fh, hdr = main
imgoff, imgcnt = struct.unpack_from('<II', hdr, 0x1c0)
if imgcnt == 0:
    imgoff, imgcnt = struct.unpack_from('<II', hdr, 24)
images = []
fh.seek(imgoff)
raw = fh.read(32 * imgcnt)
for i in range(imgcnt):
    addr, _mt, _ino, poff, _pad = struct.unpack_from('<QQQII', raw, 32 * i)
    fh.seek(poff)
    path = fh.read(256).split(b'\0')[0].decode()
    images.append((addr, path))


def segments(mh):
    h = read(mh, 32)
    _magic, _ct, _cs, _ft, ncmds, sizeofcmds, _fl, _r = struct.unpack('<IiiIIIII', h)
    cmds = read(mh + 32, sizeofcmds)
    off = 0
    segs, symtab = {}, None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', cmds, off)
        if cmd == 0x19:
            name = cmds[off + 8:off + 24].split(b'\0')[0].decode()
            vmaddr, vmsize, fileoff = struct.unpack_from('<QQQ', cmds, off + 24)
            segs[name] = (vmaddr, vmsize, fileoff)
        elif cmd == 0x2:
            symtab = struct.unpack_from('<IIII', cmds, off + 8)
        off += size
    return segs, symtab


text_ranges = []
for addr, path in images:
    try:
        segs, _ = segments(addr)
        t = segs.get('__TEXT')
        if t:
            text_ranges.append((t[0], t[0] + t[1], addr, path))
    except Exception:
        pass
text_ranges.sort()
tstarts = [t[0] for t in text_ranges]
symcache = {}


def symbols(mh):
    if mh in symcache:
        return symcache[mh]
    segs, symtab = segments(mh)
    out = []
    if symtab and '__LINKEDIT' in segs:
        le_vm, _le_size, le_foff = segs['__LINKEDIT']
        symoff, nsyms, stroff, strsize = symtab
        nl = read(le_vm + symoff - le_foff, 16 * nsyms) or b''
        strs = read(le_vm + stroff - le_foff, strsize) or b''
        for i in range(len(nl) // 16):
            strx, typ, _sect, _desc, value = struct.unpack_from('<IBBHQ', nl, 16 * i)
            if (typ & 0x0e) == 0x0e and value and not (typ & 0xe0):
                name = strs[strx:strs.find(b'\0', strx)].decode('latin-1')
                out.append((value, name))
    out.sort()
    symcache[mh] = out
    return out



want = sys.argv[2]
for addr, path in images:
    if not path.endswith('/' + want):
        continue
    for v, n in symbols(addr):
        if any(k in n for k in args):
            print('0x%x %s' % (v, n))
