$ErrorActionPreference = 'Stop'
$clang = (Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\MartinStorsjo.LLVM-MinGW*" -Recurse -Filter clang++.exe -ErrorAction SilentlyContinue | Select-Object -First 1).FullName
if (-not $clang) { $clang = (Get-Command clang++.exe -ErrorAction SilentlyContinue | Select-Object -First 1).Source }
if (-not $clang) { throw "clang++.exe (LLVM-MinGW UCRT) not found" }
$clangDir = Split-Path $clang
$windres = Join-Path $clangDir "windres.exe"
if (-not (Test-Path $windres)) { $windres = Join-Path $clangDir "llvm-windres.exe" }
if (-not (Test-Path $windres)) { throw "windres.exe / llvm-windres.exe not found" }

New-Item -ItemType Directory -Path "$PSScriptRoot\build" -Force | Out-Null
$resObj = "$PSScriptRoot\build\resource.o"
& $windres "$PSScriptRoot\src\resource.rc" -O coff -o $resObj
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$out = "$PSScriptRoot\build\FluidicIsland.exe"

$sources = @(
    "$PSScriptRoot\src\main.cpp",
    "$PSScriptRoot\src\app.cpp",
    "$PSScriptRoot\src\renderer.cpp",
    "$PSScriptRoot\src\media.cpp",
    "$PSScriptRoot\src\sensors.cpp",
    "$PSScriptRoot\src\clipboard_shelf.cpp",
    "$PSScriptRoot\src\extras.cpp",
    "$PSScriptRoot\src\knowledge_vault.cpp",
    "$PSScriptRoot\src\screen_overlay.cpp",
    "$PSScriptRoot\src\winrt_extras.cpp",
    "$PSScriptRoot\src\nus_whisper.cpp",
    "$PSScriptRoot\src\assistant_engine.cpp",
    $resObj
)

$libs = @(
    '-ld2d1', '-ldwrite',
    '-lwindowscodecs', '-lole32', '-loleaut32', '-luuid',
    '-lruntimeobject', '-lsetupapi', '-liphlpapi', '-lshlwapi',
    '-lshell32', '-luser32', '-lgdi32', '-ladvapi32',
    '-lwinhttp', '-lws2_32', '-ldxva2', '-lwbemuuid', '-lwinmm', '-ldwmapi', '-lcrypt32',
    '-lmfplat', '-lmf', '-lmfreadwrite', '-lmfuuid', '-luiautomationcore'
)

& $clang -std=c++20 -O2 -Os -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -DNTDDI_VERSION=0x0A000008 `
    -Wall -Wextra -municode -mwindows `
    -static-libstdc++ -static-libgcc -s `
    @sources @libs -o $out

if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
$fi = Get-Item $out
Write-Output ("Built: {0} ({1:N0} bytes / {2:N2} MB)" -f $fi.FullName, $fi.Length, ($fi.Length / 1MB))
