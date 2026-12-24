"""Replace members of cd/data/STTNG.ZIP by appending new copies and re-pointing their STTNG.DIR entries.
python patch_zip.py NAME=FILE ...      (backs up STTNG.DIR once; the ZIP is only appended to)
python patch_zip.py --revert           (restore STTNG.DIR and cut the ZIP back to its original size)"""
import os, shutil, struct, sys, zlib

DATA = 'D:/development/startrek-unity/cd/data'
ZIP, DIR = DATA + '/STTNG.ZIP', DATA + '/STTNG.DIR'
ORIG_SIZE = 476462541

if sys.argv[1] == '--revert':
    shutil.copyfile(DIR + '.orig', DIR)
    with open(ZIP, 'r+b') as f: f.truncate(ORIG_SIZE)
    print('reverted'); sys.exit()

if not os.path.exists(DIR + '.orig'): shutil.copyfile(DIR, DIR + '.orig')
d = bytearray(open(DIR + '.orig', 'rb').read())          # always start again from the original directory
with open(ZIP, 'r+b') as f: f.truncate(ORIG_SIZE)        # and the original zip, so a re-run does not pile up
index = {}
pos = 20
while d[pos:pos + 4] == b'PK\x01\x02':
    nl, el, cl = struct.unpack_from('<HHH', d, pos + 28)
    index[bytes(d[pos + 46:pos + 46 + nl]).decode('latin1').lower()] = pos
    pos += 46 + nl + el + cl
print(len(index), 'entries')
z = open(ZIP, 'r+b'); z.seek(0, 2)
for arg in sys.argv[1:]:
    name, path = arg.split('=', 1)
    data = open(path, 'rb').read()
    pos = index[name.lower()]
    comp = zlib.compressobj(9, zlib.DEFLATED, -15); cdata = comp.compress(data) + comp.flush()
    crc = zlib.crc32(data) & 0xffffffff
    off = z.tell()
    nm = name.encode('latin1')
    z.write(struct.pack('<IHHHHHIIIHH', 0x04034b50, 20, 0, 8, 0, 0x21, crc, len(cdata), len(data), len(nm), 0) + nm + cdata)
    struct.pack_into('<H', d, pos + 10, 8)
    struct.pack_into('<III', d, pos + 16, crc, len(cdata), len(data))
    struct.pack_into('<I', d, pos + 42, off)
    print(name, len(data), '->', len(cdata), 'at', off)
z.close()
open(DIR, 'wb').write(d)
