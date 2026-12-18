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

## Milestone 2 result: the game runs natively through its whole startup

`host\sttng-host.exe` now gets from the entry point to the point where the game installs its interrupt handlers:

1. Watcom C runtime startup, with the PSP/environment/command-tail patched to host-owned blocks
   (stub jump at obj1+`0xA2602`; lazy patch of `ES:[disp32]` reads).
2. The game prints its own banner on stdout: `Star Trek: The Next Generation, "A Final Unity", IBM Version 1.01a`.
3. Reads `STTNG.INI` through the host's DOS file layer (`C:` = `game\`, `D:` = `cd\data`, the extracted game CD).
4. Finds `D:\sttng.zip` (the resource archive on the CD) with find-first/next.
5. DPMI: memory blocks, interrupt vectors, virtual interrupt flag, locks, descriptor aliases.
6. Hooks **INT 08h** (timer, handler at obj1+`0x358E7`) and **INT 09h** (keyboard), then asks for DOS memory (`INT 31h AX=0100h`,
   256 bytes: very likely the VBE info buffers).

Setup needed: `python tools/bin2iso.py "cd/<game>.bin" cd/final-unity.iso`, then extract it with 7-Zip into `cd\data`.
`UniVESA=OFF` in `game\STTNG\STTNG.INI` (backup `STTNG.INI.orig`): `UNIVBE.DRV` is 16-bit real-mode code that a native
host can't run, and the host provides VESA itself. (This also suits the DOSBox setups.)

Other facts learned:
- Windows places its own heaps and stacks in the game's fixed address range at random (ASLR). The host checks the ranges
  at start and re-launches itself until they are free (usually first try).
- Video memory is not at `0xA0000` in this process: object 1 covers `0x10000..0xE889A`. The game's video access has to be
  intercepted at the VBE level (`INT 10h`/4F05h banks, mode set), not at the address.
- DOS memory (below 1 MB) can only be offered from the gap between the objects, `0xE8900..0xEFFFF` (~28 KB).
  That's enough for VBE info buffers but not for large real-mode buffers.

## Next, in order
1. DOS memory pool in the gap; `INT 31h AX=0100h/0101h`.
2. Timer: a thread that interrupts the main thread (SuspendThread/SetThreadContext) at 72.8 Hz and runs the game's INT 08h
   handler on its own stack frame. This is also the place where pacing/frame rate becomes ours to control.
3. VBE: `INT 10h AX=4F00h/4F01h/4F02h/4F05h`, window and framebuffer, then show it with Direct3D or SDL.
4. Keyboard (INT 09h + port 60h), mouse (INT 33h), then sound.

## Milestone 3 result: timer, VESA mode set, mouse; stops at the sound driver

New in `host\host.c`:

- **Timer**: the game programs PIT channel 0 itself (`out 43h/40h`, captured by the host's port-I/O emulation) to divisor
  **16384 = 72.826 Hz**, matching the DOSBox-X trace. A timer thread (`timer_thread`) waits on the performance counter at the
  *current PIT rate*, then briefly suspends the main thread and pushes an IRETD frame whose handler is the game's INT 08h
  routine. A small trampoline restores the interrupted code, so game code runs natively on the main thread.
  Verified: 2 ticks were delivered into the game's handler and the game carried on normally afterwards. Not yet measured over a long
  run (the game currently stops a few ticks after programming the timer, see below).
- **Port I/O**: `IN`/`OUT` instructions are emulated in the exception handler (PIT, PIC end-of-interrupt, a toggling `3DAh`
  retrace bit, everything else logged).
- **Low DOS memory pool** at `0xE9000..0xEFFFF`: the tail of object 1's 64 KB-rounded reservation. `INT 31h AX=0100h` hands out
  blocks and returns **invented selectors** (`0x1000`+): when the game loads one into a segment register the host emulates the
  `mov sreg` and remembers the base, and `ES:[disp]` accesses are then re-pointed at that block.
- **VBE**: `INT 31h AX=0300h` (real-mode interrupt) answers `4F00h` (info, mode list 101h/110h/111h) and `4F01h` (mode info);
  direct `INT 10h` handles `4F02h` set mode (the game asked for **mode 101h**, 640x480x8) and `4F05h` window position.
  **This is the first video call reached natively.** Banked drawing writes to `0xA0000`, which is inside object 1 here, so the
  display path still has to be built (below).
- **Mouse** (`INT 33h`): installed, 2 buttons; the calls (range, sensitivity, handler) are accepted and ignored.
- The game then loads `D:\legaleze.spr` (legal screen), opens `C:\STTNG\HMIDRV.386` (the HMI sound driver) and stops there.

### The sound wall (next)

`HMIDRV.386` and the HMI library code linked into the game load far pointers (`lds edx,[esp+1Ch]`, segment descriptors
from `INT 31h AX=0000h`/`0007h`/`0009h`). A 32-bit Windows process can't create descriptors, so the driver can't run as-is.
Plan: don't run HMI's driver at all. Intercept the HMI entry points the game uses (init, play sample, play MIDI, volume) and
provide them from the host (OPL/MIDI synth + PCM mixer on WASAPI). First step: find the HMI API calls (function table in
the game code around obj1+`0xCF000`) and see how much of it can be satisfied with stubs so the game gets past startup silently.

### Display (also next)

The game's drawing goes to a 64 KB window at `0xA0000` selected by `4F05h`. Since `0xA0000` is inside object 1 here, plan:
patch the video-memory addresses (found by scanning for `A0000h`-relative accesses) or catch writes to a fake window, copy each
bank into a 640x480 backing surface on bank switch/present, and show that surface with a GPU swap chain at the monitor's rate.
