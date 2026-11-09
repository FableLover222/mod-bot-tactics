# restart the bench (resets playerbots' "real player last seen" -> no logout-all), then the remaining round-5 jobs + scenarios
$b = 'E:\WoW\Server\AC-bench'
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\stop_bench.ps1 | Out-Null
Get-Process worldserver -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$b*" } | Stop-Process -Force
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\start_bench.ps1 | Out-Null
(Get-Process worldserver | Where-Object { $_.Path -like "$b\*" }).PriorityClass = 'BelowNormal'
Start-Sleep 180
$t0 = (Get-Date).ToString('yyyy-MM-dd HH:mm:ss')
Write-Output "T0 $t0"
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\bench_series.ps1 -ServerDir $b -JobsFile E:\WoW\scripts\stage1_r5b_jobs.txt -JobTimeoutMin 60
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\scenarios.ps1 -Reps 5 -Mask 48 -JobTimeoutMin 8 -Lanes 1
Write-Output "R5C DONE $t0"
