<#
.SYNOPSIS
  Copy the DOSBox ECE r4230 build into runtime\ (it is not kept in git).
  By default it is taken from an eXoDOS install; pass -Source to use another folder.
#>
param([string]$Source = 'D:\Downloads\eXoDOS\eXo\emulators\dosbox\ece4230')

$ErrorActionPreference = 'Stop'
$dest = Join-Path (Split-Path $PSScriptRoot -Parent) 'runtime\dosbox-ece4230'
if (-not (Test-Path (Join-Path $Source 'DOSBox.exe'))) { throw "No DOSBox.exe in '$Source'." }
New-Item -ItemType Directory -Force $dest | Out-Null
Copy-Item -Path (Join-Path $Source '*') -Destination $dest -Recurse -Force
Write-Host "DOSBox ECE copied to $dest"
