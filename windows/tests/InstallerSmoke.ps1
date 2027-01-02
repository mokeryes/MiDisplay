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

function Get-UserPathEntries {
    $raw = [Environment]::GetEnvironmentVariable('Path', 'User')
    if ([string]::IsNullOrWhiteSpace($raw)) { return @() }
    return @($raw -split ';' | ForEach-Object { $_.Trim().Trim('"').TrimEnd('\') } | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
}

function Refresh-ProcessPathFromRegistry {
    $machinePath = [Environment]::GetEnvironmentVariable('Path', 'Machine')
    $userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
    $parts = @()
    if (-not [string]::IsNullOrWhiteSpace($machinePath)) { $parts += $machinePath }
    if (-not [string]::IsNullOrWhiteSpace($userPath)) { $parts += $userPath }
    $env:PATH = ($parts -join ';')
}

Assert-NoInputService
$installDir = Join-Path $env:RUNNER_TEMP 'MiDisplay install test'
$normInstallDir = $installDir.Trim().TrimEnd('\')
$logDir = Join-Path $env:RUNNER_TEMP 'MiDisplay-installer-logs'
New-Item -ItemType Directory -Path $logDir -Force | Out-Null
$installArgs = @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/SP-', "/DIR=$installDir")
Invoke-Installer $SetupPath ($installArgs + "/LOG=$logDir\install.log")

# Verify User PATH contains {app} cleanly after initial install.
$pathMatchesAfterInstall = @(Get-UserPathEntries | Where-Object { [string]::Equals($_, $normInstallDir, [StringComparison]::OrdinalIgnoreCase) })
if ($pathMatchesAfterInstall.Count -ne 1) {
    throw "Expected exactly 1 HKCU\Environment\Path entry for '$normInstallDir' after install, found $($pathMatchesAfterInstall.Count)."
}

# Seed legacy pre-Phase-3 root copies AND legacy HKCU\...\Run\MiDisplay -> MiDisplay.exe
# before running an upgrade to verify [InstallDelete] cleanup + Run migration + idempotent PATH!
$legacyRootFiles = @(
    'MiDisplay.exe',
    'adb.exe', 'AdbWinApi.dll', 'AdbWinUsbApi.dll', 'NOTICE-adb.txt',
    'MtkDirectTool.jar', 'VolDirectTool.jar', 'HpdDirectTool.jar'
)
foreach ($legacyFile in $legacyRootFiles) {
    [IO.File]::WriteAllText((Join-Path $installDir $legacyFile), 'legacy-placeholder')
}

$runKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$legacyStartupCommand = '"' + (Join-Path $installDir 'MiDisplay.exe') + '"'
$expectedStartupCommand = '"' + (Join-Path $installDir 'midisplayd.exe') + '" --login'
if (-not (Test-Path -LiteralPath $runKey)) { New-Item -Path $runKey -Force | Out-Null }
Set-ItemProperty -LiteralPath $runKey -Name MiDisplay -Value $legacyStartupCommand -Type String

# Installing a second time must update the same installation cleanly, purge legacy root copies,
# migrate HKCU\...\Run\MiDisplay to midisplayd.exe --login, and keep HKCU\Environment\Path idempotent.
Invoke-Installer $SetupPath ($installArgs + "/LOG=$logDir\upgrade.log")
Assert-NoInputService

if ((Get-ItemPropertyValue -LiteralPath $runKey -Name MiDisplay) -ne $expectedStartupCommand) {
    throw "Upgrade did not migrate legacy startup preference to '$expectedStartupCommand'."
}

$pathMatchesAfterUpgrade = @(Get-UserPathEntries | Where-Object { [string]::Equals($_, $normInstallDir, [StringComparison]::OrdinalIgnoreCase) })
if ($pathMatchesAfterUpgrade.Count -ne 1) {
    throw "Upgrade duplicated or dropped HKCU\Environment\Path entry for '$normInstallDir' (found $($pathMatchesAfterUpgrade.Count))."
}

foreach ($name in @(
    'midisplayd.exe', 'midisplay.exe', 'MiDisplayUI.exe', 'MiDisplayInputService.exe',
    'NotoSansSC-OFL.txt', 'unins000.exe', 'msvcp140.dll', 'vcruntime140.dll', 'vcruntime140_1.dll',
    'tools\adb.exe', 'tools\AdbWinApi.dll', 'tools\AdbWinUsbApi.dll',
    'tools\MtkDirectTool.jar', 'tools\VolDirectTool.jar', 'tools\HpdDirectTool.jar'
)) {
    if (-not (Test-Path -LiteralPath (Join-Path $installDir $name))) { throw "Installed payload is missing $name." }
}

foreach ($legacyFile in $legacyRootFiles) {
    if (Test-Path -LiteralPath (Join-Path $installDir $legacyFile)) {
        throw "Upgrade left legacy/shadowing file at install root: $legacyFile"
    }
}

# Refresh PATH from HKCU + HKLM and verify:
#   1. `midisplay` resolves to {app}\midisplay.exe
#   2. `adb` is NEVER shadowed inside {app}
Refresh-ProcessPathFromRegistry
$resolvedMidisplay = Get-Command midisplay -ErrorAction Stop
$expectedCliExe = Join-Path $installDir 'midisplay.exe'
if (-not [string]::Equals($resolvedMidisplay.Source, $expectedCliExe, [StringComparison]::OrdinalIgnoreCase)) {
    throw "Command 'midisplay' resolved to '$($resolvedMidisplay.Source)' instead of '$expectedCliExe'."
}
$resolvedAdb = Get-Command adb -ErrorAction SilentlyContinue
if ($resolvedAdb -and $resolvedAdb.Source.StartsWith($normInstallDir + '\', [StringComparison]::OrdinalIgnoreCase)) {
    throw "Command 'adb' was shadowed by MiDisplay install directory: $($resolvedAdb.Source)"
}
Write-Host "Verified User PATH resolution: midisplay -> $($resolvedMidisplay.Source); adb not shadowed."

function Write-SeededConfigToml([string]$ConfigDir, [string]$AdbAddress = '127.0.0.1:1', [bool]$CaptureVolumeKeys = $true) {
    if (-not (Test-Path -LiteralPath $ConfigDir)) {
        New-Item -ItemType Directory -Path $ConfigDir -Force | Out-Null
    }
    $configPath = Join-Path $ConfigDir 'config.toml'
    $capVal = if ($CaptureVolumeKeys) { 'true' } else { 'false' }
    $content = @"
# Seeded by InstallerSmoke.ps1 (config.toml source of truth)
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

$installedTrayExe = Join-Path $installDir 'midisplayd.exe'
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
    if ($application.HasExited) { throw "midisplayd.exe exited during startup: $($application.ExitCode)" }
    $uiProc = Get-Process -Name 'MiDisplayUI' -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -eq $installedUiExe } |
        Select-Object -First 1
    if (-not $uiProc -or $uiProc.HasExited) {
        throw 'MiDisplayUI.exe did not stay alive during startup.'
    }
    $uiStatusJson = & midisplay --no-autostart ui status --json
    if ($LASTEXITCODE -ne 0) {
        throw "midisplay ui status --json failed during startup verification: $uiStatusJson"
    }
    $uiStatusObj = $uiStatusJson | ConvertFrom-Json
    if (-not $uiStatusObj.ok -or -not $uiStatusObj.data.connected) {
        throw "MiDisplayUI.exe did not connect over IPC during startup: $uiStatusJson"
    }
    $text = Get-Content -LiteralPath $appLog -Raw -Encoding unicode
    if ($text -notmatch 'tray installed' -or $text -notmatch 'MiDisplayUI\.exe --ipc started' -or
        $text -match 'UnhandledException|Volume key listener could not start') {
        throw 'The installed GPUI UI, IPC host, or keyboard listener did not start successfully. See app.log.'
    }
}
finally {
    if (-not $application.HasExited) { $application.Kill($true); $application.WaitForExit() }
    foreach ($residual in @(Get-Process -Name 'midisplayd', 'MiDisplay', 'MiDisplayUI' -ErrorAction SilentlyContinue |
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

# Hermetic CLI smoke check in an isolated MIDISPLAY_CONFIG_DIR with headless midisplayd.exe --daemon --no-lan-bind
$isoCliDir = Join-Path $env:RUNNER_TEMP ('midisplay-cli-smoke-' + [guid]::NewGuid().ToString('N'))
$null = Write-SeededConfigToml -ConfigDir $isoCliDir -AdbAddress '127.0.0.1:1' -CaptureVolumeKeys $true
$isoStart = [Diagnostics.ProcessStartInfo]::new($installedTrayExe)
$isoStart.UseShellExecute = $false
$isoStart.CreateNoWindow = $true
$isoStart.ArgumentList.Add('--daemon')
$isoStart.ArgumentList.Add('--no-lan-bind')
$isoStart.ArgumentList.Add('--config-dir')
$isoStart.ArgumentList.Add($isoCliDir)
$isoDaemon = [Diagnostics.Process]::Start($isoStart)
try {
    Start-Sleep -Seconds 2
    if ($isoDaemon.HasExited) {
        throw "Isolated headless midisplayd.exe exited prematurely: $($isoDaemon.ExitCode)"
    }
    $statusRaw = & midisplay --config-dir $isoCliDir --no-autostart daemon status --json
    if ($LASTEXITCODE -ne 0) { throw "midisplay daemon status --json failed: $statusRaw" }
    $statusObj = $statusRaw | ConvertFrom-Json
    if (-not $statusObj.ok -or $statusObj.data.pid -ne $isoDaemon.Id) {
        throw "Unexpected daemon status payload: $statusRaw"
    }

    $dispRaw = & midisplay --config-dir $isoCliDir --no-autostart display list --json
    if ($LASTEXITCODE -ne 0) { throw "midisplay display list --json failed: $dispRaw" }
    $dispObj = $dispRaw | ConvertFrom-Json
    if (-not $dispObj.ok) {
        throw "Unexpected display list payload: $dispRaw"
    }

    $valRaw = & midisplay --config-dir $isoCliDir config validate --json
    if ($LASTEXITCODE -ne 0) { throw "midisplay config validate --json failed: $valRaw" }
    $valObj = $valRaw | ConvertFrom-Json
    if (-not $valObj.ok) {
        throw "Unexpected config validate payload: $valRaw"
    }

    $stopRaw = & midisplay --actor human --config-dir $isoCliDir --no-autostart daemon stop --json
    if ($LASTEXITCODE -ne 0) { throw "midisplay daemon stop --json failed: $stopRaw" }
    if (-not $isoDaemon.WaitForExit(5000)) {
        throw 'midisplay daemon stop did not gracefully stop isolated midisplayd.exe.'
    }
    Write-Host 'Hermetic CLI smoke (daemon status, display list, config validate, daemon stop) passed.'
}
finally {
    if (-not $isoDaemon.HasExited) { $isoDaemon.Kill($true); $isoDaemon.WaitForExit() }
    $isoDaemon.Dispose()
    Remove-Item -LiteralPath $isoCliDir -Recurse -Force -ErrorAction SilentlyContinue
}

# Dual-mode memory & zero-d3d11.dll gate on midisplayd.exe (headless --daemon + desktop tray + decoupled resilience).
$seededConfigPath = Write-SeededConfigToml -ConfigDir $defaultConfigDir -AdbAddress '127.0.0.1:1' -CaptureVolumeKeys $true
$validateOut = & $installedCliExe config validate --json 2>&1
if ($LASTEXITCODE -ne 0) {
    throw "midisplay.exe config validate failed on seeded config.toml ($seededConfigPath): $validateOut"
}
try {
    & (Join-Path $PSScriptRoot 'TrayMemory.ps1') -Executable $installedTrayExe
}
finally {
    if (Test-Path -LiteralPath $appLog) { Copy-Item -LiteralPath $appLog -Destination $logDir -Force }
    Remove-Item -LiteralPath $defaultConfigToml -Force -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $defaultStateJson -Force -ErrorAction SilentlyContinue
}

# Simulate in-app silent desktop upgrade (/LAUNCHAFTERINSTALL): Setup.exe must close a running
# midisplayd.exe instance, overwrite files cleanly, and auto-relaunch a fresh midisplayd.exe.
$liveStart = [Diagnostics.ProcessStartInfo]::new()
$liveStart.FileName = $installedTrayExe
$liveStart.WorkingDirectory = $installDir
$liveStart.UseShellExecute = $false
$liveProc = [Diagnostics.Process]::Start($liveStart)
$relaunchTarget = $installedTrayExe
try {
    Start-Sleep -Seconds 3
    if ($liveProc.HasExited) { throw "Pre-upgrade midisplayd.exe exited unexpectedly: $($liveProc.ExitCode)" }
    $oldPid = $liveProc.Id
    Invoke-Installer $SetupPath @(
        '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/SP-',
        '/CLOSEAPPLICATIONS', '/FORCECLOSEAPPLICATIONS', '/LAUNCHAFTERINSTALL',
        "/DIR=$installDir", "/LOG=$logDir\inapp-upgrade.log"
    )
    if (-not $liveProc.WaitForExit(10000)) {
        throw 'In-app silent upgrade did not close the old midisplayd.exe instance.'
    }
    $relaunched = $null
    for ($attempt = 0; $attempt -lt 30; $attempt++) {
        $relaunched = Get-Process -Name 'midisplayd' -ErrorAction SilentlyContinue |
            Where-Object { $_.Id -ne $oldPid -and $_.Path -eq $relaunchTarget } |
            Select-Object -First 1
        if ($relaunched) { break }
        Start-Sleep -Milliseconds 200
    }
    if (-not $relaunched) {
        throw 'Setup.exe with /LAUNCHAFTERINSTALL did not auto-relaunch midisplayd.exe after silent upgrade.'
    }
    Assert-NoInputService
}
finally {
    foreach ($residual in @(Get-Process -Name 'midisplayd', 'MiDisplay', 'MiDisplayUI' -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -eq $relaunchTarget -or $_.Path -eq $installedUiExe })) {
        if (-not $residual.HasExited) { $residual.Kill($true); $residual.WaitForExit() }
        $residual.Dispose()
    }
    Start-Sleep -Milliseconds 500
}

# Simulate headless silent upgrade (/HEADLESSAFTERINSTALL): Setup.exe must close running
# midisplayd.exe --daemon and relaunch midisplayd.exe --daemon (headless mode, zero MiDisplayUI.exe).
$headlessStart = [Diagnostics.ProcessStartInfo]::new()
$headlessStart.FileName = $installedTrayExe
$headlessStart.WorkingDirectory = $installDir
$headlessStart.UseShellExecute = $false
$headlessStart.ArgumentList.Add('--daemon')
$headlessProc = [Diagnostics.Process]::Start($headlessStart)
try {
    Start-Sleep -Seconds 3
    if ($headlessProc.HasExited) { throw "Pre-upgrade headless midisplayd.exe exited unexpectedly: $($headlessProc.ExitCode)" }
    $oldHeadlessPid = $headlessProc.Id
    Invoke-Installer $SetupPath @(
        '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/SP-',
        '/CLOSEAPPLICATIONS', '/FORCECLOSEAPPLICATIONS', '/HEADLESSAFTERINSTALL',
        "/DIR=$installDir", "/LOG=$logDir\inapp-headless-upgrade.log"
    )
    if (-not $headlessProc.WaitForExit(10000)) {
        throw 'Headless silent upgrade did not close the old midisplayd.exe --daemon instance.'
    }
    $relaunchedHeadless = $null
    for ($attempt = 0; $attempt -lt 30; $attempt++) {
        $relaunchedHeadless = Get-Process -Name 'midisplayd' -ErrorAction SilentlyContinue |
            Where-Object { $_.Id -ne $oldHeadlessPid -and $_.Path -eq $relaunchTarget } |
            Select-Object -First 1
        if ($relaunchedHeadless) { break }
        Start-Sleep -Milliseconds 200
    }
    if (-not $relaunchedHeadless) {
        throw 'Setup.exe with /HEADLESSAFTERINSTALL did not auto-relaunch midisplayd.exe after silent upgrade.'
    }
    Start-Sleep -Seconds 2
    $uiAfterHeadless = @(Get-Process -Name 'MiDisplayUI' -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $installedUiExe })
    if ($uiAfterHeadless.Count -ne 0) {
        throw 'Headless silent upgrade (/HEADLESSAFTERINSTALL) must not spawn MiDisplayUI.exe.'
    }
    $headlessStatusRaw = & midisplay --no-autostart daemon status --json
    if ($LASTEXITCODE -ne 0) {
        throw "midisplay daemon status --json failed after /HEADLESSAFTERINSTALL: $headlessStatusRaw"
    }
    $headlessStatusObj = $headlessStatusRaw | ConvertFrom-Json
    if (-not $headlessStatusObj.ok -or $headlessStatusObj.data.mode -ne 'headless') {
        throw "Expected headless mode after /HEADLESSAFTERINSTALL, got: $headlessStatusRaw"
    }
    Write-Host 'Verified /HEADLESSAFTERINSTALL silent upgrade relaunched midisplayd.exe --daemon cleanly.'
}
finally {
    foreach ($residual in @(Get-Process -Name 'midisplayd', 'MiDisplay', 'MiDisplayUI' -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -eq $relaunchTarget -or $_.Path -eq $installedUiExe })) {
        if (-not $residual.HasExited) { $residual.Kill($true); $residual.WaitForExit() }
        $residual.Dispose()
    }
    Start-Sleep -Milliseconds 500
}

Invoke-Installer (Join-Path $installDir 'unins000.exe') @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', "/LOG=$logDir\uninstall.log")
if (Test-Path -LiteralPath (Join-Path $installDir 'midisplayd.exe')) { throw 'Uninstall left midisplayd.exe behind.' }
if (Test-Path -LiteralPath (Join-Path $installDir 'midisplay.exe')) { throw 'Uninstall left midisplay.exe behind.' }
if (Test-Path -LiteralPath (Join-Path $installDir 'tools\adb.exe')) { throw 'Uninstall left tools\adb.exe behind.' }
if (Get-ItemProperty -LiteralPath $runKey -Name MiDisplay -ErrorAction SilentlyContinue) {
    throw 'Uninstall left its startup entry behind.'
}
$pathMatchesAfterUninstall = @(Get-UserPathEntries | Where-Object { [string]::Equals($_, $normInstallDir, [StringComparison]::OrdinalIgnoreCase) })
if ($pathMatchesAfterUninstall.Count -ne 0) {
    throw "Uninstall left '$normInstallDir' behind in HKCU\Environment\Path."
}

# A portable copy can own the preference independently of this installation.
# Use a fresh directory: Inno's self-deletion helper may still be cleaning the old uninstaller.
$portableTestDir = Join-Path $env:RUNNER_TEMP 'MiDisplay portable ownership test'
Invoke-Installer $SetupPath @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/SP-', "/DIR=$portableTestDir", "/LOG=$logDir\reinstall.log")
$portableCommand = '"C:\Portable MiDisplay\midisplayd.exe" --login'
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
Write-Host 'Install, upgrade, User PATH, CLI smoke, GPUI startup, headless upgrade, uninstall, and startup cleanup passed.'
