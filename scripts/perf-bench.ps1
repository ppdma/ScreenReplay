# Reproducible performance scenario. Run on the target machine (RTX 3070 class GPU, Windows 10/11 x64).
# Usage: powershell -ExecutionPolicy Bypass -File scripts\perf-bench.ps1 [-Dir build\release] [-OutDir build\perf-run] [-WithGuiIdle]
param(
    [string]$Dir = "",
    [string]$OutDir = "",
    [switch]$WithGuiIdle,
    [int]$Seconds = 30
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
if (-not $Dir) { $Dir = Join-Path $root "build\release" }
$cli = Join-Path $Dir "sr_cli.exe"
$gui = Join-Path $Dir "ScreenReplay.exe"
if (-not (Test-Path $cli)) { throw "sr_cli.exe not found: $cli" }
if (-not $OutDir) { $OutDir = Join-Path $root "build\perf-run" }
if (Test-Path $OutDir) { Remove-Item $OutDir -Recurse -Force }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

function Save-Log([string]$Name, [string[]]$Lines) {
    $path = Join-Path $OutDir $Name
    $Lines | Set-Content -Path $path -Encoding UTF8
    return $Lines
}
function Summarize([string[]]$Lines, [string]$Prefix) {
    $proc = @(); $ram = @(); $fps = @()
    foreach ($l in $Lines) {
        if ($l -match "$Prefix.*PROC_CPU=([\d\.]+)%") { $proc += [double]$Matches[1] }
        if ($l -match "$Prefix.*RAM=([\d\.]+)MB") { $ram += [double]$Matches[1] }
        if ($l -match "$Prefix.*ENCODE_FPS=([\d\.]+)") { $fps += [double]$Matches[1] }
    }
    if ($proc.Count -eq 0) { return "no samples" }
    $avgP = ($proc | Measure-Object -Average).Average
    $avgR = ($ram | Measure-Object -Average).Average
    $maxR = ($ram | Measure-Object -Maximum).Maximum
    $avgF = ($fps | Measure-Object -Average).Average
    return ("samples={0} avg_proc_cpu={1:N2}% (one core) max={2:N2}% avg_ram={3:N1}MB max_ram={4:N1}MB avg_encode_fps={5:N2}" -f $proc.Count, $avgP, ($proc | Measure-Object -Maximum).Maximum, $avgR, $maxR, $avgF)
}

Write-Host "== 1. sr_cli idle (core initialized, pipeline stopped) =="
$idle = Save-Log "idle_cli.log" (& $cli idle --sec 10 2>&1 | ForEach-Object { "$_" })
Write-Host (Summarize $idle "IDLE")

if ($WithGuiIdle -and (Test-Path $gui)) {
    Write-Host "== 2. GUI hidden in tray (no instant replay) =="
    $p = Start-Process -FilePath $gui -ArgumentList "--minimized" -PassThru
    Start-Sleep -Seconds 4
    $p.Refresh(); $c0 = $p.TotalProcessorTime.TotalMilliseconds; $t0 = Get-Date; $ws = $p.WorkingSet64 / 1MB
    Start-Sleep -Seconds 10
    $p.Refresh(); $c1 = $p.TotalProcessorTime.TotalMilliseconds; $dt = ((Get-Date) - $t0).TotalMilliseconds
    $line = ("hidden_idle: proc_cpu_one_core={0:N3}% ram_ws={1:N1}MB threads={2}" -f (($c1 - $c0) / $dt * 100), ($p.WorkingSet64 / 1MB), $p.Threads.Count)
    $line | Set-Content (Join-Path $OutDir "idle_gui.log") -Encoding UTF8
    Write-Host $line
    Stop-Process -Id $p.Id -Force
}

Write-Host "== 3. Instant replay only: 1080p60 H.264 CBR 20 Mbps, RAM buffer 300 s =="
$rep = Save-Log "replay_ram.log" (& $cli replay --warmup 20 --window 10 --duration 300 --storage ram --sys 0 --save-dir (Join-Path $OutDir "replay") --no-organize 2>&1 | ForEach-Object { "$_" })
Write-Host (Summarize $rep "REPLAY_T")

Write-Host "== 4. Recording + replay + save during recording: 1080p60 H.264 CBR 20 Mbps, ${Seconds}s =="
$recDir = Join-Path $OutDir "record"
New-Item -ItemType Directory -Force -Path $recDir | Out-Null
$rec = Save-Log "record_replay.log" (& $cli record --sec $Seconds --codec h264 --res 1920x1080 --fps 60 --bitrate 20 --rc cbr --container mp4 --sys 1 --replay-sec 300 --storage ram --save-replay-at ([int]($Seconds * 0.8)) --save-window 10 --save-dir $recDir --no-organize 2>&1 | ForEach-Object { "$_" })
Write-Host (Summarize $rec "T=")
$rec | Select-String -Pattern "FINAL|REPLAY_SAVED=|DURATION=|AUDIO_TRACKS=|FILE=|RESULT=" | ForEach-Object { $_.Line } | Select-Object -Last 12

Write-Host "== 5. HEVC 1440p60 VBR 45 Mbps, MKV, 8 s =="
$hevcDir = Join-Path $OutDir "hevc"
New-Item -ItemType Directory -Force -Path $hevcDir | Out-Null
$hevc = Save-Log "record_hevc.log" (& $cli record --sec 8 --codec hevc --res 2560x1440 --fps 60 --bitrate 45 --rc vbr --container mkv --sys 0 --save-dir $hevcDir --no-organize 2>&1 | ForEach-Object { "$_" })
Write-Host (Summarize $hevc "T=")
$hevc | Select-String -Pattern "FINAL|VIDEO_CODEC=|SIZE=|RESULT=" | ForEach-Object { $_.Line } | Select-Object -Last 6
Write-Host "Logs are saved in: $OutDir"
