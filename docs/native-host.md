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

## Milestone 4 result: past startup, first drawing code runs natively

What changed, in the order it was found:

- **Sound: bypassed, not emulated.** The game's HMI sound library loads `HMIDRV.386` (a 16-bit segmented driver), which can't
  run in a Windows process (no LDT, no custom selectors). The game has an `Audio=None` option in `STTNG.INI`, so the host now
  writes its own `STTNG-HOST.INI` (Audio=None, UniVESA=OFF) next to the original and redirects the game's reads of `STTNG.INI`
  to it. The DOSBox launcher still uses the untouched original. `HMIDRV.386`/`HMIDET.*` opens are refused if anything asks.
  **Sound is therefore off in the native host for now** (real sound = a later milestone: either play the game's sample and
  MIDI calls through a host mixer/synth, or write an HMI-compatible replacement for the three or four calls it makes).
- **Memory layout moved.** After the video mode was set, the game cleared its VGA window at `0xA0000`, which in the original
  layout is *inside object 1's code* (object 1 loads at `0x10000` and runs to `0xE8900`). A code-diff-at-fault check showed
  `obj1+0x90000..` zeroed. Fix: both objects are shifted up by `0x3FF0000` (everything internal is a fixup or a relative
  branch, so a uniform shift is safe). The low megabyte is now ours: `0x20000-0x9FFFF` DOS memory pool (DPMI 0100h, real-mode
  segment = address>>4) and `0xA0000-0xBFFFF` an ordinary 128 KB buffer standing in for the VGA window.
- **Timer, now properly.** Ticks reach the game's own INT 08h handler (which chains to the old vector with `pushfd; call far`,
  emulated in the exception handler). Several races were found and fixed:
  - the handler's `mov es, ...` leaked into the interrupted code (the virtual ES base is now saved/restored per tick);
  - `POPFD` can't restore IF in user mode, so a `CLI` is honoured for 1 ms only (game critical sections are microseconds);
  - a tick sent while the main thread is inside exception dispatch is silently lost by Windows (the saved context wins), which
    left the "handler active" flag stuck: ticks now enter through a stub that proves they arrived, and a lost tick is forgotten;
  - the handler's return uses a `HLT` trampoline caught by the exception handler instead of a code stub.
- **Host image pinned** (`--image-base=0x10000000`) so the host executable no longer lands on the game's fixed ranges (this was
  the intermittent "address ranges taken" failure). The self-relaunch retry stays as a fallback.

State now: the game prints its banner, sets mode 101h, loads `LEGALEZE.SPR`, programs the palette (ports 3C8/3C9), starts
scanning for CD directories and loading `STTNG.ZIP`/`STTNG.DIR`, runs timer ticks, draws via banked VBE writes. It then
crashes **deterministically** (after ~8 ticks) in drawing code at `obj1+0x150f2`: `mov eax,[eax+4]` on an uninitialised
`[ebp-4]` (a node pointer that should have been set by an earlier branch). Not yet diagnosed. The cause is data-dependent
(something the game expected from a DOS/VBE call, a file read or an earlier stage), not the CPU.

### Next (superseded by milestone 5 below)
1. Find why that drawing function sees an uninitialised node: check which earlier call it should have come from (callers of the
   function at obj1+0x14f98..0x15100 area) and which input (file contents, VBE info, timer value) differs from DOS.
2. Display: copy the 64 KB window to a 640x480 surface on `4F05h` bank changes and at present time, show it with
   a GPU swap chain at the monitor rate (this is where the frame-rate unlock happens).
3. Keyboard (INT 09h + port 60h) and mouse (INT 33h), then sound and movies.

## Milestone 5 result: the drawing crash was a DOS/4G API detail

The "uninitialised node" at `obj1+0x150f2` was not a game bug. The function walks a chunk list (`MASK`, `RGBP`, `COMP`,
`POSN`, `TIME`... each `tag, size`) of `LEGALEZE.SPR` that the game streams into its buffer. Found by write-watching the node
pointer (`STTNG_HOST_WATCH=<addr>`) and comparing the walked chunks with the file: the data in memory stopped matching the
file, because **DOS/4G returns the full 32-bit byte count in EAX for `INT 21h AH=3Fh`** and the host returned only AX with the
upper half cleared (a 0x32000-byte read came back as 0x2000). The loader then thought the read was short and everything
after it was misaligned. `AH=40h` had the same problem. Both fixed.

Fixes in this round (all in `host.c`):
- `AH=3F/40`: full 32-bit EAX count.
- DPMI `0501` blocks now come from a bump allocator at `0x30000000` so runs are comparable (and watchable).
- `ES:[reg]` accesses through an invented ES selector (`movzx eax, es:[edi]` while reading VBE mode info) are emulated in the
  VEH (common load/store forms), not just the disp32 patcher.
- A tick delivered while the CPU is already raising an exception for the interrupted instruction replaces the context but
  keeps the old exception record; the VEH now recognises the ISR stub and just continues, and the instruction re-faults.

Debug aids added: `STTNG_HOST_WATCH=<hex addr>` (log every write to a dword), `STTNG_HOST_DUMPMEM=<hex addr>` (hex dump at
a fault), `STTNG_HOST_NOTIMER=1` (no tick delivery), and a richer fault dump (locals, argument struct, last interrupted
site).

State now: the game runs past the legal screen (400+ ticks), switches to mode 111h (VBE 4F01 mode info answered), starts
mode 101h again, opens `SAVEGAME.0` (and looks for `savegame.idx`, not present) and keeps running with no fault for
600+ ticks. Nothing is displayed yet.

### Next
1. Display: copy the 64 KB window to a 640x480 surface on `4F05h` bank changes and at present time, show it with a GPU
   swap chain at the monitor rate (this is where the frame-rate unlock happens).
2. Keyboard (INT 09h + port 60h) and mouse (INT 33h), then sound and movies.

## Milestone 6 result: the game is on screen

The host now opens a resizable Win32 window (starts 2x, 1280x960) and shows what the game draws. Bank switches (`4F05h`) save/load
64 KB pieces of a full frame buffer, palette writes (ports 3C8/3C9) feed an 8-bit palette, mode 111h is converted from RGB565.
A presenter thread repaints once per compositor frame (`DwmFlush`), i.e. at the monitor's refresh rate and independent of the
game's 72 Hz tick. `STTNG_HOST_SHOT=<prefix>` saves frames 120/360/720 as BMPs for checking without screen capture.

Verified: the Spectrum HoloByte intro (rainbow swoosh, then logo) animates correctly in the native host.

Honest caveat: presenting at monitor rate only makes the *same* game frames show with lower latency. Real extra smoothness
needs interpolation between game frames (next), since the game redraws at its own tick rate.

### Next
1. Keyboard (INT 09h / port 60h) and mouse (INT 33h) so the game can be driven past the intro.
2. Frame interpolation / smooth presentation; widescreen side panels.
3. Sound and movies.

## Milestone 7 result: keyboard and mouse, stable interrupt delivery

- **Interrupts are no longer injected from another thread.** Setting a thread's context while it is inside a trap (INT, IN/OUT,
  a fault) makes Windows mix the new context with the old exception and eventually fast-fail the process (0xC0000409 or
  0xC0000029 about 20 s into the game). The timer thread now only marks ticks/keys/mouse events pending; they are delivered
  from inside the vectored exception handler, where the context is valid. If the game has not trapped for 1 ms the timer thread
  sets the trap flag, the next instruction raises a single-step exception and the handler delivers. Stable for 60 s+ (3600 ticks).
- **Keyboard:** window key messages become scancodes (E0 prefix for extended keys), delivered to the game's own INT 09h handler;
  port 60h returns the current scancode.
- **Mouse:** INT 33h AX=0/3/4/5/6/0Bh/0Ch implemented; the game's user callback (mask 1F) is called through a register-setting
  stub; coordinates are 8 units per pixel as the game expects. Verified: a scripted click on VIEWSCREEN moves the cursor and
  changes the bridge panel.
- **INT 29h** (DOS fast console output) is the Windows fast-fail instruction; the game's two uses are patched to INT 2Ah.
- Register-based accesses to the BIOS data area (the key ring) are emulated like the ES case.
- **Headless testing:** `STTNG_HOST_HEADLESS=1` (hidden window), `STTNG_HOST_SCRIPT="ms:k:scancode:1|0;ms:m:x:y:buttons;..."`
  (scripted input), `STTNG_HOST_SHOT=<prefix>` (frames as BMP), `STTNG_HOST_INTLOG=1` (every INT, crash-proof).

### Next
1. Playability pass: sound is off, movies (`PLAYER.OVL`) untested, save/load, window scaling/aspect.
2. Interpolated presentation / widescreen side panels.

## Milestone 8 result: sound

The HMI "SOS" sound library is compiled into the game and talks to a 16-bit `HMIDRV.386` driver, which cannot run in a Windows
process. The host leaves the INI at `Audio=SB16`, overwrites the library's entry points with `INT 2Bh; RET` and answers them itself
(`hmi_call`): InitSystem/InitDriver/etc. succeed, `StartSample` (struct: +0 data, +8 length in bytes, +0x14 volume, +0x1c
buffer-finished callback), `ContinueSample` (queue the next buffer), `StopSample`, `SampleDone`, `GetPosition`, `SetVolume`.

- All audio is 16-bit mono PCM at 22050 Hz (the rate the game asks the driver for). The audio thread mixes 32 voices to
  44.1 kHz stereo and plays through `waveOut`; with no device it still advances the voices in real time.
- Music streams through two 64 KB buffers: a voice with a callback plays buffer A, buffer B is queued with ContinueSample; when
  a buffer ends the audio thread queues `callback(driver, 0|1, slot)`, which `deliver_pending` runs on the game thread through a
  stub (far call, game callback ends in RETF), and the game refills and queues the finished buffer.
- InitDriver also returns a far "service" entry the game calls every frame; it points at a RETF.
- Checked headlessly with `STTNG_HOST_WAV=<file>` (the mix is written as a WAV): the intro music and effects are smooth,
  low-frequency-dominated signals (not noise), 60 s with no fault. `STTNG_HOST_NOSOUND=1` falls back to `Audio=None`.
- Not verified by ear. Untested: save/load, MIDI music (if any), per-sample pan. (Movies: see milestone 9.)

## Milestone 9: movies (working)

- Added DOS create-file (INT 21h AH=3Ch/5Bh); the game creates `savegame.0` on start.
- Test hooks: `STTNG_HOST_NOSAVE=1` (hide saved games), script event `ms:c:<obj1 func offset hex>:<obj2 arg offset hex>` calls a
  game function on the game thread (e.g. `c:9998:0` loads movie.map, `c:a1c6:8a3` plays "teaser.fvf").
- Findings: the game plays `.FVF` files itself (`movie.cpp`, no PLAYER.OVL exec found in the code); `movie.map` lives inside
  `STTNG.ZIP`; the movie table has 27 entries (teaser, title, shiptour, warpout1-5, ...). The intro movies are not played on a
  normal start; they are triggered by game events (arrivals, warp). Calling the play function (obj1+0xa1c6) switches to mode 111,
  allocates 8 x 64 KB frame buffers and returns to mode 101 within about a second: the movie does not actually play yet. Cause not
  found; the next step is to trace the FVF open/read path (INT 21h/31h) during a real in-game trigger such as engaging warp.

### Why movies don't play (traced)

- Hook arg `7fff0000+i` passes the name of movie-table entry i (heap addresses move between runs, so don't hardcode them).
  `STTNG_HOST_TRACE=1` single-steps the hooked call and logs the first call to each distinct callee (obj1 offsets).
- The game itself tries `teaser`/`title` at startup (mode 111 then 101 twice, before the save-game open) and fails the same way,
  so this is not a hook artifact.
- Failing path: play fn obj1+0xa1c6 -> obj1+0x79a0 (FVF_Video_Params) -> obj1+0x6aa8 (open) -> obj1+0x11699 -> obj1+0x636c, which
  looks the name up in the resource table at obj2+0x9aafc (hash, obj1+0x5f90). The FVF is not in the table, so it returns -1;
  obj1+0x6aa8 ignores that and reads 0x60 header bytes from handle -1/0 (INT 21h AX=3F01 on BX=0), then the player gives up.
  No `open` of any .FVF is ever attempted. The table is built from STTNG.DIR (zip central directory, has no FVF) and directory
  scans (D:\MISC, VOICE*, SCR, BST; the CD folders do not exist in cd/data), so FVFs on the CD root (cd/data/*.FVF) are never
  registered. Hardlinking the FVFs into game/STTNG made no difference.
- Next: find what registers loose files in that table (the `%s*.*` / `%s%s` scan strings near the `teaser.fvf`/`title.fvf`/
  `shiptour.fvf` strings, and the "To play the cinematic sequence..." message), then make the host or the INI satisfy it.

### Movies: how they play now

All 27 cinematics (`cd/data/*.FVF`) play: the start-up teaser and title, and the in-game ones (warp-outs, arrivals, ...), with
their sound. Esc skips a movie, as in the original. Verified headlessly (screenshots and a WAV of the mix) for teaser, title,
warpout1, warpout3, basarriv, zooarriv and warnshot played back to back; not watched in real time or listened to.

- **Registration.** The game only finds files registered in its resource table (obj2+0x9aafc), and nothing registers the
  CD-root `.FVF` files. The host sends the start-up call of the intro (obj1+0x3c13 -> 0x3c2e) through a stub that first calls
  obj1+0x10f11(name) for every `.FVF` on the CD (after the resource manager has been set up; an earlier hook was undone by its
  re-initialisation). The table's grow-by-20% code (obj1+0x607c) cannot grow a capacity below 5, so registering more than one
  file wrecked the heap: both copies of the divisor (obj1+0x608a, 0x6146) are patched from 100 to 50.
- **DPMI.** 0000/0001 (allocate/free descriptors), 0003 (selector increment), 0006/0007 (get/set base): fake selectors from a
  64-entry table shared with DOS memory blocks, freed again by 0001/0101 so every new movie can allocate.
- **Decoder translation.** The FVF decoder (hand-written asm, obj1+0xd3800..end of obj1) reaches its frame buffers and colour
  tables through ES:, FS: and GS: on every pixel. Windows has no LDT for a 32-bit process (`NtSetInformationProcess(
  ProcessLdtInformation)` returns STATUS_NOT_IMPLEMENTED) and emulating each access in the fault handler costs minutes per frame,
  so the range is translated:
  - `tools/gen_fvf_xlat.py` (Capstone) writes `host/fvf_xlat.h`: one record per instruction (5120) saying how to rewrite it:
    segment access (1615), string instruction, relative branch, jump/call table (5), segment load (18) or plain copy.
  - At run time `xl_get(es, fs, gs)` builds a copy for one set of segment bases: the base is folded into a 32-bit displacement
    (`mov al, gs:[ebx]` -> `mov al, [ebx + base]`), string instructions get `lea edi/esi, [reg +/- base]` around them (keeps the
    flags), branches become rel32 (LOOP as `loop +2; jmp +5; jmp rel32`), jump tables are copied with their entries re-targeted
    (table size is unknown and tables run together, so the copy goes on through zeros and other code pointers), and segment
    loads become UD2. Each copy gets a 64 KB slot in one reserved region; slots are reused least-recently-used.
  - The fault handler switches between the original and the copies: after an emulated `mov sreg` inside the range, on a UD2 in
    a copy (emulate the load or pop from the original bytes, then continue in the copy for the new bases), and when an original
    instruction faults on a segment access. Ticks and sound callbacks are delivered inside the copies too (`IN_GAME_CODE`).
  - Safety net: FS is the thread's TEB on Windows, so an FS: access left in the original code would silently read the TEB; the
    range's FS: prefixes are rewritten to GS: (flat, so such an access faults and is moved to a copy).
  - Bugs found on the way, by comparing the colour table against a recomputation and the decoder's output against the slow
    emulation (`STTNG_HOST_FRAMEDUMP`, `STTNG_HOST_FAKEPOS`): Capstone does not put LOOP in the jump group (the table builder's
    loop was copied with its old rel8: colour noise), and `jmp [ebx + table]` tables were cut short at their first zero entry.
- **Movie sound.** The audio is 8-bit unsigned PCM at 22050 Hz (start flags 0x100; music 0x300 and effects 0x4110 are 16-bit),
  streamed through a 2 KB buffer that the game's callback refills with ContinueSample. The player takes its frame clock from
  GetPosition, which now returns the bytes played since StartSample (across buffers) instead of the position in the current
  buffer, which had frozen the picture.
- Debugging aids: `STTNG_HOST_MOVIETEST=warpout1.fvf,basarriv.fvf` plays movies before the intro; `STTNG_HOST_NOMOVIES=1`
  turns the registration off; `STTNG_HOST_NOXLAT=1` emulates each segment access instead (slow, and wrong for FS: offsets below
  0x1000); `STTNG_HOST_XLDUMP=1` writes each translation; `STTNG_HOST_SAMPLE=1` logs where the game thread is twice a second;
  `STTNG_HOST_SEGSITES=1` lists code sites that needed segment emulation.
- The test hook (`ms:c:...`) runs the called function as an interrupt, so nothing else (timer, sound callbacks) is delivered
  until it returns: a movie started from it freezes. Use `STTNG_HOST_MOVIETEST` for movies.

### Playback fixes and the options menu

- Movie timing (second attempt; the first passed headless tests without an audio device but not on real hardware):
  - The audio device now gets small buffers (4 x 288 frames, refilled from a waveOut event), so the mixer is only ~25 ms
    ahead of the speaker. With 4 x 1024 it ran ~90 ms ahead, and the movie player, which reads its sound from the file in
    step with the clock it gets from GetPosition, could not keep its 2 KB stream filled: the sound had gaps and the movie
    clock ran at ~83% speed.
  - Movie voices also ask the game for their next 2 KB piece ~25 ms before the current one ends (the game only queues the
    next piece from the callback, so asking at the end left a 5 ms gap every 98 ms: a 10 Hz crackle).
  - GetPosition for movie voices reports the position being heard now, from a clock on the performance counter that is
    pulled gently towards waveOut's play position (which moves in coarse, uneven steps); music and effects keep the raw
    mixer position.
  - Measured with the real device open (muted via the ini, `STTNG_HOST_WAV` still records the mix): frames 65.7 ms apart on
    average, 294 of 315 between 60 and 75 ms; no periodic gaps in the movie sound. `STTNG_HOST_PRESENTSTATS=1` logs every
    changed picture; `STTNG_HOST_XSTATS=1` lists the busiest exception sites each second (during a movie: the game polling
    GetPosition while it waits for the next frame); `STTNG_HOST_POSLOG=1` logs the movie clock.
- Movie sound: 8-bit samples get [1 2 1]/4 smoothing in place of the Sound Blaster's output filter; the movies' alternating
  0x7f/0x81 "silence" otherwise plays as an 11 kHz whine.
- Display: a bank switch and the presenter's snapshot now exclude each other (an SRW lock; re-selecting the mapped bank is a
  no-op). The game's pointer code re-selects banks constantly, so the earlier retry-until-no-switch snapshot gave up and
  showed a copy taken across a switch: one bank's picture in another bank's place (a strip of the screen repeated lower
  down, pointer included). Measured with the pointer circling on the bridge (`ms:w:<duration>` script event, frames saved
  every 15 with `STTNG_HOST_SHOTEVERY=15`): 11-38 bad frames in ~300 before, 0 after. The presenter also waits (up to
  12 ms) for 2 ms without a bank switch, so it shows finished pictures.
- Tests can build a second copy (`$env:HOST_OUT="sttng-host-test.exe"` for `host/build.ps1`) while the game is running.
- `STTNG_HOST_MUTE=1` opens no audio device (tests); the voices still advance in real time and `STTNG_HOST_WAV` still records.
- **F10** opens the host's options menu (the game's Esc stays the game's): Video (fullscreen, also Alt+Enter; keep 4:3 /
  whole-number scaling / stretch; smooth scaling; 1x/2x/3x window), Audio (volume, mute, also Ctrl+M), Game (intro movies at
  start-up). Saved in `host/sttng-host.ini`. With intro movies off, the intro routine still runs its start-up work after the
  two play calls (returning from it straight away ends the game).
- Sound effects (start flags 0x4110, e.g. doors) are 16-bit **stereo**: checked on a door sound, each channel is smooth on its
  own while the interleaved stream is not. Played as mono they ran at double speed with a loud high-pitched tone. The mixer now
  mixes in stereo (mono voices to both sides). `STTNG_HOST_SNDDUMP=1` saves one-shot samples as raw files for this kind of check.
- Test copies: `STTNG_HOST_LOG=<file>` gives a run its own log; the options file is `<exe name>.ini`, so a test build
  (`sttng-host-test.exe`) never touches the player's settings.
- Streamed sounds with start flags 0x110 (doors) are 16-bit stereo too; they were taken for 8-bit and played as raw noise.
  8-bit is now only the movie sound (0x100). Seen so far: 0x100 movie (8-bit mono), 0x300 music (16-bit mono), 0x110 streamed
  effects and 0x4110 one-shot effects (16-bit stereo).
- Audio: 6 x 288-frame buffers (~39 ms) and a time-critical sound thread, as a margin against crackles from late refills.
- **Options panel** (OPTIONS button on the game's Esc pause panel; it replaced the F10 key), drawn in the style of the game's pause panel (grey frame, blue LCARS screen, grey
  buttons): fullscreen, shape (4:3 / sharp / stretch), smooth scaling, window size, volume, sound on/off, intro movies, quit,
  resume. The game is paused while it is open (no timer ticks, the mixer stands still, input goes to the panel). Esc or RESUME
  closes it. Script event `ms:o:` toggles it in headless tests.
- The game's pause panel is recognised by 64 of its pixels (`g_pause_sig`, captured from the game; 52 must match, since the
  pointer or a lit button may cover some). While it is up, the host draws an OPTIONS button in its empty bottom-left corner
  (146,430)-(286,466), beside RESUME; a click there opens the options panel and is kept from the game.
- **Pointer.** A Windows pointer, moved by Windows itself, so it does not wait for the game or the picture (`cursor_update`). The game
  drew its own from its mouse callback (obj1+0x248fd -> 0x24600), so it lagged by the callback's turn and a presented frame (33 ms
  typical, 68 at worst in a 1708x960 window). obj1+0x24600 is patched to a plain return, and the pointer is made from the game's data:
  picture [obj2+0x683b8] (pairs of AND, XOR bytes), size +0x683a8/ac, tip +0x683b0/b4, hide count +0x683c0; scaled with the picture and
  remade when the picture, palette or size changes. The options panel uses a copy of the arrow (`g_arrow`). INT 33h AX=4 (the game moving
  the pointer) is answered with a move event at the real position. Saved test frames no longer show a pointer;
  `STTNG_HOST_SHOTCURSOR=<prefix>` saves each pointer picture.
- Crash on the TACTICAL button: a REP MOVSD (obj1+0x6629) read 3 bytes past the end of a DPMI 0501 block into the next,
  uncommitted page. DOS has memory there, so the game never noticed. Each block is now backed up to a 64 KB boundary with
  at least 64 KB to spare after its end.
- **Ship turning tied to elapsed time.** Ships in tactical spun far too fast. Slowing the game clock changed nothing; a frame
  cap helped but made everything sluggish. The cause, found with hardware write breakpoints on a ship's orientation:
  - The ship update at obj1+0x7bc6a moves ships by elapsed time (`[ebp-0x24]` = ticks since the ship's last update / 291.3,
    capped at 0x246 ticks), but turns them by a fixed amount per call: the three turn amounts (floats `[ebp-4]`, `[ebp-0xc]`,
    `[ebp-8]`, the control-input rates at ship+0x12c+0x34 times a speed table) are rounded into ship+0x18..+0x20, and
    obj1+0x7e3f7 applies them to the angles (ship+0x24..+0x2c, 14-bit, 0x4000 = 360 degrees) once per frame.
  - The host puts an INT3 at obj1+0x7c1e4, where those floats are ready, scales them by `dt * 20 * turn_speed / 100`
    (a ship turns per second what it turned per frame at 20 frames a second), keeps each ship's rounding remainder (an angle
    unit is 0.022 degrees and would round away at high frame rates), stores them and continues at obj1+0x7c20e.
  - Measured while holding the up arrow (DELEGATE off): 79 degrees/s uncapped against 61 at a 20 fps cap, where before it
    was several times faster; the rest is probably the input rates ramping up per frame while a key is held.
  - TURN SPEED in the options panel (25/50/75/100/150/200 %, `[game] turn_speed`). The frame cap stays, off by default, as
    `[game] combat_fps_cap` in the ini only.
- Test helpers for this: script steps `ms:T:` (wait for the tactical screen, then count later times from there), `ms:d:`
  (dump obj2 and the DPMI blocks to `STTNG_HOST_DUMPDIR`), `ms:M:` (find orientation matrices, hardware write breakpoints on
  four), `ms:A:` (move them to the busiest object's angles); `STTNG_HOST_SHOTTAC` (screenshots only in tactical),
  `STTNG_HOST_SHOTFROM`, `STTNG_HOST_SAMPLE=<ms>`. In tactical, turning with the arrow keys needs DELEGATE off.
- Test helpers: `STTNG_HOST_PORTLOG` (port reads), `STTNG_HOST_FRAMELOG` (game clock at each frame start),
  `STTNG_HOST_THROTTLE=<ms>` (slow the game's drawing after 32 s); saved shots log the game clock.
- **Tactical target list.** Each ship object (in the DPMI blocks) points at its description at +0x14 (`USS Enterprise NCC-1701-D\n...`,
  `Garidian Warbird class ship.\n...`, with a literal backslash-n) and at the ship it aims at at +0x548. The Enterprise's +0x548
  is the target the SENSORS panel shows (setting it switches SENSORS at once). The host finds the ships once a second while
  tactical is up (description pointer at a string start, target 0 or another ship), lists the others in a TARGETS panel over
  the top-right corner of the 3D view and, on a click, writes that ship into the Enterprise's +0x548; the panel takes those clicks,
  the game gets the rest. Not yet checked: ships that are destroyed or leave (they may stay listed), and fights with
  several ships of one kind (numbered "Garidian Warbird 1", "2"). Test steps `ms:U:` (click the bridge's tactical console until
  tactical is up), `ms:R:` (click the first red marker in the grid), `ms:X:` (log ships, retarget the Enterprise).
- **WIDESCREEN.** Options panel button and `[video] widescreen` (default on when the primary monitor is wider than 4:3). The
  picture becomes 854x480; screens other than tactical are shown 4:3 in the middle. Tactical gets its own layout, with a 3D view
  the game itself draws wider and at the window's resolution:
  - The 3D renderer is set up by obj1+0x8a6cf from the view block at obj2+0x7838c (x0, y0, x1, y1, width, height, offset; the
    tactical split view is 319,23 320x220, FULL is 0,19 641x278): buffer base 0x1214ac = back buffer [0x1534c] + offset, pitch
    0x1214c0 (640), size 0x1214c4 x 0x1214c8; the depth buffer is sized from those. An INT3 on its call to obj1+0xacc68 points the
    320x220 view at a host buffer (pitch 2048) at 534x220 times twice the window scale (supersampled, at least 2x, at
    most 2048 wide; `[video] view_supersample=0` for the window scale), filtered down on display: smoother edges and
    textures, at the same frame rate in tests (about 60 fps at 2048x840 and at 1068x440). Logged every 10 s.
  - obj1+0xa99b4(fov): focal length = half the view width / tan(fov/2), fov in 1/16384 turns (0xaab = 60 degrees); the vertical
    scale follows the height, so a wider view would stretch. The host's INT3 there widens the angle instead (88 degrees at 534
    wide), which keeps the original scale and shows more to the sides.
  - The tactical frame (obj1+0x72980) clears the game's view (0x4a94), draws the stars (0x75356), then starts the 3D frame
    (call 0xacd34 at obj1+0x729d3). The INT3 there keeps the finished frame for display and starts the next one from the game's
    stars, placed by their offset from the middle and repeated every 320 pixels for the wider sides.
  - The layout: top bar extended, with the game's HAIL (or BRIDGE) and ENGINEERING buttons shrunk side by side at its right
    end; grid, arrows and the tab panel as they are; the 3D view 534x220 at 319,23 (drawn by the host at full resolution over
    the scaled picture), the target list over its top right; the weapons row moved under the view's middle; in place of the
    game's status box, two 185-wide panels with the same readings for the target and the Enterprise: the game's picture of
    the ship, every shield section, the main systems grouped (sensors, phasers, torpedoes, tractor, life support, computer,
    warp, impulse, reactor; only those the ship has) and the shields' total. Every ship's systems object is at ship+0x564
    (the Enterprise's also at [obj2+0x996a8]): records at +0x20, count at +0x24. Pointer positions are mapped back to the game's (`wide_map`); clicks on the
    host's own parts don't reach the game.
  - Panel pictures: obj1+0x81ebb(mode) draws the open tab's panel (0 DAMAGE: the Enterprise, `[0x121380]+0xc`; 1 SENSORS: the
    target, `+4`). The ship pictures themselves are drawn only by the tab's page when it opens, so the host copies them from
    the back buffer while DAMAGE or SENSORS is open and keeps one per ship class (ship+0x1c), with the palette they were drawn
    with (each tab loads its own colours for the upper entries). For a class not kept yet the host has the game draw that
    tab's page (obj1+0x21144, page [obj2+0x996a4] + 0x14 + tab * 16; DAMAGE 2, SENSORS 5) into the scratch screen first, and
    puts the palette back. With DAMAGE open the game works out the target's shield colours as all zero; those are not taken. The shield
    sections use palette entries 245-255, set every frame from the ship's shields (obj2+0x12134c, the palette copy at
    0x11f9c7): an INT3 at obj1+0x72b74 (after the tab is drawn) has the game run 0x81ebb for both ships into a scratch screen
    (back buffer pointer [0x1534c] and the row table obj2+0x60350 swapped, the last-shown ship [0x121348] cleared) and keeps
    their colours, then puts everything back.
  - Reads of game memory from the display thread go through ReadProcessMemory (`sread`): a DPMI block can be freed under it.
  - Ship systems: `[obj2+0x996a8]+0x20` is the Enterprise's system list, 0x9c bytes each, name first, +0x30 current power
    (shields: x100 / 1.334 = the MW the status box shows), +0x34 capacity after damage, +0x38 design maximum; the shield sections
    are entries obj2+0x77f1c[0..7] (Dorsal Fore, Ventral Fore, Nacelle Port, Lateral, Nacelle Stb, Engineering, Dorsal Aft,
    Ventral Aft). SYSTEMS = average capacity/design of entries 8-31 (sensors, phasers, torpedoes, tractors, life support,
    computer cores, engines); no hull figure found yet.
  - Phaser beams are drawn by the 3D renderer, so they are in the wide view (checked frame by frame after Worf's shots; at
    2048x840 a beam is several pixels wide). The game's own 2D in its small view (seen: "SCANNING SECTOR" at the start of a
    fight, before the ships are known) was covered by the wide view: the host now takes the lit pixels of the game's view area
    that have a lit neighbour (the stars are single pixels) and differ from the stars at the frame start (copied in the frame
    INT3), skipping the game's pointer and the target list, and draws them over the wide view at +107 (same scale), both in the
    picture and in the full-resolution view. Fewer than 12000 pixels, else it is not an overlay.
  - Leaving tactical (a hail from the enemy, the bridge): the host kept the wide layout for 30 frames of grace (meant for the
    pointer covering the TACTICAL label), so the 3D view, list and panels were drawn over the hail screen. The palette indices of
    the 48 signature points are now learnt whenever the colours match; a frame matches by index too (the red flash when the ship
    is hit turns palette entry 0 red: the colours change, the indices don't, and the flash reaches the wide view, whose
    background is entry 0 as well), and fewer than 30 index matches (another screen) ends the wide layout at once. The game's
    FULL view (641x278) is shown 4:3, as before.
  - Not done: stars in the wider sides repeat the middle's; the render size is chosen when tactical starts (resize then
    re-enter).
  - Test helpers: `STTNG_HOST_VIEWDIFF=<prefix>` (save the game's picture and the wide picture when more than stars is drawn in
    the game's view area), `STTNG_HOST_SHOTFIRE=<prefix>` (save the next frames and the full-resolution view when Worf fires).
  - The plain stretch of the top bar (x 600-813) belongs to the host: clicks there go nowhere.
  - Test helpers: script step `ms:W:x:y:b` (pointer at a picture position, through the mapping), `STTNG_HOST_SHOTVIEW` (also
    save the full-resolution view).
- **Worf's tactics.** With DELEGATE on (byte +0x75 of [obj2+0x996a4], with obj2+0x120d95 set) the game runs Worf's AI
  (obj1+0x67324, called by the ship update at obj1+0x84d71) for the Enterprise each frame. On its own it fires torpedoes
  (fire orders, obj1+0x75e1a(ship, flag, spread): the weapon is picked by obj1+0x77290 from the side facing the target, always
  tube 6 fore or 7 aft) when the target is in an arc, phasers (obj1+0x7743d(ship)) only one chance in three every ~5 s inside
  6500 units, retargets freely, and in the fights tried never steered (its chase, which writes a destination: ship+0x1b8..
  +0x1c0, +0x1c4 = 1, speed at +0x190, was never reached). `[game] worf_tactics` (default 1) adds, in `worf_think`, run twice
  a second from the tactical frame's INT3 (game thread; when he fires the host calls the game's function from there):
  - who: only the ship the captain picks in the target list (row NO TARGET at the top clears it); Worf never picks one.
    With no target his AI call is skipped (INT3 at 0x84d71), so he holds fire. The game picks a target for the Enterprise by
    itself when a fight starts, so with DELEGATE on the Enterprise's target (+0x548, which the list highlights) is kept at
    the captain's: NO TARGET until he picks. A change made after DELEGATE went on and within 1.5 s of a click in the game's
    own screen counts as the captain's pick. When the target is destroyed it goes back to NO TARGET.
    A ship counts as attacking (red in the list) while it is armed (phaser/torpedo capacity left) and once it aims at the
    Enterprise and fires (its weapons' charge drops), or our shields drop while no other ship aims at us. (Before, any drop
    of our shields marked every ship aiming at us, so the Shuttle went red when only the Warbird fired.)
  - how: ATTACK closes in towards the side of the target whose shield section is weakest (its heading from its
    movement), at 999 / 600 / 300 as it gets near; phasers every ~1.5 s inside 6500, torpedoes as well once the target's
    shields are under 35%. EVADE when our shields are under 30%: away from the target (the aft towards it, torpedoes from
    the aft tube) until they are back over 60%. (A fore section under 15% used to start it too; with the rest fine the way
    out came at once and he flipped between ATTACK and EVADE every half second; waiting for the section instead kept him
    running all fight, as a section does not recover.)
  - the list shows attacking ships in red and a gold marker on the row of the ship Worf is fighting (hollow while he evades).
  - TACTICS button (wide tactical layout, left of PHASERS / BOTH / TORPEDOES at picture 320-419 x 249-294, empty there;
    shown while DELEGATE is on): what Worf is doing (ATTACK, EVADE, STAND BY with no target) and who decides: TACTICS: AUTO
    (blue) is Worf, TACTICS: ORDERED (gold) the captain. A click cycles AUTO -> ATTACK -> EVADE -> AUTO; an order holds
    until changed (the target still comes from the list). Not in the 4:3 layouts, which have no room there.
    A destroyed ship (its +0x24 set to 1; the object stays, so it stays listed) is grey with DESTROYED and can't be picked.
    What he is doing (ATTACKING AFT SHIELD, EVADING, STANDING BY) is only logged now; it was a line under the list.
  In a test fight: 22 phaser and 4 torpedo shots, the Warbird's shields from 1344 to 98.
- **Crash fix: late single steps.** The timer thread delivers interrupts by setting the trap flag on the game thread; a
  trap could land after another exception had already taken the request (and Windows reports the flag cleared). The
  handler passed it on, the system's handlers (on the host's stack, while the game runs on its own stack) failed with
  C0000029, and the game died ("jump to null" in the log, at random times). Such traps are now taken as late deliveries.
- **Crash fix: freed sound node.** About one combat in 12-30 died with an access violation at obj1+0x1358e (`mov al,
  [ebx+0x5c]`, EBX = 0). The sound update obj1+0x134a4 (main thread; busy flag obj2+0x9ee74) walks the sound list (head
  obj2+0x9ee78; node +0 sound, +8 next; `remove` obj1+0x1b76f frees the node, and the game's heap zeroes freed blocks between
  USED/FREE markers) and takes the next node before handling the current sound. States 3 and 6 call obj1+0x1322c, which
  first frees every finished sound in the whole list (obj1+0x12474, when obj1+0x125b8 says so); when that is the node the walk
  goes to next, the walk reads the freed node. A bug of the game's (the host's zero-length streaming samples, which finish at
  once, make it likelier). Traced with `STTNG_HOST_SNDLIST=1` (every write of the list head, with the interrupt state): all
  on the main thread, but that trace saw only writes of the head; freeing a node in the middle writes the node before it.
  The fix: the walk's first two instructions (obj1+0x1358b, `mov ebx,[ebp]; mov al,[ebx+0x5c]`, 6 bytes) become `call stub;
  nop`. The stub (57 bytes of machine code the host writes at start-up) looks for the node in the list: found, it does the
  same two moves; not found, it ends the pass the game's own way (EBP = a dummy node whose next is 0, AL = 7: no state, so
  the loop's test of the next node ends it and its exit clears the busy flag; the next update handles the rest moments
  later) and counts it (logged by the display thread). `STTNG_HOST_NOSNDFIX` leaves the walk as it was (testing).
  Tried first: an INT3 on the walk. The game waits for sounds in a loop that runs the walk every few microseconds, so it
  trapped all the time; at first it never delivered interrupts (the timer thread's trap flag is lost while the thread sits
  in a handler: no tick or sound callback ran and the game stopped at start-up), and delivering them from the handler
  (`sstep_settle`, as early INT3 handlers do) still left rare start-up stalls. The COUNT and SNDLIST test hooks deliver
  from their handlers too now. Then INT3s only after the two calls of obj1+0x1322c: 6 crashes in 24 fights, as other paths
  free nodes too. Result with the stub: 24 fights, no crash, 5 passes ended at a freed node (each would have been this
  crash).
- Test helpers: `ms:S:secs` (log both ships' shields, weapons, positions, Worf's destination and AI timers once a second),
  `STTNG_HOST_COUNT=off,...` (count hits on obj1 offsets holding a push ebx or a call), `STTNG_HOST_NOTURN` (leave ship
  turning to the game).
- **Tactical map zoom (any layout).** The scroll wheel over the grid zooms it, and tactical starts 30% closer than the game's
  default. The map's scale block at obj2+0x77ae8: range (int, 40000 at the start), grid cells (int, 4-64, a cell is 193/cells
  pixels), four floats the projection reads; the marker size at 0x77b04 and a line value at 0x77ee4 go with it. The game's
  arrows zoom by 2 (obj1+0x7a7d2 in, needs cells < 64; 0x7a5df out, needs cells > 4; each also clears the ships' trails). On the
  tactical frame's INT3 (obj1+0x729d3) the host runs the same routine with its factor (`mov [0x77b00], imm32`) patched to the
  step it wants (0.84 per notch), returning to the INT3, then sets range, cells, marker size and line value exactly. Test step
  `ms:Z:n` (n notches, + closer).

## Save / load and AUTO-SAVE

- **The game's own saves work in the host** (tested headless): Esc pause panel, SAVE, a slot, Enter writes
  `game\STTNG\SAVEGAME\savegame.<n>` (about 15 KB) and `savegame.idx`; LOAD and a click on a slot reads it back, fades out and
  carries on (bridge, 40 s with no fault). Nine slots.
- How the game does it (ADMINMNU.CPP, the start of obj1): `save(slot)` at obj1+0x265 (cdecl; slot 0-8 writes
  `savegame.<slot+1>`, -1 writes `savegame.0`), `load(slot)` at obj1+0x81. `savegame.0` is the new-game copy: written at
  start-up when it is missing (obj1+0x329f), loaded by NEW. `savegame.idx` is the nine slot names, 9 x 31 bytes (30 characters
  each), written by every save from the table at the first of nine pointers at obj2+0x99508. That table belongs to the pause
  panel: allocated and read from `savegame.idx` when the panel opens, freed when it closes, the pointers left behind.
- When `savegame.idx` exists the game opens its pause panel by itself at start-up (obj1+0x52014), so you can load.
- The empty `savegame.0` found before (0 bytes, 18 Dec) came from the `STTNG_HOST_NOSAVE` test hook: it also refused the C
  library's reopen of the file being written, and the game never rewrites a `savegame.0` that exists. The hook now hides
  read-only opens only, and the empty file was removed (the game wrote a proper one at the next start).
- **AUTO-SAVE** (`[game] autosave` = minutes of play, default 10, 0 = off; `autosave_slots` 1-4, default 3; also an
  AUTO-SAVE item on the OPTIONS panel: OFF / 5 / 10 / 15 / 30 MIN). The host calls the game's `save(slot)` itself:
  - where: the game's UI event loop (obj1+0xbe4d) runs one pass per event; the INT3 is on its call of obj1+0x2bc19 at the top of
    a pass (obj1+0xc13e). A save is made only when that loop is the outermost one, a main screen such as the bridge, where Esc
    would open the pause panel (the bridge's Esc handler obj1+0x50fac opens it with no conditions): no return address up the
    EBP chain inside the loop function. A menu or dialog runs a nested loop, so no save then. Also not while tactical, the
    game's pause panel or the options panel is up. The host calls save from the INT3 and returns to it, as Worf's code does.
  - when: after `autosave` minutes of play, counted by the presenter while neither panel is up. A pass happens only when an
    event arrives, so a due save waits for the next input or game event (a few seconds at most in the tests).
  - slots: the last `autosave_slots` of the nine (3: slots 7, 8, 9), named `AUTO 19 Dec 17:10`; these names show in the game's
    LOAD list. Empty slots first, then the oldest file. A slot whose name the host did not write (no `AUTO ` prefix) is a
    player's save and is never overwritten; if all of them are, no auto-save (logged).
  - names: because the game's name table may be freed memory, the host loads `savegame.idx` from disk into a table of its own
    (the game's defaults "Save Game n" when there is none), points the nine pointers at it for the save and puts the game's
    pointers back afterwards. (Writing into the game's table corrupted it: the save's own file buffers reused that memory.)
  - feedback: "AUTO-SAVED SLOT n" in the top-right corner of the picture for 3 s.
- Tested headless: forced and timed (1 minute) auto-saves on the bridge; rotation 7, 8, then 7 again with a player's save in
  slot 9 left alone; names of the other slots kept; a request while the pause panel was up waited until it closed; an auto
  slot loaded from the game's LOAD list after a restart. Not tested: auto-saves on an away mission (expected to work the same
  way if its screen runs the outermost UI loop; check the log for `autosave:` lines), and loading a save made in a different
  place than where the load is done.
- Test helpers: script steps `ms:P:` (wait for the game's pause panel, pressing Esc every 5 s; later times count from then)
  and `ms:V:` (auto-save at the next chance); `STTNG_HOST_ASLOG=1` (log the slot names after each auto-save);
  `STTNG_HOST_COUNTBT=1` with `STTNG_HOST_COUNT` (log the return addresses up the EBP chain on the first hits).

## Tactical camera, WASD / strafe, bridge sides

- **CAMERA buttons** (wide tactical, right of the weapons row; `[game] tactical_camera`): AUTO is the game's own cuts, SHIP keeps
  the 3D view on the Enterprise, TARGET on the Enterprise's target (the Enterprise while it has none). The game's camera
  object is the pointer at obj2+0x121344 (position at +0x1c, angles +0x10; obj1+0x7f7cc updates it each frame). It cuts to
  ships through obj1+0x7f45c (event shots: a ship firing or hit, queued in the table at [obj2+0x121340]) and obj1+0x7f3d6
  (ship, preset); the fall-back is the Enterprise. INT3s on both first bytes drop the event shots and swap the ship; the
  captain's own VIEW button / camera key (obj1+0x7f924, return address obj1+0x7fa3a) are left alone.
- **DELEGATE off, tactical:** W/A/S/D act as the arrow keys; Q/E slide the Enterprise sideways (the host adds the ship's right
  vector, row 0 of the orientation matrix at ship+0x64, times 220 units/s to ship+0x12c; forward is row 1, up is Z).
- **Bridge sides:** `host/bridge_sides.bin` (107 x 362 BGRX, left then right; made from an AI outpaint) is drawn in the side
  bars while the 640 picture shows the bridge, recognised by the static pixels in `host/bridge_sig.h`.
- Test hooks: `STTNG_HOST_CAMLOG=1` logs the camera object and ship positions every 500 ms.
- **Viewscreen sides:** `host/viewscreen_sides.bin` does the same for the "Standby for transport" viewscreen scene (`vs_sig.h`).
  Both strip files are AI outpaints of the game's own pictures, so they are gitignored (`*.bin`) and stay local; without them
  the side bars are simply black. Both scenes are recognised while the palette fades (brightness is fitted from the signature).
- **Palette hook:** INT3s on the game's four palette-upload loops (obj1+0x23b5f, 0x23c1a, 0xd3887, 0x23b20) do a whole
  upload at once instead of one trapped OUT per colour byte (768 per palette); fades and the tactical load were mostly that.
  `STTNG_HOST_NOPALHOOK=1` turns it off.
- **Worf releases the ship:** the speed/destination he wrote (+0x190, +0x1b8, +0x1c4) are put back when he stands down, or
  the game took the leftover speed 999 for a trip to warp on leaving tactical. `STTNG_HOST_KILLAT=ms` marks the hostiles
  destroyed after that long (testing). FACE and the new EVADE (run to 12500, then hold) are described in the tactics notes.

## Ship models, explosions and the warp after a won fight

- Models are `NAME.3DV` (parts, vertices, UVs, normals) and `NAME.MTL` (36-byte records: average colour, image name at +16).
  Axes: x right, **y down**, z forward. `tools/ships/` converts and installs new ones (`exp_ship.py`, `conv_ship.py`, `mkmtl.py`,
  `patch_zip.py`; `patch_zip.py --revert` restores the original archive, `game/STTNG/*.IMG.orig` are the original loose pictures).
- **Damaged textures**: when a ship is hit the game swaps each texture `X.IMG` for `DX.IMG`. A replaced texture needs its own
  damaged version (`mkdamage.py`), or the ship wears the old model's skin from the first hit on. `STAT*.IMG` have none.
- The lights about double a texture's brightness: light hulls need darkening (`GAIN`, `SAT`, `SOFT` in `conv_ship.py`).
- Explosions: four sprite sets, table obj2+0x120d78, picked at random by obj1+0x6a6e0(ship). One is drawn green and the big one
  uses colour 245 (magenta); `boom_recolour` in the host maps all four to fire colours once they are loaded.
- Warp: ships are run by "TACTICS" scripts (`*.BIN`). Only `ENTERPRS.BIN`, page WARP_TO_STARBASE (command 44, argument 2), ends
  a fight by warping out: obj1+0x7ef28 orders a course (obj2+0x120350 = 1, speed 730) and exit code 0x104. The host refuses it
  while DELEGATE is on. What makes the game pick that page is not known. The log has `course:` lines for these variables.
- **The warp in the middle of a fight** is a different thing: the jump obj1+0x7e8c1(ship). It plays a warp-out film, moves the ship
  far along its heading, empties both warp engines and returns to the same fight (standing down the alert if all enemies are then
  110000 away). With DELEGATE on the game's captain AI (obj1+0x67324) flies the Enterprise under the host's Worf and orders it when
  its target is about to blow itself up. An enemy under 20% strength starts a self-destruct (obj1+0x65bdc: ship+0x7a8 = now +
  5820 ticks, 20 s); in the last 1455 ticks (5 s) the AI jumps. At zero (obj1+0x6ca4d, 0x6bc04) the blast hits the ship it was
  targeting three times, each ((11250 - d/2) / 714 + 6.75)^2 * strength * 64 / 250, nothing beyond d = 22500. A ship destroyed by
  weapons does no such damage. The host's Worf leaves as soon as the countdown starts: straight away from the ship at full
  impulse, whatever his orders, with a banner over the 3D view. 900 ticks before the end he works out from his real opening speed
  whether he will be beyond 22500, and orders the jump himself if not; the AI's own order is refused meanwhile. Test:
  `STTNG_HOST_DOOMAT=ms` starts the first hostile's countdown, `STTNG_HOST_DOOMLEFT=ticks` sets its length.
- Worf's target: the captain's pick; with none, the first ship seen firing at the Enterprise, unless NO TARGET was picked.
- Testing without a save: `STTNG_HOST_NOSAVE=1`, script `1:U:` (new game, opening fight after ~40 s). `STTNG_HOST_KILLAT`,
  `BOOMAT`, `WARPAT` (ms after tactical opens) destroy the Warbird, show only its explosion, order the warp
  (`STTNG_HOST_WORFWARP=1` lets it through).

## True colour in the tactical 3D view (host/tcview.h, host/tcdraw.c)

The game draws in 256 colours: shading, glows and see-through parts are looked up in palette tables. Instead the host always draws the wide tactical 3D view itself, in 24-bit colour.
It needs WIDESCREEN; the other screens and the game's own FULL view stay 256-colour art.

- **Hooks.** Every polygon goes through obj1+0xacd70 (with z-buffer) or obj1+0xaceb8 (without): cdecl (vertices, surface, type, n,
  transparency 0..0x4000). The hooks only record the call; the game's own drawing is skipped. A vertex is 7 ints: x, y, z (bigger is
  nearer), blend to the fog/shine colour, brightness (65536 = 1x), u, v (16.16). `type & 31` says flat/textured/shaded; types 2, 6, 9
  and 11 have holes where the texel is 0.
- **Drawing.** 8 worker threads, bands of 32 rows, SSE2, perspective-correct bilinear sampling with mipmaps. tcdraw.c is compiled
  separately (-O3 -msse2) because the rest of the host must not use SSE on the game's stack.
- **Exact corners.** The game rounds projected corners to whole pixels and depth to a few hundred steps, so each corner of a slowly
  moving ship jumped by itself. It keeps the corners before projection next to them (projected obj2+0x17184c with obj2+0x171dc4, and
  0x1712d4 with 0x170fb4 when the clipper has swapped them; 16 bytes each: x, y, distance, clip flags). The host projects those again
  without rounding; a triangle whose exact corners are more than a pixel from the game's keeps the rounded ones (`tc_check`).
- **Smooth edges, closed gaps.** Bands are drawn 2x as fine both ways (`TC_AA`) and averaged. Ship parts whose edges do not quite meet
  let space show through as dotted black lines; `tc_close_gaps` fills empty runs of up to 4 fine pixels between equally distant surfaces.
- **Light.** The game has one light plus 0.55 from everywhere, so ships looked flat. `tc_lights` rewrites its table (obj2+0x146f64, count
  +0x14707c, light from everywhere +0x147088) every frame of the wide view: a strong sun, a weak light from the other side, 0.30 from
  everywhere. The sun stays put, so a ship's lit side changes as it turns. Coloured parts of the Enterprise's textures (engines, lit
  windows) shine by themselves (`glow`). Test: `STTNG_HOST_LIGHT=all,x,y,z,x,y,z` (the length of x,y,z is the strength).
- **Enterprise textures** in `host/hd` are 2048x2048 (the 1024 ones, kept in `host/hd/1024`, upscaled with Real-ESRGAN x4plus and halved).
  The damaged copy of one takes about 60 ms to make, once, when that part is first hit.
- **Sky** (`host/tcsky.h`). The game's own stars are 2D dots pushed about by the camera's turn, repeated every 320 pixels in the wide
  view. The true-colour view has 15000 stars fixed in space, a Milky Way and nebulae, made from noise at the start (about 0.4 s, on its
  own thread; black until then). The camera is the library's view matrix, obj2+0x121e94 (point of the view = point of space * matrix;
  the middle axis is up), read at the first polygon of a frame. Kept dark so that ships and shots stand out: `sky_colour`.
- **One blit per frame.** The window picture is made of several blits (the whole at 480 lines, the sharp view on top, target list,
  pointer). Done on the window itself, the compositor showed the coarse view without the sharp one in 7-12% of samples: the ship
  seemed to vibrate. They now go to a bitmap that is copied to the window once.
- **Textures.** `host/hd/NAME.bmp` (24-bit, any size) replaces the game's `TEXTURE\NAME.IMG`; without it the 8-bit texture is used.
  The folder is not in git (made from game art). A thread of its own reads all of it when the game starts (1 to 30 s, by how busy
  the disk is); until a picture is there its 8-bit version is shown, so a fight never waits for the disk. Holes come from the 8-bit original. A ship that is hit gets a nameless copy of its
  texture with burn marks: a copy that matches at least half of a known original gets the full-colour texture, darkened the same way.
- **Effects.** Small nameless pictures with holes (explosion frames, shield hits) are enlarged 4x, smooth and with soft edges.
- **Speed.** 210-250 frames per second at 2048x840 in a test fight (280-325 before the 2x finer drawing), next to 150-180 for the game's own drawing (both at once).
- **Making them.** `tools/ships/conv_ship.py` with `HD=2` writes `OUT/hd/*.bmp` next to the 8-bit textures of a converted ship.
  `tools/ships/mkhd.py` makes the rest from the game's textures upscaled 4x (Real-ESRGAN). The upscaler can fail halfway on a busy
  GPU and still write garbage; mkhd.py compares each picture with its original and leaves out those that do not match.
