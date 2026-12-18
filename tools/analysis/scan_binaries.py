import re, sys, os
base = r"D:\development\startrek-unity\game\STTNG"
pats = {
    "mov dx,3DA (vretrace status)":   rb"\xBA\xDA\x03",
    "mov dx,3C8/3C9 (palette DAC)":   rb"\xBA[\xC8\xC9]\x03",
    "in/out imm 0x40-0x43 (PIT)":     rb"[\xE4\xE5\xE6\xE7][\x40\x41\x42\x43]",
    "mov al,36h ; out 43h (PIT prog)": rb"\xB0\x36\xE6\x43",
    "mov al,34h ; out 43h":           rb"\xB0\x34\xE6\x43",
    "mov ax,4F02h (VBE set mode)":    rb"\xB8\x02\x4F",
    "mov ax,4F01h (VBE mode info)":   rb"\xB8\x01\x4F",
    "mov ax,4F00h (VBE info)":        rb"\xB8\x00\x4F",
    "mov ax,4F05h (VBE bank)":        rb"\xB8\x05\x4F",
    "mov ax,4F07h (VBE display start)": rb"\xB8\x07\x4F",
    "mov ax,4F06h (VBE logical scan)": rb"\xB8\x06\x4F",
    "mov ax,0x3508 (get INT8)":       rb"\xB8\x08\x35",
    "mov ax,0x2508 (set INT8)":       rb"\xB8\x08\x25",
    "mov ax,0x351C / 0x251C (INT1C)": rb"\xB8\x1C[\x25\x35]",
    "mov ax,0x0204/0205 (DPMI int vec)": rb"\xB8[\x04\x05]\x02",
    "int 31h":                        rb"\xCD\x31",
    "int 10h":                        rb"\xCD\x10",
    "int 21h":                        rb"\xCD\x21",
    "int 33h (mouse)":                rb"\xCD\x33",
    "int 1Ah (BIOS ticks)":           rb"\xCD\x1A",
    "mov ah,2C (DOS time)":           rb"\xB4\x2C\xCD\x21",
}
for f in ("STTNG.OVL", "PLAYER.OVL", "STTNG.EXE", "UNIVBE.DRV"):
    p = os.path.join(base, f)
    if f == "UNIVBE.DRV":
        p = os.path.join(base, "..", "..", "game", "STPREVU", "UNIVBE.DRV")
        if not os.path.exists(p): continue
    data = open(p, "rb").read()
    print(f"== {f} ({len(data)} bytes)")
    for name, pat in pats.items():
        offs = [m.start() for m in re.finditer(pat, data, re.S)]
        if offs:
            print(f"  {name:38s} {len(offs):4d}  first: {', '.join(hex(o) for o in offs[:6])}")
