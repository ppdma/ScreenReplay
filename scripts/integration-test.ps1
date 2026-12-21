# Integration test suite for ScreenReplay (uses sr_cli.exe and a real GPU/NVENC).
# Usage: powershell -ExecutionPolicy Bypass -File scripts\integration-test.ps1 [-Exe path\to\sr_cli.exe] [-SkipOnNoGpu] [-IncludeSlow]
param(
    [string]$Exe = "",
    [string]$OutDir = "",
    [switch]$SkipOnNoGpu,
    [switch]$IncludeSlow
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
if (-not $Exe) { $Exe = Join-Path $root "build\release\sr_cli.exe" }
if (-not (Test-Path $Exe)) { throw "sr_cli.exe not found: $Exe (build the project first)" }
if (-not $OutDir) { $OutDir = Join-Path $root "build\integration" }
if (Test-Path $OutDir) { Remove-Item $OutDir -Recurse -Force }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$script:passed = 0
$script:failed = 0
function Invoke-Cli([string[]]$CliArgs) {
    $out = & $Exe @CliArgs 2>&1 | Out-String
    return $out
}
function Check([string]$Name, [bool]$Cond, [string]$Output = "") {
    if ($Cond) { $script:passed++; Write-Host "[PASS] $Name" }
    else { $script:failed++; Write-Host "[FAIL] $Name"; if ($Output) { Write-Host ($Output -split "`n" | Select-Object -Last 25 | Out-String) } }
}
function Num([string]$Text, [string]$Key) {
    if ($Text -match "(?m)^$Key=([\-0-9\.]+)") { return [double]$Matches[1] }
    return $null
}

Write-Host "Integration tests: $Exe"
$info = Invoke-Cli @("info")
Check "info: hardware and display list" ($info -match "DISPLAY_0=") $info
$hasGpu = $info -match "NVENC_AVAILABLE=1"
if (-not $hasGpu) {
    if ($SkipOnNoGpu) { Write-Host "SKIP: NVENC is not available on this machine (no NVIDIA GPU). GPU integration tests were not executed."; exit 0 }
    Write-Host "FAIL: NVENC is not available - GPU integration tests need an NVIDIA GPU with NVENC."
    exit 2
}

# 1. H.264 recording (MP4), 720p30
$d1 = Join-Path $OutDir "rec_h264"; New-Item -ItemType Directory -Force -Path $d1 | Out-Null
$o = Invoke-Cli @("record", "--sec", "3", "--codec", "h264", "--res", "1280x720", "--fps", "30", "--bitrate", "6", "--sys", "0", "--container", "mp4", "--save-dir", $d1, "--no-organize")
Check "record h264 720p30 mp4: completes" ($o -match "RESULT=OK" -and $o -match "RECORDING_FINALIZED=1") $o
Check "record h264 mp4: size 1280x720" ($o -match "SIZE=1280x720" -and $o -match "VIDEO_CODEC=h264") $o
$dur = Num $o "DURATION"
Check "record h264 mp4: duration ~3s (got $dur)" ($dur -ne $null -and $dur -ge 2.6 -and $dur -le 3.5) $o
$recFile = Get-ChildItem $d1 -Filter "*.mp4" | Select-Object -First 1
Check "record h264 mp4: file exists without .srpart leftovers" ($recFile -ne $null -and @(Get-ChildItem $d1 -Filter "*.srpart.*").Count -eq 0)

# 2. HEVC recording (MKV), 720p30
$d2 = Join-Path $OutDir "rec_hevc"; New-Item -ItemType Directory -Force -Path $d2 | Out-Null
$o = Invoke-Cli @("record", "--sec", "3", "--codec", "hevc", "--res", "1280x720", "--fps", "30", "--bitrate", "6", "--sys", "0", "--container", "mkv", "--save-dir", $d2, "--no-organize")
Check "record hevc 720p30 mkv: completes with hevc codec" ($o -match "RESULT=OK" -and $o -match "VIDEO_CODEC=hevc" -and $o -match "FILE=.*\.mkv") $o

# 3. Instant replay, RAM storage
$d3 = Join-Path $OutDir "replay_ram"; New-Item -ItemType Directory -Force -Path $d3 | Out-Null
$o = Invoke-Cli @("replay", "--warmup", "5", "--window", "2", "--duration", "6", "--storage", "ram", "--sys", "0", "--save-dir", $d3, "--no-organize")
$dur = Num $o "DURATION"
Check "replay RAM: saved clip keyframe-aligned, >= 2s (got $dur)" ($o -match "RESULT=OK" -and $o -match "MODE=ram" -and $dur -ge 2.0 -and $dur -le 5.0) $o

# 4. Instant replay, SSD temp-segment storage
$d4 = Join-Path $OutDir "replay_disk"; New-Item -ItemType Directory -Force -Path $d4 | Out-Null
$o = Invoke-Cli @("replay", "--warmup", "5", "--window", "2", "--duration", "5", "--storage", "disk", "--sys", "0", "--save-dir", $d4, "--no-organize")
Check "replay disk (SSD segments): saved clip" ($o -match "RESULT=OK" -and $o -match "MODE=disk") $o

# 5. Simultaneous recording + instant replay + several consecutive saves
$d5 = Join-Path $OutDir "record_replay"; New-Item -ItemType Directory -Force -Path $d5 | Out-Null
$o = Invoke-Cli @("record", "--sec", "8", "--codec", "h264", "--res", "1280x720", "--fps", "30", "--bitrate", "6", "--sys", "0", "--replay-sec", "8", "--storage", "ram", "--save-replay-at", "5", "--multi-save", "2", "--save-window", "3", "--save-dir", $d5, "--no-organize")
$replays = @(Get-ChildItem $d5 -Filter "*Replay*.mp4")
$recordings = @(Get-ChildItem $d5 -Filter "*.mp4" | Where-Object { $_.Name -notmatch "^ScreenReplay_(Replay|Multi)" })
Check "record + replay: recording finalized and replay saved" ($o -match "RESULT=OK" -and $o -match "REPLAY_SAVED=1" -and $recordings.Count -eq 1) $o
Check "record + replay: multiple replay files saved while recording continued (found $($replays.Count))" ($replays.Count -ge 2) $o

# 6. Screenshot (PNG)
$shot = Join-Path $OutDir "screenshot.png"
$o = Invoke-Cli @("screenshot", "--out", $shot)
$pngOk = $false
if (Test-Path $shot) {
    $b = [System.IO.File]::ReadAllBytes($shot)
    $pngOk = ($b.Length -gt 1000 -and $b[0] -eq 0x89 -and $b[1] -eq 0x50 -and $b[2] -eq 0x4E -and $b[3] -eq 0x47)
}
Check "screenshot: valid PNG created" ($o -match "RESULT=OK" -and $pngOk) $o

# 7. Crash recovery: kill the recorder mid-recording, recover the .srpart file
$d7 = Join-Path $OutDir "crash"; New-Item -ItemType Directory -Force -Path $d7 | Out-Null
$proc = Start-Process -FilePath $Exe -ArgumentList @("record", "--sec", "30", "--codec", "h264", "--res", "1280x720", "--fps", "30", "--bitrate", "6", "--sys", "0", "--container", "mp4", "--save-dir", $d7, "--no-organize") -PassThru -WindowStyle Hidden
Start-Sleep -Seconds 6
if (-not $proc.HasExited) { Stop-Process -Id $proc.Id -Force }
Start-Sleep -Milliseconds 700
$part = @(Get-ChildItem $d7 -Filter "*.srpart.mp4")
Check "crash: fragmented partial file exists after forced kill" ($part.Count -eq 1) ""
$o = Invoke-Cli @("recover", "--dir", $d7)
$recovered = @(Get-ChildItem $d7 -Filter "*.mp4" | Where-Object { $_.Name -notmatch "srpart" })
Check "crash: recovery creates a final MP4" ($o -match "RECOVERED=1" -and $recovered.Count -eq 1) $o
if ($recovered.Count -eq 1) {
    $p = Invoke-Cli @("probe", $recovered[0].FullName)
    $dur = Num $p "DURATION"
    Check "crash: recovered file is a valid playable MP4 (duration $dur s)" ($p -match "RESULT=OK" -and $dur -ge 1.5) $p
}

# 8. Window capture (Windows Graphics Capture)
$d8 = Join-Path $OutDir "rec_window"
New-Item -ItemType Directory -Force -Path $d8 | Out-Null
$np = Start-Process notepad.exe -PassThru
Start-Sleep -Seconds 2
$np.Refresh()
if ($np.MainWindowHandle -ne 0) {
    $o = Invoke-Cli @("record", "--sec", "3", "--codec", "h264", "--res", "1280x720", "--fps", "30", "--bitrate", "6", "--sys", "0", "--container", "mp4", "--window-hwnd", $np.MainWindowHandle.ToString(), "--save-dir", $d8, "--no-organize")
    $dur = Num $o "DURATION"
    Check "window capture (WGC) 720p30 3s: valid clip (duration $dur)" ($o -match "RESULT=OK" -and $o -match "SIZE=1280x720" -and $dur -ge 2.6 -and $dur -le 3.6) $o
    Stop-Process -Id $np.Id -Force -ErrorAction SilentlyContinue
} else {
    Stop-Process -Id $np.Id -Force -ErrorAction SilentlyContinue
    Check "window capture (WGC): notepad window handle available" $false ""
}

# 9. Clip editor: exact trim + annotations export (FFmpeg decode -> GDI+ overlay -> NVENC)
$d9 = Join-Path $OutDir "clip_edit"; New-Item -ItemType Directory -Force -Path $d9 | Out-Null
if ($recFile -ne $null) {
    $edited = Join-Path $d9 "edited.mp4"
    $o = Invoke-Cli @("edit", $recFile.FullName, $edited, "--start", "0.5", "--end", "2.0", "--demo", "--codec", "h264", "--bitrate", "6")
    $p = Invoke-Cli @("probe", $edited)
    $dur = Num $p "DURATION"
    Check "clip editor: exact trim 0.5-2.0s with annotations exported via NVENC (duration $dur)" ($o -match "RESULT=OK" -and $p -match "RESULT=OK" -and $p -match "SIZE=1280x720" -and $dur -ge 1.3 -and $dur -le 1.7) ($o + $p)

    # 10. Clip editor v2: slow motion, 9:16 crop and blur/pixelation annotation.
    $edited2 = Join-Path $d9 "edited_9x16_slow.mp4"
    $o = Invoke-Cli @("edit", $recFile.FullName, $edited2, "--start", "0.5", "--end", "1.5", "--speed", "0.5", "--aspect", "9:16", "--demo", "--codec", "h264", "--bitrate", "6")
    $p = Invoke-Cli @("probe", $edited2)
    $dur = Num $p "DURATION"
    Check "clip editor v2: 0.5x slow-motion + 9:16 crop + blur exported (404x720, duration $dur)" ($o -match "RESULT=OK" -and $p -match "RESULT=OK" -and $p -match "SIZE=404x720" -and $dur -ge 1.8 -and $dur -le 2.2) ($o + $p)
} else {
    Check "clip editor: source recording available" $false ""
}

if ($IncludeSlow) {
    # 10. Automatic splitting of long recordings (split every 1 minute, 68 seconds total)
    $d8 = Join-Path $OutDir "split"; New-Item -ItemType Directory -Force -Path $d8 | Out-Null
    $o = Invoke-Cli @("record", "--sec", "68", "--split", "1", "--codec", "h264", "--res", "1280x720", "--fps", "30", "--bitrate", "6", "--sys", "0", "--container", "mp4", "--save-dir", $d8, "--no-organize")
    $parts = @(Get-ChildItem $d8 -Filter "*.mp4")
    Check "auto-split: recording split into two files" ($parts.Count -eq 2) $o
    if ($parts.Count -eq 2) {
        $p1 = Invoke-Cli @("probe", $parts[0].FullName)
        $p2 = Invoke-Cli @("probe", $parts[1].FullName)
        Check "auto-split: both parts are valid" ($p1 -match "RESULT=OK" -and $p2 -match "RESULT=OK") ($p1 + $p2)
    }
}

Write-Host ""
Write-Host "Integration summary: $($script:passed) passed, $($script:failed) failed"
if ($script:failed -gt 0) { exit 1 }
exit 0
