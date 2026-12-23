@echo off
chcp 65001 > nul
setlocal
rem Starting iOS without a computer: dualboot.py (what it does: its top lines) in WSL, with this package's adb.exe.
rem   dualboot.bat            what the phone and this package have (reads only)
rem   dualboot.bat make       the backup, the dual-boot image, onto the phone; then the iOS Boot app installs it
cd /d "%~dp0"
where wsl > nul 2>&1
if errorlevel 1 goto nowsl
set "PKG=%~dp0"
set "PKG=%PKG:~0,-1%"
for /f "usebackq delims=" %%p in (`wsl wslpath -a "%PKG%"`) do set "WPKG=%%p"
wsl python3 "%WPKG%/dualboot.py" --adb "%WPKG%/bin/adb.exe" %*
set "RC=%errorlevel%"
if defined DUALBOOT_CALLED exit /b %RC%
if not "%RC%"=="0" (pause & exit /b 1)
if "%~1"=="" pause
exit /b 0

:nowsl
echo 需要 WSL（组装这个包时用的那个）。
echo WSL is needed (the one this package was assembled with).
pause
exit /b 1
