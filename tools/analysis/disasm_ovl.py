"""Disassemble code from object 1 of an LE .OVL (32-bit flat) with Capstone.
Usage: python -I disasm_ovl.py <file> <obj1_offset_hex> [length_hex]
Fixups are not applied, so absolute addresses show their on-disk (unrelocated) values.
"""
import struct
import sys

import capstone

path, off = sys.argv[1], int(sys.argv[2], 16)
length = int(sys.argv[3], 16) if len(sys.argv) > 3 else 0x100
d = open(path, "rb").read()

mz = le = None
pos = 0
while True:
    i = d.find(b"MZ", pos)
    if i < 0:
        sys.exit("no LE")
    lfa = struct.unpack_from("<I", d, i + 0x3C)[0]
    if lfa and d[i + lfa:i + lfa + 2] in (b"LE", b"LX"):
        mz, le = i, i + lfa
        break
    pos = i + 2
data_pages = struct.unpack_from("<I", d, le + 0x80)[0]   # offset of 'data pages offset' in the LE header
base = 0x10000
f = mz + data_pages + off
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
for ins in md.disasm(d[f:f + length], base + off):
    print(f"{ins.address - base:08x}  {ins.bytes.hex():<24} {ins.mnemonic} {ins.op_str}")
