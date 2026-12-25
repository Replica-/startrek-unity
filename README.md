# startrek-unity

**Star Trek: The Next Generation - A Final Unity** (Spectrum HoloByte, 1995, DOS CD-ROM) running natively on Windows, without
DOSBox: in widescreen, with a sharp true-colour tactical view. The game's own 32-bit code runs directly on the processor; a small
host program (`host/`) stands in for DOS, the graphics card, the sound card and the mouse, and adds the improvements below.

![The tactical screen in widescreen](docs/images/tactical-widescreen.jpg)

> **No assets yet.** This repository holds only code, configs, docs and screenshots. It contains no game files, and the improved ship models, textures and
> the painted bridge sides seen in these screenshots are not included yet either, because they are made from the game's art. You need
> your own copy of the game. Without the extra art everything still works: ships look as in the original game and the bars
> beside the bridge are black.

## What is new

| Widescreen tactical | The game's own view (WIDESCREEN off) |
|---|---|
| ![A hit on the Enterprise](docs/images/tactical-hit.jpg) | ![The original tactical view](docs/images/tactical-original.jpg) |

- **Widescreen**, with a wider tactical view and both ships' status side by side.
- **True-colour 3D view** drawn at 2048x840 with smooth edges, sunlight and shade, glowing engines, and high-resolution textures
  if you have them.
- **A real sky**: 15,000 stars, a Milky Way and nebulae, fixed in space so they turn correctly as you fly.
- **Worf fights better** when you delegate: AUTO, EVADE, FACE, ATTACK, OPTIMAL and CLOSE buttons, he goes for the target you pick, and he
  flies clear of ships about to blow themselves up.
- **Camera buttons**: AUTO, SHIP or TARGET.
- **A smooth mouse pointer**, moved by Windows instead of the game.
- **Auto-save**, high frame rates with ships that still turn at the right speed, and all the movies.

![The bridge in widescreen](docs/images/bridge-widescreen.jpg)

An **OPTIONS** button on the game's pause panel (Esc) opens the display, sound and game settings:

![The options panel](docs/images/options.jpg)

| Key | |
|---|---|
| Alt+Enter | Fullscreen on / off |
| Ctrl+M | Sound on / off |
| Mouse wheel over the tactical map | Zoom the map |
| W A S D | Steer in tactical (DELEGATE off) |
| Q / E | Slide the ship sideways (DELEGATE off) |

## Running it natively

You need Windows, your own copy of the game, Python, 7-Zip, and [MSYS2](https://www.msys2.org) with the 32-bit compiler
(`pacman -S mingw-w64-i686-gcc`).

1. Put the installed game in `game\STTNG\` and the CD image (`.bin` / `.cue`) in `cd\`.
2. Turn the CD image into an ISO, then extract that with 7-Zip into `cd\data\`:

   ```powershell
   python tools\bin2iso.py "cd\<game>.bin" cd\final-unity.iso
   ```
3. Build the host:

   ```powershell
   .\host\build.ps1
   ```
4. Start the game from its own folder:

   ```powershell
   cd game\STTNG
   ..\..\host\sttng-host.exe STTNG.OVL
   ```

How it works, in detail: [docs/native-host.md](docs/native-host.md).

This is an unofficial fan project, not connected with or endorsed by the owners of Star Trek or of the game.

# Running it in DOSBox

The original way, taken out of eXoDOS so it can be tuned to run better than the stock setup. It has none of the improvements above.

## Layout

| Path | In git | What |
|---|---|---|
| `launch.ps1` / `launch.bat` | yes | Launcher: starts DOSBox with `dosbox\dosbox.conf` from the project root |
| `host\` | yes | The native host: source and build script |
| `docs\` | yes | Notes and screenshots |
| `dosbox\dosbox.conf` | yes | DOSBox config, all paths relative to the project root |
| `dosbox\exodos-original\` | yes | The original eXoDOS config and launch scripts, kept for reference |
| `tools\setup-runtime.ps1` | yes | Copies DOSBox ECE r4230 from an eXoDOS install into `runtime\` |
| `game\` | no | DOS C: drive: `STTNG\` (installed game, saves in `STTNG\SAVEGAME`), `STPREVU\` (demo), `run.bat` (eXoDOS menu) |
| `cd\` | no | CD images: game CD (mounted as D:) and the demo CD (E:); `cd\data\`: the game CD's files, for the native host |
| `host\hd\`, `host\*.bin` | no | High-resolution ship textures and widescreen side pictures (made from game art) |
| `runtime\dosbox-staging\` | no | DOSBox Staging 0.81, the default runner |
| `runtime\dosbox-ece4230\` | no | DOSBox ECE r4230, the build eXoDOS uses for this game |
| `extras\` | no | Install guide, technical supplement, strategy guide (PDF) |
| `archive\` | no | The original eXoDOS zip |

Inside DOSBox: `C:` = `game\`, `D:` = the game CD, `E:` = the demo CD. The game's `STTNG.INI` expects
`Path=C:\STTNG\` and `CD=D:\`, so keep those drive letters.

## Launch

The default runner is **DOSBox Staging** (`dosbox\staging.conf`: dynamic core, `cycles=max`, vsync off, sharp shader).
`-Runner ece` goes back to the original eXoDOS setup (DOSBox ECE r4230 with `dosbox\dosbox.conf`).

```powershell
.\launch.ps1                  # straight into the game
.\launch.ps1 -Runner ece      # the original eXoDOS runner and settings
.\launch.ps1 -Mode menu       # eXoDOS menu: game / interactive demo / demo loop
.\launch.ps1 -Mode demo
.\launch.ps1 -Mode setup      # the game's SETUP.EXE (sound card, video)
.\launch.ps1 -Fullscreen
.\launch.ps1 -Conf dosbox\my-test.conf          # layer extra settings over the base config
.\launch.ps1 -DosBox C:\path\to\dosbox.exe     # try another DOSBox build (or set STUNITY_DOSBOX)
```

`launch.bat` passes its arguments to `launch.ps1`, so it can be double-clicked. The VS Code workspace has tasks for the same.

## Setting up on a new machine

1. Put the game data in `game\` and `cd\` (from the eXoDOS zip in `archive\`, or your own copy of the CD).
2. Run `.\tools\setup-runtime.ps1` (or `-Source <folder with DOSBox.exe>`).
3. `.\launch.ps1`

## Current settings (from eXoDOS)

DOSBox ECE r4230, `machine=svga_s3`, `memsize=32`, `core=auto`, `cycles=30000` (fixed), `output=openglnb`,
`windowresolution=1280x960`. The game is set up for Sound Blaster 16 (220/7/5), the high-res 640x480 video mode and UniVBE.

Why it runs badly and what to try: [docs/performance.md](docs/performance.md). Opt-in overlays are in `dosbox\experiments\`.
