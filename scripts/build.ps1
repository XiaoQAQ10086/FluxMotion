# FluxMotion One-Click Build, Test, PE Hygiene Gate & Stage Script
# Usage: .\scripts\build.ps1 [-Config Release|Debug] [-Clean] [-ReleaseTag v0.1.1-preview]
param(
    [ValidateSet("Release", "Debug")]
    [string]$Config = "Release",
    [switch]$Clean,
    [string]$ReleaseTag = "v0.1.1-preview"
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$BuildDir = Join-Path $RepoRoot "build\$Config"
$DistDir  = Join-Path $RepoRoot "dist\FluxMotion-$Config"
$AssetDir = Join-Path $RepoRoot "dist\release-assets"

# Locate Visual Studio (2022 / 18+ BuildTools or IDE) with C++ x64 workload via vswhere, with static fallback
$vsRoot = $null
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (Test-Path $vswhere) {
    $vsRoot = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1
    if ($vsRoot -and -not (Test-Path (Join-Path $vsRoot "VC\Auxiliary\Build\vcvars64.bat"))) {
        $vsRoot = $null
    }
}
if (-not $vsRoot) {
    $vsCandidates = @(
        "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools",
        "C:\Program Files\Microsoft Visual Studio\18\Community",
        "C:\Program Files\Microsoft Visual Studio\18\Professional",
        "C:\Program Files\Microsoft Visual Studio\18\Enterprise",
        "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools",
        "C:\Program Files\Microsoft Visual Studio\2022\Community",
        "C:\Program Files\Microsoft Visual Studio\2022\Professional",
        "C:\Program Files\Microsoft Visual Studio\2022\Enterprise"
    )
    $vsRoot = $vsCandidates | Where-Object { Test-Path (Join-Path $_ "VC\Auxiliary\Build\vcvars64.bat") } | Select-Object -First 1
}
if (-not $vsRoot) {
    throw "Visual Studio (2022 / 18+ BuildTools or IDE) with C++ x64 workload not found."
}

$vcvars = Join-Path $vsRoot "VC\Auxiliary\Build\vcvars64.bat"
$cmake  = Join-Path $vsRoot "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
$ctest  = Join-Path $vsRoot "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\ctest.exe"
$ninja  = Join-Path $vsRoot "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"

if (-not (Test-Path $cmake)) { $cmake = (Get-Command cmake).Source }
if (-not (Test-Path $ctest)) { $ctest = (Get-Command ctest).Source }
if (-not (Test-Path $ninja)) { $ninja = (Get-Command ninja).Source }

if ($Clean -and (Test-Path $BuildDir)) {
    Write-Host "[FluxMotion] Cleaning $BuildDir ..." -ForegroundColor Yellow
    Remove-Item -Recurse -Force $BuildDir
}

# Import MSVC x64 environment into current PowerShell session
Write-Host "[FluxMotion] Initializing MSVC x64 environment from $vsRoot ..." -ForegroundColor Cyan
$envLines = cmd /c "`"$vcvars`" >nul 2>&1 && set"
foreach ($line in $envLines) {
    if ($line -match '^([^=]+)=(.*)$') {
        [System.Environment]::SetEnvironmentVariable($Matches[1], $Matches[2], "Process")
    }
}

Write-Host "[FluxMotion] Configuring CMake ($Config, Ninja, /MT static CRT) ..." -ForegroundColor Cyan
& $cmake -S $RepoRoot -B $BuildDir -G Ninja `
    "-DCMAKE_BUILD_TYPE=$Config" `
    "-DCMAKE_MAKE_PROGRAM=$ninja" `
    "-DCMAKE_C_COMPILER=cl.exe" `
    "-DCMAKE_CXX_COMPILER=cl.exe"
if ($LASTEXITCODE -ne 0) { throw "CMake configure failed ($LASTEXITCODE)." }

Write-Host "[FluxMotion] Building all targets ..." -ForegroundColor Cyan
& $cmake --build $BuildDir
if ($LASTEXITCODE -ne 0) { throw "CMake build failed ($LASTEXITCODE)." }

Write-Host "[FluxMotion] Running offline unit tests (CTest) ..." -ForegroundColor Cyan
& $ctest --test-dir $BuildDir --output-on-failure
if ($LASTEXITCODE -ne 0) { throw "CTest failed ($LASTEXITCODE)." }

Write-Host "[FluxMotion] Running PE Hygiene Gate (zero external CRT, zero ordinal imports) ..." -ForegroundColor Cyan
& (Join-Path $PSScriptRoot "check_pe_hygiene.ps1") -BinDir (Join-Path $BuildDir "bin")
if ($LASTEXITCODE -ne 0) { throw "PE Hygiene Gate failed ($LASTEXITCODE)." }

# Stage clean ready-to-drop distribution directory
Write-Host "[FluxMotion] Staging distribution folder -> $DistDir ..." -ForegroundColor Cyan
if (Test-Path $DistDir) { Remove-Item -Recurse -Force $DistDir }
New-Item -ItemType Directory -Force -Path (Join-Path $DistDir "fluxmotion") | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $DistDir "alternatives") | Out-Null

Copy-Item (Join-Path $BuildDir "bin\proxies\version.dll") (Join-Path $DistDir "version.dll")
Copy-Item (Join-Path $BuildDir "bin\fluxmotion\fluxmotion_core.dll") (Join-Path $DistDir "fluxmotion\fluxmotion_core.dll")
Copy-Item (Join-Path $RepoRoot "config\fluxmotion.ini") (Join-Path $DistDir "fluxmotion.ini")

foreach ($alt in @("winmm.dll", "dbghelp.dll", "dinput8.dll", "dxgi.dll", "FluxMotion.asi")) {
    Copy-Item (Join-Path $BuildDir "bin\proxies\$alt") (Join-Path $DistDir "alternatives\$alt")
}

# Build incremental-update manifest.json & flat GitHub Release assets
if ($Config -eq "Release") {
    if (Test-Path $AssetDir) { Remove-Item -Recurse -Force $AssetDir }
    New-Item -ItemType Directory -Force -Path $AssetDir | Out-Null

    $zipName = "FluxMotion-$ReleaseTag-win64.zip"
    $zipPath = Join-Path $AssetDir $zipName
    Compress-Archive -Path (Join-Path $DistDir "*") -DestinationPath $zipPath -Force
    $zipInfo = Get-Item $zipPath
    $zipHash = (Get-FileHash -Algorithm SHA256 -Path $zipPath).Hash.ToLowerInvariant()

    $fileSpecs = @(
        @{ rel = "fluxmotion/fluxmotion_core.dll"; asset = "fluxmotion_core.dll"; role = "core";          required = $true;  preserve = $false },
        @{ rel = "version.dll";                    asset = "version.dll";         role = "proxy_default"; required = $false; preserve = $false },
        @{ rel = "fluxmotion.ini";                 asset = "fluxmotion.ini";      role = "config";        required = $false; preserve = $true  },
        @{ rel = "alternatives/winmm.dll";         asset = "winmm.dll";           role = "proxy_alt";     required = $false; preserve = $false },
        @{ rel = "alternatives/dxgi.dll";          asset = "dxgi.dll";            role = "proxy_alt";     required = $false; preserve = $false },
        @{ rel = "alternatives/dbghelp.dll";       asset = "dbghelp.dll";         role = "proxy_alt";     required = $false; preserve = $false },
        @{ rel = "alternatives/dinput8.dll";       asset = "dinput8.dll";         role = "proxy_alt";     required = $false; preserve = $false },
        @{ rel = "alternatives/FluxMotion.asi";    asset = "FluxMotion.asi";      role = "proxy_asi";     required = $false; preserve = $false }
    )

    $manifestFiles = @()
    foreach ($spec in $fileSpecs) {
        $srcFile = Join-Path $DistDir ($spec.rel -replace '/', '\')
        $fi = Get-Item $srcFile
        $sha = (Get-FileHash -Algorithm SHA256 -Path $srcFile).Hash.ToLowerInvariant()
        Copy-Item $srcFile (Join-Path $AssetDir $spec.asset) -Force
        $manifestFiles += [ordered]@{
            path                 = $spec.rel
            asset                = $spec.asset
            role                 = $spec.role
            required             = $spec.required
            preserve_user_config = $spec.preserve
            size                 = $fi.Length
            sha256               = $sha
        }
    }

    $manifestObj = [ordered]@{
        schema_version = 1
        project        = "FluxMotion"
        repo           = "XiaoQAQ10086/FluxMotion"
        version        = ($ReleaseTag -replace '^v', '')
        tag            = $ReleaseTag
        generated_utc  = (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ")
        full_archive   = [ordered]@{
            asset  = $zipName
            size   = $zipInfo.Length
            sha256 = $zipHash
        }
        files          = $manifestFiles
    }

    $manifestJson = $manifestObj | ConvertTo-Json -Depth 6
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText((Join-Path $DistDir "manifest.json"), $manifestJson, $utf8NoBom)
    [System.IO.File]::WriteAllText((Join-Path $AssetDir "manifest.json"), $manifestJson, $utf8NoBom)
}

Write-Host "`n[FluxMotion] SUCCESS! Ready-to-test package staged at:" -ForegroundColor Green
Write-Host "  $DistDir" -ForegroundColor Green
Get-ChildItem $DistDir -Recurse -File | ForEach-Object {
    Write-Host ("  {0,-40} {1,10:N0} B" -f $_.FullName.Replace($DistDir + '\', ''), $_.Length)
}
if ($Config -eq "Release" -and (Test-Path $AssetDir)) {
    Write-Host "`n[FluxMotion] Release & incremental-update assets staged at:" -ForegroundColor Green
    Write-Host "  $AssetDir" -ForegroundColor Green
    Get-ChildItem $AssetDir -File | ForEach-Object {
        Write-Host ("  {0,-40} {1,10:N0} B" -f $_.Name, $_.Length)
    }
}
