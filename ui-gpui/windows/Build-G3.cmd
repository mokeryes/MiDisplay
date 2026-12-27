@echo off
setlocal
cd /d "%~dp0"
if not exist "ui-gpui\windows\build.ps1" cd /d "%~dp0..\.."
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto :vs
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS goto :vs
call "%VS%\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64
if errorlevel 1 goto :failed
cd /d "%~dp0"
if not exist "ui-gpui\windows\build.ps1" cd /d "%~dp0..\.."
where rustup.exe || goto :failed
where fxc.exe || goto :failed
pushd ui-gpui
rustup run 1.100.1 rustc -V >nul 2>&1 || rustup toolchain install 1.100.1 --profile minimal --no-self-update || goto :failed
rustup target add x86_64-pc-windows-msvc || goto :failed
popd
powershell.exe -NoProfile -ExecutionPolicy Bypass -File ui-gpui\windows\build.ps1 -Live || goto :failed
set "CL=/DMIDISPLAY_GPUI_G3 %CL%"
set "SDKARG="
if defined WindowsSDKVersion set "SDKARG=-SdkVersion %WindowsSDKVersion:\=%"
powershell.exe -NoProfile -ExecutionPolicy Bypass -File windows\build.ps1 -Configuration Release %SDKARG% || goto :failed
copy /y build\g2-windows\MiDisplay-G3.exe windows\build\Release\ || goto :failed
copy /y build\g2-windows\NotoSansSC-OFL.txt windows\build\Release\ || goto :failed
echo Build complete. Quit the installed MiDisplay and run windows\build\Release\MiDisplay.exe
start "" explorer.exe "%CD%\windows\build\Release"
pause
exit /b 0
:vs
echo Install Visual Studio 2022 with Desktop development with C++ and Windows SDK 10.0.22621.0.
:failed
echo Build failed. Check the error above.
pause
exit /b 1
