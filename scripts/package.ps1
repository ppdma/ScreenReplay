# Builds the portable package (zip) and the NSIS installer (if makensis is available).
# Usage: powershell -ExecutionPolicy Bypass -File scripts\package.ps1 [-Config release] [-Version 0.1.0] [-NsisDir <dir>]
param(
    [ValidateSet("debug", "release")]
    [string]$Config = "release",
    [ValidatePattern('^\d+\.\d+\.\d+(?:[-+][0-9A-Za-z.+-]+)?$')]
    [string]$Version = "0.10.1",
    [string]$NsisDir = "",
    [switch]$SkipBuild,
    [switch]$SkipInstaller
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$configName = $Config.Substring(0, 1).ToUpper() + $Config.Substring(1)

if (-not $SkipBuild) {
    & (Join-Path $PSScriptRoot "build.ps1") -Config $Config
    if ($LASTEXITCODE -ne 0) { throw "Build failed" }
}
$bin = Join-Path $root "build\$Config"
if (-not (Test-Path (Join-Path $bin "ScreenReplay.exe"))) { throw "ScreenReplay.exe not found in $bin" }

$dist = Join-Path $root "dist"
$stage = Join-Path $dist "ScreenReplay-$Version-win64"
if (Test-Path -LiteralPath $stage) {
    $resolvedStage = (Resolve-Path -LiteralPath $stage).Path
    $resolvedDist = (Resolve-Path -LiteralPath $dist).Path
    if ((Split-Path -Parent $resolvedStage) -ne $resolvedDist -or
        ((Get-Item -LiteralPath $resolvedStage).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw "Unexpected packaging directory: $resolvedStage"
    }
    Remove-Item -LiteralPath $resolvedStage -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $stage | Out-Null
Copy-Item (Join-Path $bin "ScreenReplay.exe") $stage
Copy-Item (Join-Path $bin "sr_cli.exe") $stage
Copy-Item (Join-Path $root "third_party\ffmpeg\bin\*.dll") $stage
Copy-Item (Join-Path $root "third_party\ffmpeg\LICENSE.txt") (Join-Path $stage "FFmpeg-LICENSE.txt")
Copy-Item (Join-Path $root "README.md") $stage -ErrorAction SilentlyContinue
Copy-Item (Join-Path $root "CHANGELOG.md") $stage -ErrorAction SilentlyContinue
if (Test-Path (Join-Path $root "docs")) { Copy-Item (Join-Path $root "docs") (Join-Path $stage "docs") -Recurse }
# Portable mode flag: settings/logs/videos stay in the application folder.
Set-Content (Join-Path $stage "portable.flag") "Portable ScreenReplay build. Do not delete: data is stored next to the executable." -Encoding ASCII
Set-Content (Join-Path $stage "Портативная версия.txt") "Запустите ScreenReplay.exe. Настройки, журналы и записи сохраняются в папках data и Videos рядом с программой.`r`nФайл portable.flag включает портативный режим - не удаляйте его." -Encoding UTF8

$zip = Join-Path $dist "ScreenReplay-$Version-portable-win64.zip"
if (Test-Path $zip) { Remove-Item $zip -Force }
Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zip
Write-Host "Portable package: $zip"

if (-not $SkipInstaller) {
    if (-not $NsisDir) {
        foreach ($cand in @("C:\Program Files (x86)\NSIS", "C:\Program Files\NSIS", (Join-Path $env:LOCALAPPDATA "Programs\NSIS"),
                            (Join-Path $env:TEMP "opencode\deps\nsis-3.11"), (Join-Path $env:TEMP "opencode\deps\nsis-3.10"))) {
            if (Test-Path (Join-Path $cand "makensis.exe")) { $NsisDir = $cand; break }
        }
    }
    $makensis = if ($NsisDir) { Join-Path $NsisDir "makensis.exe" } else { $null }
    if (-not $makensis -or -not (Test-Path $makensis)) {
        Write-Warning "makensis.exe not found (set -NsisDir). Installer EXE was not built."
    } else {
        Push-Location (Join-Path $root "installer")
        try {
            & $makensis "/INPUTCHARSET" "UTF8" "/DAPP_VERSION=$Version" "/DOUT_DIR=$dist" "ScreenReplay.nsi"
            if ($LASTEXITCODE -ne 0) { throw "makensis failed ($LASTEXITCODE)" }
        } finally {
            Pop-Location
        }
        Write-Host "Installer: $(Join-Path $dist "ScreenReplay-$Version-setup.exe")"
    }
}

$artifacts = @($zip)
$setup = Join-Path $dist "ScreenReplay-$Version-setup.exe"
if (-not $SkipInstaller -and (Test-Path -LiteralPath $setup -PathType Leaf)) { $artifacts += $setup }
$checksums = foreach ($artifact in $artifacts) {
    $hash = (Get-FileHash -LiteralPath $artifact -Algorithm SHA256).Hash.ToLowerInvariant()
    "$hash  $([IO.Path]::GetFileName($artifact))"
}
$checksums | Set-Content -LiteralPath (Join-Path $dist "ScreenReplay-$Version-SHA256SUMS.txt") -Encoding ASCII
