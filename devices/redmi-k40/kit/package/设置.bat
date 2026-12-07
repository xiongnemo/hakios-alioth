@echo off
cd /d "%~dp0"
rem boot\settings.txt: the settings start.bat adds to the kernel's arguments at every start (made by assemble)
if not exist boot\settings.txt (echo # KEY=VALUE, one per line: lang=zh-Hans touch_crc0=1 ...> boot\settings.txt)
start "" notepad.exe "%~dp0boot\settings.txt"
