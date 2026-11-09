# Runs the bench scenario tests (".bench scenario <name> <reps>", mod-bot-tactics ArenaBench.cpp) one after another on
# the running bench worldserver and evaluates each recorded replay (Replay.Scenarios in replay_lib.cs).
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\scenarios.ps1 [-Reps 5] [-Only a,b] [-ServerDir E:\WoW\Server\AC-bench]
#   ... -EvalOnly [-Since '2026-11-09 12:00']   re-evaluates existing scn_*.jsonl replays without running anything
# Output: a pass/fail table (+ reasons of the failures) on the console and in <ServerDir>\logs\scenarios_<stamp>.md
param(
    [string]$ServerDir = 'E:\WoW\Server\AC-bench',
    [int]$Reps = 5,
    [string[]]$Only = @(),
    [int]$JobTimeoutMin = 15,
    [switch]$EvalOnly,
    [string]$Since = '',
    [int]$Lanes = 0,
    [int]$Mask = -1   # arena bench pvp mask for the scenarios (48 = Stage 1 PvP brain on both sides)
)
$All = @('hunter_vs_warrior_contact', 'hunter_vs_slowed_warrior', 'healer_under_dk', 'cc_no_overlap', 'peel_for_healer',
    'kill_target_focus', 'interrupt_heal', 'los_pillar', 'no_idle_ranged', 'deterrence_usage', 'trinket_logic',
    'own_cc_not_broken')
$names = if ($Only.Count) { $Only | ForEach-Object { $_ -split ',' } | Where-Object { $_ } } else { $All }
$lib = Join-Path $PSScriptRoot 'replay_lib.cs'
if (-not ('Replay.Match' -as [type])) { Add-Type -Path $lib -ReferencedAssemblies System.Core }
$replays = Join-Path $ServerDir 'logs\replays'
$log = Join-Path $ServerDir 'logs\Server.log'
$startAll = if ($Since) { [datetime]$Since } else { Get-Date }

if (-not $EvalOnly) {
    foreach ($n in $names) {
        $before = @(Get-Content $log).Count
        & powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'ws_console.ps1') "bench scenario $n $Reps$(if ($Mask -ge 0) { " mask=$Mask" })$(if ($Lanes -gt 0) { " lanes=$Lanes" })" -ServerDir $ServerDir | Out-Null
        $deadline = (Get-Date).AddMinutes($JobTimeoutMin)
        $summary = $null
        while ((Get-Date) -lt $deadline -and -not $summary) {
            Start-Sleep -Seconds 10
            $summary = Get-Content $log | Select-Object -Skip $before |
                Where-Object { $_ -match '\[Bench\] (done|aborted|stopped)' } | Select-Object -First 1
        }
        if (-not $summary) {
            & powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'ws_console.ps1') 'bench stop' -ServerDir $ServerDir | Out-Null
            Start-Sleep -Seconds 20
            $summary = 'TIMEOUT'
        }
        Write-Output "$(Get-Date -Format HH:mm:ss) $n : $summary"
        Start-Sleep -Seconds 5
    }
}

$rows = @()
$lines = @("# Scenario results ($(Get-Date -Format 'yyyy-MM-dd HH:mm'))", '', '| scenario | pass | runs | reasons (failures first) |', '|---|---|---|---|')
foreach ($n in $names) {
    $files = Get-ChildItem -Path $replays -Filter "scn_${n}_*.jsonl" -ErrorAction SilentlyContinue | Where-Object { $_.LastWriteTime -ge $startAll } | Sort-Object Name
    $res = @()
    foreach ($f in $files) {
        $m = [Replay.Match]::Load($f.FullName)
        if (-not $m) { continue }
        if ($m.Result -eq 'abort') { continue }
        $r = [Replay.Scenarios]::Eval($m)
        $res += $r
    }
    $pass = @($res | Where-Object { $_.Pass }).Count
    $why = ($res | Sort-Object Pass | ForEach-Object { ($(if ($_.Pass) { 'ok' } else { 'FAIL' })) + ' ' + $_.File.Replace("scn_${n}_", '').Replace('.jsonl', '') + ': ' + $_.Why }) -join '<br>'
    $rows += [pscustomobject]@{ Scenario = $n; Pass = "$pass/$($res.Count)"; Rate = $(if ($res.Count) { [math]::Round(100.0 * $pass / $res.Count) } else { 0 }) }
    $lines += "| $n | $pass/$($res.Count) | $($res.Count) | $why |"
    foreach ($r in $res | Where-Object { -not $_.Pass }) { Write-Output ("  FAIL {0} {1}: {2}" -f $n, $r.File, $r.Why) }
}
$rows | Format-Table -AutoSize | Out-String -Width 200 | Write-Output
$out = Join-Path $ServerDir ('logs\scenarios_' + (Get-Date -Format 'yyyyMMdd_HHmmss') + '.md')
Set-Content -Path $out -Value $lines -Encoding utf8
Write-Output "report $out"
