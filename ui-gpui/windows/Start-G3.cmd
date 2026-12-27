@echo off
setlocal
cd /d "%~dp0"
if not exist "windows\build\Release\MiDisplay.exe" if exist "..\..\windows\build\Release\MiDisplay.exe" cd /d "..\.."
set "MIDISPLAY_PREVIEW_SETTINGS=1"
set "RUST_BACKTRACE=1"
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Start-G3.ps1"
echo Report: "%CD%\G3-start.txt"
pause
