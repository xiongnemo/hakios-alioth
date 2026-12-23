@echo off
cd /d "%~dp0"
set "DUALBOOT_CALLED=1"
call "%~dp0dualboot.bat" make --lang zh %*
pause
