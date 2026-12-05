# Builds MarstekTray.exe with the toolchain in C:\workenv (w64devkit + CMake + Ninja).
$ErrorActionPreference = 'Stop'
$env:PATH = "C:\workenv\w64devkit\bin;C:\workenv\ninja;C:\workenv\cmake-4.4.3-windows-x86_64\bin;$env:PATH"
Set-Location $PSScriptRoot
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
cmake --build build
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Write-Host "Built: $PSScriptRoot\build\MarstekTray.exe"
