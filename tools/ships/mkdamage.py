"""python mkdamage.py IMG OUT SAUCTOP.IMG DSAUCTOP.IMG [seed]: the damaged version (D*.IMG) of a ship texture. The game swaps every
texture NAME.IMG of a hit ship for DNAME.IMG, so a replaced texture needs one of its own. The scorch marks are taken from the
original pair SAUCTOP/DSAUCTOP and burnt in at random places of the used (not flat) parts of the new texture."""
import sys, os, numpy as np
from PIL import Image
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from palq import quant
img, out, a, b = sys.argv[1:5]; rng = np.random.default_rng(int(sys.argv[5]) if len(sys.argv) > 5 else 1)
L = lambda f: np.asarray(Image.open(f).convert('RGB').convert('L')).astype(float)
A, B = L(a), L(b); r = np.where(A > 8, np.clip(B / np.maximum(A, 1), 0, 1), 1)
marks = [r[20:98, 25:75], r[58:92, 155:190], r[80:142, 165:218]]       # streak, small burn, big burn (244x192 picture)
src = Image.open(img); pal = src.getpalette(); T = np.asarray(src.convert('RGB')).astype(float); H, W, _ = T.shape
g = T.mean(2); busy = np.abs(np.diff(g, axis=1, prepend=g[:, :1])) > 4
n = 0
for _ in range(400):
    if n >= max(4, W * H // 40000): break
    m = marks[rng.integers(3)]; s = rng.uniform(1.0, 1.7); m = Image.fromarray((m * 255).astype(np.uint8)).rotate(int(rng.integers(360)), expand=True, fillcolor=255)
    m = np.asarray(m.resize((int(m.width * s), int(m.height * s)), Image.BILINEAR)) / 255.0; h, w = m.shape
    if h >= H or w >= W: continue
    y, x = rng.integers(H - h), rng.integers(W - w)
    if busy[y:y + h, x:x + w].mean() < 0.12: continue
    T[y:y + h, x:x + w] *= m[..., None]; n += 1
quant(Image.fromarray(np.clip(T, 0, 255).astype(np.uint8)), pal).save(out, format='GIF'); print(out, (W, H), n, 'marks')
