"""Convert a MODE1/2352 .bin data track to a plain 2048-byte-sector .iso.
Usage: python -I bin2iso.py in.bin out.iso
"""
import sys

src, dst = sys.argv[1], sys.argv[2]
n = 0
with open(src, "rb") as f, open(dst, "wb") as o:
    while True:
        s = f.read(2352)
        if len(s) < 2352:
            break
        o.write(s[16:16 + 2048])
        n += 1
print(f"{n} sectors -> {dst}")
