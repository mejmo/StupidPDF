# Builds the viewer and its installer: dist\StupidPDF-Setup-<version>.exe
# Needs Visual Studio 2022 C++ tools, CMake and Inno Setup 6.
# CI signs the program between the two halves. It also signs the uninstaller, which Inno Setup hands out with
# -PrepareUninstaller (in build\uninstaller) and puts in the installer with -InstallerOnly -SignedUninstaller.
param([switch]$NoInstaller, [switch]$InstallerOnly, [switch]$PrepareUninstaller, [switch]$SignedUninstaller)
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot

if (-not $InstallerOnly -and -not $PrepareUninstaller) {
    cmake -S . -B build -G 'Visual Studio 17 2022' -A x64
    if ($LASTEXITCODE) { throw 'cmake failed' }
    cmake --build build --config Release
    if ($LASTEXITCODE) { throw 'build failed' }
}
if (-not $NoInstaller) {
    $iscc = "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe" |
        Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $iscc) { throw 'Inno Setup 6 not found' }
    $uninstaller = 'build\uninstaller'
    if ($PrepareUninstaller) {
        if (Test-Path $uninstaller) { Remove-Item $uninstaller -Recurse }
        $null = New-Item -ItemType Directory $uninstaller
        & $iscc /Q /DSignedUninstaller installer.iss  # writes the file, then stops and asks for a signature
        $files = @(Get-ChildItem $uninstaller -Filter 'uninst-*.e32')
        if ($LASTEXITCODE -ne 2 -or $files.Count -ne 1) { throw 'Inno Setup did not prepare the uninstaller' }
        Rename-Item $files[0].FullName "$($files[0].Name).exe"  # a name that signing tools know
        $global:LASTEXITCODE = 0
        return
    }
    $options = @('/Q')
    if ($SignedUninstaller) {
        $files = @(Get-ChildItem $uninstaller -Filter 'uninst-*.e32.exe')
        if ($files.Count -ne 1) { throw 'Run -PrepareUninstaller first, and sign what it makes' }
        Copy-Item $files[0].FullName ($files[0].FullName -replace '\.exe$')
        $options += '/DSignedUninstaller'
    }
    & $iscc @options installer.iss
    if ($LASTEXITCODE) { throw 'installer failed' }
    Get-ChildItem dist
}
