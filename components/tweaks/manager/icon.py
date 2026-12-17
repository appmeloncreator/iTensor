# the Tweaks icon: three sliders; without any library. icon.py DIRECTORY
import struct, sys, zlib
def icon(n):
    def inside(x, y, cx, cy, hw, r):
        dx = max(abs(x - cx) - hw, 0); return (dx * dx + (y - cy) ** 2) ** .5 - r
    rows = []
    for j in range(n):
        row = bytearray([0])
        for i in range(n):
            x, y = (i + .5) / n, (j + .5) / n
            c = [int(a + (b - a) * y) for a, b in ((88, 46), (96, 52), (230, 170))]
            for cy, k in ((.3, .62), (.5, .36), (.7, .56)):
                for d, col in ((inside(x, y, .5, cy, .27, .022), (190, 196, 255)), (inside(x, y, k, cy, 0, .07), (255, 255, 255))):
                    a = min(max(.5 - d * n, 0), 1); c = [int(p + (q - p) * a) for p, q in zip(c, col)]
            row += bytes(c)
        rows.append(bytes(row))
    def chunk(t, d): return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
    return b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', n, n, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(b''.join(rows), 9)) + chunk(b'IEND', b'')
for s in (2, 3): open('%s/AppIcon60x60@%dx.png' % (sys.argv[1], s), 'wb').write(icon(60 * s))
