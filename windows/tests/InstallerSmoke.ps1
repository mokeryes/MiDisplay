#Requires -Version 7.0
param(
    [Parameter(Mandatory)] [string]$SetupPath
)

$ErrorActionPreference = 'Stop'
if ($env:GITHUB_ACTIONS -ne 'true') {
    throw 'Run this installation/uninstallation smoke test only on a disposable GitHub Actions runner.'
}

function Invoke-Installer([string]$Executable, [string[]]$Arguments) {
    $startInfo = [Diagnostics.ProcessStartInfo]::new()
    $startInfo.FileName = $Executable
    $startInfo.UseShellExecute = $false
    $startInfo.CreateNoWindow = $true
    foreach ($argument in $Arguments) { $startInfo.ArgumentList.Add($argument) }
    $installer = [Diagnostics.Process]::Start($startInfo)
    if (-not $installer.WaitForExit(120000)) {
        $installer.Kill($true)
        throw 'The installer timed out.'
    }
    if ($installer.ExitCode -ne 0) { throw "Installer exit code: $($installer.ExitCode)" }
}

function Assert-NoInputService {
    if ((Test-Path -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Services\MiDisplayInputService') -or
        (Test-Path -LiteralPath 'HKLM:\SOFTWARE\MiDisplay\InputService')) {
        throw 'Silent per-user installation must leave the optional system input service uninstalled on this clean runner.'
    }
}

Assert-NoInputService
$installDir = Join-Path $env:RUNNER_TEMP 'MiDisplay install test'
$logDir = Join-Path $env:RUNNER_TEMP 'MiDisplay-installer-logs'
New-Item -ItemType Directory -Path $logDir -Force | Out-Null
$installArgs = @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/SP-', "/DIR=$installDir")
Invoke-Installer $SetupPath ($installArgs + "/LOG=$logDir\install.log")
$runKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$startupCommand = '"' + (Join-Path $installDir 'MiDisplay.exe') + '"'
if (-not (Test-Path -LiteralPath $runKey)) { New-Item -Path $runKey -Force | Out-Null }
Set-ItemProperty -LiteralPath $runKey -Name MiDisplay -Value $startupCommand -Type String
# Installing a second time must update the same installation successfully.
Invoke-Installer $SetupPath ($installArgs + "/LOG=$logDir\upgrade.log")
Assert-NoInputService
if ((Get-ItemPropertyValue -LiteralPath $runKey -Name MiDisplay) -ne $startupCommand) {
    throw 'Upgrade changed the startup preference.'
}

foreach ($name in @(
    'MiDisplay.exe', 'MiDisplayUI.exe', 'MiDisplayInputService.exe',
    'NotoSansSC-OFL.txt', 'unins000.exe', 'vcruntime140.dll',
    'adb.exe', 'AdbWinApi.dll', 'AdbWinUsbApi.dll',
    'MtkDirectTool.jar', 'VolDirectTool.jar', 'HpdDirectTool.jar'
)) {
    if (-not (Test-Path -LiteralPath (Join-Path $installDir $name))) { throw "Installed payload is missing $name." }
}

function Write-SeededConfigToml([string]$ConfigDir, [string]$AdbAddress = '127.0.0.1:1', [bool]$CaptureVolumeKeys = $true) {
    if (-not (Test-Path -LiteralPath $ConfigDir)) {
        New-Item -ItemType Directory -Path $ConfigDir -Force | Out-Null
    }
    $configPath = Join-Path $ConfigDir 'config.toml'
    $capVal = if ($CaptureVolumeKeys) { 'true' } else { 'false' }
    $content = @"
# Seeded by InstallerSmoke.ps1 (Phase 1 config.toml source of truth)
schema_version = 1

[daemon]
launch_at_login = false
startup_mode = "engine_and_tray"
debug_logging = false

[audio]
capture_volume_keys = $capVal

[displays]
selected_id = "00000000-0000-4000-8000-000000000001"
sync_input_switch = true

[[displays.smart_monitors]]
id = "00000000-0000-4000-8000-000000000001"
name = "Smoke Loopback Monitor"
linked_display_id = ""
manual_display_override = false

[displays.smart_monitors.adb]
enabled = true
address = "$AdbAddress"
"@
    $utf8NoBom = [Text.UTF8Encoding]::new($false)
    [IO.File]::WriteAllText($configPath, ($content -replace "`r`n", "`n"), $utf8NoBom)
    return $configPath
}

$installedTrayExe = Join-Path $installDir 'MiDisplay.exe'
$installedUiExe = Join-Path $installDir 'MiDisplayUI.exe'
$installedCliExe = Join-Path $installDir 'midisplay.exe'
$defaultConfigDir = Join-Path $env:APPDATA 'MiDisplay'
$defaultConfigToml = Join-Path $defaultConfigDir 'config.toml'
$defaultStateJson = Join-Path $env:LOCALAPPDATA 'MiDisplay\state.json'

# Clean any stale 3-tier config on this disposable runner so legacy Registry migration starts deterministically.
Remove-Item -LiteralPath $defaultConfigToml -Force -ErrorAction SilentlyContinue
Remove-Item -LiteralPath $defaultStateJson -Force -ErrorAction SilentlyContinue

$startInfo = [Diagnostics.ProcessStartInfo]::new()
$startInfo.FileName = $installedTrayExe
$startInfo.UseShellExecute = $false
$startInfo.CreateNoWindow = $true
$startInfo.Environment['MIDISPLAY_NO_AUTO_HIDE'] = '1'
$startInfo.Environment['MIDISPLAY_PREVIEW_HUD'] = '1'
$configKey = 'HKCU:\Software\Wuhan\MiDisplay'
if (-not (Test-Path -LiteralPath $configKey)) { New-Item -Path $configKey -Force | Out-Null }
# Seed legacy Registry values BEFORE first launch to verify read-only migration preservation.
Set-ItemProperty -LiteralPath $configKey -Name CaptureVolumeKeys -Value 1 -Type DWord
Set-ItemProperty -LiteralPath $configKey -Name SyncInputSwitch -Value 1 -Type DWord
Remove-ItemProperty -LiteralPath $configKey -Name DeviceAddress -ErrorAction SilentlyContinue
$application = [Diagnostics.Process]::Start($startInfo)
$appLog = Join-Path $env:LOCALAPPDATA 'MiDisplay\app.log'
try {
    Start-Sleep -Seconds 8
    if ($application.HasExited) { throw "MiDisplay exited during startup: $($application.ExitCode)" }
    $uiProc = Get-Process -Name 'MiDisplayUI' -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -eq $installedUiExe } |
        Select-Object -First 1
    if (-not $uiProc -or $uiProc.HasExited) {
        throw 'MiDisplayUI.exe did not stay alive during startup.'
    }
    $text = Get-Content -LiteralPath $appLog -Raw -Encoding unicode
    if ($text -notmatch 'GPUI UI ready' -or $text -notmatch 'GPUI snapshot delivered' -or
        $text -match 'UnhandledException|Volume key listener could not start') {
        throw 'The installed GPUI UI, snapshot delivery, or keyboard listener did not start successfully. See app.log.'
    }
}
finally {
    if (-not $application.HasExited) { $application.Kill($true); $application.WaitForExit() }
    foreach ($residual in @(Get-Process -Name 'MiDisplay', 'MiDisplayUI' -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -eq $installedTrayExe -or $_.Path -eq $installedUiExe })) {
        if (-not $residual.HasExited) { $residual.Kill($true); $residual.WaitForExit() }
        $residual.Dispose()
    }
    if (Test-Path -LiteralPath $appLog) { Copy-Item -LiteralPath $appLog -Destination $logDir -Force }
}

# Explicit legacy-migration read-only preservation check: Registry values MUST stay intact for downgrade rollback.
if ((Get-ItemPropertyValue -LiteralPath $configKey -Name CaptureVolumeKeys) -ne 1 -or
    (Get-ItemPropertyValue -LiteralPath $configKey -Name SyncInputSwitch) -ne 1) {
    throw 'Legacy Registry values must remain read-only and preserved after first launch.'
}
if (Test-Path -LiteralPath $defaultConfigToml) {
    $migratedToml = Get-Content -LiteralPath $defaultConfigToml -Raw -Encoding utf8
    if ([string]::IsNullOrWhiteSpace($migratedToml)) {
        throw "Migrated config.toml is empty: $defaultConfigToml"
    }
    Write-Host "Verified migrated config.toml alongside read-only Registry preservation: $defaultConfigToml"
}

# Phase 1 split-brain fix (Spec §7.1): seed the loopback smart monitor via config.toml
# (or CLI when bundled) rather than writing DeviceAddress to Registry after first launch,
# so normal tray mode and headless --daemon mode stay configured without opening first-run settings.
$seededConfigPath = Write-SeededConfigToml -ConfigDir $defaultConfigDir -AdbAddress '127.0.0.1:1' -CaptureVolumeKeys $true
if (Test-Path -LiteralPath $installedCliExe -PathType Leaf) {
    $validateOut = & $installedCliExe config validate --json 2>&1
    if ($LASTEXITCODE -ne 0) {
        throw "midisplay.exe config validate failed on seeded config.toml ($seededConfigPath): $validateOut"
    }
}
try {
    & (Join-Path $PSScriptRoot 'TrayMemory.ps1') -Executable (Join-Path $installDir 'MiDisplay.exe')
}
finally {
    if (Test-Path -LiteralPath $appLog) { Copy-Item -LiteralPath $appLog -Destination $logDir -Force }
    Remove-Item -LiteralPath $defaultConfigToml -Force -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $defaultStateJson -Force -ErrorAction SilentlyContinue
}

# Simulate in-app silent upgrade (/LAUNCHAFTERINSTALL): Setup.exe must close a running
# MiDisplay.exe instance, overwrite files cleanly, and auto-relaunch a fresh MiDisplay.exe.
$liveStart = [Diagnostics.ProcessStartInfo]::new()
$liveStart.FileName = Join-Path $installDir 'MiDisplay.exe'
$liveStart.WorkingDirectory = $installDir
$liveStart.UseShellExecute = $false
$liveProc = [Diagnostics.Process]::Start($liveStart)
$relaunchTarget = Join-Path $installDir 'MiDisplay.exe'
try {
    Start-Sleep -Seconds 3
    if ($liveProc.HasExited) { throw "Pre-upgrade MiDisplay exited unexpectedly: $($liveProc.ExitCode)" }
    $oldPid = $liveProc.Id
    Invoke-Installer $SetupPath @(
        '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/SP-',
        '/CLOSEAPPLICATIONS', '/FORCECLOSEAPPLICATIONS', '/LAUNCHAFTERINSTALL',
        "/DIR=$installDir", "/LOG=$logDir\inapp-upgrade.log"
    )
    if (-not $liveProc.WaitForExit(10000)) {
        throw 'In-app silent upgrade did not close the old MiDisplay instance.'
    }
    $relaunched = $null
    for ($attempt = 0; $attempt -lt 30; $attempt++) {
        $relaunched = Get-Process -Name 'MiDisplay' -ErrorAction SilentlyContinue |
            Where-Object { $_.Id -ne $oldPid -and $_.Path -eq $relaunchTarget } |
            Select-Object -First 1
        if ($relaunched) { break }
        Start-Sleep -Milliseconds 200
    }
    if (-not $relaunched) {
        throw 'Setup.exe with /LAUNCHAFTERINSTALL did not auto-relaunch MiDisplay.exe after silent upgrade.'
    }
    Assert-NoInputService
}
finally {
    foreach ($residual in @(Get-Process -Name 'MiDisplay', 'MiDisplayUI' -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -eq $relaunchTarget -or $_.Path -eq $installedUiExe })) {
        if (-not $residual.HasExited) { $residual.Kill($true); $residual.WaitForExit() }
        $residual.Dispose()
    }
    Start-Sleep -Milliseconds 500
}

Invoke-Installer (Join-Path $installDir 'unins000.exe') @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', "/LOG=$logDir\uninstall.log")
if (Test-Path -LiteralPath (Join-Path $installDir 'MiDisplay.exe')) { throw 'Uninstall left the application executable behind.' }
if (Get-ItemProperty -LiteralPath $runKey -Name MiDisplay -ErrorAction SilentlyContinue) {
    throw 'Uninstall left its startup entry behind.'
}

# A portable copy can own the preference independently of this installation.
# Use a fresh directory: Inno's self-deletion helper may still be cleaning the old uninstaller.
$portableTestDir = Join-Path $env:RUNNER_TEMP 'MiDisplay portable ownership test'
Invoke-Installer $SetupPath @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/SP-', "/DIR=$portableTestDir", "/LOG=$logDir\reinstall.log")
$portableCommand = '"C:\Portable MiDisplay\MiDisplay.exe"'
Set-ItemProperty -LiteralPath $runKey -Name MiDisplay -Value $portableCommand -Type String
try {
    Invoke-Installer (Join-Path $portableTestDir 'unins000.exe') @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', "/LOG=$logDir\portable-uninstall.log")
    if ((Get-ItemPropertyValue -LiteralPath $runKey -Name MiDisplay) -ne $portableCommand) {
        throw 'Uninstall removed the startup preference of a portable copy.'
    }
}
finally {
    Remove-ItemProperty -LiteralPath $runKey -Name MiDisplay -ErrorAction SilentlyContinue
}
Write-Host 'Install, upgrade, GPUI startup, uninstall, and startup preference cleanup passed.'
