#!/usr/bin/env python3
"""Make a static arm64 Mach-O executable of one that lld linked as a dyld one (lld ignores -static).

For programs built -static -nostdlib with -no_pie -no_fixup_chains (no imports; pointers written as their
unslid addresses, so nothing has to be fixed up when it is not slid): LC_LOAD_DYLINKER is dropped, LC_MAIN
becomes LC_UNIXTHREAD (pc = the entry point), and MH_DYLDLINK and MH_PIE are cleared, as Apple's ld64 -static
writes it. Refuses a program with imports or with chained fixups.  usage: machostatic.py FILE"""
import struct
import sys

LC_SEGMENT_64, LC_MAIN, LC_LOAD_DYLINKER, LC_UNIXTHREAD = 0x19, 0x80000028, 0xE, 0x5
LC_DYLD_CHAINED_FIXUPS, LC_LOAD_DYLIB, LC_DYLD_INFO_ONLY = 0x80000034, 0xC, 0x80000022
MH_DYLDLINK, MH_PIE = 0x4, 0x200000

path = sys.argv[1]
d = bytearray(open(path, 'rb').read())
magic, cpu, sub, ftype, ncmds, sizeofcmds, flags, _ = struct.unpack_from('<IiiIIIII', d, 0)
assert magic == 0xFEEDFACF and cpu == 0x0100000C and ftype == 2, 'not an arm64 executable'
cmds, off, text_vmaddr, entry, first_data = [], 32, None, None, None
for _ in range(ncmds):
    cmd, size = struct.unpack_from('<II', d, off)
    body = bytes(d[off:off + size])
    if cmd in (LC_DYLD_CHAINED_FIXUPS, LC_LOAD_DYLIB):
        sys.exit(f'machostatic: {path}: has chained fixups or imports (link it -no_fixup_chains, without libraries)')
    if cmd == LC_SEGMENT_64:
        name = body[8:24].rstrip(b'\0')
        vmaddr, vmsize, fileoff = struct.unpack_from('<QQQ', body, 24)
        if name == b'__TEXT':
            text_vmaddr = vmaddr
        nsects = struct.unpack_from('<I', body, 64)[0]
        for i in range(nsects):
            s = 72 + i * 80
            soff = struct.unpack_from('<I', body, s + 48)[0]
            if soff and (first_data is None or soff < first_data):
                first_data = soff
    if cmd == LC_MAIN:
        entry = struct.unpack_from('<Q', body, 8)[0]
    if cmd == LC_DYLD_INFO_ONLY:
        # rebases, binds: a static program has no binds; rebases only matter when slid, and it is not slid
        bind_size = struct.unpack_from('<I', body, 20)[0]
        if bind_size:
            sys.exit(f'machostatic: {path}: has binds')
    if cmd not in (LC_LOAD_DYLINKER, LC_MAIN):
        cmds.append(body)
    off += size
if entry is None and not (flags & MH_DYLDLINK):
    print(f'machostatic: {path}: already static'); sys.exit(0)
assert text_vmaddr is not None and entry is not None, 'no __TEXT or no LC_MAIN'
# LC_UNIXTHREAD: flavor ARM_THREAD_STATE64 (6), count 68: x0..x28, fp, lr, sp, pc, cpsr, pad
state = [0] * 33
state[32] = text_vmaddr + entry          # pc
thread = struct.pack('<IIII', LC_UNIXTHREAD, 16 + 68 * 4, 6, 68) + struct.pack('<33Q', *state) + struct.pack('<II', 0, 0)
cmds.append(thread)
blob = b''.join(cmds)
assert 32 + len(blob) <= first_data, 'no room for the load commands'
d[32:32 + sizeofcmds] = bytes(sizeofcmds)
d[32:32 + len(blob)] = blob
struct.pack_into('<IIII', d, 16, len(cmds), len(blob), flags & ~(MH_DYLDLINK | MH_PIE), 0)
open(path, 'wb').write(d)
print(f'machostatic: {path}: static, entry {text_vmaddr + entry:#x}')
