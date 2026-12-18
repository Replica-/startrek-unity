"""Find a string in the relocated object dumps (made with STTNG_HOST_DUMP=1) and disassemble around its references.
Usage: python -I xref.py <dump_dir> <string> [context_bytes_before] [context_bytes_after]
       python -I xref.py <dump_dir> @0x<addr> ...      # references to an address instead of a string
"""
import re
import sys

import capstone

d, needle = sys.argv[1], sys.argv[2]
before = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x60
after = int(sys.argv[4], 0) if len(sys.argv) > 4 else 0x60
O1, O2 = 0x10000, 0xF0000
obj1 = open(f"{d}/obj1.bin", "rb").read()
obj2 = open(f"{d}/obj2.bin", "rb").read()

addrs = []
if needle.startswith("@"):
    addrs = [int(needle[1:], 16)]
else:
    for base, blob in ((O1, obj1), (O2, obj2)):
        for m in re.finditer(re.escape(needle.encode()), blob):
            addrs.append(base + m.start())
    print("string at:", [hex(a) for a in addrs])

md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
for a in addrs:
    pat = a.to_bytes(4, "little")
    refs = [O1 + m.start() for m in re.finditer(re.escape(pat), obj1)]
    print(f"refs to {a:#x}:", [hex(r) for r in refs])
    for r in refs[:3]:
        lo = max(0, r - before - O1)
        print(f"--- around {r:#x}")
        for ins in md.disasm(obj1[lo:r - O1 + after], O1 + lo):
            mark = "  <==" if ins.address <= r < ins.address + ins.size else ""
            print(f"{ins.address:08x}  {ins.mnemonic} {ins.op_str}{mark}")
