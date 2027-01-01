# Replaces third_party\pdfium with the newest release of bblanchon/pdfium-binaries, without V8 (JavaScript).
# The package must match the SHA-256 that GitHub lists and be signed by that project's own build.
# Needs the GitHub CLI, signed in.  -Check: only says whether there is a newer one, and verifies its package.
# -Verify file: only checks that a pdfium.dll is the one this script once put here, by the SHA-256 it wrote down.
param([switch]$Check, [string]$Verify)
$ErrorActionPreference = 'Stop'
$repo = 'bblanchon/pdfium-binaries'
$package = 'pdfium-win-x64.tgz'
$target = Join-Path $PSScriptRoot 'third_party/pdfium'
$list = 'pdfium.dll.sha256'

if ($Verify) {
    $expected = (Get-Content (Join-Path $target $list) -TotalCount 1).Split(' ')[0]
    $actual = (Get-FileHash $Verify -Algorithm SHA256).Hash.ToLower()
    if ($expected -notmatch '^[0-9a-f]{64}$' -or $actual -ne $expected) { throw "$Verify has SHA-256 $actual, expected $expected" }
    "$Verify is the verified one"
    return
}

$current = [int](Select-String -Path (Join-Path $target 'VERSION') -Pattern '^BUILD=(\d+)').Matches[0].Groups[1].Value
$json = gh api "repos/$repo/releases/latest"
if ($LASTEXITCODE) { throw 'Could not ask GitHub for the newest release' }
$release = ($json -join "`n") | ConvertFrom-Json
if ($release.tag_name -notmatch '^chromium/(\d+)$') { throw "Unexpected release name: $($release.tag_name)" }
$latest = [int]$Matches[1]
if ($latest -le $current) { "PDFium $current is the newest."; return }

$asset = @($release.assets | Where-Object { $_.name -eq $package })
if ($asset.Count -ne 1 -or $asset[0].digest -notmatch '^sha256:([0-9a-f]{64})$') { throw "No SHA-256 listed for $package" }
$expected = $Matches[1]

$temp = Join-Path ([IO.Path]::GetTempPath()) "pdfium-$([guid]::NewGuid())"
$null = New-Item -ItemType Directory $temp, "$temp/new"
try {
    gh release download "chromium/$latest" -R $repo -p $package -D $temp
    if ($LASTEXITCODE) { throw 'Download failed' }
    $actual = (Get-FileHash "$temp/$package" -Algorithm SHA256).Hash.ToLower()
    if ($actual -ne $expected) { throw "SHA-256 is $actual, but GitHub lists $expected" }
    gh attestation verify "$temp/$package" --repo $repo | Out-Null
    if ($LASTEXITCODE) { throw 'The package is not signed by the build of pdfium-binaries' }

    Push-Location $temp  # a relative path, as some versions of tar take C: for the name of a computer
    tar -xzf $package -C new
    Pop-Location
    if ($LASTEXITCODE) { throw 'Could not unpack the package' }
    if (-not (Select-String -Path "$temp/new/args.gn" -Pattern '^\s*pdf_enable_v8\s*=\s*false' -Quiet)) { throw 'This package contains V8' }
    if (-not (Select-String -Path "$temp/new/VERSION" -Pattern "^BUILD=$latest\s*$" -Quiet)) { throw 'The package is another version than its release says' }

    "PDFium $current -> $latest"
    "$package SHA-256: $actual"
    $dll = (Get-FileHash "$temp/new/bin/pdfium.dll" -Algorithm SHA256).Hash.ToLower()
    "pdfium.dll SHA-256: $dll"
    if ($Check) { return }

    Remove-Item "$temp/new/*" -Recurse -Include *.orig
    Remove-Item $target -Recurse -Force
    Copy-Item "$temp/new" $target -Recurse
    [IO.File]::WriteAllText((Join-Path $target $list), "$dll *bin/pdfium.dll`n")
    $readme = Join-Path $PSScriptRoot 'README.md'
    $text = [IO.File]::ReadAllText($readme)
    [IO.File]::WriteAllText($readme, $text.Replace("chromium/$current", "chromium/$latest"))
    'Replaced third_party\pdfium. Build and run the tests before committing.'
} finally {
    Remove-Item $temp -Recurse -Force
}
