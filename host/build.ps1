# Build the 32-bit host with MSYS2 mingw32 gcc (the game's code is 32-bit and runs natively).
$ErrorActionPreference = 'Stop'
$gcc = 'C:\msys64\mingw32\bin\gcc.exe'
if (-not (Test-Path $gcc)) { throw "mingw32 gcc not found at $gcc (pacman -S mingw-w64-i686-gcc in MSYS2)." }
$env:PATH = (Split-Path $gcc) + ';' + $env:PATH   # gcc's helper programs need their own folder on PATH
$here = $PSScriptRoot
# The game's objects live at fixed low addresses (0x10000-0x273000). Keep ASLR on (with ASLR off Windows packs its own
# heaps into the low range) but move the preferred image base high so the host image doesn't land there.
$tc = Join-Path ([IO.Path]::GetTempPath()) "sttng-tcdraw-$PID.o"   # the true-colour triangle code: optimised, SSE2
& $gcc -O3 -msse2 -mfpmath=sse -ffast-math -g -Wall -c -o $tc (Join-Path $here "tcdraw.c")
if ($LASTEXITCODE) { throw "build failed" }
& $gcc -O1 -g -Wall -mwindows -static '-Wl,--image-base=0x10000000' '-Wl,--dynamicbase' -o (Join-Path $here $(if ($env:HOST_OUT) { $env:HOST_OUT } else { "sttng-host.exe" })) (Join-Path $here "host.c") $tc -lgdi32 -luser32 -ldwmapi -lwinmm
Remove-Item $tc -ErrorAction SilentlyContinue
if ($LASTEXITCODE) { throw "build failed" }
Write-Host "built host\$(if ($env:HOST_OUT) { $env:HOST_OUT } else { "sttng-host.exe" })"
