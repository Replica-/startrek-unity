# Why it runs badly, and what to try

Notes from reading the eXoDOS setup (`dosbox\exodos-original\`) and the game's own `STTNG.INI`.
None of these changes are tested yet. Each is an opt-in overlay, so the default launch stays exactly as eXoDOS ran it.

## What the current setup does

- **DOSBox ECE r4230**: an SDL1 build of DOSBox 0.74 from around 2019, with fixed `cycles=30000` and `core=auto`.
- **30000 fixed cycles is about a 486DX2-66**, the game's *minimum* spec. Final Unity renders 640x480 SVGA
  scenes and plays CD video, and it recommends a Pentium 90. At this speed you get slow away-team screens,
  choppy movies and slow space combat. This is the most likely cause.
- `core=auto` only switches to the dynamic core once the game enters protected mode. Fine, but `dynamic` is explicit.
- eXoDOS's global `options.conf` forced `fullscreen=true` and `windowresolution=2560x1920` on top of the game's config.
  This project doesn't use `options.conf`, so it opens a 1280x960 window.
- `STTNG.INI` has `UniVESA=ON`, so the game loads its bundled UniVBE driver. DOSBox's `svga_s3` already has
  VESA 2.0 with a linear framebuffer, so UniVBE adds nothing and may be slower or cause glitches.

## Proposals, in order

1. **More CPU**: `.\launch.ps1 -Conf dosbox\experiments\fast-ece.conf` (dynamic core, `pentium_slow`, `cycles=max`).
   If audio crackles at `max`, use a fixed value instead and tune it (try 80000 to 150000).
2. **Turn off UniVBE**: run `.\launch.ps1 -Mode setup` (or set `UniVESA=OFF` in `game\STTNG\STTNG.INI`)
   and compare. Back up the INI first.
3. **DOSBox Staging** (eXoDOS already ships 0.81.0a): better dynamic core, vsync, sharp/CRT shaders and integer scaling.
   `.\launch.ps1 -DosBox D:\Downloads\eXoDOS\eXo\emulators\dosbox\staging0.81.0a\dosbox.exe -Conf dosbox\experiments\staging.conf`.
   For a real switch, use the current Staging release copied into `runtime\`.
4. **DOSBox-X** (eXoDOS ships one in `emulators\dosbox\x`): it has a proper `cputype=pentium`, and its S3 and VESA
   emulation is more complete. Worth a try if Staging still has video glitches.
5. **CD access**: the game streams movies and voice from the CD. The cue/bin works, but CD speed limits in ECE can
   stall movies. Staging/DOSBox-X read images faster. If it still stalls, copy the CD's data into `game\` and point `CD=` at it.
6. Later: upscale the 640x480 output with a shader (Staging `glshader`), and maybe swap the movies for
   upscaled versions (ffmpeg / Real-ESRGAN). That depends on reverse-engineering the movie format.

## How to compare

Use one save (`game\STTNG\SAVEGAME`) and one scene (bridge, then away team, then a space battle).
The ECE window title shows the cycles. In Staging, Ctrl+F12 / Ctrl+F11 change cycles while the game runs.
