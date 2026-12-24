"""python render.py model.3dv out.png [yaw pitch] -- software preview of a game .3dv with its textures
atlas: dict of material index -> image path (via ATL env var 'idx=path,idx=path')."""
import math, os, struct, sys
import numpy as np
from PIL import Image
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from rd3dv import read3dv

fn, out = sys.argv[1], sys.argv[2]
yaw = math.radians(float(sys.argv[3])) if len(sys.argv) > 3 else 0.6
pitch = math.radians(float(sys.argv[4])) if len(sys.argv) > 4 else 0.35
tex = {}
for kv in os.environ['ATL'].split(','):
    k, v = kv.split('='); tex[int(k)] = np.asarray(Image.open(v).convert('RGB'))
h, parts = read3dv(fn)
allv = np.vstack([p['V'] for p in parts]); c = (allv.min(0) + allv.max(0)) / 2; R = np.linalg.norm(allv - c, axis=1).max()
W = Hh = 520
img = np.zeros((Hh, W, 3), np.uint8); zb = np.full((Hh, W), 1e9)
cy, sy, cp, sp = math.cos(yaw), math.sin(yaw), math.cos(pitch), math.sin(pitch)
def view(v):
    v = v - c
    x = v[:, 0] * cy + v[:, 2] * sy; z = -v[:, 0] * sy + v[:, 2] * cy
    y = v[:, 1] * cp - z * sp; z = v[:, 1] * sp + z * cp
    return np.stack([x, y, z], 1)
light = np.array([0.4, 0.7, -0.6]); light /= np.linalg.norm(light)
for p in parts:
    V = view(p['V']); UV = p['UV']
    for poly in p['P']:
        m, a, b, d = [int(x) for x in poly]; m &= 0x7fff
        t = V[[a, b, d]]
        if m not in tex: continue
        e1, e2 = t[1] - t[0], t[2] - t[0]
        n = np.cross(e1, e2)
        # the game's winding: geometric normal faces outwards; visible if it points towards the camera (-z is toward us here)
        if n[2] > 0: continue
        nn = n / max(np.linalg.norm(n), 1e-9)
        shade = 0.45 + 0.55 * max(0.0, float(nn @ light))
        s = (W * 0.45) / R
        px = t[:, 0] * s + W / 2; py = Hh / 2 - t[:, 1] * s; pz = t[:, 2]
        x0, x1 = int(max(0, min(px) - 1)), int(min(W - 1, max(px) + 1)); y0, y1 = int(max(0, min(py) - 1)), int(min(Hh - 1, max(py) + 1))
        if x0 > x1 or y0 > y1: continue
        xs, ys = np.meshgrid(np.arange(x0, x1 + 1) + 0.5, np.arange(y0, y1 + 1) + 0.5)
        den = (py[1] - py[2]) * (px[0] - px[2]) + (px[2] - px[1]) * (py[0] - py[2])
        if abs(den) < 1e-9: continue
        l0 = ((py[1] - py[2]) * (xs - px[2]) + (px[2] - px[1]) * (ys - py[2])) / den
        l1 = ((py[2] - py[0]) * (xs - px[2]) + (px[0] - px[2]) * (ys - py[2])) / den
        l2 = 1 - l0 - l1
        ins = (l0 >= -1e-6) & (l1 >= -1e-6) & (l2 >= -1e-6)
        if not ins.any(): continue
        z = l0 * pz[0] + l1 * pz[1] + l2 * pz[2]
        u = l0 * UV[a, 0] + l1 * UV[b, 0] + l2 * UV[d, 0]; v = l0 * UV[a, 1] + l1 * UV[b, 1] + l2 * UV[d, 1]
        T = tex[m]; th, tw = T.shape[:2]
        tu = np.clip((u * tw).astype(int), 0, tw - 1); tv = np.clip((v * th).astype(int), 0, th - 1)
        col = (T[tv, tu] * shade).astype(np.uint8)
        sub = zb[y0:y1 + 1, x0:x1 + 1]; ok = ins & (z < sub)
        sub[ok] = z[ok]; img[y0:y1 + 1, x0:x1 + 1][ok] = col[ok]
Image.fromarray(img).save(out)
