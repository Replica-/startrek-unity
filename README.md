# startrek-unity

A standalone launcher for **Star Trek: The Next Generation – A Final Unity** (Spectrum HoloByte, 1995, DOS CD-ROM),
taken out of eXoDOS so it can be tuned to run better than the stock eXoDOS setup.

Only the wrapper, configs and docs are in git. Game files, CD images and DOSBox binaries are kept locally and ignored.

## Layout

| Path | In git | What |
|---|---|---|
| `launch.ps1` / `launch.bat` | yes | Launcher: starts DOSBox with `dosbox\dosbox.conf` from the project root |
| `dosbox\dosbox.conf` | yes | DOSBox config, all paths relative to the project root |
| `dosbox\exodos-original\` | yes | The original eXoDOS config and launch scripts, kept for reference |
| `tools\setup-runtime.ps1` | yes | Copies DOSBox ECE r4230 from an eXoDOS install into `runtime\` |
| `game\` | no | DOS C: drive: `STTNG\` (installed game, saves in `STTNG\SAVEGAME`), `STPREVU\` (demo), `run.bat` (eXoDOS menu) |
| `cd\` | no | CD images: game CD (mounted as D:) and the demo CD (E:) |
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
