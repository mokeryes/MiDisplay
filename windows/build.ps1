#Requires -Version 5.1
<#
.SYNOPSIS
    构建 MiDisplay（Windows / C++ + WinUI 3）。
#>
param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",
    [ValidateSet("x64")]
    [string]$Platform = "x64"
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$repoRoot = Split-Path -Parent $root
$project = Join-Path $root "MonitorSwitch.vcxproj"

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

if (-not (Test-Path (Join-Path $root "Assets\AppIcon.ico"))) {
    Write-Host "生成应用图标…"
    $python = Get-Command python -ErrorAction SilentlyContinue
    if ($python) {
        & $python.Source (Join-Path $root "tools\make_icon.py")
    }
    else {
        throw "缺少 Assets\AppIcon.ico（可用 python tools/make_icon.py 生成）"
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

# 编译前自动释放本构建目录下的 MiDisplay.exe 与后台驻留 adb.exe 文件锁，无需手动退出托盘或开任务管理器杀 adb
if (Test-Path -LiteralPath $outDir) {
    $resolvedOutDir = (Resolve-Path -LiteralPath $outDir).Path
    $localAdb = Join-Path $resolvedOutDir "adb.exe"
    $runningLocalProcs = @(Get-Process -Name "MiDisplay", "adb" -ErrorAction SilentlyContinue | Where-Object {
        $_.Path -and $_.Path.StartsWith($resolvedOutDir, [System.StringComparison]::OrdinalIgnoreCase)
    })
    if ($runningLocalProcs.Count -gt 0) {
        Write-Host "检测到构建目录内有正在运行的 MiDisplay / adb 进程，正在自动释放文件锁..."
        if (Test-Path -LiteralPath $localAdb) {
            try { & $localAdb kill-server *> $null } catch {}
        }
        $runningLocalProcs | Stop-Process -Force -ErrorAction SilentlyContinue
        Start-Sleep -Milliseconds 300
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
$gitShaDir = Join-Path $root "obj"
if (-not (Test-Path -LiteralPath $gitShaDir)) {
    New-Item -ItemType Directory -Path $gitShaDir -Force | Out-Null
}
$gitShaHeaderPath = Join-Path $gitShaDir "MiDisplayGitSha.h"
$gitShaHeaderContent = "#pragma once`n#define MIDISPLAY_GIT_SHA `"$gitSha`"`n"
$existingGitShaHeader = if (Test-Path -LiteralPath $gitShaHeaderPath) {
    (Get-Content -LiteralPath $gitShaHeaderPath -Raw -Encoding UTF8) -replace "`r`n", "`n"
} else {
    $null
}
if ($existingGitShaHeader -ne $gitShaHeaderContent) {
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($gitShaHeaderPath, $gitShaHeaderContent, $utf8NoBom)
}

Write-Host "MSBuild: $msbuild (git=$gitSha)"
& $msbuild $project /restore /m /nologo "/p:Configuration=$Configuration" "/p:Platform=$Platform" "/p:MiDisplayGitSha=$gitSha" /v:minimal
if ($LASTEXITCODE -ne 0) {
    throw "构建失败，退出码 $LASTEXITCODE"
}

$exe = Join-Path $outDir "MiDisplay.exe"
if (-not (Test-Path $exe)) {
    throw "未生成 $exe"
}

& (Join-Path $root "scripts\fetch-bundled-tools.ps1") -TargetDir $outDir

Write-Host ""
Write-Host "构建完成: $exe" -ForegroundColor Green
