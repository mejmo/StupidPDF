# Builds the viewer and its installer: dist\StupidPDF-Setup-<version>.exe
# Needs Visual Studio 2022 C++ tools, CMake and Inno Setup 6.
param([switch]$NoInstaller, [switch]$InstallerOnly)  # CI signs the program between the two halves
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot

if (-not $InstallerOnly) {
    cmake -S . -B build -G 'Visual Studio 17 2022' -A x64
    if ($LASTEXITCODE) { throw 'cmake failed' }
    cmake --build build --config Release
    if ($LASTEXITCODE) { throw 'build failed' }
}
if (-not $NoInstaller) {
    $iscc = "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe" |
        Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $iscc) { throw 'Inno Setup 6 not found' }
    & $iscc /Q installer.iss
    if ($LASTEXITCODE) { throw 'installer failed' }
    Get-ChildItem dist
}
