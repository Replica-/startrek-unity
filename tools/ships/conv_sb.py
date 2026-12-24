"""Convert the Starfleet Academy starbase (starbase.pickle) into this game's STARBASE.3DV + atlas texture.
python conv_sb.py OUTDIR [scale]
Writes OUTDIR/STARBASE.3DV, OUTDIR/STATOP.IMG (a GIF atlas in the game's palette)."""
import math, os, pickle, struct, sys
import numpy as np
from PIL import Image

OUT = sys.argv[1]
SCALE = float(sys.argv[2]) if len(sys.argv) > 2 else 56.0
HERE = os.path.dirname(os.path.abspath(__file__))
PICKLE = 'E:/Development/StarFleetAcademy/models/starbase/starbase.pickle'
ORIG = HERE + '/starbase.3dv'
os.makedirs(OUT, exist_ok=True)
parts = pickle.load(open(PICKLE, 'rb'))

# which parts to keep (the thousands of tiny window polygons are dropped), and their cluster grids
DROP_FLAT_ABOVE = 4000          # flat parts with more polygons than this are left out
ZC = 6.5                        # centre height (SFA units) to subtract


def tx(v):                      # SFA (x, y, z up) -> game (x, y up, z)
    v = np.asarray(v, float)
    return np.stack([v[..., 0], -(v[..., 2] - ZC), v[..., 1]], -1) * SCALE


def txn(n):
    n = np.asarray(n, float)
    return np.stack([n[..., 0], -n[..., 2], n[..., 1]], -1)


meshes = []     # dict(V, N, UV (or None), tris, kind, image or colour)
for p in parts:
    nfaces = len(p['tris'])
    textured = 'image' in p
    if not textured and nfaces > DROP_FLAT_ABOVE:
        continue
    V = tx(np.array(p['verts'])); N = txn(np.array(p['normals']))
    UV = np.array(p['uvs'][0]) if textured and p['uvs'] and len(p['uvs'][0]) else None
    tris = []
    for f in p['tris']:
        for k in range(1, len(f) - 1):
            tris.append((f[0], f[k], f[k + 1]))
    tris = np.array(tris)
    if textured and UV is not None:
        # cluster in UV space: a lathe is a grid in (u, v)
        cu = len(np.unique(np.round(UV[:, 0], 4))); cv = len(np.unique(np.round(UV[:, 1], 4)))
        nu, nv = min(cu, 28), min(cv, 10)
        lu = np.round(UV[:, 0] * nu).astype(int); lv = np.round(UV[:, 1] * nv).astype(int)
        key = lu * 1000 + lv
        dist = (UV[:, 0] * nu - lu) ** 2 + (UV[:, 1] * nv - lv) ** 2
    else:
        # flat parts: cluster by position
        ext = V.max(0) - V.min(0); cell = max(ext.max() / 6.0, 1.0)
        c = np.floor((V - V.min(0)) / cell).astype(int)
        key = c[:, 0] * 1000000 + c[:, 1] * 1000 + c[:, 2]
    uk, inv = np.unique(key, return_inverse=True)
    m = len(uk)
    cnt = np.bincount(inv, minlength=m).astype(float)
    def mean(a):
        out = np.zeros((m, a.shape[1]))
        for d in range(a.shape[1]): out[:, d] = np.bincount(inv, weights=a[:, d], minlength=m) / cnt
        return out
    if textured and UV is not None:
        # a real vertex stands for each lattice point (so seams and rings meet exactly); its UV is the lattice point
        order = np.lexsort((dist, inv)); firstidx = order[np.searchsorted(inv[order], np.arange(m))]
        Vc, Nc = V[firstidx], N[firstidx]
        lu0 = np.round(UV[firstidx, 0] * nu) / nu; lv0 = np.round(UV[firstidx, 1] * nv) / nv
        UVc = np.stack([lu0, lv0], 1)
    else:
        Vc, Nc = mean(V), mean(N)
        UVc = mean(UV) if UV is not None else None
    t2 = inv[tris]
    ok = (t2[:, 0] != t2[:, 1]) & (t2[:, 1] != t2[:, 2]) & (t2[:, 0] != t2[:, 2])
    t2 = t2[ok]
    if len(t2) == 0:
        print('%-16s %6d tris -> dropped' % (p['name'], nfaces)); continue
    # drop duplicate triangles (same corners in any order)
    s = np.sort(t2, axis=1); _, first = np.unique(s, axis=0, return_index=True); t2 = t2[np.sort(first)]
    # orient: geometric normal should agree with the average vertex normal
    a, b, c3 = Vc[t2[:, 0]], Vc[t2[:, 1]], Vc[t2[:, 2]]
    cr = np.cross(b - a, c3 - a); navg = Nc[t2[:, 0]] + Nc[t2[:, 1]] + Nc[t2[:, 2]]
    flip = (cr * navg).sum(1) < 0
    t2[flip] = t2[flip][:, [0, 2, 1]]
    # keep only used vertices
    used = np.unique(t2); remap = -np.ones(m, int); remap[used] = np.arange(len(used))
    meshes.append(dict(name=p['name'], V=Vc[used], N=Nc[used] / np.maximum(np.linalg.norm(Nc[used], axis=1, keepdims=True), 1e-9),
                       UV=UVc[used] if UVc is not None else None, T=remap[t2], textured=textured and UVc is not None,
                       image=p.get('image'), colour=p['colour'], glows=p['glows']))
    print('%-16s %6d tris -> %4d  (%d verts)' % (p['name'], nfaces, len(t2), len(used)))

# --- atlas -------------------------------------------------------------------------------
pal_img = Image.open(HERE + '/statop.img'); palette = pal_img.getpalette()
ATLAS_W = 1024
shelf_x = shelf_y = shelf_h = 0
placed = []
def place(w, h):
    global shelf_x, shelf_y, shelf_h
    if shelf_x + w > ATLAS_W: shelf_x = 0; shelf_y += shelf_h + 2; shelf_h = 0
    pos = (shelf_x, shelf_y); shelf_x += w + 2; shelf_h = max(shelf_h, h); return pos
tiles = []
for mm in meshes:
    if mm['textured']:
        (h, w), data = mm['image']
        im = Image.fromarray(np.frombuffer(data, np.uint8).reshape(h, w, 3))
        s = min(1.0, 512.0 / max(h, w)); w2, h2 = max(4, int(w * s)), max(4, int(h * s))
        im = im.resize((w2, h2), Image.LANCZOS)
    else:
        col = tuple(int(round(255 * max(0, min(1, c)) ** (1 / 1.0))) for c in mm['colour'])
        w2 = h2 = 6; im = Image.new('RGB', (6, 6), col)
    x, y = place(w2, h2); tiles.append((im, x, y, w2, h2))
H = shelf_y + shelf_h; H = (H + 7) // 8 * 8
atlas = Image.new('RGB', (ATLAS_W, H), (0, 0, 0))
for im, x, y, w2, h2 in tiles: atlas.paste(im, (x, y))
print('atlas', atlas.size)
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from palq import quant
q = quant(atlas, palette)
q.save(OUT + '/STATOP.IMG', format='GIF')
atlas.save(OUT + '/atlas_rgb.png'); q.convert('RGB').save(OUT + '/atlas_q.png')

# --- the model ---------------------------------------------------------------------------
MAT = 2                                         # STATOP.IMG in the original material list
FLIPV = int(os.environ.get('FLIPV', '1'))
entries, blobs = [], []
allv = []
for mm, (im, x, y, w2, h2) in zip(meshes, tiles):
    V, N, T = mm['V'], mm['N'], mm['T']
    if mm['textured']:
        u = mm['UV'][:, 0]; v = mm['UV'][:, 1]
        if FLIPV: v = 1 - v
        U = (x + 0.5 + u * (w2 - 1)) / ATLAS_W; Vv = (y + 0.5 + v * (h2 - 1)) / H
    else:
        U = np.full(len(V), (x + 3) / ATLAS_W); Vv = np.full(len(V), (y + 3) / H)
    UV16 = np.stack([np.round(U * 65536), np.round(Vv * 65536)], 1).astype(np.uint32)
    a, b, c = V[T[:, 0]], V[T[:, 1]], V[T[:, 2]]
    pn = np.cross(b - a, c - a); pn /= np.maximum(np.linalg.norm(pn, axis=1, keepdims=True), 1e-9)
    E = -(pn * a).sum(1)
    allv.append(V)
    entries.append((len(V), len(T), V.astype('<f4'), UV16, np.hstack([np.full((len(T), 1), MAT), T]).astype('<u2'), N.astype('<f4'), pn.astype('<f4'), E.astype('<f4')))
allv = np.vstack(allv); ext = allv.max(0) - allv.min(0)
print('extent', ext.round(0), 'bbox', allv.min(0).round(0), allv.max(0).round(0))

n = len(entries); tab = 0x3c
off = tab + 0x2c * n
body = bytearray(); ent = bytearray()
for nv, npl, V, UV16, P, N, pn, E in entries:
    ptrs = []
    for arr in (V, UV16, P, N, pn, E):
        ptrs.append(off + len(body)); body += arr.tobytes()
    ent += struct.pack('<11I', nv, npl, 2, ptrs[0], ptrs[1], 0, 0, ptrs[2], ptrs[3], ptrs[4], ptrs[5])
hdr = struct.pack('<IIIIfffIfII', 0, n, tab, 0, float(ext[0]), float(ext[1]), float(ext[2]), 0, 60.716, 0, 0x2c)
hdr = hdr.ljust(tab, b'\0')
image = hdr + bytes(ent) + bytes(body)
orig = open(ORIG, 'rb').read()
maxv = max(e[0] for e in entries); maxp = max(e[1] for e in entries)
head = struct.pack('<IHHH', len(image), 0x6e, maxv, maxp) + orig[10:30]
open(OUT + '/STARBASE.3DV', 'wb').write(head + image)
print('wrote STARBASE.3DV', len(head + image), 'bytes, parts', n, 'verts', sum(e[0] for e in entries), 'tris', sum(e[1] for e in entries))
