# Builds ScreenReplay with the Visual Studio Build Tools (MSVC + Ninja + CMake).
# Usage: powershell -ExecutionPolicy Bypass -File scripts\build.ps1 [-Config debug|release] [-Target sr_tests] [-RunTests]
param(
    [ValidateSet("debug", "release")]
    [string]$Config = "debug",
    [string]$Target = "",
    [switch]$RunTests,
    [switch]$Clean
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { throw "vswhere.exe not found. Install Visual Studio Build Tools 2022 with the C++ workload." }
$vsRoot = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsRoot) { throw "MSVC C++ build tools not found. Install 'Visual Studio Build Tools 2022' + 'Desktop development with C++'." }
$vcvars = Join-Path $vsRoot "VC\Auxiliary\Build\vcvars64.bat"
$cmake = Join-Path $vsRoot "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
$ctest = Join-Path $vsRoot "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\ctest.exe"
$ninja = Join-Path $vsRoot "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
$buildDir = Join-Path $root "build\$Config"

if ($Clean -and (Test-Path $buildDir)) { Remove-Item -Recurse -Force $buildDir }
if (-not (Test-Path (Join-Path $root "third_party\ffmpeg\include\libavformat\avformat.h"))) {
    & (Join-Path $PSScriptRoot "fetch-deps.ps1")
}
if (-not (Test-Path (Join-Path $buildDir "CMakeCache.txt"))) {
    $configureCmd = "`"$cmake`" -S `"$root`" -B `"$buildDir`" -G Ninja -DCMAKE_BUILD_TYPE=$($Config.Substring(0,1).ToUpper() + $Config.Substring(1)) -DCMAKE_MAKE_PROGRAM=`"$ninja`" -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl"
    cmd /c "call `"$vcvars`" >nul && $configureCmd"
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed ($LASTEXITCODE)" }
}
$buildCmd = "`"$cmake`" --build `"$buildDir`""
if ($Target) { $buildCmd += " --target $Target" }
cmd /c "call `"$vcvars`" >nul && $buildCmd"
if ($LASTEXITCODE -ne 0) { throw "Build failed ($LASTEXITCODE)" }
if ($RunTests) {
    & $ctest --test-dir $buildDir --output-on-failure
    if ($LASTEXITCODE -ne 0) { throw "Tests failed ($LASTEXITCODE)" }
}
Write-Host "Build OK: $buildDir"
