# FluxMotion One-Click Build, Test, PE Hygiene Gate & Stage Script
# Usage: .\scripts\build.ps1 [-Config Release|Debug] [-Clean]
param(
    [ValidateSet("Release", "Debug")]
    [string]$Config = "Release",
    [switch]$Clean
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$BuildDir = Join-Path $RepoRoot "build\$Config"
$DistDir  = Join-Path $RepoRoot "dist\FluxMotion-$Config"

# Locate VS 2022 BuildTools / Community
$vsCandidates = @(
    "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools",
    "C:\Program Files\Microsoft Visual Studio\2022\Community",
    "C:\Program Files\Microsoft Visual Studio\2022\Professional",
    "C:\Program Files\Microsoft Visual Studio\2022\Enterprise"
)
$vsRoot = $vsCandidates | Where-Object { Test-Path (Join-Path $_ "VC\Auxiliary\Build\vcvars64.bat") } | Select-Object -First 1
if (-not $vsRoot) {
    throw "Visual Studio 2022 (BuildTools or IDE) with C++ x64 workload not found."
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

Write-Host "`n[FluxMotion] SUCCESS! Ready-to-test package staged at:" -ForegroundColor Green
Write-Host "  $DistDir" -ForegroundColor Green
Get-ChildItem $DistDir -Recurse -File | ForEach-Object {
    Write-Host ("  {0,-40} {1,10:N0} B" -f $_.FullName.Replace($DistDir + '\', ''), $_.Length)
}
