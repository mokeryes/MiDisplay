#Requires -Version 5.1
<#
.SYNOPSIS
    一键本地构建并覆盖安装 MiDisplay（Windows）。
#>
[CmdletBinding()]
param(
    [switch]$Pull,
    [string]$Branch = "",
    [switch]$SkipBuild,
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",
    [string]$InstallDir = "",
    [switch]$NoLaunch
)

$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$repoRoot = Split-Path -Parent $root

function Invoke-GitChecked {
    param(
        [Parameter(Mandatory = $true)]
        [string[]]$GitArgs
    )
    $global:LASTEXITCODE = 0
    & git -C $repoRoot @GitArgs
    if ($LASTEXITCODE -ne 0) {
        throw "git $($GitArgs -join ' ') 失败，退出码 $LASTEXITCODE"
    }
}

function Copy-ArtifactWithRetry {
    param(
        [Parameter(Mandatory = $true)]
        [string]$SourcePath,
        [Parameter(Mandatory = $true)]
        [string]$DestPath,
        [int]$MaxAttempts = 5,
        [int]$DelayMs = 300
    )
    for ($attempt = 1; $attempt -le $MaxAttempts; $attempt++) {
        try {
            Copy-Item -LiteralPath $SourcePath -Destination $DestPath -Force
            return
        }
        catch {
            if ($attempt -ge $MaxAttempts) {
                throw "复制失败 ($SourcePath -> $DestPath): $($_.Exception.Message)"
            }
            Write-Host "目标文件暂时被占用，等待重试 ($attempt/$MaxAttempts): $DestPath" -ForegroundColor Yellow
            Start-Sleep -Milliseconds $DelayMs
        }
    }
}

if ($Branch -or $Pull) {
    if (-not (Get-Command git -ErrorAction SilentlyContinue)) {
        throw "未找到 git，请先安装 Git for Windows 并加入 PATH"
    }

    $global:LASTEXITCODE = 0
    $dirtyLines = @(& git -C $repoRoot status --porcelain --untracked-files=no)
    if ($LASTEXITCODE -ne 0) {
        throw "检查 Git 工作区状态失败，退出码 $LASTEXITCODE"
    }
    $nonEmptyDirty = @($dirtyLines | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
    if ($nonEmptyDirty.Count -gt 0) {
        Write-Host "检测到本地已追踪文件存在未提交修改：" -ForegroundColor Red
        foreach ($line in $nonEmptyDirty) {
            Write-Host "  $line" -ForegroundColor Yellow
        }
        throw "为避免覆盖本地未提交改动，已中止拉取；请先提交或暂存修改后重试。"
    }

    Write-Host "正在从 origin 拉取最新提交..." -ForegroundColor Cyan
    Invoke-GitChecked -GitArgs @("fetch", "origin")

    if (-not [string]::IsNullOrWhiteSpace($Branch)) {
        Write-Host "切换分支 -> $Branch" -ForegroundColor Cyan
        Invoke-GitChecked -GitArgs @("checkout", $Branch)
    }

    Invoke-GitChecked -GitArgs @("pull", "--ff-only")
}

$curBranch = "unknown"
$curCommit = "unknown"
try {
    $global:LASTEXITCODE = 0
    $branchOut = (& git -C $repoRoot rev-parse --abbrev-ref HEAD 2>$null)
    if ($LASTEXITCODE -eq 0 -and -not [string]::IsNullOrWhiteSpace($branchOut)) {
        $curBranch = $branchOut.Trim()
    }
    $global:LASTEXITCODE = 0
    $commitOut = (& git -C $repoRoot rev-parse --short HEAD 2>$null)
    if ($LASTEXITCODE -eq 0 -and -not [string]::IsNullOrWhiteSpace($commitOut)) {
        $curCommit = $commitOut.Trim()
    }
}
catch {}

Write-Host "当前仓库状态: $curBranch ($curCommit)" -ForegroundColor Cyan

if ([string]::IsNullOrWhiteSpace($InstallDir)) {
    $localProgramsDir = Join-Path $env:LOCALAPPDATA "Programs\MiDisplay"
    $localProgramsExe = Join-Path $localProgramsDir "MiDisplay.exe"
    $programFilesDir = "C:\Program Files\MiDisplay"
    $programFilesExe = Join-Path $programFilesDir "MiDisplay.exe"
    if (Test-Path -LiteralPath $localProgramsExe -PathType Leaf) {
        $InstallDir = $localProgramsDir
    }
    elseif (Test-Path -LiteralPath $programFilesExe -PathType Leaf) {
        $InstallDir = $programFilesDir
    }
    else {
        $InstallDir = $localProgramsDir
    }
}
$InstallDir = [System.IO.Path]::GetFullPath($InstallDir).TrimEnd('\', '/')

Write-Host "目标安装目录: $InstallDir" -ForegroundColor Cyan

if (-not $SkipBuild) {
    $buildScript = Join-Path $root "build.ps1"
    if (-not (Test-Path -LiteralPath $buildScript -PathType Leaf)) {
        throw "未找到构建脚本: $buildScript"
    }
    Write-Host "开始构建 ($Configuration)..." -ForegroundColor Cyan
    $global:LASTEXITCODE = 0
    & $buildScript -Configuration $Configuration
    if ($LASTEXITCODE -ne 0) {
        throw "构建失败 (build.ps1 退出码 $LASTEXITCODE)"
    }
}
else {
    Write-Host "跳过构建（-SkipBuild），直接复制现有构建产物..." -ForegroundColor Yellow
}

$outDir = Join-Path $root "build\$Configuration"
$srcMainExe = Join-Path $outDir "MiDisplay.exe"
$srcUiExe = Join-Path $outDir "MiDisplayUI.exe"
$srcFontLicense = Join-Path $outDir "NotoSansSC-OFL.txt"

if (-not (Test-Path -LiteralPath $srcMainExe -PathType Leaf)) {
    throw "未找到构建产物: $srcMainExe"
}
if (-not (Test-Path -LiteralPath $srcUiExe -PathType Leaf)) {
    throw "未找到构建产物: $srcUiExe"
}

# 停止运行中实例前先校验目标目录可创建且具备写入权限，避免无权限时白白关掉现有进程
try {
    if (-not (Test-Path -LiteralPath $InstallDir)) {
        New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null
    }
    $probeFile = Join-Path $InstallDir ".midisplay-write-probe-$PID.tmp"
    [System.IO.File]::WriteAllText($probeFile, "ok")
    Remove-Item -LiteralPath $probeFile -Force -ErrorAction SilentlyContinue
}
catch {
    throw "目标安装目录无写入权限 ($InstallDir)，请以管理员身份运行或通过 -InstallDir 指定用户目录: $($_.Exception.Message)"
}

# 优雅退出正在运行的 MiDisplay 与 MiDisplayUI（严禁触碰 MiDisplayInputService）
$runningProcs = @(Get-Process -Name "MiDisplay", "MiDisplayUI" -ErrorAction SilentlyContinue)
if ($runningProcs.Count -gt 0) {
    Write-Host "正在关闭运行中的 MiDisplay / MiDisplayUI..." -ForegroundColor Cyan
    foreach ($proc in $runningProcs) {
        try {
            if ($proc.MainWindowHandle -ne [IntPtr]::Zero) {
                $null = $proc.CloseMainWindow()
            }
        }
        catch {}
    }

    $deadline = (Get-Date).AddSeconds(2)
    while ((Get-Date) -lt $deadline) {
        $stillAlive = @(Get-Process -Name "MiDisplay", "MiDisplayUI" -ErrorAction SilentlyContinue)
        if ($stillAlive.Count -eq 0) {
            break
        }
        Start-Sleep -Milliseconds 100
    }

    $remainingProcs = @(Get-Process -Name "MiDisplay", "MiDisplayUI" -ErrorAction SilentlyContinue)
    if ($remainingProcs.Count -gt 0) {
        $remainingProcs | Stop-Process -Force -ErrorAction SilentlyContinue
        $killDeadline = (Get-Date).AddSeconds(3)
        while ((Get-Date) -lt $killDeadline) {
            $left = @(Get-Process -Name "MiDisplay", "MiDisplayUI" -ErrorAction SilentlyContinue)
            if ($left.Count -eq 0) {
                break
            }
            Start-Sleep -Milliseconds 100
        }
    }
}

if (-not (Test-Path -LiteralPath $InstallDir)) {
    New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null
}

Copy-ArtifactWithRetry -SourcePath $srcMainExe -DestPath (Join-Path $InstallDir "MiDisplay.exe")
Copy-ArtifactWithRetry -SourcePath $srcUiExe -DestPath (Join-Path $InstallDir "MiDisplayUI.exe")
if (Test-Path -LiteralPath $srcFontLicense -PathType Leaf) {
    Copy-ArtifactWithRetry -SourcePath $srcFontLicense -DestPath (Join-Path $InstallDir "NotoSansSC-OFL.txt")
}

$bundledTools = @(
    "MiDisplayBLE.apk",
    "adb.exe",
    "AdbWinApi.dll",
    "AdbWinUsbApi.dll",
    "NOTICE-adb.txt",
    "MtkDirectTool.jar",
    "VolDirectTool.jar",
    "HpdDirectTool.jar",
    "MiDisplayInputService.exe"
)
$copiedTools = @()
$missingTools = @()
foreach ($toolName in $bundledTools) {
    $srcTool = Join-Path $outDir $toolName
    if (Test-Path -LiteralPath $srcTool -PathType Leaf) {
        $dstTool = Join-Path $InstallDir $toolName
        try {
            Copy-ArtifactWithRetry -SourcePath $srcTool -DestPath $dstTool
            $copiedTools += $toolName
        }
        catch {
            Write-Host "跳过占用中的可选配套工具 $toolName : $($_.Exception.Message)" -ForegroundColor Yellow
        }
    }
    else {
        $missingTools += $toolName
    }
}
if ($copiedTools.Count -gt 0) {
    Write-Host "已复制内置配套工具: $($copiedTools -join ', ')" -ForegroundColor Cyan
}
if ($missingTools.Count -gt 0) {
    Write-Host "未在构建目录发现的可选配套工具（已跳过）: $($missingTools -join ', ')" -ForegroundColor DarkGray
}

$installedExe = Join-Path $InstallDir "MiDisplay.exe"

# 已安装 MiDisplayInputService 时自动检测版本/哈希/白名单路径与运行态并平滑升级
$installedSvc = Get-Service -Name "MiDisplayInputService" -ErrorAction SilentlyContinue
$dstSvcExe = Join-Path $InstallDir "MiDisplayInputService.exe"
if ($null -ne $installedSvc -and (Test-Path -LiteralPath $dstSvcExe -PathType Leaf)) {
    try {
        $localSvcSha = (Get-FileHash -Algorithm SHA256 -LiteralPath $dstSvcExe).Hash
        $regKeyPath = "HKLM:\SOFTWARE\MiDisplay\InputService"
        $regSha = ""
        $regProto = $null
        $regClientExe = ""
        try {
            if (Test-Path -LiteralPath $regKeyPath) {
                $regProps = Get-ItemProperty -LiteralPath $regKeyPath -ErrorAction SilentlyContinue
                if ($null -ne $regProps) {
                    if ($null -ne $regProps.PSObject.Properties["InstalledSha256"]) {
                        $regSha = [string]$regProps.InstalledSha256
                    }
                    if ($null -ne $regProps.PSObject.Properties["ProtocolVersion"]) {
                        $regProto = [int]$regProps.ProtocolVersion
                    }
                    if ($null -ne $regProps.PSObject.Properties["TrustedClientExe"]) {
                        $regClientExe = [string]$regProps.TrustedClientExe
                    }
                }
            }
        }
        catch {}

        $shaMismatch = -not [string]::Equals($regSha.Trim(), $localSvcSha.Trim(), [System.StringComparison]::OrdinalIgnoreCase)
        $protoMismatch = ($regProto -ne 2)
        $clientMismatch = -not [string]::Equals($regClientExe.Trim(), $installedExe.Trim(), [System.StringComparison]::OrdinalIgnoreCase)
        $notRunning = ($installedSvc.Status -ne [System.ServiceProcess.ServiceControllerStatus]::Running)

        if ($shaMismatch -or $protoMismatch -or $clientMismatch -or $notRunning) {
            Write-Host "检测到已安装的 MiDisplayInputService 需要平滑升级或恢复运行..." -ForegroundColor Cyan
            $isAdmin = $false
            try {
                $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
                $principal = New-Object Security.Principal.WindowsPrincipal($identity)
                $isAdmin = $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
            }
            catch {}

            $svcExitCode = -1
            if ($isAdmin) {
                $global:LASTEXITCODE = 0
                & $dstSvcExe --install-service --client-exe "$installedExe"
                $svcExitCode = $LASTEXITCODE
            }
            else {
                $svcProc = Start-Process -FilePath $dstSvcExe -ArgumentList @("--install-service", "--client-exe", "`"$installedExe`"") -Verb RunAs -Wait -PassThru
                if ($null -ne $svcProc) {
                    $svcExitCode = $svcProc.ExitCode
                }
            }

            if ($svcExitCode -eq 0) {
                Write-Host "MiDisplayInputService 已完成平滑升级并运行就绪。" -ForegroundColor Green
            }
            else {
                Write-Host "警告: MiDisplayInputService 自动升级返回退出码 $svcExitCode；主程序将安全回落用户态运行，您可稍后在设置中再次升级服务。" -ForegroundColor Yellow
            }
        }
    }
    catch {
        Write-Host "警告: MiDisplayInputService 自动升级未完成（可能已取消 UAC 提权）: $($_.Exception.Message)。主程序将安全回落用户态运行，您可稍后在设置中再次升级服务。" -ForegroundColor Yellow
    }
}

if (-not $NoLaunch) {
    Write-Host "正在启动 MiDisplay..." -ForegroundColor Cyan
    Start-Process -FilePath $installedExe -WorkingDirectory $InstallDir
}

Write-Host ""
Write-Host "安装完成!" -ForegroundColor Green
Write-Host "  安装路径: $InstallDir" -ForegroundColor Green
Write-Host "  代码版本: $curBranch @ $curCommit" -ForegroundColor Green
