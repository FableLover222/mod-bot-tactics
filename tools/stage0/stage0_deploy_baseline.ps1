# Stage 0: deploy staging\<Ver> to the bench, run the recorded 2v2 baseline (stage0_baseline_jobs.txt), then the anomaly report.
param([string]$Ver = 'v62', [switch]$SkipDeploy, [switch]$SkipJobs)
$b = 'E:\WoW\Server\AC-bench'
if (-not $SkipDeploy) {
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\stop_bench.ps1 | Out-Null
    Copy-Item "E:\WoW\build\staging\$Ver\*" $b\ -Force
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\start_bench.ps1 | Out-Null
    (Get-Process worldserver | Where-Object { $_.Path -like "$b\*" }).PriorityClass = 'BelowNormal'
    Add-Content E:\WoW\build\PROGRESS.md "- $(Get-Date -Format 'yyyy-MM-dd HH:mm') bench switched to $Ver (Stage 0: fight recorder + scenario command on top of v61)"
    Start-Sleep 180
}
$t0 = Get-Date
if (-not $SkipJobs) {
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\bench_series.ps1 -ServerDir $b -JobsFile E:\WoW\scripts\stage0_baseline_jobs.txt -JobTimeoutMin 40
}
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\replay_anomalies.ps1 -Dir "$b\logs\replays" -Since ($t0.ToString('yyyy-MM-dd HH:mm:ss')) -Out "$b\logs\stage0_baseline_anomalies.md"
