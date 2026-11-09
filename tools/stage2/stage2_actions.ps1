# Stage 2: per spec (brain vs old AI) spell casts per alive-minute and brain actions, from arena replays.
# Usage: stage2_actions.ps1 -Since '2026-11-09 20:00' [-Filter 'arena_*paladin2p-dk2p_vs_paladin2p-dk2p*'] [-Top 25]
param([string]$Dir = 'E:\WoW\Server\AC-bench\logs\replays', [string]$Since = '', [string]$Filter = 'arena_*', [int]$Top = 25)
$names = @{}
Get-Content E:\WoW\build\spell_names.tsv | ForEach-Object { $p = $_ -split "`t"; if ($p.Count -ge 2) { $names[$p[0]] = $p[1] } }
$casts = @{}; $acts = @{}; $alive = @{}; $res = @{}
Get-ChildItem -Path $Dir -Filter ($Filter + '.jsonl') | Where-Object { -not $Since -or $_.LastWriteTime -ge [datetime]$Since } | ForEach-Object {
    $lines = Get-Content $_.FullName
    if ($lines.Count -lt 3) { return }
    $h = $lines[0] | ConvertFrom-Json
    $f = $lines[-1]
    if ($f -notmatch '"result":"([^"]+)"') { return }
    $mask = [int]$h.pvpMask
    $unitKey = @{}
    foreach ($u in $h.units) {
        if ($u.pet -eq 1) { continue }
        $brain = (($u.side -eq 'A') -and ($mask -band 16)) -or (($u.side -eq 'B') -and ($mask -band 32))
        $unitKey[$u.id] = "$($u.spec)$(if ($brain) { '/brain' } else { '/old' })"
    }
    $sideBrain = if ($mask -band 16) { 'A' } elseif ($mask -band 32) { 'B' } else { '-' }
    $comp = "$($h.comp.A) vs $($h.comp.B) brain=$sideBrain"
    if (-not $res.ContainsKey($comp)) { $res[$comp] = @(0, 0) }
    $res[$comp][1]++
    if ($Matches[1] -eq $sideBrain) { $res[$comp][0]++ }
    $last = @{}
    foreach ($l in $lines) {
        if ($l -match '"e":"ok","u":"([^"]+)","sp":(\d+)') {
            $k = $unitKey[$Matches[1]]; if (-not $k) { continue }
            $key = "$k | $($Matches[2]) $($names[$Matches[2]])"
            $casts[$key] = 1 + [int]$casts[$key]
        }
        elseif ($l -match '^\{"t":(\d+),"u":"([^"]+)".*"hp":(\d+)') {
            $uid = $Matches[2]; $k = $unitKey[$uid]; if (-not $k) { continue }
            if ([int]$Matches[3] -gt 0) { $alive[$k] = 200 + [int]$alive[$k] }
            if ($l -match '"act":"([^"]+)"') {
                $a = $Matches[1]
                if ($last[$uid] -ne $a) { $acts["$k | $a"] = 1 + [int]$acts["$k | $a"]; $last[$uid] = $a }
            }
        }
    }
}
'== results (brain side wins / matches)'
$res.Keys | Sort-Object | ForEach-Object { "{0}: {1}/{2}" -f $_, $res[$_][0], $res[$_][1] }
'== casts per alive-minute (top per unit kind)'
$alive.Keys | Sort-Object | ForEach-Object {
    $k = $_; $min = $alive[$k] / 60000.0
    "-- $k ({0:N1} alive-min)" -f $min
    $casts.Keys | Where-Object { $_.StartsWith("$k | ") } | Sort-Object { - $casts[$_] } | Select-Object -First $Top |
        ForEach-Object { "   {0,6:N2}  {1}" -f ($casts[$_] / [math]::Max($min, 0.01)), $_.Substring($k.Length + 3) }
}
'== brain action changes (top)'
$acts.Keys | Sort-Object { - $acts[$_] } | Select-Object -First ($Top * 2) | ForEach-Object { "{0,6}  {1}" -f $acts[$_], $_ }
