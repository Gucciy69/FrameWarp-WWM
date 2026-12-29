<#
.SYNOPSIS
  One-click Release build, unit test, PE safety audit, and dist packaging for FrameWarp-WWM.
#>
param(
  [switch]$Clean
)

$ErrorActionPreference = "Stop"
$proj = $PSScriptRoot
$build = Join-Path $proj "build"
$dist  = Join-Path $proj "dist"

# Locate CMake (prefer VS 2022 Build Tools bundled CMake or PATH)
$cmake = $null
$cmd = Get-Command cmake -ErrorAction SilentlyContinue
if ($cmd) { $cmake = $cmd.Source }
if (-not $cmake) {
  $candidates = @(
    "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe",
    "C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe",
    "C:\Program Files\CMake\bin\cmake.exe"
  )
  $cmake = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
}
if (-not $cmake) { throw "CMake not found. Install Visual Studio 2022 Build Tools (C++ Desktop workload) or CMake." }
$ctest = Join-Path (Split-Path $cmake -Parent) "ctest.exe"

if ($Clean -and (Test-Path $build)) {
  Remove-Item -Path $build -Recurse -Force
}

Write-Host "=== [1/4] CMake Configure ===" -ForegroundColor Cyan
& $cmake -S $proj -B $build -G "Visual Studio 17 2022" -A x64
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "=== [2/4] CMake Build (Release) ===" -ForegroundColor Cyan
& $cmake --build $build --config Release --parallel
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "=== [3/4] CTest ===" -ForegroundColor Cyan
& $ctest --test-dir $build -C Release --output-on-failure
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "=== [4/4] Package & Audit ===" -ForegroundColor Cyan
New-Item -ItemType Directory -Path $dist -Force | Out-Null
$dxgi = Join-Path $build "Release\dxgi.dll"
Copy-Item -Path $dxgi -Destination $dist -Force
Copy-Item -Path (Join-Path $proj "config\FrameWarp.ini") -Destination $dist -Force

# Verify zero unintended strings
$bytes = [System.IO.File]::ReadAllBytes($dxgi)
$ascii = [System.Text.Encoding]::ASCII.GetString($bytes)
$utf16 = [System.Text.Encoding]::Unicode.GetString($bytes)
$bad = 0
foreach ($kw in @("mfgunlock", "mfg_unlock", "mfg-unlock", "mfgadaunlock", "dlssg_sm86", "dlssg-sm86", "reshade", "optiscaler")) {
  $bad += ([regex]::Matches($ascii, [regex]::Escape($kw), [System.Text.RegularExpressions.RegexOptions]::IgnoreCase)).Count
  $bad += ([regex]::Matches($utf16, [regex]::Escape($kw), [System.Text.RegularExpressions.RegexOptions]::IgnoreCase)).Count
}
if ($bad -ne 0) { throw "Unexpected identifier string found in dxgi.dll ($bad hits)." }

$sha = (Get-FileHash (Join-Path $dist "dxgi.dll") -Algorithm SHA256).Hash
Write-Host "Build succeeded!" -ForegroundColor Green
Write-Host "  Output : $dist\dxgi.dll (SHA-256: $sha)"
Write-Host "  Config : $dist\FrameWarp.ini"
