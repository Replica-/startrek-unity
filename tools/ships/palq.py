"""Quantise an RGB atlas to the game palette, using only the palette entries the game's own ship textures use
(the rest are interface and effect colours that the game recolours)."""
import numpy as np
from PIL import Image
ALLOWED = [2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 64, 66, 71, 75, 77, 81, 82, 83, 84, 85, 90, 94, 96, 97, 98, 99, 100, 103, 106, 107, 109, 110, 112, 115, 116, 117, 119, 120, 121, 122, 123, 124, 125, 126, 127, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140, 141, 142, 153, 157, 158, 159, 160, 161, 162, 163, 164, 165, 166, 168, 169, 170, 171, 172, 174, 175, 176, 177, 178, 183, 184, 185, 186, 187, 188, 212, 213, 214, 224, 225, 227, 232, 233, 234, 238, 240, 242]

def quant(rgb_img, palette):
    pal = np.array(palette, int).reshape(-1, 3)[ALLOWED]
    a = np.asarray(rgb_img.convert('RGB'), int)
    h, w, _ = a.shape
    flat = a.reshape(-1, 3)
    out = np.empty(len(flat), np.uint8)
    for i in range(0, len(flat), 65536):
        d = ((flat[i:i + 65536, None, :] - pal[None]) ** 2).sum(2)
        out[i:i + 65536] = np.array(ALLOWED, np.uint8)[d.argmin(1)]
    q = Image.fromarray(out.reshape(h, w), 'P'); q.putpalette(palette)
    return q
