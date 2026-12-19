#Requires -Version 5.1
<#
.SYNOPSIS
    Build the Rust core static library (midisplay_core.lib) for Windows MSVC (/MD).
#>
param(
    [string]$Target = "x86_64-pc-windows-msvc",
    [string]$Features = "bundled-aec3,bundled-opus"
)

$ErrorActionPreference = "Stop"

if ([string]::IsNullOrWhiteSpace($Target) -or $Target -notmatch '^[A-Za-z0-9._-]+$') {
    throw "Invalid Rust target triple: $Target"
}

if ([string]::IsNullOrWhiteSpace($Features) -or $Features -notmatch '^[A-Za-z0-9][A-Za-z0-9._-]*(,[A-Za-z0-9][A-Za-z0-9._-]*)*$') {
    throw "Invalid Cargo features list: $Features"
}

# CRT /MD invariant: refuse static CRT (+crt-static) so midisplay_core.lib never
# mixes /MT with MonitorSwitch's /MD (Release) or /MDd (Debug) runtime libraries.
$targetEnvKey = "CARGO_TARGET_$($Target.ToUpperInvariant().Replace('-', '_'))_RUSTFLAGS"
$rustflagsCandidates = [System.Collections.Generic.List[string]]::new()
$rustflagsCandidates.Add("RUSTFLAGS")
$rustflagsCandidates.Add("CARGO_ENCODED_RUSTFLAGS")
$rustflagsCandidates.Add($targetEnvKey)
foreach ($envItem in Get-ChildItem -Path Env: -ErrorAction SilentlyContinue) {
    if ($envItem.Name -like "CARGO_TARGET_*_RUSTFLAGS" -and -not $rustflagsCandidates.Contains($envItem.Name)) {
        $rustflagsCandidates.Add($envItem.Name)
    }
}

foreach ($varName in $rustflagsCandidates) {
    $value = [Environment]::GetEnvironmentVariable($varName, 'Process')
    if (-not [string]::IsNullOrWhiteSpace($value) -and $value -match '\+crt-static') {
        throw "Forbidden +crt-static detected in $varName='$value'. MiDisplay Windows builds require dynamic CRT (/MD); remove +crt-static and retry."
    }
}

$coreDir = Join-Path $PSScriptRoot "..\core-rs"
if (-not (Test-Path -LiteralPath $coreDir -PathType Container)) {
    throw "Rust core workspace not found: $coreDir"
}

$cargo = Get-Command cargo -ErrorAction SilentlyContinue
if (-not $cargo) {
    throw "cargo executable not found in PATH. Install the Rust toolchain with target $Target."
}

Write-Host "Building Rust core staticlib (target=$Target, features=$Features, CRT=/MD)..."
Push-Location -LiteralPath $coreDir
try {
    & $cargo.Source build -p midisplay-ffi-c --release --features $Features --target $Target
    if ($LASTEXITCODE -ne 0) {
        throw "cargo build -p midisplay-ffi-c --release --features $Features --target $Target failed with exit code $LASTEXITCODE."
    }
}
finally {
    Pop-Location
}

$libPath = Join-Path $coreDir "target\$Target\release\midisplay_core.lib"
$headerPath = Join-Path $coreDir "include\midisplay_core.h"

foreach ($artifact in @(
    @{ Label = "Static library"; Path = $libPath },
    @{ Label = "C ABI header"; Path = $headerPath }
)) {
    if (-not (Test-Path -LiteralPath $artifact.Path -PathType Leaf)) {
        throw "$($artifact.Label) missing after build: $($artifact.Path)"
    }
    $item = Get-Item -LiteralPath $artifact.Path
    if ($item.Length -le 0) {
        throw "$($artifact.Label) is empty after build: $($artifact.Path)"
    }
    Write-Host ("Verified {0}: {1} ({2:N0} bytes)" -f $artifact.Label, $item.FullName, $item.Length)
}
