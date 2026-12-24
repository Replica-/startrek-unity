import sys
src, dst, idx, name = sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4]
d = bytearray(open(src,'rb').read()); o = 30 + 36*idx + 16
old = bytes(d[o:o+20]).split(b'\0')[0]; d[o:o+20] = name.encode().ljust(20, b'\0'); open(dst,'wb').write(d); print(old, '->', name)
if len(sys.argv) > 5:
    import struct; v = int(open(sys.argv[5]).read()); struct.pack_into('<I', d, 30 + 36*idx, v); open(dst,'wb').write(d); print('avg', hex(v))
