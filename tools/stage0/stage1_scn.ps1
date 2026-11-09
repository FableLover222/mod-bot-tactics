$b = 'E:\WoW\Server\AC-bench'
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\start_bench.ps1 | Out-Null
(Get-Process worldserver | Where-Object { $_.Path -like "$b\*" }).PriorityClass = 'BelowNormal'
Start-Sleep 180
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\scenarios.ps1 -Reps 5 -Mask 48 -JobTimeoutMin 6
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\bench_series.ps1 -ServerDir $b -JobsFile E:\WoW\scripts\stage1_other_base_jobs.txt -JobTimeoutMin 30
Write-Output "STAGE1 SCN DONE"
