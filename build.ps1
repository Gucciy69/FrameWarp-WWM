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

if ($Clean -and (Test-Path -LiteralPath $build)) {
  $dir = Get-Item -LiteralPath $build -Force
  if ($dir.Parent.FullName -ne $proj -or $dir.Name -ne "build" -or
      ($dir.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
    throw "Refusing to clean unexpected build path: $build"
  }
  Remove-Item -LiteralPath $dir.FullName -Recurse -Force
}

Write-Host "=== [1/4] CMake Configure ===" -ForegroundColor Cyan
& $cmake -S $proj -B $build -G "Visual Studio 17 2022" -A x64
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "=== [2/4] CMake Build (Release) ===" -ForegroundColor Cyan
& $cmake --build $build --config Release --parallel
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "=== [3/4] CTest ===" -ForegroundColor Cyan
& $ctest --test-dir $build -C Release --output-on-failure --no-tests=error
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "=== [4/4] Audit & Package ===" -ForegroundColor Cyan
$dxgi = Join-Path $build "Release\dxgi.dll"

# Verify zero unintended strings
$bytes = [System.IO.File]::ReadAllBytes($dxgi)
$ascii = [System.Text.Encoding]::ASCII.GetString($bytes)
# Scan both alignments so a wide string at an odd file offset is covered too.
$utf16 = [System.Text.Encoding]::Unicode.GetString($bytes)
$utf16Odd = [System.Text.Encoding]::Unicode.GetString($bytes, 1, $bytes.Length - 1)
$bad = 0
foreach ($kw in @("mfgunlock", "mfg_unlock", "mfg-unlock", "mfgadaunlock", "dlssg_sm86", "dlssg-sm86", "reshade", "optiscaler")) {
  foreach ($data in @($ascii, $utf16, $utf16Odd)) {
    if ($data.IndexOf($kw, [StringComparison]::OrdinalIgnoreCase) -ge 0) { ++$bad }
  }
}
if ($bad -ne 0) { throw "Unexpected identifier string found in dxgi.dll ($bad hits)." }

Write-Host "  Identifier scan: 0 hits (ASCII and UTF-16LE)"

# Prefer the toolchain selected by CMake when running outside a developer shell.
$linker = Get-Content -LiteralPath (Join-Path $build "CMakeCache.txt") |
  Where-Object { $_ -match '^CMAKE_LINKER:FILEPATH=' } | Select-Object -First 1
$dumpbin = if ($linker) { Join-Path (Split-Path ($linker -split '=', 2)[1]) "dumpbin.exe" }
if (-not $dumpbin -or -not (Test-Path -LiteralPath $dumpbin)) {
  $dumpbin = (Get-Command dumpbin.exe -ErrorAction SilentlyContinue).Source
}
if (-not $dumpbin) { throw "MSVC dumpbin.exe not found." }

function Get-ImageReport([string]$option) {
  $lines = & $dumpbin /nologo $option $dxgi
  if ($LASTEXITCODE -ne 0 -or -not $lines) { throw "dumpbin $option failed." }
  return $lines
}

# Check the complete case-sensitive name/ordinal mapping, including unnamed extras.
$expected = @{}
foreach ($line in Get-Content -LiteralPath (Join-Path $proj "src\dxgi.def")) {
  if ($line -match '^\s*(\w+)\s*=\s*\w+\s+@(\d+)\s*$') {
    $expected.Add([int]$Matches[2], $Matches[1])
  }
}
$exports = Get-ImageReport /exports
if ($expected.Count -ne 20 -or -not ($exports -match '^\s*20 number of functions\s*$') -or
    -not ($exports -match '^\s*20 number of names\s*$')) { throw "Expected 20 named DXGI exports." }
foreach ($line in $exports) {
  if ($line -match '^\s*(\d+)\s+[0-9A-F]+\s+[0-9A-F]{8}\s+(\w+)\s*$') {
    $ordinal = [int]$Matches[1]
    if ($expected[$ordinal] -cne $Matches[2]) { throw "Unexpected export: $line" }
    $expected.Remove($ordinal)
  }
}
if ($expected.Count) { throw "Missing or unrecognized exports: $($expected.Values -join ', ')" }
Write-Host "  DXGI exports: 20/20 names and ordinals match dxgi.def"

$headers = Get-ImageReport /headers
if (-not ($headers -match '^\s*0+\s+\[\s*0+\]\s+RVA \[size\] of Delay Import Directory\s*$')) {
  throw "Delay import directory is present or could not be verified."
}

# Fail closed on unknown rows, including ordinal-only entries. CompareStringOrdinal is a named import.
$allowed = @("KERNEL32.dll", "USER32.dll", "ADVAPI32.dll", "VERSION.dll")
$modules = @()
$imports = Get-ImageReport /imports
$inTable = $false
$named = 0
foreach ($line in $imports) {
  $row = $line.Trim()
  if ($row -eq "Section contains the following imports:") { $inTable = $true; continue }
  if (-not $inTable -or -not $row) { continue }
  if ($row -eq "Summary") { break }
  if ($row -in $allowed) { $modules += $row; continue }
  if ($row -match '^[0-9A-F]+\s+(Import Address Table|Import Name Table|time date stamp|Index of first forwarder reference)$') {
    continue
  }
  if ($modules.Count -and $row -match '^[0-9A-F]+\s+[A-Z_]\w*$' -and $row -notmatch '\sOrdinal$') {
    ++$named
    continue
  }
  throw "Disallowed module, ordinal import or unrecognized import row: $row"
}
if (-not $named) { throw "No named imports found in dumpbin report." }
Write-Host "  Static imports: $($modules -join ', ') ($named named, 0 ordinal, 0 delay)"

# Only audited Release artifacts may replace dist.
New-Item -ItemType Directory -Path $dist -Force | Out-Null
Copy-Item -LiteralPath $dxgi -Destination $dist -Force
Copy-Item -LiteralPath (Join-Path $proj "config\FrameWarp.ini") -Destination $dist -Force

$sha = (Get-FileHash (Join-Path $dist "dxgi.dll") -Algorithm SHA256).Hash
Write-Host "Build succeeded!" -ForegroundColor Green
Write-Host "  Output : $dist\dxgi.dll (SHA-256: $sha)"
Write-Host "  Config : $dist\FrameWarp.ini"
