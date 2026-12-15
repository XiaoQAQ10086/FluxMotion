# FluxMotion PE Hygiene Gate
# Verifies every shipped DLL/.asi:
#   1. Zero external dynamic MSVC/UCRT runtime DLL imports (VCRUNTIME*, MSVCP*, UCRTBASE*, api-ms-win-crt*)
#   2. Zero ordinal-only imports (prevents proxy .lib shadowing bugs like dlssg_for_sm86 #742)
param(
    [Parameter(Mandatory=$true)]
    [string]$BinDir
)

$ErrorActionPreference = "Stop"
$dumpbin = Get-Command dumpbin.exe -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source
if (-not $dumpbin) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $vsRoot = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1
        if ($vsRoot) {
            $dumpbin = Get-ChildItem (Join-Path $vsRoot "VC\Tools\MSVC\*\bin\Hostx64\x64\dumpbin.exe") -ErrorAction SilentlyContinue | Select-Object -Last 1 -ExpandProperty FullName
        }
    }
}
if (-not $dumpbin) {
    $dumpbin = Get-ChildItem "C:\Program Files*\Microsoft Visual Studio\*\*\VC\Tools\MSVC\*\bin\Hostx64\x64\dumpbin.exe" -ErrorAction SilentlyContinue | Select-Object -Last 1 -ExpandProperty FullName
}
if (-not $dumpbin -or -not (Test-Path $dumpbin)) {
    throw "dumpbin.exe not found."
}

$forbiddenDlls = @(
    '^VCRUNTIME',
    '^MSVCP',
    '^UCRTBASE',
    '^API-MS-WIN-CRT'
)

$files = Get-ChildItem $BinDir -Recurse -File | Where-Object { $_.Extension -in @('.dll', '.asi') }
if ($files.Count -eq 0) {
    throw "No DLL/ASI files found in $BinDir"
}

$failed = $false
foreach ($f in $files) {
    $out = & $dumpbin /IMPORTS $f.FullName 2>&1
    $currentDll = ""
    $ordinalHits = @()
    $crtHits = @()
    foreach ($line in $out) {
        if ($line -match '^\s{4}([A-Za-z0-9_\-\.]+\.dll)\s*$') {
            $currentDll = $Matches[1]
            foreach ($pat in $forbiddenDlls) {
                if ($currentDll.ToUpperInvariant() -match $pat) {
                    $crtHits += $currentDll
                }
            }
        } elseif ($line -match 'Ordinal\s+\d+') {
            $ordinalHits += "${currentDll}: $($line.Trim())"
        }
    }
    if ($crtHits.Count -gt 0 -or $ordinalHits.Count -gt 0) {
        $failed = $true
        Write-Host "[FAIL] $($f.Name)" -ForegroundColor Red
        foreach ($c in ($crtHits | Select-Object -Unique)) {
            Write-Host "  - Forbidden dynamic CRT import: $c" -ForegroundColor Red
        }
        foreach ($o in $ordinalHits) {
            Write-Host "  - Forbidden ordinal import: $o" -ForegroundColor Red
        }
    } else {
        Write-Host "[PASS] $($f.Name) (zero external CRT, zero ordinal imports)" -ForegroundColor Green
    }
}

if ($failed) { exit 1 }
exit 0
