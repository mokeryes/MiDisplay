@echo off
setlocal
chcp 65001 >nul

cd /d "%~dp0.."
if errorlevel 1 (
    echo [MiDisplay] Failed to switch to repository root.
    pause
    exit /b 1
)

where git >nul 2>&1
if errorlevel 1 (
    echo [MiDisplay] git was not found in PATH. Please install Git for Windows first.
    pause
    exit /b 1
)

set "DIRTY="
for /f "delims=" %%i in ('git status --porcelain --untracked-files=no') do (
    if not defined DIRTY set "DIRTY=%%i"
)
if defined DIRTY (
    echo [MiDisplay] Local tracked modifications detected in repository:
    git status --short --untracked-files=no
    echo [MiDisplay] Please commit or stash your changes before updating so local work is not clobbered.
    pause
    exit /b 1
)

echo [MiDisplay] Fetching latest commits from origin...
git fetch origin
if errorlevel 1 (
    echo [MiDisplay] git fetch origin failed.
    pause
    exit /b 1
)

echo [MiDisplay] Pulling latest changes (fast-forward only)...
git pull --ff-only
if errorlevel 1 (
    echo [MiDisplay] git pull --ff-only failed. Please resolve branch divergence manually.
    pause
    exit /b 1
)

echo [MiDisplay] Running local build and install script...
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" %*
set "EXIT_CODE=%ERRORLEVEL%"
if not "%EXIT_CODE%"=="0" (
    echo [MiDisplay] Build/install failed with exit code %EXIT_CODE%.
    pause
    exit /b %EXIT_CODE%
)

echo.
echo [MiDisplay] Update and install completed successfully.
timeout /t 4
exit /b 0
