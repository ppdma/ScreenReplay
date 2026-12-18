# Downloads the third-party build dependencies into third_party/:
#   - FFmpeg shared development build (BtbN, win64-gpl-shared): headers, import libs, DLLs, ffmpeg/ffprobe CLI
#   - nv-codec-headers (tag n12.0.16.0, matching NVIDIA driver 528+/SDK 12.0): nvEncodeAPI.h
# Usage: powershell -ExecutionPolicy Bypass -File scripts\fetch-deps.ps1 [-Force]
param(
    [switch]$Force,
    [string]$Root = (Split-Path -Parent $PSScriptRoot)
)
$ErrorActionPreference = "Stop"
$tp = Join-Path $Root "third_party"
New-Item -ItemType Directory -Force -Path $tp | Out-Null

$ffDir = Join-Path $tp "ffmpeg"
if ($Force -or -not (Test-Path (Join-Path $ffDir "include\libavformat\avformat.h"))) {
    $zipUrl = "https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/ffmpeg-master-latest-win64-gpl-shared.zip"
    $zip = Join-Path $env:TEMP "screenreplay-ffmpeg-shared.zip"
    $tmp = Join-Path $env:TEMP "screenreplay-ffmpeg-extract"
    Write-Host "Downloading FFmpeg shared build..."
    curl.exe -L --fail --retry 3 -o $zip $zipUrl
    if ($LASTEXITCODE -ne 0) { throw "FFmpeg download failed" }
    if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
    Expand-Archive -Path $zip -DestinationPath $tmp -Force
    $dir = Get-ChildItem $tmp -Directory | Where-Object Name -like "ffmpeg-*" | Select-Object -First 1
    if (-not $dir) { throw "Unexpected FFmpeg archive layout" }
    if (Test-Path $ffDir) { Remove-Item $ffDir -Recurse -Force }
    New-Item -ItemType Directory -Force -Path $ffDir | Out-Null
    foreach ($sub in "include", "lib", "bin") {
        Copy-Item (Join-Path $dir.FullName $sub) (Join-Path $ffDir $sub) -Recurse -Force
    }
    Copy-Item (Join-Path $dir.FullName "LICENSE.txt") (Join-Path $ffDir "LICENSE.txt") -Force
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
    Write-Host "FFmpeg installed into $ffDir"
} else {
    Write-Host "FFmpeg already present in $ffDir"
}

$nvDir = Join-Path $tp "nv-codec-headers"
$nvHeader = Join-Path $nvDir "include\ffnvcodec\nvEncodeAPI.h"
if ($Force -or -not (Test-Path $nvHeader)) {
    New-Item -ItemType Directory -Force -Path (Split-Path $nvHeader) | Out-Null
    $nvUrl = "https://raw.githubusercontent.com/FFmpeg/nv-codec-headers/n12.0.16.0/include/ffnvcodec/nvEncodeAPI.h"
    Write-Host "Downloading nvEncodeAPI.h (nv-codec-headers n12.0.16.0)..."
    curl.exe -L --fail --retry 3 -o $nvHeader $nvUrl
    if ($LASTEXITCODE -ne 0) { throw "nvEncodeAPI.h download failed" }
    @"
nv-codec-headers (tag n12.0.16.0) - MIT license
Source: https://github.com/FFmpeg/nv-codec-headers
Only include/ffnvcodec/nvEncodeAPI.h is vendored here; it is used to dynamically load nvEncodeAPI64.dll from the NVIDIA driver.
"@ | Set-Content (Join-Path $nvDir "README.txt") -Encoding UTF8
    Write-Host "nvEncodeAPI.h installed into $nvHeader"
} else {
    Write-Host "nvEncodeAPI.h already present"
}
Write-Host "Dependencies OK"
