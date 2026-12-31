#Requires -Version 5.1
[CmdletBinding()]
param(
    [Parameter(Position=0)][ValidateSet('start','status','stop')][string]$Action='status',
    [Parameter(Position=1)][ValidateRange(1,3600)][int]$Seconds=1800
)
$ErrorActionPreference = 'Stop'
$folder = Join-Path $env:LOCALAPPDATA 'MiDisplay\Logs\GameMouse'
$control = Join-Path $folder 'active.txt'
$now = [DateTimeOffset]::UtcNow.ToUnixTimeSeconds()
$expires = [long]0
if (Test-Path -LiteralPath $control -PathType Leaf) {
    $raw = [IO.File]::ReadAllText($control).Trim()
    if ($raw -match '^[0-9]{1,12}$') { $expires = [long]$raw }
}
if ($Action -eq 'stop') {
    if (Test-Path -LiteralPath $control -PathType Leaf) { Remove-Item -LiteralPath $control }
    Write-Output "Stop requested. Wait for the recorder to flush before copying."
} elseif ($Action -eq 'start') {
    if ($expires -gt $now) { throw "An active request already exists. Stop it first." }
    New-Item -ItemType Directory -Path $folder -Force | Out-Null
    $expires = $now + $Seconds
    while (Test-Path -LiteralPath (Join-Path $folder "win-$expires.mgt")) { $expires-- }
    if ($expires -le $now) { throw "Choose a longer duration to avoid filename conflicts." }
    $tmp = Join-Path $folder ([IO.Path]::GetRandomFileName())
    try {
        [IO.File]::WriteAllText($tmp, [string]$expires, [Text.Encoding]::ASCII)
        Move-Item -LiteralPath $tmp -Destination $control -Force
    } finally {
        if (Test-Path -LiteralPath $tmp -PathType Leaf) { Remove-Item -LiteralPath $tmp }
    }
    Write-Output "Recording requested. Check status after 2 seconds to verify the app is writing."
}
if ($expires -gt $now -and $Action -ne 'stop') {
    $file = Join-Path $folder "win-$expires.mgt"
    Write-Output "Request expires in $($expires-$now) s. Target: $file"
    if (Test-Path -LiteralPath $file) { Write-Output "Current bytes: $((Get-Item -LiteralPath $file).Length)" }
} else { Write-Output "No active request. Files: $folder" }
