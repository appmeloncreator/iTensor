import glob, hashlib, struct, sys
raw, d = sys.argv[1], sys.argv[2]
BS = 4096
img = bytearray()
for p in sorted(glob.glob(d + '/system27.*.simg')):
    f = open(p, 'rb')
    magic, maj, mi, fh, ch, bs, nb, nc, _ = struct.unpack('<IHHHHIIII', f.read(28))
    assert magic == 0xED26FF3A and bs == BS
    if not img:
        img = bytearray(nb * BS)
    pos = 0
    for _ in range(nc):
        kind, _, blocks, total = struct.unpack('<HHII', f.read(12))
        body = f.read(total - 12)
        if kind == 0xCAC1:
            assert len(body) == blocks * BS
            img[pos * BS:(pos + blocks) * BS] = body
        elif kind == 0xCAC2:
            img[pos * BS:(pos + blocks) * BS] = body * (blocks * BS // 4)
        pos += blocks
    assert pos == nb, (p, pos, nb)
a = hashlib.sha256(img).hexdigest()
b = hashlib.sha256(open(raw, 'rb').read()).hexdigest()
print(a == b, a)
