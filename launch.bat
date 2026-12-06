@echo off
rem Double-click launcher. Arguments are passed to launch.ps1, e.g.: launch.bat -Mode menu -Fullscreen
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0launch.ps1" %*
