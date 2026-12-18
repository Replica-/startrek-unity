"""Print the LX (DOS/4G) header and object table of a Watcom .OVL/.EXE.
Usage: python -I lx_info.py <file>
"""
import struct
import sys

path = sys.argv[1]
d = open(path, "rb").read()


def find_lx(data):
    """Return (mz_offset, lx_offset). The LX header is at e_lfanew of an MZ header; DOS/4G may chain stubs."""
    pos = 0
    while True:
        i = data.find(b"MZ", pos)
        if i < 0:
            return None, None
        if i + 0x40 <= len(data):
            lfa = struct.unpack_from("<I", data, i + 0x3C)[0]
            if lfa and i + lfa + 2 <= len(data) and data[i + lfa:i + lfa + 2] in (b"LX", b"LE"):
                return i, i + lfa
        pos = i + 2


mz, lx = find_lx(d)
print(f"file={path} size={len(d)} mz@{mz} lx@{lx}")
if lx is None:
    sys.exit("no LX header found")

FIELDS = ("ver flags pages eip_obj eip esp_obj esp page_size page_shift fixup_size fixup_cksum loader_size "
          "loader_cksum obj_tbl nobj obj_pagemap obj_iter rsrc_tbl nrsrc rname_tbl entry_tbl mdir nmdir "
          "fixup_page_tbl fixup_rec_tbl import_mod_tbl nimport_mod import_proc_tbl per_page_cksum data_pages "
          "preload nonres_off nonres_size nonres_cksum auto_ds debug_off debug_len inst_preload inst_demand "
          "heap stack").split()
vals = struct.unpack_from("<BBIHH" + "I" * len(FIELDS), d, lx + 2)
cpu, os_ = vals[3], vals[4]
h = dict(zip(FIELDS, vals[5:]))
print(f"sig={d[lx:lx+2]} cpu={cpu} (2=386) os={os_} (1=OS/2, 0=unknown) flags={h['flags']:#x} pages={h['pages']} "
      f"page_size={h['page_size']} objects={h['nobj']}")
print(f"entry: object {h['eip_obj']} + {h['eip']:#x}; stack: object {h['esp_obj']} + {h['esp']:#x}")
print(f"fixup section {h['fixup_size']} bytes; imported modules={h['nimport_mod']}; debug info {h['debug_len']} bytes")

print("objects:")
for i in range(h["nobj"]):
    vsize, base, oflags, pidx, npages, _ = struct.unpack_from("<IIIIII", d, lx + h["obj_tbl"] + i * 24)
    bits = "32-bit" if oflags & 0x2000 else "16-bit"
    kind = ("X" if oflags & 4 else "-") + ("W" if oflags & 2 else "-") + ("R" if oflags & 1 else "-")
    print(f"  obj{i + 1}: base={base:#010x} size={vsize:#x} ({vsize/1024:.0f} KB) {bits} {kind} pages={npages}")
