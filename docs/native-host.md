# Running without DOSBox: what a native host needs

Facts from `tools/analysis/lx_info.py` and `scan_binaries.py`:

- `STTNG.OVL` is an LE (DOS/4G) executable, **386 flat 32-bit**: object 1 = code, 866 KB at `0x10000`;
  object 2 = data+bss, 1.5 MB at `0xF0000`. No 16-bit objects. Entry: object 1 + `0xA2554`.
- 260 KB of fixups, all internal (no imported modules). The objects have fixed load addresses.
- `PLAYER.OVL` (movie player) is the same format, 31 KB code, 74 KB data, loaded as a separate program.
- `STTNG.EXE` is only the DOS/4G stub; a native host replaces it.

## Idea

Build a **32-bit Windows host** that loads the LE objects at their fixed addresses, applies the fixups, and runs the
game's code **natively on the CPU** (no instruction emulation). It would stand in for DOS/4G, DOS, the BIOS and the
hardware. Native execution removes CPU emulation as a speed limit and lets us wrap the 72.8 Hz tick and the
draw path freely (for example: draw into a texture and present with a GPU swap chain at any refresh rate).

## What the host has to provide

| Need | Evidence in the binary | How |
|---|---|---|
| Load LE objects, fixups | LE header | Straightforward (parser started in `lx_info.py`) |
| DOS services (INT 21h) | 282 call sites | File I/O, memory, time, exec (for `PLAYER.OVL`). Map `C:` to `game\`, `D:` to the CD data |
| DPMI (INT 31h) | 192 call sites | Interrupt vectors, memory, real-mode calls, physical mapping |
| Video (INT 10h, VBE 4F00..4F05) | 53 + banked 4F05 x29 | Fake a VBE BIOS. Map a 64 KB window at `0xA0000` and copy banks to a backing store |
| Timer (INT 08h, PIT) | one hook, 72.8 Hz | A timer thread that interrupts the main thread and calls the game's handler |
| Mouse (INT 33h) | 25 | Win32 mouse |
| Keyboard (INT 09h / port 60h) | not scanned yet | Win32 keyboard, feed port reads |
| Sound: SB16 DSP + DMA, OPL, MPU-401 / MIDI | HMI drivers (`HMIDET.DRV` etc.) | Port I/O must be trapped; OPL and SB DSP/DMA need real emulation code (e.g. Nuked-OPL3) |
| CD data and CD audio | CD in `D:`, MSCDEX | Read the bin/cue ourselves |
| Port I/O (`in`/`out`) and `INT n` | everywhere | 32-bit Windows turns these into exceptions: a vectored exception handler can emulate each one and step over it |

## Honest size

This is a small DOS emulator (a "DOS extender to Win32" shim). The core idea is sound because the code is flat 32-bit and
the hardware is simple, but the sound stack (HMI drivers poking SB/OPL/MPU ports and DMA) and the movie player are the
costly parts. The risk is mostly in sound and in timing-sensitive port I/O. A first milestone that proves the approach
is cheap: load `STTNG.OVL`, handle INT 21h/31h/10h, show the first screen, with no sound.

## Order I'd do it in

1. Output-side frame work on Staging (done: unlocked CPU, host-rate presentation).
2. Prove the loader: map objects, apply fixups, run to the first VBE call, dump the framebuffer.
3. Add DOS/DPMI/video until the intro draws; then timer, mouse, keyboard.
4. Sound last (OPL + SB DMA); movies via `PLAYER.OVL` or a replacement.

## Milestone 1 result (host\host.c, 32-bit mingw build via host\build.ps1)

Run: `cd game\STTNG; ..\..\host\sttng-host.exe STTNG.OVL`

Works:
- Finds the LE header (stub at `0x352A4`, LE at `0x38194`), maps object 1 at `0x10000` and object 2 at `0xF0000`
  with `VirtualAlloc`, loads all 371 pages (page data starts at stub offset + `0x42E00`).
- Applies all 29,699 internal fixups (19 of them straddle a page boundary and patch the end of the previous page).
- Jumps to the entry point on the game's own stack. The entry code is the Watcom startup
  (`WATCOM C/C++32 Run-Time system` banner, so offsets and fixups are right) and **executes natively**.
- A vectored exception handler turns privileged instructions and `INT n` into host calls. So far handled:
  `STI`/`CLI`, `INT 21h AH=30h` (DOS version), `INT 21h AX=FF00h` (DOS/4G identify; return AL != 0),
  `INT 31h AX=0006h` (segment base = 0 in the flat model).

Where it stops (next work):
- `66 26 8B 0D 2C 00 00 00` = `mov cx, es:[0x2C]` at obj1+`0xA26C2`. The startup reads the DOS PSP (environment segment at
  PSP+2Ch, command tail at PSP+80h) through `ES`. DOS/4G gives the program a PSP selector; Windows gives us a flat ES with
  base 0, and page 0 can't be mapped. 64-bit Windows also has no LDT support to create a selector with another base.
- Plan: **patch the few ES-override sites**. The 32-bit displacement of each `26 .. disp32` access in the startup/runtime
  is rewritten to point at a PSP block that the host allocates (data-driven patch list; the runtime uses it only for
  environment and command line). The same trick applies to any other segment-override use found by scanning for
  `26/64/65` prefixes with absolute displacements.
- After that: more DPMI calls (memory, interrupt vectors, real-mode callbacks), DOS file I/O, then the first `INT 10h`/VBE call.
