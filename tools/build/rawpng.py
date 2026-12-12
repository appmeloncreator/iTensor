"""rawpng.py RAW PNG: hkshot's dump (u32 w, u32 h, BGRA rows) to a PNG, standard library only"""
import struct, sys, zlib
b = open(sys.argv[1], 'rb').read()
w, h = struct.unpack_from('<II', b)
px = b[8:8 + w * h * 4]
rows = bytearray()
for y in range(h):
    r = px[y * w * 4:(y + 1) * w * 4]
    rows.append(0)
    for x in range(0, len(r), 4):
        rows += bytes((r[x + 2], r[x + 1], r[x]))
def chunk(t, d):
    return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(bytes(rows), 6)) + chunk(b'IEND', b'')
open(sys.argv[2], 'wb').write(png)
print(f'{sys.argv[2]}: {w}x{h}')
