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
    # Ask rustc for the system link inputs of this exact graph, including GPUI.
    $log = "$dir/rustc.txt"
    $argsList = @('rustc','--lib','--release','--locked','--target',$target,'--','--print','native-static-libs')
    $proc = Start-Process cargo.exe -ArgumentList $argsList -WorkingDirectory $PWD.Path -Wait -PassThru -NoNewWindow -RedirectStandardError $log
    if ($proc.ExitCode) { Get-Content $log -Tail 40; throw 'Rust build failed' }
    $line = Get-Content $log | Where-Object { $_ -match 'native-static-libs: ' } | Select-Object -Last 1
    if (!$line) { throw "No native library list in $log" }
    $libs = ($line -replace '^.*native-static-libs: ', '').Trim() -split '\s+'
    $lib = "$dir/target/$target/release/midisplay_gpui.lib"
    $exe = if ($Live) { "MiDisplay-G3.exe" } else { "G2.exe" }
    & cl.exe @flags windows/host.cpp "/Fo$dir/host.obj" "/Fe$dir/$exe" /link /MACHINE:X64 $lib @libs user32.lib psapi.lib shell32.lib advapi32.lib
    if ($LASTEXITCODE) { throw 'G2 host link failed' }
    Copy-Item -Path "assets/fonts/OFL.txt" -Destination "$dir/NotoSansSC-OFL.txt"
    if ($Smoke) {
        & "$dir/G2.exe" --smoke
        if ($LASTEXITCODE) { throw "Dual-screen smoke failed ($LASTEXITCODE)" }
    }
} finally {
    $env:CARGO_TARGET_DIR = $oldTarget
    Pop-Location
}
