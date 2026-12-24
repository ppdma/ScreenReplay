# Downloads the third-party build dependencies into third_party/:
#   - FFmpeg shared development build (BtbN, win64-gpl-shared): headers, import libs, DLLs, ffmpeg/ffprobe CLI
#   - nv-codec-headers (tag n12.0.16.0, matching NVIDIA driver 528+/SDK 12.0): nvEncodeAPI.h
# Usage: powershell -ExecutionPolicy Bypass -File scripts\fetch-deps.ps1 [-Force]
param(
    [switch]$Force,
    [string]$Root = (Split-Path -Parent $PSScriptRoot),
    [string]$FFmpegArchive = ""
)
$ErrorActionPreference = "Stop"
$tp = Join-Path $Root "third_party"
New-Item -ItemType Directory -Force -Path $tp | Out-Null
$tp = (Resolve-Path -LiteralPath $tp).Path

$ffDir = Join-Path $tp "ffmpeg"
$ffArchiveName = "ffmpeg-N-130109-g56e11dfd4e-win64-gpl-shared.zip"
$zipUrl = "https://github.com/FFmpeg-Builds/FFmpeg-Builds/releases/download/autobuild-2026-12-17-12-44/$ffArchiveName"
$expectedHash = "4290715D35B3191419C773693AEE2EA67B733BAC620D88B1E19E7A0B208D63A3"
$stamp = Join-Path $ffDir "screenreplay-archive.sha256"
$requiredFiles = @("include\libavformat\avformat.h", "lib\avformat.lib", "bin\ffmpeg.exe", "bin\ffprobe.exe", "LICENSE.txt")
$installed = (Test-Path -LiteralPath $stamp -PathType Leaf) -and
    ((Get-Content -Raw -LiteralPath $stamp).Trim() -eq $expectedHash) -and
    -not ($requiredFiles | Where-Object { -not (Test-Path -LiteralPath (Join-Path $ffDir $_) -PathType Leaf) })
if ($Force -or $FFmpegArchive -or -not $installed) {
    $stage = Join-Path $tp ("ffmpeg-stage-" + [Guid]::NewGuid().ToString("N"))
    New-Item -ItemType Directory -Path $stage | Out-Null
    $stage = (Resolve-Path -LiteralPath $stage).Path
    if ((Split-Path -Parent $stage) -ne $tp) { throw "Unexpected FFmpeg staging directory: $stage" }
    $backup = Join-Path $stage "previous"
    try {
        if ($FFmpegArchive) {
            $zip = (Resolve-Path -LiteralPath $FFmpegArchive).Path
        } else {
            $zip = Join-Path $stage $ffArchiveName
            Write-Host "Downloading $ffArchiveName..."
            curl.exe -L --fail --retry 3 -o $zip $zipUrl
            if ($LASTEXITCODE -ne 0) { throw "FFmpeg download failed" }
        }
        $actualHash = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash
        if ($actualHash -ne $expectedHash) { throw "FFmpeg SHA-256 mismatch: expected $expectedHash, got $actualHash" }
        $unpacked = Join-Path $stage "unpacked"
        Expand-Archive -LiteralPath $zip -DestinationPath $unpacked
        $dirName = [IO.Path]::GetFileNameWithoutExtension($ffArchiveName)
        $dir = (Resolve-Path -LiteralPath (Join-Path $unpacked $dirName)).Path
        if ((Split-Path -Parent $dir) -ne $unpacked -or (Split-Path -Parent $ffDir) -ne $tp) {
            throw "Unexpected FFmpeg installation paths"
        }
        foreach ($file in $requiredFiles) {
            if (-not (Test-Path -LiteralPath (Join-Path $dir $file) -PathType Leaf)) { throw "Missing $file in FFmpeg archive" }
        }
        Set-Content -LiteralPath (Join-Path $dir "screenreplay-archive.sha256") -Value $expectedHash -Encoding ascii
        if (Test-Path -LiteralPath $ffDir) {
            if ((Get-Item -LiteralPath $ffDir).Attributes -band [IO.FileAttributes]::ReparsePoint) {
                throw "FFmpeg directory is a reparse point: $ffDir"
            }
            Move-Item -LiteralPath $ffDir -Destination $backup
        }
        try {
            Move-Item -LiteralPath $dir -Destination $ffDir
        } catch {
            if (Test-Path -LiteralPath $backup) { Move-Item -LiteralPath $backup -Destination $ffDir }
            throw
        }
        Write-Host "Verified FFmpeg installed into $ffDir"
    } finally {
        if ((Test-Path -LiteralPath $backup) -and -not (Test-Path -LiteralPath $ffDir)) {
            Write-Warning "Previous FFmpeg installation kept in $backup"
        } else {
            Remove-Item -LiteralPath $stage -Recurse -Force
        }
    }
} else {
    Write-Host "Pinned FFmpeg already present in $ffDir"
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
