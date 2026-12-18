# STTNG executable analysis (frame pacing and VESA)

Static findings from `tools/analysis/scan_binaries.py` (byte-pattern scan, no decompiler). Offsets are file offsets.
Ghidra via REA only loaded the 64 KB DOS stub of the `.OVL` files, so these are pattern hits, not full disassembly.

## Layout of the program

- `STTNG.EXE` (24 KB, Watcom, DOS/4GW stub): loader only. It looks for a DPMI host and starts `STTNG.OVL`.
- `STTNG.OVL` (2 MB, DOS/4G LX, Watcom C): the game. `PLAYER.OVL` (movie player) and `MEMCHECK.OVL` are separate LX programs.

## Timing

- `STTNG.OVL` hooks **INT 08h** (the PIT timer IRQ): get vector at `0x12ea59`, set at `0x12ea72` (handler linear address
  `0xb6871`), and restore at `0x12eb46`.
- Right after installing the handler it programs **PIT channel 0**: `mov al,36h / out 43h`, then the divisor from its
  argument `[ebp+8]` to port 40h (`0x12ea80`). A second copy of the same routine is at `0x9d97b`.
  So the tick rate is a **parameter** (not a fixed 18.2 Hz). Game updates are driven from this tick.
- `PLAYER.OVL` has its own INT 08h hook (`0x30f39..0x31026`) and a PIT routine at `0x260b` (mode 34h).
- BIOS ticks (INT 1Ah) are used in 3 places, and DOS time (AH=2Ch) in 6, probably for timeouts and random seeds.
- Vertical-retrace waits (port 3DAh) appear 5 times, all next to palette (3C8h/3C9h) writes, so they look like
  **palette fades**, not a frame limiter. There is no retrace wait in the main draw path from this scan.

## Video

- VBE: get info (4F00h) at `0x9cb5c`, mode info (4F01h) at `0x9cbbb`, set mode (4F02h) at `0x9c40b` and `0x9cd69`.
- Mode table at `0x9c3f0` holds the 0x10E..0x112 family (640x480 high-colour variants).
- **Bank switching (4F05h) appears 29 times**: the game draws through banked 64 KB windows, not a linear framebuffer.
  That's slow even in a fast emulator, because each bank switch is an emulated BIOS call. This is a likely
  frame-rate cost on top of CPU speed.
- No 4F07h (display start) or 4F06h hits, so no hardware page flipping or scrolling in the VESA path.
- `UNIVBE.DRV` is a VBE shim: its own 4F01h/4F02h and retrace code is only used when `UniVESA=ON`.

## What this means

1. Frame pacing is tick-driven from a variable PIT divisor. A frame-rate unlock is possible if we find that divisor
   and the game's update-per-tick logic; changing the divisor alone speeds up the game, not just the drawing.
2. The banked VESA path is the bigger cost. Options: make bank switching cheaper (Staging/DOSBox-X dynamic core,
   `vesa_lfb`-style tweaks), or patch the draw routine to use a linear buffer. A linear-buffer patch is a good
   first real fix because it doesn't touch game logic.
3. A decoupled-render approach would need the game to expose its state between ticks, which it won't.
   The realistic ways to add smoothness are output-side (interpolation) or a draw-path patch.

## Next steps

- Dynamic trace: log PIT channel 0 divisor writes and VBE calls while the game runs (needs the DOSBox Staging
  debugger build, `runtime\dosbox-staging\dosbox_with_debugger.exe`, or a small logging patch).
- Find the caller of the PIT routine to learn the tick rate. Check whether it changes between screens.
- Decode the LX object table so the code can be loaded in a real disassembler.
