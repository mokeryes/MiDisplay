# Run in an x64 VS Developer PowerShell with Windows SDK and rustup.
param([switch]$Smoke,[switch]$Live)
$ErrorActionPreference = 'Stop'
$oldTarget = $env:CARGO_TARGET_DIR
Push-Location "$PSScriptRoot/.."
try {
    $dir = [IO.Path]::GetFullPath("$PWD/../build/g2-windows")
    New-Item -ItemType Directory -Force $dir | Out-Null
    $env:CARGO_TARGET_DIR = "$dir/target"
    $target = 'x86_64-pc-windows-msvc'
    $flags = @('/nologo','/std:c++20','/EHsc','/utf-8','/MD','/W4','/O2')
    if ($Live) { $flags += "/DMIDISPLAY_GPUI_G3"; if ($Smoke) { throw "Run -Smoke separately from -Live" } }
    & cl.exe @flags windows/test.cpp "/Fo$dir/test.obj" "/Fe$dir/test.exe"
    if ($LASTEXITCODE) { throw 'Snapshot test compilation failed' }
    & "$dir/test.exe"
    if ($LASTEXITCODE) { throw 'Snapshot tests failed' }
    & cl.exe @flags "/Iwindows" windows/tests/bridge_protocol_tests.cpp "/Fo$dir/bridge_protocol_tests.obj" "/Fe$dir/bridge_protocol_tests.exe"
    if ($LASTEXITCODE) { throw 'Bridge protocol test compilation failed' }
    & "$dir/bridge_protocol_tests.exe"
    if ($LASTEXITCODE) { throw 'Bridge protocol tests failed' }
    # Ask rustc for the system link inputs of this exact graph, including GPUI.
    $log = "$dir/rustc.txt"
    $messages = "$dir/cargo.jsonl"
    $argsList = @('rustc','--message-format=json-render-diagnostics','--lib','--release','--locked','--target',$target,'--','--print','native-static-libs')
    $proc = Start-Process cargo.exe -ArgumentList $argsList -WorkingDirectory $PWD.Path -Wait -PassThru -NoNewWindow -RedirectStandardError $log -RedirectStandardOutput $messages
    if ($proc.ExitCode) { Get-Content $log -Tail 40; throw 'Rust build failed' }
    $line = Get-Content $log | Where-Object { $_ -match 'native-static-libs: ' } | Select-Object -Last 1
    if (!$line) { throw "No native library list in $log" }
    $libs = ($line -replace '^.*native-static-libs: ', '').Trim() -split '\s+'
    # native-static-libs omits Cargo's search paths. Resolve the exact resource
    # from this build, including cached builds with multiple profile hashes.
    $search = @()
    $resource = $null
    foreach ($record in [IO.File]::ReadLines($messages)) {
        if ($record -notmatch '"reason"\s*:\s*"build-script-executed"') { continue }
        $entry = $record | ConvertFrom-Json
        foreach ($path in $entry.linked_paths) {
            $native = $path -replace '^(native|all)=', ''
            if (!(Test-Path -LiteralPath $native -PathType Container)) { continue }
            $search += "/LIBPATH:$native"
            if ($entry.linked_libs -contains 'dylib=gpui') {
                $candidate = Join-Path $native 'gpui.lib'
                if (Test-Path -LiteralPath $candidate -PathType Leaf) { $resource = $candidate }
            }
        }
    }
    $linkOptions = @($search | Select-Object -Unique)
    if ($libs -contains 'gpui.lib') {
        if (!$resource) { throw "Missing GPUI manifest resource. Check $messages and $log" }
        Write-Host "GPUI resource: $resource"
        $libs = @($libs | Where-Object { $_ -ne 'gpui.lib' })
        # gpui.lib is an MSVC resource with RT_MANIFEST #1, not a COFF archive.
        $linkOptions += @('/MANIFEST:NO', $resource)
    }
    $lib = "$dir/target/$target/release/midisplay_gpui.lib"
    $exe = if ($Live) { "MiDisplay-G3.exe" } else { "G2.exe" }
    & cl.exe @flags windows/host.cpp "/Fo$dir/host.obj" "/Fe$dir/$exe" /link /MACHINE:X64 @linkOptions $lib @libs user32.lib gdi32.lib psapi.lib shell32.lib advapi32.lib
    if ($LASTEXITCODE) { throw "$exe link failed ($LASTEXITCODE)" }
    Copy-Item -Path "assets/fonts/OFL.txt" -Destination "$dir/NotoSansSC-OFL.txt"
    if ($Smoke) {
        & "$dir/G2.exe" --smoke
        if ($LASTEXITCODE) { throw "Dual-screen smoke failed ($LASTEXITCODE)" }
    }
} finally {
    $env:CARGO_TARGET_DIR = $oldTarget
    Pop-Location
}
