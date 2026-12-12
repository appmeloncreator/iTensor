import gzip, struct
d = gzip.open('/usr/share/consolefonts/Lat2-Terminus16.psf.gz').read()
assert d[0] == 0x36 and d[1] == 0x04
mode, h = d[2], d[3]
n = 512 if mode & 1 else 256
glyphs = d[4:4 + n * h]
tab = d[4 + n * h:]
umap = {}
i, g = 0, 0
while g < n and i + 1 < len(tab):
    u = struct.unpack_from('<H', tab, i)[0]; i += 2
    if u == 0xFFFF:
        g += 1; continue
    if u == 0xFFFE:
        continue
    umap.setdefault(u, g)
out = ['/* Terminus 8x16 (Lat2-Terminus16, SIL OFL 1.1), ASCII 32..126: the big-text summary (bigtext.c). Generated. */',
       'static const uint8_t big_font[95][16] = {']
for c in range(32, 127):
    gi = umap.get(c, c)
    row = glyphs[gi * h:(gi + 1) * h]
    out.append('\t{ ' + ', '.join(f'0x{b:02x}' for b in row) + ' },')
out.append('};')
open('/home/melono/hk/hakios-xnu-kernel/arch/arm64/boot/src/big_font.h', 'w').write('\n'.join(out) + '\n')
print('font ok', h)
