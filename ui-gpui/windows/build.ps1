#Requires -Version 5.1
<#
.SYNOPSIS
    Build the production GPUI UI executable (MiDisplayUI.exe) and run pure C++20 bridge tests.
#>
param(
    [string]$OutputDir,
    [switch]$SkipTests,
    [switch]$RunTests
)

$ErrorActionPreference = 'Stop'

if ($SkipTests -and $RunTests) {
    throw 'Do not specify both -SkipTests and -RunTests.'
}

$uiGpuiRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$repoRoot = [IO.Path]::GetFullPath((Join-Path $uiGpuiRoot '..'))
if ([string]::IsNullOrWhiteSpace($OutputDir)) {
    $OutputDir = Join-Path $repoRoot 'windows\build\Release'
}
$OutputDir = [IO.Path]::GetFullPath($OutputDir)
$objDir = Join-Path $repoRoot 'windows\obj\gpui-ui'
$testObjDir = Join-Path $objDir 'tests'

function Import-VcVars64 {
    if (Get-Command cl.exe -ErrorAction SilentlyContinue) {
        return
    }
    $vswhere = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path -LiteralPath $vswhere -PathType Leaf)) {
        throw "cl.exe not found in PATH and vswhere.exe was not found at: $vswhere"
    }
    $vsPath = (& $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1)
    if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($vsPath)) {
        throw 'Visual Studio with VC x64 build tools was not found via vswhere.exe.'
    }
    $vcvars = Join-Path $vsPath.Trim() 'VC\Auxiliary\Build\vcvars64.bat'
    if (-not (Test-Path -LiteralPath $vcvars -PathType Leaf)) {
        throw "vcvars64.bat not found at: $vcvars"
    }
    Write-Host "Importing MSVC x64 environment from: $vcvars"
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = 'cmd.exe'
    $psi.Arguments = "/d /s /c `"`"$vcvars`" >nul && set`""
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.CreateNoWindow = $true
    $proc = [System.Diagnostics.Process]::Start($psi)
    try {
        $stdoutTask = $proc.StandardOutput.ReadToEndAsync()
        $stderrTask = $proc.StandardError.ReadToEndAsync()
        $proc.WaitForExit()
        $stdout = $stdoutTask.GetAwaiter().GetResult()
        $stderr = $stderrTask.GetAwaiter().GetResult()
        if ($proc.ExitCode -ne 0) {
            if ($stderr) { Write-Host $stderr }
            throw "Failed to initialize MSVC x64 environment from $vcvars (exit code $($proc.ExitCode))."
        }
    }
    finally {
        $proc.Dispose()
    }
    foreach ($line in ($stdout -split "`r?`n")) {
        if ($line -match '^([^=]+)=(.*)$') {
            [Environment]::SetEnvironmentVariable($Matches[1], $Matches[2], 'Process')
        }
    }
    if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
        throw 'cl.exe is still not available in PATH after importing vcvars64.bat.'
    }
}

function Find-FxcExe {
    $cmd = Get-Command fxc.exe -ErrorAction SilentlyContinue
    if ($cmd -and (Test-Path -LiteralPath $cmd.Source -PathType Leaf)) {
        return $cmd.Source
    }
    $sdkBinCandidates = @()
    if ($env:WindowsSdkDir -and $env:WindowsSDKVersion) {
        $sdkVer = $env:WindowsSDKVersion.TrimEnd('\')
        $sdkBinCandidates += (Join-Path $env:WindowsSdkDir "bin\$sdkVer\x64\fxc.exe")
    }
    $kitsBin = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Windows Kits\10\bin'
    if (Test-Path -LiteralPath $kitsBin -PathType Container) {
        $sdkDirs = Get-ChildItem -LiteralPath $kitsBin -Directory -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -match '^10\.\d+\.\d+\.\d+$' } |
            Sort-Object { [version]$_.Name } -Descending
        foreach ($d in $sdkDirs) {
            $sdkBinCandidates += (Join-Path $d.FullName 'x64\fxc.exe')
        }
    }
    foreach ($cand in $sdkBinCandidates) {
        if (Test-Path -LiteralPath $cand -PathType Leaf) {
            return $cand
        }
    }
    return $null
}

Import-VcVars64

$fxcPath = Find-FxcExe
if ($fxcPath) {
    Write-Host "Found fxc.exe: $fxcPath"
    if (-not $env:GPUI_FXC_PATH) { $env:GPUI_FXC_PATH = $fxcPath }
    if (-not (Get-Command fxc.exe -ErrorAction SilentlyContinue)) {
        $env:PATH = "$(Split-Path -Parent $fxcPath);$env:PATH"
    }
}
else {
    Write-Warning 'fxc.exe (Windows SDK shader compiler) was not found in PATH or Windows Kits\10\bin.'
}

$oldTarget = $env:CARGO_TARGET_DIR
Push-Location -LiteralPath $uiGpuiRoot
try {
    New-Item -ItemType Directory -Force -Path $OutputDir, $objDir | Out-Null

    if ([string]::IsNullOrWhiteSpace($env:CARGO_TARGET_DIR)) {
        $env:CARGO_TARGET_DIR = Join-Path $uiGpuiRoot 'target'
    }
    $targetDir = [IO.Path]::GetFullPath($env:CARGO_TARGET_DIR)
    $target = 'x86_64-pc-windows-msvc'
    $includeUi = "/I$uiGpuiRoot\windows"
    $includeWin = "/I$repoRoot\windows"
    $commonFlags = @('/nologo', '/std:c++20', '/EHsc', '/utf-8', '/MD', '/W4', '/O2', '/DUNICODE', '/D_UNICODE', '/DNOMINMAX', '/DWIN32_LEAN_AND_MEAN', $includeUi, $includeWin)

    if (-not $SkipTests) {
        New-Item -ItemType Directory -Force -Path $testObjDir | Out-Null
        $bridgeTestsDir = Join-Path $uiGpuiRoot 'windows\tests'
        $testFiles = @(
            (Join-Path $uiGpuiRoot 'windows\test.cpp'),
            (Join-Path $bridgeTestsDir 'bridge_protocol_tests.cpp')
        )
        $testFiles += @(
            Get-ChildItem -LiteralPath $bridgeTestsDir -Filter 'test_wave*.cpp' -File |
                Sort-Object Name |
                ForEach-Object { $_.FullName }
        )
        foreach ($testFile in $testFiles) {
            if (-not (Test-Path -LiteralPath $testFile -PathType Leaf)) {
                throw "Missing GPUI bridge test source: $testFile"
            }
            $testName = [IO.Path]::GetFileNameWithoutExtension($testFile)
            $testObj = Join-Path $testObjDir "$testName.obj"
            $testExe = Join-Path $testObjDir "$testName.exe"
            Write-Host "Compiling GPUI bridge test: $testName"
            & cl.exe @commonFlags $testFile "/Fo$testObj" "/Fe$testExe"
            if ($LASTEXITCODE -ne 0) {
                throw "GPUI bridge test compilation failed: $testName (exit code $LASTEXITCODE)"
            }
            Write-Host "Running GPUI bridge test: $testName"
            & $testExe
            if ($LASTEXITCODE -ne 0) {
                throw "GPUI bridge test failed: $testName (exit code $LASTEXITCODE)"
            }
        }
    }

    # CRT /MD invariant: refuse static CRT (+crt-static) so midisplay_gpui.lib never
    # mixes /MT with MiDisplayUI.exe's /MD runtime libraries.
    $targetEnvKey = "CARGO_TARGET_$($target.ToUpperInvariant().Replace('-', '_'))_RUSTFLAGS"
    $rustflagsCandidates = [System.Collections.Generic.List[string]]::new()
    $rustflagsCandidates.Add('RUSTFLAGS')
    $rustflagsCandidates.Add('CARGO_ENCODED_RUSTFLAGS')
    $rustflagsCandidates.Add($targetEnvKey)
    foreach ($envItem in Get-ChildItem -Path Env: -ErrorAction SilentlyContinue) {
        if ($envItem.Name -like 'CARGO_TARGET_*_RUSTFLAGS' -and -not $rustflagsCandidates.Contains($envItem.Name)) {
            $rustflagsCandidates.Add($envItem.Name)
        }
    }
    foreach ($varName in $rustflagsCandidates) {
        $value = [Environment]::GetEnvironmentVariable($varName, 'Process')
        if (-not [string]::IsNullOrWhiteSpace($value) -and $value -match '\+crt-static') {
            throw "Forbidden +crt-static detected in $varName='$value'. MiDisplay Windows builds require dynamic CRT (/MD); remove +crt-static and retry."
        }
    }

    # Resolve pinned Rust 1.100.1 toolchain if installed via rustup; otherwise rely on ui-gpui/rust-toolchain.toml.
    $rustupCmd = Get-Command rustup.exe -ErrorAction SilentlyContinue
    $hasPinnedToolchain = $false
    if ($rustupCmd) {
        $toolchains = (& $rustupCmd.Source toolchain list 2>$null) -join "`n"
        if ($toolchains -match '(?m)^1\.100\.1(?:-|\s|$)') {
            $hasPinnedToolchain = $true
        }
    }

    $log = Join-Path $objDir 'rustc.txt'
    $messages = Join-Path $objDir 'cargo.jsonl'
    $rustcArgs = @('rustc', '--color=never', '--message-format=json-render-diagnostics', '--lib', '--release', '--locked', '--target', $target, '--', '--print', 'native-static-libs')
    if ($hasPinnedToolchain) {
        $buildExe = $rustupCmd.Source
        $buildArgs = @('run', '1.100.1', 'cargo') + $rustcArgs
        Write-Host "Building ui-gpui staticlib with Rust 1.100.1 (CARGO_TARGET_DIR=$targetDir)..."
    }
    else {
        $buildExe = (Get-Command cargo.exe -ErrorAction Stop).Source
        $buildArgs = $rustcArgs
        Write-Host "Building ui-gpui staticlib with cargo (CARGO_TARGET_DIR=$targetDir)..."
    }

    $proc = Start-Process -FilePath $buildExe -ArgumentList $buildArgs -WorkingDirectory $uiGpuiRoot -Wait -PassThru -NoNewWindow -RedirectStandardError $log -RedirectStandardOutput $messages
    if ($proc.ExitCode -ne 0) {
        if (Test-Path -LiteralPath $log) { Get-Content -LiteralPath $log -Tail 40 }
        throw "Rust ui-gpui build failed (exit code $($proc.ExitCode))."
    }

    $line = Get-Content -LiteralPath $log | Where-Object { $_ -match 'native-static-libs: ' } | Select-Object -Last 1
    if (-not $line) { throw "No native library list in $log" }
    $cleanLine = ($line -replace "$([char]27)\[[0-9;]*[A-Za-z]", '')
    $libs = @(($cleanLine -replace '^.*native-static-libs:\s*', '').Trim() -split '\s+' | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })

    # native-static-libs omits Cargo's search paths. Resolve gpui.lib from this build.
    $search = @()
    $resource = $null
    foreach ($record in [IO.File]::ReadLines($messages)) {
        if ($record -notmatch '"reason"\s*:\s*"build-script-executed"') { continue }
        $entry = $record | ConvertFrom-Json
        foreach ($path in $entry.linked_paths) {
            $native = $path -replace '^(native|all)=', ''
            if (-not (Test-Path -LiteralPath $native -PathType Container)) { continue }
            $search += "/LIBPATH:$native"
            if ($entry.linked_libs -contains 'dylib=gpui') {
                $candidate = Join-Path $native 'gpui.lib'
                if (Test-Path -LiteralPath $candidate -PathType Leaf) { $resource = $candidate }
            }
        }
    }

    $linkOptions = @($search | Select-Object -Unique)
    if ($libs -contains 'gpui.lib') {
        if (-not $resource) { throw "Missing GPUI manifest resource. Check $messages and $log" }
        Write-Host "GPUI resource: $resource"
        $libs = @($libs | Where-Object { $_ -ne 'gpui.lib' })
        # gpui.lib is an MSVC resource with RT_MANIFEST #1, not a COFF archive.
        $linkOptions += @('/MANIFEST:NO', $resource)
    }

    $appIconPath = Join-Path $repoRoot 'windows\Assets\AppIcon.ico'
    $uiRc = Join-Path $uiGpuiRoot 'windows\ui.rc'
    if (-not (Test-Path -LiteralPath $appIconPath -PathType Leaf)) {
        throw "Missing Windows app icon: $appIconPath"
    }
    if (-not (Test-Path -LiteralPath $uiRc -PathType Leaf)) {
        throw "Missing GPUI resource script: $uiRc"
    }
    $rcExe = (Get-Command rc.exe -ErrorAction Stop).Source
    $uiRes = Join-Path $objDir 'ui.res'
    $uiResHashFile = Join-Path $objDir 'ui.res.sha256'
    $rcHash = (Get-FileHash -LiteralPath $uiRc -Algorithm SHA256).Hash
    $icoHash = (Get-FileHash -LiteralPath $appIconPath -Algorithm SHA256).Hash
    $expectedUiResSignature = "$rcHash|$icoHash"
    $cachedUiResSignature = ''
    if (Test-Path -LiteralPath $uiResHashFile -PathType Leaf) {
        $rawSig = Get-Content -LiteralPath $uiResHashFile -Raw -Encoding UTF8
        if ($null -ne $rawSig) {
            $cachedUiResSignature = $rawSig.Trim()
        }
    }
    if (-not (Test-Path -LiteralPath $uiRes -PathType Leaf) -or $cachedUiResSignature -ne $expectedUiResSignature) {
        $appIconDir = Split-Path -Parent $appIconPath
        Write-Host "Compiling GPUI icon resource: $uiRc -> $uiRes (include: $appIconDir)"
        & $rcExe /nologo /i "$appIconDir" /fo "$uiRes" "$uiRc"
        if ($LASTEXITCODE -ne 0) {
            throw "Failed to compile GPUI icon resource $uiRc (exit code $LASTEXITCODE)"
        }
        if (-not (Test-Path -LiteralPath $uiRes -PathType Leaf)) {
            throw "Compiled GPUI icon resource missing: $uiRes"
        }
        Set-Content -LiteralPath $uiResHashFile -Value $expectedUiResSignature -Encoding UTF8 -NoNewline
    }
    # Pass raw .res files directly to link.exe (never manual cvtres) so MSVC merges
    # RT_MANIFEST #1 (gpui.lib) and RT_GROUP_ICON #1 (ui.res) cleanly without LNK1241/CVT1100.
    $linkOptions += $uiRes

    $lib = Join-Path $targetDir "$target\release\midisplay_gpui.lib"
    if (-not (Test-Path -LiteralPath $lib -PathType Leaf)) {
        throw "Missing Rust static library: $lib"
    }

    $hostSource = Join-Path $uiGpuiRoot 'windows\host.cpp'
    $hostObj = Join-Path $objDir 'host.obj'
    $outputExe = Join-Path $OutputDir 'MiDisplayUI.exe'
    $hostFlags = $commonFlags + @('/DMIDISPLAY_GPUI_G3')
    $hostContent = Get-Content -LiteralPath $hostSource -Raw -Encoding UTF8
    $entryArgs = @()
    if ($hostContent -match '(?m)^\s*(?:int|INT)\s+wmain\s*\(' -and
        $hostContent -notmatch '(?m)^\s*(?:int|INT)\s+(?:WINAPI|APIENTRY|__stdcall)?\s*w?WinMain\s*\(') {
        $entryArgs += '/ENTRY:wmainCRTStartup'
    }
    $sysLibs = @(
        'user32.lib', 'gdi32.lib', 'psapi.lib', 'shell32.lib', 'advapi32.lib',
        'ole32.lib', 'comdlg32.lib', 'comctl32.lib', 'dwmapi.lib', 'uuid.lib', 'shlwapi.lib'
    )

    Write-Host "Linking MiDisplayUI.exe -> $outputExe"
    & cl.exe @hostFlags $hostSource "/Fo$hostObj" "/Fe$outputExe" /link /SUBSYSTEM:WINDOWS @entryArgs /MACHINE:X64 @linkOptions $lib @libs @sysLibs
    if ($LASTEXITCODE -ne 0) {
        throw "MiDisplayUI.exe link failed ($LASTEXITCODE)"
    }

    $oflSource = Join-Path $uiGpuiRoot 'assets\fonts\OFL.txt'
    $oflDest = Join-Path $OutputDir 'NotoSansSC-OFL.txt'
    if (-not (Test-Path -LiteralPath $oflSource -PathType Leaf)) {
        throw "Missing Noto Sans SC OFL license: $oflSource"
    }
    Copy-Item -LiteralPath $oflSource -Destination $oflDest -Force

    foreach ($artifact in @($outputExe, $oflDest)) {
        if (-not (Test-Path -LiteralPath $artifact -PathType Leaf) -or (Get-Item -LiteralPath $artifact).Length -le 0) {
            throw "Expected GPUI output missing or empty: $artifact"
        }
    }
    Write-Host "GPUI UI build complete: $outputExe" -ForegroundColor Green
}
finally {
    $env:CARGO_TARGET_DIR = $oldTarget
    Pop-Location
}
