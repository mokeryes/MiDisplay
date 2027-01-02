#Requires -Version 7.0
param(
    [Parameter(Mandatory)] [string]$Executable,
    [string]$ConfigDir = ''
)

$ErrorActionPreference = 'Stop'
$exe = (Get-Item -LiteralPath $Executable).FullName
$uiExe = Join-Path (Split-Path -Parent $exe) 'MiDisplayUI.exe'
if (-not (Test-Path -LiteralPath $uiExe -PathType Leaf)) {
    throw "Missing sibling GPUI executable: $uiExe"
}

if ((Get-Process -Name midisplayd -ErrorAction SilentlyContinue) -or
    (Get-Process -Name MiDisplay -ErrorAction SilentlyContinue) -or
    (Get-Process -Name MiDisplayUI -ErrorAction SilentlyContinue)) {
    throw 'Close the running copy before starting this lifecycle test.'
}

function Test-HasConfiguredMonitor([string]$OverrideDir) {
    $tomlPath = if (-not [string]::IsNullOrWhiteSpace($OverrideDir)) {
        Join-Path $OverrideDir 'config.toml'
    } else {
        Join-Path $env:APPDATA 'MiDisplay\config.toml'
    }
    if (Test-Path -LiteralPath $tomlPath -PathType Leaf) {
        $raw = Get-Content -LiteralPath $tomlPath -Raw -Encoding utf8
        if ($raw -match '\[\[displays\.smart_monitors\]\]' -and $raw -match 'address\s*=\s*"[^"]+"') {
            return $true
        }
    }
    if ([string]::IsNullOrWhiteSpace($OverrideDir)) {
        if (Get-ItemPropertyValue 'HKCU:\Software\Wuhan\MiDisplay' DeviceAddress -ErrorAction SilentlyContinue) {
            return $true
        }
    }
    return $false
}

if (-not (Test-HasConfiguredMonitor $ConfigDir)) {
    throw 'This test requires a configured monitor in config.toml (or legacy Registry DeviceAddress) so first-run settings do not open.'
}

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;

namespace MonitorSwitch.Tests
{
    public static class Windows
    {
        private delegate bool EnumWindowsProc(IntPtr hwnd, IntPtr param);
        [DllImport("user32.dll")] private static extern bool EnumWindows(EnumWindowsProc callback, IntPtr param);
        [DllImport("user32.dll")] private static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint pid);
        [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr hwnd);
        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        private static extern int GetWindowText(IntPtr hwnd, StringBuilder text, int capacity);
        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        private static extern int GetClassName(IntPtr hwnd, StringBuilder className, int capacity);
        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        private static extern IntPtr FindWindow(string className, string title);
        [DllImport("user32.dll", SetLastError = true)]
        private static extern bool PostMessageW(IntPtr hwnd, uint message, IntPtr wparam, IntPtr lparam);

        public static IntPtr FindVisible(uint pid, string title)
        {
            var result = IntPtr.Zero;
            var buffer = new StringBuilder(256);
            EnumWindows((hwnd, param) => {
                GetWindowThreadProcessId(hwnd, out uint owner);
                if (owner != pid || !IsWindowVisible(hwnd)) return true;
                if (GetWindowText(hwnd, buffer, buffer.Capacity) == 0 || buffer.ToString() != title) return true;
                result = hwnd;
                return false;
            }, IntPtr.Zero);
            return result;
        }

        public static bool CloseWindow(IntPtr hwnd) => PostMessageW(hwnd, 0x0010, IntPtr.Zero, IntPtr.Zero);

        public static bool CloseTray(uint pid)
        {
            var target = IntPtr.Zero;
            var className = new StringBuilder(128);
            EnumWindows((hwnd, param) => {
                GetWindowThreadProcessId(hwnd, out uint owner);
                if (owner != pid) return true;
                if (GetClassName(hwnd, className, className.Capacity) > 0 && className.ToString() == "MiDisplayTrayWindow")
                {
                    target = hwnd;
                    return false;
                }
                return true;
            }, IntPtr.Zero);
            if (target != IntPtr.Zero) return CloseWindow(target);
            var hwnd = FindWindow("MiDisplayTrayWindow", null);
            return hwnd != IntPtr.Zero && GetWindowThreadProcessId(hwnd, out uint owner) != 0 &&
                owner == pid && CloseWindow(hwnd);
        }
    }
}
'@

function Get-TrayProcesses {
    Get-Process -Name midisplayd -ErrorAction SilentlyContinue | Where-Object Path -eq $exe
}

function Get-UiProcesses {
    Get-Process -Name MiDisplayUI -ErrorAction SilentlyContinue | Where-Object Path -eq $uiExe
}

function Wait-Until([scriptblock]$Check, [string]$Failure) {
    $clock = [Diagnostics.Stopwatch]::StartNew()
    do {
        $value = & $Check
        if ($value) { return $value }
        Start-Sleep -Milliseconds 50
    } while ($clock.Elapsed.TotalSeconds -lt 15)
    throw $Failure
}

function Start-App(
    [string]$HudPreview = '',
    [switch]$SettingsPreview,
    [string[]]$Arguments = @(),
    [string]$ConfigDirOverride = '')
{
    $start = [Diagnostics.ProcessStartInfo]::new($exe)
    $start.UseShellExecute = $false
    foreach ($arg in $Arguments) { $start.ArgumentList.Add($arg) }
    $null = $start.Environment.Remove('MIDISPLAY_NO_AUTO_HIDE')
    $null = $start.Environment.Remove('MIDISPLAY_PREVIEW_HUD')
    $null = $start.Environment.Remove('MIDISPLAY_PREVIEW_SETTINGS')
    $null = $start.Environment.Remove('MONITORSWITCH_NO_AUTO_HIDE')
    $null = $start.Environment.Remove('MONITORSWITCH_PREVIEW_HUD')
    $null = $start.Environment.Remove('MONITORSWITCH_PREVIEW_SETTINGS')
    $null = $start.Environment.Remove('MIDISPLAY_CONFIG_DIR')
    if ($HudPreview) { $start.Environment['MIDISPLAY_PREVIEW_HUD'] = $HudPreview }
    if ($SettingsPreview) { $start.Environment['MIDISPLAY_PREVIEW_SETTINGS'] = '1' }
    if (-not [string]::IsNullOrWhiteSpace($ConfigDirOverride)) {
        $start.Environment['MIDISPLAY_CONFIG_DIR'] = $ConfigDirOverride
    } elseif (-not [string]::IsNullOrWhiteSpace($ConfigDir)) {
        $start.Environment['MIDISPLAY_CONFIG_DIR'] = $ConfigDir
    }
    [Diagnostics.Process]::Start($start)
}

function Invoke-PanelToggle {
    # A second launch signals the tray and exits, just like clicking the tray icon.
    $trigger = Start-App
    try {
        if (-not $trigger.WaitForExit(5000) -or $trigger.ExitCode -ne 0) { throw 'Panel toggle failed.' }
    }
    finally { $trigger.Dispose() }
}

function Wait-ForUi([Diagnostics.Process]$Tray) {
    $ui = Wait-Until {
        if ($Tray.HasExited) { throw "Tray process exited before MiDisplayUI.exe launched (exit code $($Tray.ExitCode))." }
        Get-UiProcesses | Select-Object -First 1
    } 'The GPUI UI process (MiDisplayUI.exe) did not launch.'
    # Keep a process handle so ExitCode remains available after the process exits.
    $null = $ui.SafeHandle
    return $ui
}

function Wait-ForWindow([Diagnostics.Process]$Ui, [string]$Title) {
    Wait-Until {
        $handle = [MonitorSwitch.Tests.Windows]::FindVisible($Ui.Id, $Title)
        if ($handle -ne [IntPtr]::Zero) { $handle }
    } "The '$Title' window did not become visible."
}

function Assert-TrayHealthy(
    [Diagnostics.Process]$Tray,
    [string]$Phase,
    [int[]]$AllowedUiCounts = @(0, 1),
    [string[]]$ExtraForbiddenModules = @())
{
    $trayCount = @(Get-TrayProcesses).Count
    $uiProcs = @(Get-UiProcesses)
    $uiCount = $uiProcs.Count
    if ($Tray.HasExited -or $trayCount -ne 1 -or ($uiCount -notin $AllowedUiCounts)) {
        throw "$Phase left unexpected process state (tray exited=$($Tray.HasExited), tray count=$trayCount, ui count=$uiCount)."
    }
    $Tray.Refresh()
    $loaded = $Tray.Modules.ModuleName
    $forbidden = @('Microsoft.UI.Xaml.dll', 'Microsoft.WindowsAppRuntime.dll', 'd3d11.dll') + $ExtraForbiddenModules
    foreach ($module in $forbidden) {
        if ($module -in $loaded) { throw "$module was loaded in the resident engine ($Phase)." }
    }
    $sample = Wait-Until {
        $perf = Get-CimInstance Win32_PerfFormattedData_PerfProc_Process -Filter "IDProcess = $($Tray.Id)"
        if ($perf.WorkingSetPrivate) { $perf }
    } "Missing private working set sample for $Phase."
    Write-Host ('{0}: tray private working set {1:N2} MiB, total working set {2:N2} MiB, private commit {3:N2} MiB' -f
        $Phase, ($sample.WorkingSetPrivate / 1MB), ($sample.WorkingSet / 1MB), ($sample.PrivateBytes / 1MB))
    if ($sample.WorkingSetPrivate -ge 15MB) { throw "$Phase exceeded the 15 MiB tray private working set budget." }
    foreach ($uiProc in $uiProcs) {
        $uiPerf = Get-CimInstance Win32_PerfFormattedData_PerfProc_Process -Filter "IDProcess = $($uiProc.Id)" -ErrorAction SilentlyContinue
        if ($uiPerf -and $uiPerf.WorkingSetPrivate) {
            Write-Host ('{0}: MiDisplayUI (PID {1}) private working set {2:N2} MiB, total working set {3:N2} MiB, private commit {4:N2} MiB' -f
                $Phase, $uiProc.Id, ($uiPerf.WorkingSetPrivate / 1MB), ($uiPerf.WorkingSet / 1MB), ($uiPerf.PrivateBytes / 1MB))
        }
    }
}

function Assert-ResidentUiAlive([Diagnostics.Process]$Tray, [Diagnostics.Process]$Ui, [int]$ExpectedUiPid, [string]$Phase) {
    # Wait past the legacy 1s retire window to confirm the GPUI UI child stays resident hidden.
    Start-Sleep -Milliseconds 1500
    if ($Ui.HasExited) {
        throw "$Phase unexpectedly terminated the resident GPUI UI process (exit code $($Ui.ExitCode))."
    }
    $currentUi = @(Get-UiProcesses)
    if ($currentUi.Count -ne 1 -or $currentUi[0].Id -ne $ExpectedUiPid) {
        throw "$Phase did not preserve the single resident GPUI UI process (expected PID $ExpectedUiPid)."
    }
    Assert-TrayHealthy $Tray $Phase @(1)
}

function Assert-GracefulTrayExit([Diagnostics.Process]$Tray, [Diagnostics.Process]$Ui, [string]$Phase) {
    if (-not [MonitorSwitch.Tests.Windows]::CloseTray($Tray.Id)) {
        throw "$Phase could not send WM_CLOSE to MiDisplayTrayWindow."
    }
    if (-not $Tray.WaitForExit(5000)) {
        throw "$Phase tray process did not exit cleanly within 5s after CloseTray."
    }
    if ($Ui -and -not $Ui.WaitForExit(5000)) {
        throw "$Phase resident GPUI UI child process did not exit cleanly within 5s after CloseTray."
    }
    $null = Wait-Until { (@(Get-TrayProcesses).Count -eq 0) -and (@(Get-UiProcesses).Count -eq 0) } "$Phase left residual midisplayd or MiDisplayUI processes after CloseTray."
    Write-Host "${Phase}: engine (midisplayd.exe) and GPUI UI exited cleanly with zero leftovers."
}

function Stop-TestTray([Diagnostics.Process]$Tray) {
    try {
        if (-not $Tray.HasExited) {
            if (-not [MonitorSwitch.Tests.Windows]::CloseTray($Tray.Id) -or -not $Tray.WaitForExit(4000)) {
                $Tray.Kill($true)
                $Tray.WaitForExit()
            }
        }
        # Keep the next phase isolated even if a regression left an orphaned tray or UI process.
        foreach ($orphan in @(@(Get-TrayProcesses) + @(Get-UiProcesses))) {
            if (-not $orphan.HasExited) { $orphan.Kill($true); $orphan.WaitForExit() }
            $orphan.Dispose()
        }
    }
    finally { $Tray.Dispose() }
}

# Phase 0: Headless --daemon mode (0 MiDisplayUI.exe, <15 MiB engine working set, zero d3d11/d2d1/dwrite, graceful WM_CLOSE exit).
$daemonConfigDir = Join-Path ([IO.Path]::GetTempPath()) ("midisplay-daemon-mem-" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $daemonConfigDir -Force | Out-Null
$daemonToml = @"
schema_version = 1

[daemon]
startup_mode = "headless"

[displays]
selected_id = "00000000-0000-4000-8000-000000000002"

[[displays.smart_monitors]]
id = "00000000-0000-4000-8000-000000000002"
name = "Daemon Loopback Monitor"

[displays.smart_monitors.adb]
enabled = true
address = "127.0.0.1:1"
"@
[IO.File]::WriteAllText((Join-Path $daemonConfigDir 'config.toml'), ($daemonToml -replace "`r`n", "`n"), [Text.UTF8Encoding]::new($false))
$daemon = Start-App -Arguments @('--daemon', '--no-lan-bind', '--config-dir', $daemonConfigDir)
try {
    Start-Sleep -Seconds 2
    Assert-TrayHealthy $daemon 'Headless daemon (--daemon)' @(0) @('d2d1.dll', 'dwrite.dll')
    Assert-GracefulTrayExit $daemon $null 'Headless daemon (--daemon)'
    if ($daemon.ExitCode -ne 0) {
        throw "Headless daemon exited with non-zero code: $($daemon.ExitCode)"
    }
}
finally {
    Stop-TestTray $daemon
    Remove-Item -LiteralPath $daemonConfigDir -Recurse -Force -ErrorAction SilentlyContinue
}

# Phase 1: Cold start + repeated panel open/close reuse the SAME resident GPUI UI PID + clean CloseTray exit.
$tray = Start-App
$residentUi = $null
try {
    Start-Sleep -Seconds 2
    Assert-TrayHealthy $tray 'Cold start' @(0, 1)
    $residentUiPid = $null
    foreach ($cycle in 1..3) {
        Invoke-PanelToggle
        $ui = Wait-ForUi $tray
        if ($null -eq $residentUiPid) {
            $residentUiPid = $ui.Id
            $residentUi = $ui
        }
        else {
            if ($ui.Id -ne $residentUiPid) {
                $ui.Dispose()
                throw "Panel cycle $cycle spawned a new GPUI UI PID $($ui.Id) instead of reusing resident PID $residentUiPid."
            }
            $ui.Dispose()
        }
        $window = Wait-ForWindow $residentUi 'MiDisplay Panel'
        if ($cycle -eq 1) { Invoke-PanelToggle }
        elseif (-not [MonitorSwitch.Tests.Windows]::CloseWindow($window)) { throw 'Could not close the panel.' }
        $null = Wait-Until { -not [MonitorSwitch.Tests.Windows]::IsWindowVisible($window) } "Panel cycle $cycle window did not hide."
        Assert-ResidentUiAlive $tray $residentUi $residentUiPid "Panel cycle $cycle"
    }
    Assert-GracefulTrayExit $tray $residentUi 'Resident panel cycles'
}
finally {
    if ($residentUi) { $residentUi.Dispose() }
    Stop-TestTray $tray
}

# Phase 2: Timed volume HUD (alone and alongside settings) keeps resident GPUI UI alive and exits cleanly on CloseTray.
foreach ($withSettings in @($false, $true)) {
    $tray = Start-App -HudPreview '2' -SettingsPreview:$withSettings
    $ui = $null
    try {
        $ui = Wait-ForUi $tray
        $hud = Wait-ForWindow $ui 'MiDisplay HUD'
        $phase = 'Timed volume HUD'
        if ($withSettings) {
            $settings = Wait-ForWindow $ui 'MiDisplay'
            $null = Wait-Until { -not [MonitorSwitch.Tests.Windows]::IsWindowVisible($hud) } 'The volume HUD did not hide.'
            Start-Sleep -Milliseconds 2000
            if ($ui.HasExited -or -not [MonitorSwitch.Tests.Windows]::IsWindowVisible($settings)) {
                throw 'Closing the HUD must leave visible settings running.'
            }
            if (-not [MonitorSwitch.Tests.Windows]::CloseWindow($settings)) { throw 'Could not close settings.' }
            $null = Wait-Until { -not [MonitorSwitch.Tests.Windows]::IsWindowVisible($settings) } 'Settings window did not close.'
            $phase = 'Settings closed after volume HUD'
        }
        else {
            $null = Wait-Until { -not [MonitorSwitch.Tests.Windows]::IsWindowVisible($hud) } 'The volume HUD did not hide.'
        }
        Assert-ResidentUiAlive $tray $ui $ui.Id $phase
        Assert-GracefulTrayExit $tray $ui $phase
    }
    finally {
        if ($ui) { $ui.Dispose() }
        Stop-TestTray $tray
    }
}

# Phase 3: Decoupled resilience (§6.2 & §7.2):
#   a) Killing MiDisplayUI.exe must leave midisplayd.exe healthy (<15 MiB, zero d3d11.dll).
#   b) Unexpectedly killing midisplayd.exe must NOT crash MiDisplayUI.exe (stays alive with offline
#      reconnect, zero TerminateProcess), and restarting midisplayd.exe reconnects cleanly so CloseTray
#      exits both via ui.quit.
$tray = Start-App -SettingsPreview
$restartedTray = $null
try {
    $ui = Wait-ForUi $tray
    try {
        $null = Wait-ForWindow $ui 'MiDisplay'
        # 3a: Kill MiDisplayUI.exe -> engine survives with <15 MiB and zero d3d11.dll
        $ui.Kill()
        if (-not $ui.WaitForExit(5000)) {
            throw 'Killed MiDisplayUI.exe did not terminate.'
        }
        $ui.Dispose()
        Start-Sleep -Milliseconds 500
        Assert-TrayHealthy $tray 'Engine after MiDisplayUI kill' @(0)

        # Relaunch UI via tray toggle, then kill engine unexpectedly -> UI stays resilient & reconnects
        Invoke-PanelToggle
        $ui = Wait-ForUi $tray
        $null = Wait-ForWindow $ui 'MiDisplay Panel'
        $tray.Kill()
        if (-not $tray.WaitForExit(5000)) {
            throw 'Killed midisplayd.exe did not terminate.'
        }
        Start-Sleep -Milliseconds 1200
        if ($ui.HasExited) {
            throw "MiDisplayUI.exe exited/crashed unexpectedly when midisplayd.exe died (exit code $($ui.ExitCode)); expected decoupled offline resilience."
        }
        Write-Host 'MiDisplayUI.exe stayed alive resiliently after unexpected midisplayd.exe exit.'

        # Restart midisplayd.exe -> MiDisplayUI.exe auto-reconnects, then CloseTray sends ui.quit to both
        $restartedTray = Start-App
        Start-Sleep -Seconds 3
        Assert-TrayHealthy $restartedTray 'Engine restarted for UI reconnect' @(1)
        Assert-GracefulTrayExit $restartedTray $ui 'Reconnected engine + UI shutdown'
    }
    finally {
        if ($ui) { $ui.Dispose() }
    }
}
finally {
    if ($restartedTray) { Stop-TestTray $restartedTray }
    Stop-TestTray $tray
}
