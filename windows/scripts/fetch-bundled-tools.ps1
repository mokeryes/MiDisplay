#Requires -Version 5.1
<#
.SYNOPSIS
    为 Windows 产物目录准备开箱零依赖资源（硬件直写 JAR、官方 adb.exe 套件与 MiDisplayBLE.apk）。
#>
param(
    [Parameter(Mandatory)]
    [string]$TargetDir,
    [switch]$RequireApk
)

$ErrorActionPreference = 'Stop'

# Windows PowerShell 5.1 默认可能未启用 TLS 1.2
try {
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
}
catch {
    # 忽略旧框架或不支持设置时的异常
}

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$windowsRoot = Split-Path -Parent $scriptDir
$repoRoot = Split-Path -Parent $windowsRoot

if (-not (Test-Path -LiteralPath $TargetDir)) {
    New-Item -ItemType Directory -Path $TargetDir -Force | Out-Null
}
$resolvedTargetDir = (Resolve-Path -LiteralPath $TargetDir).Path
$toolsDir = Join-Path $resolvedTargetDir 'tools'
if (-not (Test-Path -LiteralPath $toolsDir)) {
    New-Item -ItemType Directory -Path $toolsDir -Force | Out-Null
}

function Invoke-DownloadWithRetry {
    param(
        [Parameter(Mandatory)][string]$Uri,
        [Parameter(Mandatory)][string]$OutFile,
        [int]$MaxAttempts = 3
    )

    $lastError = $null
    for ($attempt = 1; $attempt -le $MaxAttempts; $attempt++) {
        try {
            $headers = @{ 'User-Agent' = 'MiDisplay-Windows-Build' }
            Invoke-WebRequest -Uri $Uri -OutFile $OutFile -Headers $headers -UseBasicParsing
            if ((Test-Path -LiteralPath $OutFile) -and ((Get-Item -LiteralPath $OutFile).Length -gt 0)) {
                return
            }
            throw "下载文件为空: $Uri"
        }
        catch {
            $lastError = $_
            if ($attempt -lt $MaxAttempts) {
                Start-Sleep -Seconds 2
            }
        }
    }
    throw "下载失败 ($Uri): $lastError"
}

# 1. 复制仓库根 Assets/ 下的 3 个最新硬件直写 JAR 到隔离目录 <target>\tools\（§1.2.2）
$rootAssetsDir = Join-Path $repoRoot 'Assets'
$jarNames = @('MtkDirectTool.jar', 'VolDirectTool.jar', 'HpdDirectTool.jar')
foreach ($jar in $jarNames) {
    $srcJar = Join-Path $rootAssetsDir $jar
    if (-not (Test-Path -LiteralPath $srcJar)) {
        throw "缺少硬件直写 JAR: $srcJar"
    }
    Copy-Item -LiteralPath $srcJar -Destination (Join-Path $toolsDir $jar) -Force
    $legacyRootJar = Join-Path $resolvedTargetDir $jar
    if (Test-Path -LiteralPath $legacyRootJar -PathType Leaf) {
        Remove-Item -LiteralPath $legacyRootJar -Force -ErrorAction SilentlyContinue
    }
}

# 2. 获取并缓存 Google 官方 Windows platform-tools（adb.exe + DLL + NOTICE）
$cacheDir = Join-Path $windowsRoot 'build\tools\platform-tools'
$adbFiles = @('adb.exe', 'AdbWinApi.dll', 'AdbWinUsbApi.dll')
$cacheComplete = $true
foreach ($name in $adbFiles) {
    if (-not (Test-Path -LiteralPath (Join-Path $cacheDir $name))) {
        $cacheComplete = $false
        break
    }
}

if (-not $cacheComplete) {
    Write-Host '下载 Google 官方 Android platform-tools (Windows)...'
    New-Item -ItemType Directory -Path $cacheDir -Force | Out-Null

    $tmpDir = Join-Path ([IO.Path]::GetTempPath()) ('midisplay-adb-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $tmpDir -Force | Out-Null
    try {
        $zipPath = Join-Path $tmpDir 'platform-tools-latest-windows.zip'
        $extractDir = Join-Path $tmpDir 'extracted'
        Invoke-DownloadWithRetry -Uri 'https://dl.google.com/android/repository/platform-tools-latest-windows.zip' -OutFile $zipPath

        Expand-Archive -LiteralPath $zipPath -DestinationPath $extractDir -Force
        $extractedToolsDir = Join-Path $extractDir 'platform-tools'
        foreach ($name in $adbFiles) {
            $src = Join-Path $extractedToolsDir $name
            if (-not (Test-Path -LiteralPath $src)) {
                throw "platform-tools 压缩包中缺少 $name"
            }
            Copy-Item -LiteralPath $src -Destination (Join-Path $cacheDir $name) -Force
        }

        $noticeSrc = Join-Path $extractedToolsDir 'NOTICE.txt'
        if (Test-Path -LiteralPath $noticeSrc) {
            Copy-Item -LiteralPath $noticeSrc -Destination (Join-Path $cacheDir 'NOTICE-adb.txt') -Force
        }
    }
    finally {
        if (Test-Path -LiteralPath $tmpDir) {
            Remove-Item -LiteralPath $tmpDir -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

# 清理旧版根目录遗留的 adb 组件（防止 {app} 加入用户 PATH 后遮蔽系统 Android SDK adb）
$legacyRootAdb = Join-Path $resolvedTargetDir 'adb.exe'
if (Test-Path -LiteralPath $legacyRootAdb -PathType Leaf) {
    $runningLegacyAdb = @(Get-Process -Name 'adb' -ErrorAction SilentlyContinue | Where-Object {
        $_.Path -and [string]::Equals($_.Path, $legacyRootAdb, [System.StringComparison]::OrdinalIgnoreCase)
    })
    if ($runningLegacyAdb.Count -gt 0) {
        try { & $legacyRootAdb kill-server *> $null } catch {}
        $runningLegacyAdb | Stop-Process -Force -ErrorAction SilentlyContinue
        Start-Sleep -Milliseconds 250
    }
}
foreach ($legacyName in @('adb.exe', 'AdbWinApi.dll', 'AdbWinUsbApi.dll', 'NOTICE-adb.txt')) {
    $legacyPath = Join-Path $resolvedTargetDir $legacyName
    if (Test-Path -LiteralPath $legacyPath -PathType Leaf) {
        Remove-Item -LiteralPath $legacyPath -Force -ErrorAction SilentlyContinue
    }
}

# 覆盖复制前：若 <target>\tools\ 已有同名且大小完全一致的 adb 组件则跳过重写；若需更新且正在后台驻留则自动停止释放文件锁
$targetAdbExe = Join-Path $toolsDir 'adb.exe'
$runningTargetAdb = @(Get-Process -Name 'adb' -ErrorAction SilentlyContinue | Where-Object {
    $_.Path -and [string]::Equals($_.Path, $targetAdbExe, [System.StringComparison]::OrdinalIgnoreCase)
})
$needCopyAdb = $false
foreach ($name in $adbFiles) {
    $srcPath = Join-Path $cacheDir $name
    $dstPath = Join-Path $toolsDir $name
    if (-not (Test-Path -LiteralPath $dstPath)) {
        $needCopyAdb = $true
        break
    }
    if ((Get-Item -LiteralPath $srcPath).Length -ne (Get-Item -LiteralPath $dstPath).Length) {
        $needCopyAdb = $true
        break
    }
}
if ($needCopyAdb -and $runningTargetAdb.Count -gt 0) {
    try { & $targetAdbExe kill-server *> $null } catch {}
    $runningTargetAdb | Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 250
}
if ($needCopyAdb) {
    foreach ($name in $adbFiles) {
        Copy-Item -LiteralPath (Join-Path $cacheDir $name) -Destination (Join-Path $toolsDir $name) -Force
    }
}
$cachedNotice = Join-Path $cacheDir 'NOTICE-adb.txt'
if (Test-Path -LiteralPath $cachedNotice) {
    Copy-Item -LiteralPath $cachedNotice -Destination (Join-Path $toolsDir 'NOTICE-adb.txt') -Force
}

# 3. 就位 MiDisplayBLE.apk（按优先级查找本地产物或从 GitHub Releases 拉取）
$apkCacheDir = Join-Path $windowsRoot 'build\tools'
$apkCachePath = Join-Path $apkCacheDir 'MiDisplayBLE.apk'
$apkCandidates = @(
    (Join-Path $repoRoot 'android\build\MiDisplayBLE.apk'),
    (Join-Path $windowsRoot 'Assets\MiDisplayBLE.apk'),
    $apkCachePath
)

$apkSource = $null
foreach ($candidate in $apkCandidates) {
    if (Test-Path -LiteralPath $candidate) {
        $apkSource = $candidate
        break
    }
}

if (-not $apkSource) {
    Write-Host '本地未找到 MiDisplayBLE.apk，尝试从 GitHub Releases 拉取最新版...'
    try {
        $headers = @{
            'User-Agent' = 'MiDisplay-Windows-Build'
            'Accept'     = 'application/vnd.github+json'
        }
        $release = Invoke-RestMethod -Uri 'https://api.github.com/repos/mokeryes/MiDisplay/releases/latest' -Headers $headers -TimeoutSec 15
        $apkAsset = $null
        if ($release -and $release.assets) {
            $apkAsset = $release.assets | Where-Object { $_.name -like 'MiDisplayBLE*.apk' } | Select-Object -First 1
        }
        if ($apkAsset -and $apkAsset.browser_download_url) {
            New-Item -ItemType Directory -Path $apkCacheDir -Force | Out-Null
            $tmpApk = Join-Path $apkCacheDir ('MiDisplayBLE.tmp-' + [guid]::NewGuid().ToString('N') + '.apk')
            try {
                Invoke-DownloadWithRetry -Uri $apkAsset.browser_download_url -OutFile $tmpApk
                Move-Item -LiteralPath $tmpApk -Destination $apkCachePath -Force
                $apkSource = $apkCachePath
            }
            finally {
                if (Test-Path -LiteralPath $tmpApk) {
                    Remove-Item -LiteralPath $tmpApk -Force -ErrorAction SilentlyContinue
                }
            }
        }
    }
    catch {
        Write-Warning "从 GitHub Releases 获取 MiDisplayBLE.apk 失败: $_"
    }
}

if ($apkSource) {
    Copy-Item -LiteralPath $apkSource -Destination (Join-Path $resolvedTargetDir 'MiDisplayBLE.apk') -Force
    Write-Host "已就位内置工具与资源: $resolvedTargetDir (含 MiDisplayBLE.apk)"
}
elseif ($RequireApk) {
    throw '缺少 MiDisplayBLE.apk：本地未构建且无法从 GitHub Releases 下载。'
}
else {
    Write-Host '提示: 未找到 MiDisplayBLE.apk（可运行 android/build-apk.sh 或放入 windows/Assets/MiDisplayBLE.apk），已跳过 APK 内置，不阻塞本地编译。' -ForegroundColor Yellow
}
