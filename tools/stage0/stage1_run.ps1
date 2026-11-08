# Stage 1: (optionally) deploy staging\<Ver> to the BENCH, run a jobs file, then the anomaly report for those matches.
param([string]$Ver = '', [Parameter(Mandatory = $true)][string]$JobsFile, [string]$Report = 'stage1', [int]$ScenarioMask = -1, [switch]$Scenarios)
$b = 'E:\WoW\Server\AC-bench'
if ($Ver) {
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\stop_bench.ps1 | Out-Null
    Copy-Item "E:\WoW\build\staging\$Ver\*" $b\ -Force
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\start_bench.ps1 | Out-Null
    (Get-Process worldserver | Where-Object { $_.Path -like "$b\*" }).PriorityClass = 'BelowNormal'
    Add-Content E:\WoW\build\PROGRESS.md "- $(Get-Date -Format 'yyyy-MM-dd HH:mm') bench switched to $Ver (Stage 1 PvP brain)"
    Start-Sleep 180
}
$t0 = Get-Date
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\bench_series.ps1 -ServerDir $b -JobsFile $JobsFile -JobTimeoutMin 60
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\replay_anomalies.ps1 -Dir "$b\logs\replays" -Since ($t0.ToString('yyyy-MM-dd HH:mm:ss')) -Out "$b\logs\${Report}_anomalies.md"
if ($Scenarios) {
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\scenarios.ps1 -Reps 5 -Mask $ScenarioMask
}
