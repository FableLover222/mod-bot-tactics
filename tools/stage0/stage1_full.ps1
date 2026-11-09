# Stage 1 full measurement on one build: gate (128), other comps, scenarios with brain on (mask 48).
param([Parameter(Mandatory = $true)][string]$Ver, [switch]$SkipOther, [switch]$SkipScenarios)
$b = 'E:\WoW\Server\AC-bench'
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\stop_bench.ps1 | Out-Null
Get-Process worldserver -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$b*" } | Stop-Process -Force
Copy-Item "E:\WoW\build\staging\$Ver\*" $b\ -Force
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\start_bench.ps1 | Out-Null
(Get-Process worldserver | Where-Object { $_.Path -like "$b\*" }).PriorityClass = 'BelowNormal'
Add-Content E:\WoW\build\PROGRESS.md "- $(Get-Date -Format 'yyyy-MM-dd HH:mm') bench switched to $Ver (Stage 1 PvP brain); gate run"
Start-Sleep 180
$t0 = (Get-Date).ToString('yyyy-MM-dd HH:mm:ss')
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\bench_series.ps1 -ServerDir $b -JobsFile E:\WoW\scripts\stage1_gate_jobs.txt -JobTimeoutMin 60
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\replay_anomalies.ps1 -Dir "$b\logs\replays" -Since $t0 -Filter 'arena_*paladin0p-warrior0p*' -Out "$b\logs\stage1_${Ver}_gate_anomalies.md"
if (-not $SkipOther) {
    $t1 = (Get-Date).ToString('yyyy-MM-dd HH:mm:ss')
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\bench_series.ps1 -ServerDir $b -JobsFile E:\WoW\scripts\stage1_other_jobs.txt -JobTimeoutMin 60
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\replay_anomalies.ps1 -Dir "$b\logs\replays" -Since $t1 -Out "$b\logs\stage1_${Ver}_other_anomalies.md" -NoPerMatch
}
if (-not $SkipScenarios) {
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\scenarios.ps1 -Reps 5 -Mask 48 -JobTimeoutMin 6
}
Write-Output "STAGE1 FULL DONE $Ver"
