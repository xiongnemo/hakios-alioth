@echo off
cd /d "%~dp0"
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%~dp0fetch-phone-log.ps1" -Lang zh %*
pause
