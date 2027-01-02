#Requires -Version 5.1
<#
.SYNOPSIS
    构建 MiDisplay（Windows / C++ + GPUI）。
#>
param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",
    [ValidateSet("x64")]
    [string]$Platform = "x64",
    [ValidatePattern('^10[.]0[.][0-9]+[.]0$')]
    [string]$SdkVersion,
    [switch]$SkipRustCore,
    [switch]$SkipCli,
    [switch]$SkipGpuiUi
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$repoRoot = Split-Path -Parent $root
$project = Join-Path $root "MonitorSwitch.vcxproj"
$serviceProject = Join-Path $root "service\MiDisplayInputService.vcxproj"

$versionFile = Join-Path $repoRoot "VERSION.txt"
if (-not (Test-Path -LiteralPath $versionFile)) {
    throw "缺少仓库根目录 VERSION.txt: $versionFile"
}
$rawVersion = (Get-Content -LiteralPath $versionFile -Raw -Encoding UTF8).Trim()
if ($rawVersion -notmatch '^(\d+)\.(\d+)\.(\d+)(?:-[0-9A-Za-z.-]+)?$') {
    throw "根目录 VERSION.txt 版本格式非法: $rawVersion"
}
$verMajor = $Matches[1]
$verMinor = $Matches[2]
$verPatch = $Matches[3]
$verBuild = 0
$versionHeaderPath = Join-Path $root "Version.h"
$versionHeaderContent = @"
#pragma once

#define MIDISPLAY_VERSION_MAJOR $verMajor
#define MIDISPLAY_VERSION_MINOR $verMinor
#define MIDISPLAY_VERSION_PATCH $verPatch
#define MIDISPLAY_VERSION_BUILD $verBuild

#define MIDISPLAY_VERSION_COMMA $verMajor,$verMinor,$verPatch,$verBuild
#define MIDISPLAY_VERSION_STR "$rawVersion"
#define MIDISPLAY_VERSION_FILE_STR "$verMajor.$verMinor.$verPatch.$verBuild"
#define MIDISPLAY_VERSION_WSTR L"$rawVersion"
"@
$normalizedHeader = ($versionHeaderContent -replace "`r`n", "`n") + "`n"
$existingHeader = if (Test-Path -LiteralPath $versionHeaderPath) {
    (Get-Content -LiteralPath $versionHeaderPath -Raw -Encoding UTF8) -replace "`r`n", "`n"
} else {
    $null
}
if ($existingHeader -ne $normalizedHeader) {
    Write-Host "同步 Version.h -> $rawVersion"
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($versionHeaderPath, $normalizedHeader, $utf8NoBom)
}

$iconPath = Join-Path $root "Assets\AppIcon.ico"
if (-not (Test-Path $iconPath)) {
    Write-Host "生成应用图标…"
    $python = Get-Command python -ErrorAction SilentlyContinue
    if ($python) {
        & $python.Source (Join-Path $root "tools\make_icon.py")
    }
    else {
        throw "缺少 Assets\AppIcon.ico（可用 python tools/make_icon.py 生成）"
    }
}

# 防止 MSBuild 增量构建复用旧 MonitorSwitch.res 导致 EXE 仍内嵌老图标（按 SHA-256 精确追踪 AppIcon.ico 变更）
$objDir = Join-Path $root "obj"
if (Test-Path -LiteralPath $iconPath) {
    if (-not (Test-Path -LiteralPath $objDir)) {
        New-Item -ItemType Directory -Path $objDir -Force | Out-Null
    }
    $iconHash = (Get-FileHash -LiteralPath $iconPath -Algorithm SHA256).Hash.ToLowerInvariant()
    $iconHashStamp = Join-Path $objDir "AppIcon.ico.sha256"
    $prevIconHash = if (Test-Path -LiteralPath $iconHashStamp) {
        (Get-Content -LiteralPath $iconHashStamp -Raw -Encoding UTF8).Trim()
    } else {
        ""
    }
    if ($prevIconHash -ne $iconHash) {
        $staleRes = @(Get-ChildItem -LiteralPath $objDir -Filter "*.res" -Recurse -File -ErrorAction SilentlyContinue)
        foreach ($resFile in $staleRes) {
            Write-Host "检测到 AppIcon.ico 已变化，清理旧资源缓存: $($resFile.FullName)"
            Remove-Item -LiteralPath $resFile.FullName -Force -ErrorAction SilentlyContinue
        }
        $utf8NoBomStamp = New-Object System.Text.UTF8Encoding($false)
        [System.IO.File]::WriteAllText($iconHashStamp, "$iconHash`n", $utf8NoBomStamp)
    }
}

$vswhere = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) "Microsoft Visual Studio\Installer\vswhere.exe"
$msbuild = $null
if (Test-Path $vswhere) {
    $msbuild = & $vswhere -latest -products '*' -requires Microsoft.Component.MSBuild -find "MSBuild\**\Bin\MSBuild.exe" |
        Select-Object -First 1
}
if (-not $msbuild -or -not (Test-Path $msbuild)) {
    throw "未找到 MSBuild，请先安装 Visual Studio 2022（勾选「使用 C++ 的桌面开发」）"
}

$outDir = Join-Path $root "build\$Configuration"

# 编译前自动释放本构建目录下的 midisplayd.exe / MiDisplay.exe / midisplay.exe / MiDisplayUI.exe / MiDisplayInputService.exe 与后台驻留 adb.exe 文件锁（仅限本构建目录，绝不误杀 Program Files 下的已安装服务）
if (Test-Path -LiteralPath $outDir) {
    $resolvedOutDir = (Resolve-Path -LiteralPath $outDir).Path
    $resolvedOutDirPrefix = $resolvedOutDir.TrimEnd('\') + '\'
    $localAdbCandidates = @(
        (Join-Path $resolvedOutDir "tools\adb.exe"),
        (Join-Path $resolvedOutDir "adb.exe")
    )
    $runningLocalProcs = @(Get-Process -Name "midisplayd", "MiDisplay", "midisplay", "MiDisplayUI", "MiDisplayInputService", "adb" -ErrorAction SilentlyContinue | Where-Object {
        $_.Path -and $_.Path.StartsWith($resolvedOutDirPrefix, [System.StringComparison]::OrdinalIgnoreCase)
    })
    if ($runningLocalProcs.Count -gt 0) {
        Write-Host "检测到构建目录内有正在运行的 midisplayd / MiDisplay / midisplay / MiDisplayUI / MiDisplayInputService / adb 进程，正在自动释放文件锁..."
        foreach ($localAdb in $localAdbCandidates) {
            if (Test-Path -LiteralPath $localAdb) {
                try { & $localAdb kill-server *> $null } catch {}
            }
        }
        $runningLocalProcs | Stop-Process -Force -ErrorAction SilentlyContinue
        Start-Sleep -Milliseconds 300
    }
    # 清理旧版构建残留（MiDisplay.exe 及根目录 adb/JAR，避免 package.ps1 打包时带入根目录遮蔽文件）
    foreach ($staleRoot in @(
        "MiDisplay.exe", "adb.exe", "AdbWinApi.dll", "AdbWinUsbApi.dll", "NOTICE-adb.txt",
        "MtkDirectTool.jar", "VolDirectTool.jar", "HpdDirectTool.jar"
    )) {
        $stalePath = Join-Path $resolvedOutDir $staleRoot
        if (Test-Path -LiteralPath $stalePath -PathType Leaf) {
            Remove-Item -LiteralPath $stalePath -Force -ErrorAction SilentlyContinue
        }
    }
}

$gitSha = "unknown"
try {
    $shaOut = (& git -C $repoRoot rev-parse --short=7 HEAD 2>$null)
    if ($LASTEXITCODE -eq 0 -and -not [string]::IsNullOrWhiteSpace($shaOut)) {
        $gitSha = $shaOut.Trim()
    }
} catch {}
if ($gitSha -notmatch '^[0-9A-Za-z._-]+$') {
    $gitSha = "unknown"
}

# 过滤 LIB / LIBPATH 中不存在的目录（例如缺失的 atlmfc\lib\x64），根治 Roslyn XAML warning CS1668
foreach ($envName in @('LIB', 'LIBPATH')) {
    $rawVal = [Environment]::GetEnvironmentVariable($envName, 'Process')
    if (-not [string]::IsNullOrWhiteSpace($rawVal)) {
        $existingDirs = @(
            $rawVal -split ';' |
            ForEach-Object { $_.Trim() } |
            Where-Object { $_ -and (Test-Path -LiteralPath $_ -PathType Container) }
        )
        [Environment]::SetEnvironmentVariable($envName, ($existingDirs -join ';'), 'Process')
    }
}

if (-not $SkipRustCore) {
    if ($Configuration -eq "Debug") {
        throw "midisplay_core.lib 使用 Release /MD（_ITERATOR_DEBUG_LEVEL=0）构建，与 Debug|x64（/MDd，_ITERATOR_DEBUG_LEVEL=2）链接会触发 LNK2038。请改用 -Configuration Release，或仅在单独调试且自行处理 CRT 匹配后传 -SkipRustCore。"
    }
    Write-Host "构建 Rust core（默认 features=bundled-aec3,bundled-opus，CRT=/MD）..."
    $global:LASTEXITCODE = 0
    & (Join-Path $PSScriptRoot "..\scripts\build-rust-core-windows.ps1")
    if ($LASTEXITCODE -ne 0) {
        throw "Rust core 构建失败，退出码 $LASTEXITCODE"
    }
}
else {
    Write-Host "跳过 Rust core 构建（-SkipRustCore）"
}

# MiDisplayGitSha.h 统一由 MonitorSwitch.vcxproj 的 GenerateGitShaHeader Target (WriteOnlyWhenDifferent) 按需生成，避免重复写入
Write-Host "MSBuild: $msbuild (git=$gitSha)"
$sdkArgs = @()
if ($SdkVersion) { $sdkArgs += "/p:WindowsTargetPlatformVersion=$SdkVersion" }
& $msbuild $project @sdkArgs /restore /m /nologo "/p:Configuration=$Configuration" "/p:Platform=$Platform" "/p:MiDisplayGitSha=$gitSha" /v:minimal
if ($LASTEXITCODE -ne 0) {
    throw "构建失败，退出码 $LASTEXITCODE"
}

$exe = Join-Path $outDir "midisplayd.exe"
if (-not (Test-Path -LiteralPath $exe)) {
    throw "未生成 $exe"
}

Write-Host "MSBuild (InputService): $serviceProject"
& $msbuild $serviceProject @sdkArgs /m /nologo "/p:Configuration=$Configuration" "/p:Platform=$Platform" /v:minimal
if ($LASTEXITCODE -ne 0) {
    throw "MiDisplayInputService 构建失败，退出码 $LASTEXITCODE"
}

$serviceExe = Join-Path $outDir "MiDisplayInputService.exe"
if (-not (Test-Path -LiteralPath $serviceExe)) {
    throw "未生成 $serviceExe"
}

if (-not $SkipCli) {
    # Enforce dynamic CRT (/MD) invariant for midisplay.exe as well.
    foreach ($varName in @('RUSTFLAGS', 'CARGO_ENCODED_RUSTFLAGS', 'CARGO_TARGET_X86_64_PC_WINDOWS_MSVC_RUSTFLAGS')) {
        $val = [Environment]::GetEnvironmentVariable($varName, 'Process')
        if (-not [string]::IsNullOrWhiteSpace($val) -and $val -match '\+crt-static') {
            throw "Forbidden +crt-static detected in $varName='$val'. MiDisplay CLI requires dynamic CRT (/MD)."
        }
    }
    $cargo = Get-Command cargo -ErrorAction SilentlyContinue
    if (-not $cargo) {
        throw "未找到 cargo，无法构建 midisplay.exe CLI"
    }
    $coreDir = Join-Path $repoRoot "core-rs"
    Write-Host "构建 Rust CLI (midisplay.exe, target=x86_64-pc-windows-msvc, CRT=/MD)..."
    Push-Location -LiteralPath $coreDir
    try {
        $global:LASTEXITCODE = 0
        & $cargo.Source build --release -p midisplay-cli --target x86_64-pc-windows-msvc
        if ($LASTEXITCODE -ne 0) {
            throw "midisplay-cli 构建失败，退出码 $LASTEXITCODE"
        }
    }
    finally {
        Pop-Location
    }
    $builtCli = Join-Path $coreDir "target\x86_64-pc-windows-msvc\release\midisplay.exe"
    if (-not (Test-Path -LiteralPath $builtCli -PathType Leaf)) {
        throw "未生成 $builtCli"
    }
    $cliExe = Join-Path $outDir "midisplay.exe"
    Copy-Item -LiteralPath $builtCli -Destination $cliExe -Force
    if (-not (Test-Path -LiteralPath $cliExe -PathType Leaf)) {
        throw "复制 midisplay.exe 失败: $cliExe"
    }
}
else {
    Write-Host "跳过 Rust CLI 构建（-SkipCli）"
}

& (Join-Path $root "scripts\fetch-bundled-tools.ps1") -TargetDir $outDir

if (-not $SkipGpuiUi) {
    $gpuiBuildScript = Join-Path $repoRoot "ui-gpui\windows\build.ps1"
    if (-not (Test-Path -LiteralPath $gpuiBuildScript -PathType Leaf)) {
        throw "未找到 GPUI 构建脚本: $gpuiBuildScript"
    }
    Write-Host "构建 GPUI UI (MiDisplayUI.exe)..."
    $global:LASTEXITCODE = 0
    & $gpuiBuildScript -OutputDir $outDir
    if ($LASTEXITCODE -ne 0) {
        throw "GPUI UI 构建失败，退出码 $LASTEXITCODE"
    }
    foreach ($gpuiArtifact in @("MiDisplayUI.exe", "NotoSansSC-OFL.txt")) {
        $gpuiPath = Join-Path $outDir $gpuiArtifact
        if (-not (Test-Path -LiteralPath $gpuiPath -PathType Leaf)) {
            throw "未生成 $gpuiPath"
        }
    }
}
else {
    Write-Host "跳过 GPUI UI 构建（-SkipGpuiUi）"
}

# 通知 Windows 资源管理器刷新图标缓存，避免原地覆盖编译后仍显示旧缩略图
try {
    if (-not ("MiDisplayShellIconRefresh" -as [type])) {
        Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class MiDisplayShellIconRefresh {
    [DllImport("shell32.dll")]
    public static extern void SHChangeNotify(uint wEventId, uint uFlags, IntPtr dwItem1, IntPtr dwItem2);
}
"@ -ErrorAction SilentlyContinue | Out-Null
    }
    [MiDisplayShellIconRefresh]::SHChangeNotify(0x08000000, 0x0000, [IntPtr]::Zero, [IntPtr]::Zero)
} catch {}

Write-Host ""
Write-Host "构建完成: $exe" -ForegroundColor Green
if (-not $SkipCli) {
    Write-Host "Rust CLI: $(Join-Path $outDir 'midisplay.exe')" -ForegroundColor Green
}
if (-not $SkipGpuiUi) {
    Write-Host "GPUI UI: $(Join-Path $outDir 'MiDisplayUI.exe')" -ForegroundColor Green
}
