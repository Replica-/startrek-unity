import struct
import numpy as np
def read3dv(fn):
    d = open(fn, 'rb').read()
    img = d[30:]
    n, tab = struct.unpack_from('<iI', img, 4)
    parts = []
    for i in range(abs(n)):
        e = struct.unpack_from('<11I', img, tab + 0x2c * i)
        nv, npoly = e[0], e[1]
        V = np.array([struct.unpack_from('<3f', img, e[3] + 12 * k) for k in range(nv)])
        UV = np.array([struct.unpack_from('<2I', img, e[4] + 8 * k) for k in range(nv)]) / 65536.0
        P = np.array([struct.unpack_from('<4H', img, e[7] + 8 * k) for k in range(npoly)])
        parts.append(dict(V=V, UV=UV, P=P, e=e))
    return img[:tab], parts
if __name__ == '__main__':
    import sys
    h, parts = read3dv(sys.argv[1])
    allv = np.vstack([p['V'] for p in parts])
    print('bbox', allv.min(0).round(0), allv.max(0).round(0))
    for i, p in enumerate(parts):
        print(i, len(p['V']), len(p['P']), p['V'].min(0).round(0), p['V'].max(0).round(0), 'mats', sorted(set(p['P'][:, 0].tolist())), 'uv', p['UV'].min(0).round(2), p['UV'].max(0).round(2))
