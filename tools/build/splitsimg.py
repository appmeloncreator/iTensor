#!/usr/bin/env python3
"""Split a raw image into Android sparse images, each under MAX bytes, that together write the whole raw image.
Each piece covers the full partition size: its own range as RAW (zero blocks as FILL 0), the rest DONT_CARE,
so flashing them one after another to the same partition gives the raw image at offset 0.
usage: splitsimg.py RAW OUTDIR [MAX]"""
import os
import struct
import sys

BS = 4096
raw, out = sys.argv[1], sys.argv[2]
MAX = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0xE000000   # 224 MiB, under the phone's 0xf900000
size = os.path.getsize(raw)
assert size % BS == 0
nblocks = size // BS
os.makedirs(out, exist_ok=True)
ZERO = bytes(BS)
budget = (MAX - 4096) // BS            # blocks of data per piece (headers are tiny)


def chunk_hdr(kind, blocks, total):
    return struct.pack('<HHII', kind, 0, blocks, total)


pieces = []
with open(raw, 'rb') as f:
    start, idx = 0, 0
    while start < nblocks:
        end = min(nblocks, start + budget)
        f.seek(start * BS)
        data = f.read((end - start) * BS)
        chunks = []                     # (kind, blocks, payload)
        if start:
            chunks.append((0xCAC3, start, b''))
        b = 0
        n = end - start
        while b < n:
            z = data[b * BS:(b + 1) * BS] == ZERO
            e = b + 1
            while e < n and (data[e * BS:(e + 1) * BS] == ZERO) == z:
                e += 1
            if z:
                chunks.append((0xCAC2, e - b, struct.pack('<I', 0)))
            else:
                chunks.append((0xCAC1, e - b, data[b * BS:e * BS]))
            b = e
        if end < nblocks:
            chunks.append((0xCAC3, nblocks - end, b''))
        name = os.path.join(out, f'system27.{idx:02d}.simg')
        with open(name, 'wb') as o:
            o.write(struct.pack('<IHHHHIIII', 0xED26FF3A, 1, 0, 28, 12, BS, nblocks, len(chunks), 0))
            for kind, blocks, payload in chunks:
                o.write(chunk_hdr(kind, blocks, 12 + len(payload)))
                o.write(payload)
        pieces.append((name, os.path.getsize(name), start, end))
        start, idx = end, idx + 1
for name, sz, s, e in pieces:
    print(f'{os.path.basename(name)} {sz} bytes, blocks {s}..{e - 1}')
print(f'{len(pieces)} pieces for {nblocks} blocks')
