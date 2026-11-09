# Brain win rate per map and comp from replays (header mapKey/pvpMask, footer result). Brain side: mask 16 = A, 32 = B.
param([string]$Dir = 'E:\WoW\Server\AC-bench\logs\replays', [string]$Since = '', [string]$Filter = 'arena_*')
$rows = @{}
Get-ChildItem -Path $Dir -Filter ($Filter + '.jsonl') | Where-Object { -not $Since -or $_.LastWriteTime -ge [datetime]$Since } | ForEach-Object {
    $lines = Get-Content $_.FullName
    if ($lines.Count -lt 2) { return }
    $h = $lines[0]; $f = $lines[-1]
    if ($h -notmatch '"mapKey":"([^"]+)"') { return }; $map = $Matches[1]
    if ($h -notmatch '"pvpMask":(-?\d+)') { return }; $mask = [int]$Matches[1]
    if ($f -notmatch '"result":"([^"]+)"') { return }; $res = $Matches[1]
    $side = if ($mask -band 16) { 'A' } elseif ($mask -band 32) { 'B' } else { 'A' }
    $opp = if ($_.Name -match '_vs_([a-z0-9]+-[a-z0-9]+)_m') { $Matches[1] } else { '?' }
    $me = if ($_.Name -match '_2v2_([a-z0-9]+-[a-z0-9]+)_vs_') { $Matches[1] } else { '?' }
    $enemy = if ($side -eq 'A') { $opp } else { $me }
    $focus = if (($side -eq 'A' -and ($mask -band 128)) -or ($side -eq 'B' -and ($mask -band 64))) { ' focus-hunter' } else { '' }
    $tag = if ($mask -band 48) { 'brain' } else { "mask$mask" }
    $k = "$enemy$focus | $tag | $map"
    if (-not $rows.ContainsKey($k)) { $rows[$k] = @(0, 0) }
    $rows[$k][1]++
    if ($res -eq $side) { $rows[$k][0]++ }
}
$rows.Keys | Sort-Object | ForEach-Object { "{0} : {1}/{2}" -f $_, $rows[$_][0], $rows[$_][1] }
