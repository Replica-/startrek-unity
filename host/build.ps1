# Build the 32-bit host with MSYS2 mingw32 gcc (the game's code is 32-bit and runs natively).
$ErrorActionPreference = 'Stop'
$gcc = 'C:\msys64\mingw32\bin\gcc.exe'
if (-not (Test-Path $gcc)) { throw "mingw32 gcc not found at $gcc (pacman -S mingw-w64-i686-gcc in MSYS2)." }
$env:PATH = (Split-Path $gcc) + ';' + $env:PATH   # gcc's helper programs need their own folder on PATH
$here = $PSScriptRoot
& $gcc -O1 -g -Wall -static -o (Join-Path $here 'sttng-host.exe') (Join-Path $here 'host.c')
if ($LASTEXITCODE) { throw "build failed" }
Write-Host "built host\sttng-host.exe"
