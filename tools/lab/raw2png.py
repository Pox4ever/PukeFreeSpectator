import sys, zlib, struct
src, out, w, h, step = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5])
d = open(src, 'rb').read()
ow, oh = w // step, h // step
rows = []
for y in range(oh):
    o = (y * step) * w * 4
    line = d[o:o + w * 4]
    px = bytearray(b'\x00')
    for x in range(ow):
        p = x * step * 4
        px += line[p:p + 3]
    rows.append(bytes(px))
raw = b''.join(rows)
def chunk(t, b): return struct.pack('>I', len(b)) + t + b + struct.pack('>I', zlib.crc32(t + b) & 0xffffffff)
png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', ow, oh, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b'')
open(out, 'wb').write(png)
