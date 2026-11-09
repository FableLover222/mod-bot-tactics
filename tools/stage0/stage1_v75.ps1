$b = 'E:\WoW\Server\AC-bench'
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\stop_bench.ps1 | Out-Null
Get-Process worldserver -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$b*" } | Stop-Process -Force
Copy-Item "E:\WoW\build\staging\v75\*" $b\ -Force
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\start_bench.ps1 | Out-Null
(Get-Process worldserver | Where-Object { $_.Path -like "$b\*" }).PriorityClass = 'BelowNormal'
Add-Content E:\WoW\build\PROGRESS.md "- $(Get-Date -Format 'yyyy-MM-dd HH:mm') bench switched to v75 (kite hysteresis); targeted check"
Start-Sleep 180
$t0 = (Get-Date).ToString('yyyy-MM-dd HH:mm:ss')
Write-Output "T0 $t0"
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\scenarios.ps1 -Reps 5 -Mask 48 -JobTimeoutMin 8 -Lanes 1 -Only hunter_vs_warrior_contact,hunter_vs_slowed_warrior,deterrence_usage,peel_for_healer
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\bench_series.ps1 -ServerDir $b -JobsFile E:\WoW\scripts\stage1_v75_jobs.txt -JobTimeoutMin 40
Write-Output "V75 DONE $t0"
