@echo off
cd /d "%~dp0"
echo To get a log: hold five fingers on the screen for 2 seconds (touch_exit=1), then run fetch-log.bat
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%~dp0start.ps1" -TouchExit %*
if errorlevel 1 pause
