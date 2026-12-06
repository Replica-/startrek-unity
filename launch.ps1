<#
.SYNOPSIS
  Launch Star Trek: TNG - A Final Unity in DOSBox from this project.

.EXAMPLE
  .\launch.ps1                 # straight into the game
  .\launch.ps1 -Mode menu      # eXoDOS menu (game / interactive demo / demo loop)
  .\launch.ps1 -Mode setup     # the game's SETUP.EXE (sound card etc.)
  .\launch.ps1 -Fullscreen
  .\launch.ps1 -Conf dosbox\experiment.conf   # layer an extra config on top of the base one
#>
[CmdletBinding()]
param(
    [ValidateSet('game', 'menu', 'demo', 'setup')]
    [string]$Mode = 'game',
    [switch]$Fullscreen,
    [string[]]$Conf = @(),
    [string]$DosBox
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot

if (-not $DosBox) {
    $DosBox = if ($env:STUNITY_DOSBOX) { $env:STUNITY_DOSBOX } else { Join-Path $root 'runtime\dosbox-ece4230\DOSBox.exe' }
}
if (-not (Test-Path $DosBox)) {
    throw "DOSBox not found at '$DosBox'. Run .\tools\setup-runtime.ps1 or pass -DosBox <path>."
}
foreach ($need in 'game\STTNG\STTNG.EXE', 'cd\Star Trek The Next Generation - A Final Unity.cue') {
    if (-not (Test-Path (Join-Path $root $need))) { throw "Missing game data: $need (see README)." }
}

$dosArgs = @('-conf', (Join-Path $root 'dosbox\dosbox.conf'))
foreach ($c in $Conf) { $dosArgs += @('-conf', (Resolve-Path $c).Path) }
if ($Fullscreen) { $dosArgs += '-fullscreen' }

$commands = switch ($Mode) {
    'game'  { 'cd \STTNG', 'STTNG' }
    'menu'  { 'call run' }
    'demo'  { 'cd \STPREVU', 'STPREVU demo' }
    'setup' { 'cd \STTNG', 'SETUP' }
}
foreach ($c in $commands) { $dosArgs += @('-c', $c) }
$dosArgs += @('-c', 'exit', '-noconsole')

$env:SDL_WINDOWS_DPI_SCALING = '0'
Push-Location $root
try {
    $p = Start-Process -FilePath $DosBox -ArgumentList ($dosArgs | ForEach-Object { if ($_ -match '\s') { "`"$_`"" } else { $_ } }) -WorkingDirectory $root -PassThru -Wait
    if ($p.ExitCode) { Write-Warning "DOSBox exited with code $($p.ExitCode)" }
}
finally {
    Pop-Location
    foreach ($f in 'stdout.txt', 'stderr.txt') { Remove-Item (Join-Path $root $f) -ErrorAction SilentlyContinue }
}
