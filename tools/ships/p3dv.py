import struct, sys
fn = sys.argv[1]
d = open(fn, 'rb').read()
size, ver, a, b = struct.unpack_from('<IHHH', d, 0)
print('size', size, 'ver', hex(ver), a, b, 'name', d[10:30])
img = d[30:]
print('image len', len(img), 'size field', size)
z, n, tab = struct.unpack_from('<iiI', img, 0)
print('hdr', z, n, hex(tab), [hex(x) for x in struct.unpack_from('<10I', img, 0)])
cnt = abs(n)
ents = []
for i in range(cnt):
    e = struct.unpack_from('<11I', img, tab + 0x2c * i)
    ents.append(e)
    print(i, 'counts', e[:3], 'ptrs', [hex(x) for x in e[3:]])
if len(sys.argv) > 2:
    i = int(sys.argv[2]); e = ents[i]
    nv, npoly, x = e[:3]
    print('verts')
    for k in range(min(nv, 12)):
        print(' ', [round(v, 2) for v in struct.unpack_from('<3f', img, e[3] + 12 * k)])
    print('arr1 raw', [img[e[4] + 10 * k:e[4] + 10 * k + 10].hex() for k in range(min(npoly, 8))])
    print('arr1 raw', e[4], e[7])

if len(sys.argv) > 2:
    nv, npoly = e[0], e[1]
    print('A (e4) per-vertex 8B as 4xu16:', [struct.unpack_from('<4H', img, e[4] + 8 * k) for k in range(min(nv, 6))])
    print('B (e7) per-poly 8B as 4xu16:', [struct.unpack_from('<4H', img, e[7] + 8 * k) for k in range(min(npoly, 8))])
    print('B as 2xu32:', [struct.unpack_from('<2I', img, e[7] + 8 * k) for k in range(min(npoly, 4))])
    print('E (e10) per-poly 4B:', [img[e[10] + 4 * k:e[10] + 4 * k + 4].hex() for k in range(min(npoly, 8))])
    print('normals:', [[round(v, 2) for v in struct.unpack_from('<3f', img, e[8] + 12 * k)] for k in range(3)])
    print('pnormals:', [[round(v, 2) for v in struct.unpack_from('<3f', img, e[9] + 12 * k)] for k in range(3)])
