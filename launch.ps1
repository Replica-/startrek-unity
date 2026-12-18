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
    [string]$DosBox,
    [ValidateSet('staging', 'ece')]
    [string]$Runner = 'staging'
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot

$baseConf = Join-Path $root 'dosbox\dosbox.conf'
if ($Runner -eq 'staging') {
    $baseConf = Join-Path $root 'dosbox\staging.conf'
    $defaultExe = 'runtime\dosbox-staging\dosbox.exe'
} else {
    $defaultExe = 'runtime\dosbox-ece4230\DOSBox.exe'
}
if (-not $DosBox) {
    $DosBox = if ($env:STUNITY_DOSBOX) { $env:STUNITY_DOSBOX } else { Join-Path $root $defaultExe }
}
if (-not (Test-Path $DosBox)) {
    throw "DOSBox not found at '$DosBox'. Run .\tools\setup-runtime.ps1 or pass -DosBox <path>."
}
foreach ($need in 'game\STTNG\STTNG.EXE', 'cd\Star Trek The Next Generation - A Final Unity.cue') {
    if (-not (Test-Path (Join-Path $root $need))) { throw "Missing game data: $need (see README)." }
}

$dosArgs = @('-conf', $baseConf)
foreach ($c in $Conf) { $dosArgs += @('-conf', (Resolve-Path $c).Path) }
if ($Fullscreen) { $dosArgs += '-fullscreen' }

$commands = switch ($Mode) {
    'game'  { 'cd \STTNG', 'STTNG' }
    'menu'  { 'call run' }
    'demo'  { 'cd \STPREVU', 'STPREVU demo' }
    'setup' { 'cd \STTNG', 'SETUP' }
}
$autoConf = $null
if ($Runner -eq 'staging') {
    # Staging runs -c commands before its autoexec, so pass the commands as an extra [autoexec] section.
    $autoConf = Join-Path ([IO.Path]::GetTempPath()) "stunity-autoexec-$PID.conf"
    Set-Content -Path $autoConf -Encoding ascii -Value (@('[autoexec]') + $commands + 'exit')
    $dosArgs += @('-conf', $autoConf, '--noconsole')
} else {
    foreach ($c in $commands) { $dosArgs += @('-c', $c) }
    $dosArgs += @('-c', 'exit', '-noconsole')
}

$env:SDL_WINDOWS_DPI_SCALING = '0'
Push-Location $root
try {
    $p = Start-Process -FilePath $DosBox -ArgumentList ($dosArgs | ForEach-Object { if ($_ -match '\s') { "`"$_`"" } else { $_ } }) -WorkingDirectory $root -PassThru -Wait
    if ($p.ExitCode) { Write-Warning "DOSBox exited with code $($p.ExitCode)" }
}
finally {
    Pop-Location
    if ($autoConf) { Remove-Item $autoConf -ErrorAction SilentlyContinue }
    foreach ($f in 'stdout.txt', 'stderr.txt') { Remove-Item (Join-Path $root $f) -ErrorAction SilentlyContinue }
}
