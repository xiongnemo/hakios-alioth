@echo off
cd /d "%~dp0"
echo Without the baseband: iOS starts without the modem's driver (to tell whether a failed start comes from there).
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%~dp0start.ps1" -NoBaseband %*
if errorlevel 1 pause
