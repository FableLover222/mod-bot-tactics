# Anomaly report over fight-recorder replays (mod-bot-tactics FightRecorder, <ServerDir>\logs\replays\*.jsonl).
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\replay_anomalies.ps1 [-Dir <replays dir>] [-Filter 'arena_*'] [-Since '2026-11-09 10:00'] [-Out report.md] [-Top 5] [-NoPerMatch]
# Writes: the report (markdown: aggregate table per class:spec + per-match top-N examples) and, next to every replay,
# <match>.anomalies.json (sidecar the viewer E:\WoW\build\replay\viewer.html shows as timeline markers).
# Detectors and their definitions: E:\WoW\scripts\replay_lib.cs (Replay.Detectors).
param(
    [string]$Dir = 'E:\WoW\Server\AC-bench\logs\replays',
    [string]$Filter = '*',
    [string]$Since = '',
    [string]$Out = '',
    [int]$Top = 5,
    [switch]$NoPerMatch,
    [switch]$IncludeScenarios
)
$lib = Join-Path $PSScriptRoot 'replay_lib.cs'
if (-not ('Replay.Match' -as [type])) { Add-Type -Path $lib -ReferencedAssemblies System.Core }

$files = Get-ChildItem -Path $Dir -Filter ($Filter + '.jsonl') | Sort-Object LastWriteTime
if ($Since) { $files = $files | Where-Object { $_.LastWriteTime -ge [datetime]$Since } }
if (-not $IncludeScenarios) { $files = $files | Where-Object { $_.Name -notlike 'scn_*' } }
$ms = New-Object 'System.Collections.Generic.List[Replay.Match]'
$all = New-Object 'System.Collections.Generic.List[System.Collections.Generic.List[Replay.Anomaly]]'
foreach ($f in $files) {
    $m = [Replay.Match]::Load($f.FullName)
    if (-not $m) { continue }
    if ($m.Result -eq 'abort' -or -not $m.Result) { continue }
    $a = [Replay.Detectors]::Run($m)
    [void][Replay.Report]::WriteSidecar($m, $a)
    $ms.Add($m); $all.Add($a)
}
if ($ms.Count -eq 0) { Write-Output "no replays in $Dir matching $Filter"; exit 1 }
$md = [Replay.Report]::Build($ms, $all, $Top, -not $NoPerMatch)
if (-not $Out) { $Out = Join-Path $Dir ('anomalies_' + (Get-Date -Format 'yyyyMMdd_HHmmss') + '.md') }
Set-Content -Path $Out -Value $md -Encoding utf8
Write-Output "matches $($ms.Count), report $Out"
# console: the aggregate table only
($md -split "`n") | Select-Object -First (12 + 40) | Where-Object { $_ -notmatch '^### ' } | Select-Object -First 40

