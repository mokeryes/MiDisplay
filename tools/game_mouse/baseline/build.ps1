$ErrorActionPreference = 'Stop'

if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    $vswhere = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft Visual Studio\Installer\vswhere.exe'
    $vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath |
        Select-Object -First 1
    if (-not $vs) { throw 'Install the Visual Studio 2022 C++ desktop toolset and Windows SDK.' }
    Import-Module (Join-Path $vs 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll')
    Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=amd64 -host_arch=amd64'
}

$outDir = Join-Path $PSScriptRoot 'build'
New-Item -ItemType Directory -Path $outDir -Force | Out-Null
Push-Location $outDir
try {
    & cl.exe /nologo /std:c++20 /EHsc /MT /utf-8 /O2 /W4 /WX /permissive- ../MouseBaseline.cpp user32.lib
    if ($LASTEXITCODE -ne 0) { throw "MouseBaseline build failed ($LASTEXITCODE)" }
    & .\MouseBaseline.exe --self-test
    if ($LASTEXITCODE -ne 0) { throw "MouseBaseline self-test failed ($LASTEXITCODE)" }
} finally {
    Pop-Location
}
