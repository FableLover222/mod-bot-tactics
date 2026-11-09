# Stage 2 (role brain) bench run: optional deploy of staging\<Ver> to the BENCH, then each job of a jobs file and
# (optionally) the scenarios, each under E:\WoW\build\bench.lock (shared bench: one holder per deploy / batch).
param([string]$Ver = '', [string]$JobsFile = '', [switch]$Scenarios, [string[]]$ScnOnly = @(), [int]$JobTimeoutMin = 40)
$b = 'E:\WoW\Server\AC-bench'
$lock = 'E:\WoW\build\bench.lock'
function Take-Lock([string]$what) {
    while ($true) {
        try { $fs = [IO.File]::Open($lock, 'CreateNew', 'Write', 'None'); $w = New-Object IO.StreamWriter($fs); $w.WriteLine("stage2 $what $(Get-Date -Format s) pid $PID"); $w.Close(); return }
        catch { Start-Sleep 15 }
    }
}
function Drop-Lock { Remove-Item $lock -Force -ErrorAction SilentlyContinue }
if ($Ver) {
    Take-Lock "deploy $Ver"
    try {
        & powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\stop_bench.ps1 | Out-Null
        Get-Process worldserver -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$b*" } | Stop-Process -Force
        Copy-Item "E:\WoW\build\staging\$Ver\*" $b\ -Force
        & powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\start_bench.ps1 | Out-Null
        (Get-Process worldserver | Where-Object { $_.Path -like "$b\*" }).PriorityClass = 'BelowNormal'
        Add-Content E:\WoW\build\PROGRESS.md "- $(Get-Date -Format 'yyyy-MM-dd HH:mm') bench switched to $Ver (Stage 2 role brain)"
        Start-Sleep 180
    }
    finally { Drop-Lock }
}
$t0 = (Get-Date).ToString('yyyy-MM-dd HH:mm:ss')
Write-Output "T0 $t0"
if ($JobsFile) {
    $jobs = Get-Content $JobsFile | Where-Object { $_.Trim() -and -not $_.Trim().StartsWith('#') }
    foreach ($j in $jobs) {
        $tmp = Join-Path $env:TEMP "stage2_job_$PID.txt"
        Set-Content $tmp $j
        Take-Lock "job $j"
        try { & powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\bench_series.ps1 -ServerDir $b -JobsFile $tmp -JobTimeoutMin $JobTimeoutMin }
        finally { Drop-Lock }
    }
}
if ($Scenarios) {
    $all = @('hunter_vs_warrior_contact', 'hunter_vs_slowed_warrior', 'healer_under_dk', 'cc_no_overlap', 'peel_for_healer',
        'kill_target_focus', 'interrupt_heal', 'los_pillar', 'no_idle_ranged', 'deterrence_usage', 'trinket_logic', 'own_cc_not_broken')
    $names = if ($ScnOnly.Count) { $ScnOnly | ForEach-Object { $_ -split ',' } | Where-Object { $_ } } else { $all }
    $ts = (Get-Date).ToString('yyyy-MM-dd HH:mm:ss')
    foreach ($n in $names) {
        Take-Lock "scenario $n"
        try { & powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\scenarios.ps1 -Reps 5 -Mask 48 -JobTimeoutMin 8 -Lanes 1 -Only $n }
        finally { Drop-Lock }
    }
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\scenarios.ps1 -EvalOnly -Since $ts -Only ($names -join ',')
}
Write-Output "STAGE2 RUN DONE $Ver $t0"
