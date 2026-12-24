"""python conv_ship.py PICKLE ORIG.3DV OUTDIR OUTNAME IMGNAME AXES [flat-threshold]
AXES: 3 letters for game (x,y,z) taken from Blender (x,y,z) with optional '-', e.g. 'xzy'  (game y up, z forward)
Writes OUTDIR/OUTNAME (.3DV) and OUTDIR/IMGNAME (GIF atlas in the game palette), fitting size/centre to ORIG."""
import os, pickle, struct, sys, collections
import numpy as np
from PIL import Image
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
pk, orig3dv, OUT, OUTNAME, IMGNAME, AXES = sys.argv[1:7]
HERE = os.path.dirname(os.path.abspath(__file__))
os.makedirs(OUT, exist_ok=True)
P = pickle.load(open(pk, 'rb'))
def ax(s):
    out = []; i = 0
    while i < len(s):
        sg = 1
        if s[i] == '-': sg = -1; i += 1
        out.append(('xyz'.index(s[i]), sg)); i += 1
    return out
M = ax(AXES)
def tx(a): return np.stack([a[:, i] * sg for i, sg in M], 1)
# original bbox
sys.path.insert(0, 'D:/development/startrek-unity/tools/ships')
from rd3dv import read3dv
_, op = read3dv(orig3dv); ov = np.vstack([p['V'] for p in op]); omin, omax = ov.min(0), ov.max(0)
allv = tx(np.vstack([np.array(p['verts']) for p in P])); nmin, nmax = allv.min(0), allv.max(0)
scale = (omax - omin).max() / (nmax - nmin).max()
shift = (omin + omax) / 2 - (nmin + nmax) / 2 * scale
print('scale', scale, 'orig extent', (omax - omin).round(0), 'new extent', ((nmax - nmin) * scale).round(0))
# group by image
groups = collections.OrderedDict()
for p in P: groups.setdefault(p.get('imgname') or '_none', []).append(p)
pal = Image.open('statop.img').getpalette() if True else Image.open(os.path.dirname(HERE) + '/../scratchpad/m3/statop.img').getpalette()
# tiles
# SPLIT="12:SAUCTOP.IMG,13:SAUCBOT.IMG,6:HULSIDE.IMG": one image and material per texture instead of one atlas. The game burns
# damage into a ship's texture and breaks one of 1024x1024 doing it; 512x512 is safe.
SPLIT = [x.split(':') for x in os.environ.get('SPLIT', '').split(',') if x]; slot = {}
ATLAS_W = 1024; sx = sy = sh = 0; tiles = {}
def place(w, h):
    global sx, sy, sh
    if sx + w > ATLAS_W: sx = 0; sy += sh + 2; sh = 0
    r = (sx, sy); sx += w + 2; sh = max(sh, h); return r
TS = int(os.environ.get('TILE', '256'))
imgs = {}; full = {}
for name, ps in groups.items():
    ok = True
    for p in ps:
        uv = np.array(p['uvs'][0])
        if len(uv) and (uv.min() < -0.02 or uv.max() > 1.02): ok = False
    src = next((p.get('image') for p in ps if 'image' in p), None)
    if src is None: continue
    (h, w), data = src
    im = Image.fromarray(np.frombuffer(data, np.uint8).reshape(h, w, 3))
    full[name] = im
    if ok:
        s = min(1.0, TS / max(h, w)); im = im.resize((max(4, int(w * s)), max(4, int(h * s))), Image.LANCZOS)
    else:
        avg = tuple(int(x) for x in np.asarray(im.resize((32, 32))).reshape(-1, 3).mean(0)); im = Image.new('RGB', (6, 6), avg)
        print('flat tile for', name)
    imgs[name] = (im, ok)
    if SPLIT: slot[name] = SPLIT[len(slot)]; tiles[name] = (0, 0) + im.size
    else: tiles[name] = place(*im.size) + im.size
if '_none' in groups: tiles['_none'] = place(6, 6) + (6, 6); imgs['_none'] = (Image.new('RGB', (6, 6), (150, 150, 150)), False)
H = (sy + sh + 7) // 8 * 8
atlas = Image.new('RGB', (ATLAS_W, H))
if not SPLIT:
    for n, (im, ok) in imgs.items(): atlas.paste(im, tiles[n][:2])
from palq import quant
# The game's lights about double a texture's brightness and it samples single texels, so a light hull burns out to white and
# small dark windows flicker: GAIN darkens, SAT takes the tint out of the greys (colours stay), SOFT flattens fine detail.
GAIN, SAT, SOFT = (float(os.environ.get(k, v)) for k, v in (('GAIN', '1'), ('SAT', '1'), ('SOFT', '0')))
def tone(atlas):
    if (GAIN, SAT, SOFT) == (1, 1, 0): return atlas
    from PIL import ImageFilter
    a = np.asarray(atlas).astype(float); med = np.asarray(atlas.filter(ImageFilter.MedianFilter(5))).astype(float)
    a = a * (1 - SOFT) + med * SOFT
    l = a.mean(2, keepdims=True); chroma = a.max(2, keepdims=True) - a.min(2, keepdims=True)
    k = SAT + (1 - SAT) * np.clip((chroma - 40) / 40, 0, 1)     # greys go neutral, strong colours are left alone
    a = l + (a - l) * k
    a *= GAIN + (1 - GAIN) * np.clip((chroma - 60) / 60, 0, 1)
    return Image.fromarray(np.clip(a, 0, 255).astype(np.uint8))
def write_img(im, fn):
    q = quant(tone(im), pal); q.save(OUT + '/' + fn, format='GIF')
    q.convert('RGB').save(OUT + '/atlas_q_' + fn + '.png'); print('image', fn, im.size)
    av = np.asarray(q.convert('RGB')).reshape(-1, 3).mean(0); open(OUT + '/avg555_' + fn + '.txt' if SPLIT else OUT + '/avg555.txt', 'w').write(str(int(av[0]) >> 3 << 10 | int(av[1]) >> 3 << 5 | int(av[2]) >> 3))
if SPLIT:
    for n, (m_, fn) in slot.items(): write_img(imgs[n][0], fn)
else: write_img(atlas, IMGNAME)
# HD=2: also the full-colour textures of the true-colour view, OUT/hd/NAME.bmp (goes to host/hd), HD times the size where the
# source has it. Same layout as the 8-bit ones; no SOFT or SAT, that view filters its textures.
HD = int(os.environ.get('HD', '0'))
if HD:
    os.makedirs(OUT + '/hd', exist_ok=True); G = float(os.environ.get('HDGAIN', GAIN)); lut = [min(255, int(i * G)) for i in range(256)] * 3
    if SPLIT: hd = {fn: full[n].resize([min(a, b * HD) for a, b in zip(full[n].size, imgs[n][0].size)], Image.LANCZOS) for n, (m_, fn) in slot.items()}
    else:
        big = atlas.resize((ATLAS_W * HD, H * HD), Image.NEAREST)
        for n, (im, ok) in imgs.items():
            if ok and n in full: big.paste(full[n].resize((im.width * HD, im.height * HD), Image.LANCZOS), [v * HD for v in tiles[n][:2]])
        hd = {IMGNAME: big}
    for fn, im in hd.items(): im.point(lut).save(OUT + '/hd/' + fn.rsplit('.', 1)[0] + '.bmp'); print('hd', fn, im.size)
MAT = int(os.environ.get('MAT', '0'))
entries = []
for name, ps in groups.items():
    X, x0, y0, w, h = None, *tiles[name]
    ok = imgs[name][1]; aw, ah, mat = (w, h, int(slot[name][0])) if SPLIT else (ATLAS_W, H, MAT)
    V, N, UV, T = [], [], [], []
    for p in ps:
        v = tx(np.array(p['verts'])) * scale + shift; n = tx(np.array(p['normals'])); uv = np.array(p['uvs'][0]); t = np.array(p['tris'])
        base = sum(len(a) for a in V); V.append(v); N.append(n); UV.append(uv); T.append(t + base)
    V = np.vstack(V); N = np.vstack(N); UV = np.vstack(UV); T = np.vstack(T)
    # weld by position + uv
    key = np.round(V / 0.05).astype(np.int64); uk = np.round(UV * 512).astype(np.int64)
    full = np.hstack([key, uk]); _, first, inv = np.unique(full, axis=0, return_index=True, return_inverse=True); inv = inv.ravel()
    Vw, Nw, UVw = V[first], N[first], UV[first]; t2 = inv[T]
    okt = (t2[:, 0] != t2[:, 1]) & (t2[:, 1] != t2[:, 2]) & (t2[:, 0] != t2[:, 2]); t2 = t2[okt]
    a, b, c = Vw[t2[:, 0]], Vw[t2[:, 1]], Vw[t2[:, 2]]
    cr = np.cross(b - a, c - a); navg = Nw[t2[:, 0]] + Nw[t2[:, 1]] + Nw[t2[:, 2]]
    fl = (cr * navg).sum(1) < 0; t2[fl] = t2[fl][:, [0, 2, 1]]
    used = np.unique(t2); rm = -np.ones(len(Vw), int); rm[used] = np.arange(len(used)); t2 = rm[t2]
    Vw, Nw, UVw = Vw[used], Nw[used], UVw[used]
    if len(t2) == 0: continue
    if ok:
        u = UVw[:, 0]; vv = 1 - UVw[:, 1]
        U = (x0 + 0.5 + u * (w - 1)) / aw; Vt = (y0 + 0.5 + vv * (h - 1)) / ah
    else:
        U = np.full(len(Vw), (x0 + 3) / aw); Vt = np.full(len(Vw), (y0 + 3) / ah)
    UV16 = np.stack([np.round(U * 65536), np.round(Vt * 65536)], 1).astype(np.uint32)
    Nw = Nw / np.maximum(np.linalg.norm(Nw, axis=1, keepdims=True), 1e-9)
    a, b, c = Vw[t2[:, 0]], Vw[t2[:, 1]], Vw[t2[:, 2]]
    pn = np.cross(b - a, c - a); pn /= np.maximum(np.linalg.norm(pn, axis=1, keepdims=True), 1e-9); E = -(pn * a).sum(1)
    # split if over 60000 verts is not needed; u16 indices
    assert len(Vw) < 65000
    entries.append((len(Vw), len(t2), Vw.astype('<f4'), UV16, np.hstack([np.full((len(t2), 1), mat), t2]).astype('<u2'), Nw.astype('<f4'), pn.astype('<f4'), E.astype('<f4')))
    print('%-22s verts %5d tris %5d' % (name, len(Vw), len(t2)))
allv = np.vstack([e[2] for e in entries]); ext = allv.max(0) - allv.min(0)
n = len(entries); tab = 0x3c; off = tab + 0x2c * n; body = bytearray(); ent = bytearray()
for nv, npl, V_, UV16, Pl, N_, pn, E in entries:
    ptrs = []
    for arr in (V_, UV16, Pl, N_, pn, E): ptrs.append(off + len(body)); body += arr.tobytes()
    ent += struct.pack('<11I', nv, npl, 2, ptrs[0], ptrs[1], 0, 0, ptrs[2], ptrs[3], ptrs[4], ptrs[5])
hdr = struct.pack('<IIIIfffIfII', 0, n, tab, 0, float(ext[0]), float(ext[1]), float(ext[2]), 0, 60.716, 0, 0x2c).ljust(tab, b'\0')
image = hdr + bytes(ent) + bytes(body)
o = open(orig3dv, 'rb').read()
head = struct.pack('<IHHH', len(image), 0x6e, max(e[0] for e in entries), max(e[1] for e in entries)) + o[10:30]
open(OUT + '/' + OUTNAME, 'wb').write(head + image)
print('wrote', OUTNAME, len(head + image), 'bytes; parts', n, 'verts', sum(e[0] for e in entries), 'tris', sum(e[1] for e in entries), 'extent', ext.round(0))
