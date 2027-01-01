#Requires -Version 5.1
<#
.SYNOPSIS
    Builds Bloodfin natively on Windows (x86_64) into a portable zip containing
    bloodfin.exe + libmpv-2.dll (zero GitHub Actions required).

.DESCRIPTION
    Prerequisites on Windows:
      - Visual Studio 2022 (or Build Tools for VS 2022) with "Desktop development with C++"
      - 7-Zip (`7z` on PATH, or installed in C:\Program Files\7-Zip\7z.exe)

.PARAMETER Version
    Version label for the output zip (defaults to current git tag or short SHA).

.PARAMETER PublishRelease
    Optional: upload the built zip + sha256 to the matching GitHub Release via `gh`.
#>
param(
    [string]$Version = "",
    [switch]$PublishRelease
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
Set-Location $RepoRoot

if ([string]::IsNullOrWhiteSpace($Version)) {
    $Version = (git describe --tags --exact-match 2>$null)
    if ([string]::IsNullOrWhiteSpace($Version)) {
        $Version = (git rev-parse --short HEAD).Trim()
    }
}

# 1. Enter MSVC x64 environment if lib.exe isn't already on PATH
if (-not (Get-Command lib.exe -ErrorAction SilentlyContinue)) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhere)) {
        throw "Visual Studio Build Tools not found. Install 'Desktop development with C++' (VS 2022+)."
    }
    $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if ([string]::IsNullOrWhiteSpace($vsPath)) {
        throw "MSVC x64 C++ tools not found in Visual Studio installation."
    }
    $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
    Write-Host "Loading MSVC x64 environment from $vcvars..."
    $envLines = cmd /c "`"$vcvars`" >nul && set"
    foreach ($line in $envLines) {
        if ($line -match '^([^=]+)=(.*)$') {
            Set-Item -Path "Env:$($Matches[1])" -Value $Matches[2]
        }
    }
}

# 2. Locate 7z
$SevenZipCmd = Get-Command 7z -ErrorAction SilentlyContinue
$SevenZip = if ($SevenZipCmd) { $SevenZipCmd.Source } else { $null }
if (-not $SevenZip -and (Test-Path "C:\Program Files\7-Zip\7z.exe")) {
    $SevenZip = "C:\Program Files\7-Zip\7z.exe"
}
if (-not $SevenZip) {
    throw "7-Zip not found. Install via: winget install 7zip.7zip"
}

$CacheDir = Join-Path $env:LOCALAPPDATA "bloodfin-build-cache"
New-Item -ItemType Directory -Force -Path $CacheDir | Out-Null

# 3. Download Blood v0.0.26 Windows toolchain (cached)
$BloodDir = Join-Path $CacheDir "blood-0.0.26"
$BloodExe = Get-ChildItem -Path $BloodDir -Recurse -Filter "blood.exe" -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $BloodExe) {
    Remove-Item -Recurse -Force $BloodDir -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force -Path $BloodDir | Out-Null
    $bloodZip = Join-Path $CacheDir "blood-0.0.26-windows-x86_64.zip"
    if (-not (Test-Path $bloodZip)) {
        Write-Host "Downloading Blood v0.0.26 (Windows x86_64)..."
        Invoke-WebRequest -Uri "https://github.com/anomalyco/blood/releases/download/v0.0.26/blood-0.0.26-windows-x86_64.zip" -OutFile $bloodZip
    }
    Write-Host "Extracting Blood v0.0.26..."
    & $SevenZip x $bloodZip "-o$BloodDir" -y | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "7-Zip failed to extract Blood archive" }
    $BloodExe = Get-ChildItem -Path $BloodDir -Recurse -Filter "blood.exe" | Select-Object -First 1
    if (-not $BloodExe) { throw "blood.exe not found in Blood archive" }
}
$env:PATH = "$($BloodExe.DirectoryName);$env:PATH"
& $BloodExe.FullName --version

# 4. Download libmpv (x86_64) and build MSVC import library (cached)
$MpvDir = Join-Path $CacheDir "mpv-dev"
$MpvDll = Get-ChildItem -Path $MpvDir -Recurse -Filter "libmpv-2.dll" -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $MpvDll) {
    New-Item -ItemType Directory -Force -Path $MpvDir | Out-Null
    Write-Host "Fetching latest shinchiro/mpv-winbuild-cmake x86_64 dev archive..."
    $release = Invoke-RestMethod -Uri "https://api.github.com/repos/shinchiro/mpv-winbuild-cmake/releases/latest" -Headers @{ "User-Agent" = "bloodfin-builder" }
    $asset = $release.assets | Where-Object { $_.name -match '^mpv-dev-x86_64-\d+.*\.7z$' } | Select-Object -First 1
    if (-not $asset) {
        $asset = $release.assets | Where-Object { $_.name -match '^mpv-dev-x86_64.*\.7z$' } | Select-Object -First 1
    }
    if (-not $asset) { throw "Could not find mpv-dev-x86_64 asset" }
    $archive = Join-Path $CacheDir $asset.name
    Invoke-WebRequest -Uri $asset.browser_download_url -OutFile $archive
    & $SevenZip x $archive "-o$MpvDir" -y | Out-Null
    $MpvDll = Get-ChildItem -Path $MpvDir -Recurse -Filter "libmpv-2.dll" | Select-Object -First 1
}
$MpvInc = (Get-ChildItem -Path $MpvDir -Recurse -Filter "client.h" | Select-Object -First 1).Directory.Parent.FullName
$MpvLibDir = Join-Path $MpvDir "msvc-lib"
$MpvLib = Join-Path $MpvLibDir "libmpv.lib"
if (-not (Test-Path $MpvLib)) {
    New-Item -ItemType Directory -Force -Path $MpvLibDir | Out-Null
    $defPath = Join-Path $MpvLibDir "mpv.def"
    $exports = & dumpbin /exports $MpvDll.FullName | ForEach-Object {
        if ($_ -match '^\s*\d+\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+([A-Za-z_][A-Za-z0-9_@?$]*)') { $Matches[1] }
    }
    @("LIBRARY libmpv-2.dll", "EXPORTS") + $exports | Set-Content -Path $defPath -Encoding ASCII
    & lib.exe /def:$defPath /out:$MpvLib /machine:x64 /nologo
    if ($LASTEXITCODE -ne 0) { throw "lib.exe failed to generate libmpv.lib" }
}

$env:INCLUDE = "$MpvInc;$env:INCLUDE"
$env:LIB = "$MpvLibDir;$env:LIB"
$env:CPATH = $MpvInc
$env:LIBRARY_PATH = $MpvLibDir
$env:PATH = "$($MpvDll.DirectoryName);$env:PATH"

# 5. Check, test, and build release binary
Write-Host "Running blood check..."
& $BloodExe.FullName check app pkg/jellyfin pkg/player
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "Running blood test..."
& $BloodExe.FullName test app pkg/jellyfin pkg/player
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "Building bloodfin.exe (release)..."
& $BloodExe.FullName build bloodfin.main --release -o bloodfin.exe
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

# 6. Package portable zip
$OutDir = Join-Path $RepoRoot "dist"
$StageDir = Join-Path $OutDir "bloodfin-$Version-windows-x86_64"
Remove-Item -Recurse -Force $StageDir -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path $StageDir | Out-Null

Copy-Item -Path (Join-Path $RepoRoot "bloodfin.exe") -Destination (Join-Path $StageDir "bloodfin.exe") -Force
Copy-Item -Path $MpvDll.FullName -Destination (Join-Path $StageDir "libmpv-2.dll") -Force
Copy-Item -Path (Join-Path $RepoRoot "LICENSE") -Destination (Join-Path $StageDir "LICENSE.txt") -Force
@"
Bloodfin $Version (Windows x86_64)
==================================

Native Jellyfin client built with Blood, Direct3D 12, DirectWrite, WinHTTP, and libmpv.

How to run:
1. Extract this folder anywhere (keep bloodfin.exe and libmpv-2.dll together).
2. Double-click bloodfin.exe.
3. Connect to your Jellyfin server (username/password or Quick Connect).

Config & poster cache:
- Settings: %APPDATA%\bloodfin\config.json
- Poster cache: %LOCALAPPDATA%\bloodfin\posters
"@ | Set-Content -Path (Join-Path $StageDir "README.txt") -Encoding UTF8

$ZipPath = Join-Path $OutDir "bloodfin-$Version-windows-x86_64.zip"
Remove-Item -Force $ZipPath -ErrorAction SilentlyContinue
Compress-Archive -Path "$StageDir\*" -DestinationPath $ZipPath -Force
$Hash = (Get-FileHash -Path $ZipPath -Algorithm SHA256).Hash.ToLower()
$ShaPath = "$ZipPath.sha256"
"$Hash  $(Split-Path -Leaf $ZipPath)" | Set-Content -Path $ShaPath -Encoding ASCII

Write-Host "`nBuilt portable Windows package:"
Write-Host "  $ZipPath"
Write-Host "  $ShaPath"

if ($PublishRelease) {
    gh release upload $Version $ZipPath $ShaPath --clobber
}
