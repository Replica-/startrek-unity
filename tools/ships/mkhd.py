"""python mkhd.py ORIG_DIR UPSCALED_DIR OUT [skip names...]: full-colour textures for the true-colour view (host/hd/NAME.bmp) from
the game's textures (NAME.png) and their 4x upscaled versions. The upscaler shifts colours a little: put back the original's.
Refuses a picture that does not match its original (the GPU upscaler can fail halfway and still write a file)."""
import os, sys, numpy as np
from PIL import Image
src, up, out = sys.argv[1:4]; skip = {x.lower() for x in sys.argv[4:]}; os.makedirs(out, exist_ok=True); n = 0
for f in sorted(os.listdir(src)):
    name = f[:-4].lower()
    if name in skip: continue
    a = Image.open(src + '/' + f).convert('RGB'); b = Image.open(up + '/' + f).convert('RGB'); A = np.asarray(a).astype(float)
    d = A - np.asarray(b.resize(a.size, Image.BOX)).astype(float)
    if np.abs(d).mean() > 16: print('does not match, left out:', f, round(np.abs(d).mean(), 1)); continue
    k = 4 if max(a.size) <= 256 else 2; size = (a.width * k, a.height * k); b = b.resize(size, Image.LANCZOS)
    c = [Image.fromarray(d[..., i].astype(np.float32)).resize(size, Image.BILINEAR) for i in range(3)]
    Image.fromarray(np.clip(np.asarray(b).astype(float) + np.stack([np.asarray(x) for x in c], 2), 0, 255).astype(np.uint8)).save(out + '/' + name.split('zz_')[-1] + '.bmp'); n += 1
print(n, 'textures')
