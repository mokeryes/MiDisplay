$ErrorActionPreference = 'Stop'
$report = Join-Path $PWD 'G3-start.txt'
$bin = Join-Path $PWD 'windows\build\Release'
$exe = Join-Path $bin 'MiDisplay.exe'
$ui = Join-Path $bin 'MiDisplay-G3.exe'
function Report([string]$line) {
    Write-Host $line
    Add-Content -LiteralPath $report -Value $line -Encoding UTF8
}
Set-Content -LiteralPath $report -Value "G3 startup $(Get-Date -Format s)" -Encoding UTF8
try {
    foreach ($file in @($exe,$ui)) {
        if (!(Test-Path -LiteralPath $file)) {
            Report "MISSING $([IO.Path]::GetFileName($file)). Extract next to Build-G3.cmd and check the build."
            return
        }
    }
    $existing = @(Get-Process -Name MiDisplay,MiDisplay-G3 -ErrorAction SilentlyContinue)
    if ($existing.Count) {
        foreach ($p in $existing) {
            Report "ALREADY_RUNNING $($p.ProcessName) pid=$($p.Id) fromTestFolder=$($p.Path -in @($exe,$ui))"
        }
        Report 'Quit MiDisplay from the tray first, then run Start-G3.cmd again.'
        return
    }
    $start = Get-Date
    $env:MIDISPLAY_PREVIEW_SETTINGS='1'
    $env:RUST_BACKTRACE='1'
    $app = Start-Process -FilePath $exe -WorkingDirectory $bin -PassThru
    Report "START host pid=$($app.Id)"
    $seen = @{}
    $until = $start.AddSeconds(16)
    do {
        foreach ($child in @(Get-Process -Name MiDisplay-G3 -ErrorAction SilentlyContinue)) {
            if (!$seen.ContainsKey($child.Id) -and $child.Path -eq $ui) {
                try {
                    $null = $child.Handle
                    $seen[$child.Id]=$child
                    Report "START UI pid=$($child.Id)"
                } catch { Report 'UI disappeared during startup' }
            }
        }
        Start-Sleep -Milliseconds 200
    } while (!$app.HasExited -and (Get-Date) -lt $until)
    foreach ($p in (@($app) + @($seen.Values))) {
        $p.Refresh()
        if ($p.HasExited) {
            Report ('EXIT pid={0} code=0x{1:X8}' -f $p.Id,$p.ExitCode)
        } else {
            Report "RUNNING pid=$($p.Id) visibleMainWindow=$($p.MainWindowHandle -ne 0)"
        }
    }
    if (!$seen.Count) { Report 'UI not observed' }
    $log = Join-Path $env:LOCALAPPDATA 'MiDisplay\app.log'
    if (Test-Path $log) {
        Get-Content $log -Tail 160 -Encoding UTF8 | Where-Object {$_ -match 'tray installed|tray exiting|WinUI process|G3 (UI|snapshot|host)'} | Select-Object -Last 10 | ForEach-Object {Report "Tray: $_"}
    }
    Get-WinEvent -FilterHashtable @{LogName='Application';Id=1000;StartTime=$start} -ErrorAction SilentlyContinue | ForEach-Object {
        $fields = $_.Properties
        if ($fields.Count -ge 7 -and $fields[0].Value -in @('MiDisplay.exe','MiDisplay-G3.exe')) {
            Report "CRASH app=$($fields[0].Value) module=$($fields[3].Value) exception=$($fields[6].Value)"
        }
    }
} catch { Report "ERROR $($_.Exception.Message)" }
