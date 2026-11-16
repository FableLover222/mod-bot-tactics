# Self-tuning loop for the PvP brain's numbers (src/brain/Params.h).
#
# Per spec: coordinate hill-climb over a list of keys. A candidate = the incumbent with one key moved one step. It is
# measured head-to-head on the duel bench, brain vs brain in the mirror (side A = candidate numbers via pA=, side B =
# incumbent via pB=; the bench rotates characters between sides, so "no difference" is exactly 50%), in batches of
# -Rounds rounds: stop early when it is behind after the first batch, accept when the one-sided z >= -AcceptZ after at
# least two batches, give up at -MaxRounds. An accepted move becomes the incumbent and the same key is pushed one more
# step in that direction. Draws count half.
# Validation at the end (fresh rounds, not used for selection): final vs defaults in the mirror (-ValRounds) and, per
# -ValOpp entry, final and defaults each against the same opponent (rate difference, e.g. brain vs old AI).
#
# Output (never live config): <OutDir>\evals.csv (every bench job), state.json (resume), report.md (results table,
# win-rate gains with 95% CI), suggested_config.diff (a BotTactics.Brain.Params line to review by hand).
#
# Bench: main bench only by default, lock E:\WoW\build\bench.lock with want file bench.want.tuning (FIFO turns: after
# -HoldMin minutes the lock is released when someone else is waiting). The bench is (re)deployed from staging\<Ver>.
# -DryRun simulates bench results (hidden true effects) to test the loop without a bench.
#
# Example:
#   powershell -NoProfile -ExecutionPolicy Bypass -File tune.ps1 -Spec warrior:0 -Keys arms.hs_rage,melee.defminor_hp_warrior `
#       -Ver tune1 -OutDir E:\WoW\build\tuning\arms1 -Hours 4 -ValOpp 'paladin:2 272','deathknight:2 272'
param(
    [Parameter(Mandatory = $true)][string]$Spec,          # bench side spec, e.g. warrior:0 (Arms), warrior:1 (Fury)
    [string[]]$Keys = @(),                                # keys to tune (default: all keys of -KeyPrefix)
    [string]$KeyPrefix = '',                              # e.g. arms. (used when -Keys is empty)
    [Parameter(Mandatory = $true)][string]$OutDir,
    [string]$Ver = '',                                    # staging build to deploy (empty: bench must already run)
    [int]$Rounds = 32, [int]$MaxRounds = 128, [int]$Lanes = 8, [int]$Season = 1,
    [int]$Mask = 816,                                     # brain both sides incl. melee specs (16|32|256|512)
    [double]$AcceptZ = 1.645,                             # one-sided 95%
    [double]$Hours = 4.0,                                 # search budget (validation comes on top)
    [int]$ValRounds = 96, [string[]]$ValOpp = @(),        # ValOpp: "<opponent spec> <mask>", e.g. 'paladin:2 272'
    [int]$ValOppRounds = 64,
    [switch]$SkipValidation,
    [string]$Bench = 'bench', [int]$HoldMin = 35, [int]$JobTimeoutMin = 30,
    [string]$ParamsH = '',                                  # default: ..\src\brain\Params.h next to this script
    [switch]$DryRun
)
$ErrorActionPreference = 'Stop'
# whole pairs of batches only (sides alternate per batch; an unpaired last batch would only cost bench time)
$MaxRounds = [int]([Math]::Ceiling($MaxRounds / (2.0 * $Rounds)) * 2 * $Rounds)
if (-not $ParamsH) { $ParamsH = Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) '..\src\brain\Params.h' }
if ($OutDir -like 'E:\WoW\Server*') { throw 'OutDir must not be inside a server folder (no live config writes)' }
New-Item -ItemType Directory -Force $OutDir | Out-Null
$log = Join-Path $OutDir 'tune.log'
function Say([string]$s) { $l = "$(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') $s"; Add-Content -Path $log -Value $l -Encoding utf8; [Console]::Out.WriteLine($l) }   # not the pipeline: functions return values

# ---------------------------------------------------------------- parameter table (from Params.h)
$defs = [ordered]@{}
foreach ($line in Get-Content $ParamsH) {
    $m = [regex]::Match($line, 'X\(\s*\w+\s*,\s*"([^"]+)"\s*,\s*([-\d.]+)\s*,\s*([-\d.]+)\s*,\s*([-\d.]+)\s*\)')
    if ($m.Success) { $defs[$m.Groups[1].Value] = @{ def = [double]$m.Groups[2].Value; lo = [double]$m.Groups[3].Value; hi = [double]$m.Groups[4].Value } }
}
if (-not $defs.Count) { throw "no X(...) entries in $ParamsH" }
# per-spec defaults S(CLASS, tab, ID, value): the binary's default for -Spec (ID -> key through the X(...) lines)
$idKey = @{}
foreach ($line in Get-Content $ParamsH) { $m = [regex]::Match($line, 'X\(\s*(\w+)\s*,\s*"([^"]+)"'); if ($m.Success) { $idKey[$m.Groups[1].Value] = $m.Groups[2].Value } }
foreach ($line in Get-Content $ParamsH) {
    $m = [regex]::Match($line, '^\s*S\(\s*(\w+)\s*,\s*(\d)\s*,\s*(\w+)\s*,\s*([-\d.]+)\s*\)')
    if (-not $m.Success) { continue }
    $sp = "$($m.Groups[1].Value.ToLower().Replace('_', '')):$($m.Groups[2].Value)"
    $k = $idKey[$m.Groups[3].Value]
    if ($k -and $sp -eq $Spec) { $defs[$k].def = [double]$m.Groups[4].Value }
}
if (-not $Keys.Count) { $Keys = @($defs.Keys | Where-Object { $KeyPrefix -and $_.StartsWith($KeyPrefix) }) }
$Keys = @($Keys | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
foreach ($k in $Keys) { if (-not $defs.Contains($k)) { throw "unknown key $k" } }
function StepOf([string]$k) {
    $d = $defs[$k]
    if ($d.hi - $d.lo -le 1) { return 1 }                       # flag: toggle
    if ($k -match '_ms$') { return [Math]::Max(250, [Math]::Round($d.def * 0.25 / 250) * 250) }
    if ($k -match '_yd$') { return 3 }
    return 10                                                    # HP %, rage, mana %
}
function ItemsOf($set) { (@($set.Keys | Sort-Object | ForEach-Object { "$_=$($set[$_])" }) -join ',') }   # only non-defaults

# ---------------------------------------------------------------- state (resume)
$statePath = Join-Path $OutDir 'state.json'
$state = @{ incumbent = @{}; tried = @{}; spentMin = 0.0; phase = 'search'; history = @() }
if (Test-Path $statePath) {
    $j = Get-Content $statePath -Raw | ConvertFrom-Json
    $state.spentMin = [double]$j.spentMin; $state.phase = $j.phase
    foreach ($p in $j.incumbent.PSObject.Properties) { $state.incumbent[$p.Name] = [double]$p.Value }
    foreach ($p in $j.tried.PSObject.Properties) { $state.tried[$p.Name] = $p.Value }
    $state.history = @($j.history)
    Say "RESUME phase $($state.phase), incumbent: $(ItemsOf $state.incumbent), spent $([Math]::Round($state.spentMin)) min"
}
function Save-State { $state | ConvertTo-Json -Depth 6 | Set-Content $statePath -Encoding utf8 }

# ---------------------------------------------------------------- bench plumbing
$srv = if ($Bench -eq 'bench') { 'E:\WoW\Server\AC-bench' } else { "E:\WoW\Server\AC-$Bench" }
$lock = "E:\WoW\build\$Bench.lock"
$want = "E:\WoW\build\$Bench.want.tuning"
$series = Join-Path $srv 'logs\bench_series.txt'
$script:heldSince = $null
function Wait-Cool { while (Test-Path 'E:\WoW\monitor\PAUSED_HOT.flag') { Start-Sleep 30 } }
function Others-Waiting { @(Get-ChildItem "E:\WoW\build\$Bench.want.*" -ErrorAction SilentlyContinue | Where-Object { $_.FullName -ne $want -and ((Get-Date) - $_.LastWriteTime).TotalHours -lt 3 }).Count -gt 0 }
function Take-Lock([string]$what) {
    if ($DryRun) { $script:heldSince = Get-Date; return }
    Wait-Cool
    while ($true) {
        try {
            $fs = [IO.File]::Open($lock, 'CreateNew', 'Write', 'None'); $w = New-Object IO.StreamWriter($fs)
            $w.WriteLine("tuning $what $(Get-Date -Format s) pid $PID"); $w.Close()
            Remove-Item $want -Force -ErrorAction SilentlyContinue
            $script:heldSince = Get-Date; Say "LOCK taken ($what)"; return
        } catch { if (-not (Test-Path $want)) { Set-Content $want "tuning $(Get-Date -Format s)" }; Start-Sleep 15 }
    }
}
function Drop-Lock {
    if (-not $script:heldSince) { return }
    if (-not $DryRun) { Remove-Item $lock -Force -ErrorAction SilentlyContinue; Say 'LOCK released' }
    $script:heldSince = $null
    # FIFO: let a waiting agent take it before we queue again
    if (-not $DryRun) { $t = Get-Date; while ((Others-Waiting) -and ((Get-Date) - $t).TotalMinutes -lt 5 -and -not (Test-Path $lock)) { Start-Sleep 10 } }
}
function Bench-Proc { Get-Process worldserver -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$srv\*" } }
function Ensure-Bench {
    if ($DryRun) { return }
    Wait-Cool
    if (-not $Ver) { if (-not (Bench-Proc)) { throw 'bench down and no -Ver to deploy' }; return }
    $need = (Get-FileHash "E:\WoW\build\staging\$Ver\worldserver.exe" -Algorithm MD5).Hash
    $have = if (Test-Path "$srv\worldserver.exe") { (Get-FileHash "$srv\worldserver.exe" -Algorithm MD5).Hash } else { '' }
    if ($need -eq $have -and (Bench-Proc)) { return }
    Say "DEPLOY $Ver to $Bench (binary match=$($need -eq $have))"
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File "E:\WoW\scripts\stop_$Bench.ps1" | Out-Null
    $p = Bench-Proc; if ($p) { $p | Stop-Process -Force }   # only the bench's own worldserver (path match)
    Start-Sleep 3
    Copy-Item "E:\WoW\build\staging\$Ver\*" "$srv\" -Force
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File "E:\WoW\scripts\start_$Bench.ps1" | Out-Null
    Start-Sleep 5
    $p = Bench-Proc; if (-not $p) { throw 'bench start failed' }
    $p.PriorityClass = 'BelowNormal'
    Add-Content E:\WoW\build\PROGRESS.md "- $(Get-Date -Format 'yyyy-MM-dd HH:mm') $Bench switched to $Ver (tuning agent, self-tuning loop)"
    Start-Sleep 180
    if (-not (Bench-Proc)) { throw 'bench died during warm-up' }
    Probe-Console
}
# After a fresh start the console sometimes drops commands (smoke 2026-11-16: a job and its resend were both lost, 20 min
# timeout). Probe: a duel command with a bad token only logs "Bench not started (brain params): ... 'tuneprobe'" to
# Server.log and starts nothing. Repeat until it shows up (up to ~5 min).
function Probe-Console {
    $sl = Join-Path $srv 'logs\Server.log'
    for ($i = 0; $i -lt 10; $i++) {
        $n0 = @(Get-Content $sl).Count
        & powershell.exe -NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\ws_console.ps1 'bench duel warrior:0 warrior:0 1 1 0 1 tuneprobe' -ServerDir $srv | Out-Null
        Start-Sleep 30
        if (Get-Content $sl | Select-Object -Skip $n0 | Where-Object { $_ -match "tuneprobe" }) { Say "console ok (probe $($i + 1))"; return }
    }
    throw 'bench console does not answer'
}

# hidden "true" effects for -DryRun: a few keys help when moved up, some when moved down
$dryTruth = @{}
if ($DryRun) { $rnd = New-Object Random 7; foreach ($k in $Keys) { $dryTruth[$k] = ($rnd.NextDouble() - 0.5) * 0.012 } }
function Dry-Result([hashtable]$a, [hashtable]$b, [int]$n) {
    $pa = 0.5
    foreach ($k in $Keys) {
        $va = if ($a.Contains($k)) { $a[$k] } else { $defs[$k].def }
        $vb = if ($b.Contains($k)) { $b[$k] } else { $defs[$k].def }
        $pa += $dryTruth[$k] * ($va - $vb) / (StepOf $k)
    }
    $pa = [Math]::Min(0.95, [Math]::Max(0.05, $pa)); $w = 0; $d = 0
    for ($i = 0; $i -lt $n; $i++) { $x = $script:rng.NextDouble(); if ($x -lt 0.02) { $d++ } elseif ($x -lt 0.02 + $pa * 0.98) { $w++ } }
    @{ w = $w; l = $n - $w - $d; d = $d; line = "dry wins A $w B $($n - $w - $d) draws $d"; min = 4.5 }
}
$script:rng = New-Object Random 11

# one bench job; returns @{w; l; d; line; min} or $null (failed twice)
$evalsCsv = Join-Path $OutDir 'evals.csv'
if (-not (Test-Path $evalsCsv)) { 'time,phase,label,job,wins_a,wins_b,draws,minutes' | Set-Content $evalsCsv -Encoding utf8 }
function Run-Job([string]$label, [string]$job, [hashtable]$dryA, [hashtable]$dryB) {
    for ($try = 0; $try -lt 2; $try++) {
        if (-not $script:heldSince) { Take-Lock $label }
        $t0 = Get-Date
        if ($DryRun) { $r = Dry-Result $dryA $dryB ([int]($job -split ' ')[2]) }
        else {
            try { Ensure-Bench } catch { Say "ERROR deploy: $_"; Drop-Lock; Start-Sleep 60; continue }
            $tmp = Join-Path $env:TEMP "tune_job_$PID.txt"
            Set-Content $tmp $job
            $n0 = @(Get-Content $series -ErrorAction SilentlyContinue).Count
            $p = Start-Process powershell.exe -ArgumentList "-NoProfile -ExecutionPolicy Bypass -File E:\WoW\scripts\bench_series.ps1 -ServerDir $srv -JobsFile $tmp -JobTimeoutMin $JobTimeoutMin" -WindowStyle Hidden -PassThru
            $dead = $false
            while (-not $p.HasExited) {
                Start-Sleep 10
                if (-not (Bench-Proc)) { Start-Sleep 10; if (-not (Bench-Proc)) { $dead = $true; break } }
            }
            if ($dead) {
                # our own runner only: the child bench_series and its children
                Get-CimInstance Win32_Process -Filter "ParentProcessId=$($p.Id)" | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
                Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue
                Say "BENCH DOWN during $label - redeploy and retry"; continue
            }
            $line = Get-Content $series -ErrorAction SilentlyContinue | Select-Object -Skip $n0 | Where-Object { $_ -like "*| $job |*" } | Select-Object -Last 1
            if (-not $line) {
                $line = Get-ChildItem (Join-Path $srv 'logs\bench_series.*.txt') -ErrorAction SilentlyContinue | Where-Object { $_.LastWriteTime -ge $t0 } |
                    ForEach-Object { Get-Content $_.FullName } | Where-Object { $_ -like "*| $job |*" } | Select-Object -Last 1
            }
            $m = [regex]::Match("$line", 'wins A (\d+) B (\d+) draws (\d+)')
            if (-not $m.Success) { Say "NO RESULT for $label ($line)"; continue }
            $r = @{ w = [int]$m.Groups[1].Value; l = [int]$m.Groups[2].Value; d = [int]$m.Groups[3].Value; line = $line; min = ((Get-Date) - $t0).TotalMinutes }
        }
        $state.spentMin += $r.min
        "$(Get-Date -Format s),$($state.phase),$label,`"$job`",$($r.w),$($r.l),$($r.d),$([Math]::Round($r.min, 1))" | Add-Content $evalsCsv -Encoding utf8
        Say "RESULT $label | $job | A $($r.w) B $($r.l) D $($r.d)"
        if ((((Get-Date) - $script:heldSince).TotalMinutes -ge $HoldMin) -and (Others-Waiting)) { Drop-Lock }
        return $r
    }
    return $null
}

function Mirror-Job([hashtable]$a, [hashtable]$b, [int]$n) {
    $job = "$Spec $Spec $n $Season $Mask $Lanes"
    $ia = ItemsOf $a; $ib = ItemsOf $b
    if ($ia) { $job += " pA=$ia" }
    if ($ib) { $job += " pB=$ib" }
    $job
}
# z / Wilson interval of a win share (draws half)
function Score([int]$w, [int]$l, [int]$d) { $n = $w + $l + $d; if (-not $n) { return 0.5 }; ($w + 0.5 * $d) / $n }
function ZOf([int]$w, [int]$l, [int]$d) { $n = $w + $l + $d; if (-not $n) { return 0 }; ((Score $w $l $d) - 0.5) / [Math]::Sqrt(0.25 / $n) }
function Wilson([double]$p, [int]$n, [double]$z = 1.96) {
    if (-not $n) { return @(0, 1) }
    $c = $p + $z * $z / (2 * $n); $s = $z * [Math]::Sqrt($p * (1 - $p) / $n + $z * $z / (4 * $n * $n)); $den = 1 + $z * $z / $n
    @((($c - $s) / $den), (($c + $s) / $den))
}

# ---------------------------------------------------------------- search
function Eval-H2H([hashtable]$cand, [hashtable]$inc, [string]$label) {
    # Batches alternate sides (candidate on A, then on B): the mirror is NOT side-neutral on the main bench (arms1 run
    # 2026-11-16: side A won 122 of 288 rounds over 9 candidate batches, z -2.6), so a decision needs both orientations.
    $W = 0; $L = 0; $D = 0; $b = 0
    while ($W + $L + $D -lt $MaxRounds) {
        $swap = ($b % 2) -eq 1; $b++
        $r = if ($swap) { Run-Job "$label (cand B)" (Mirror-Job $inc $cand $Rounds) $inc $cand } else { Run-Job $label (Mirror-Job $cand $inc $Rounds) $cand $inc }
        if (-not $r) { return @{ ok = $false; w = $W; l = $L; d = $D; why = 'bench failure' } }
        if ($swap) { $W += $r.l; $L += $r.w } else { $W += $r.w; $L += $r.l }
        $D += $r.d
        if ($b % 2) { continue }   # decide only on balanced pairs of batches
        $n = $W + $L + $D; $z = ZOf $W $L $D
        if ((Score $W $L $D) -le 0.5) { return @{ ok = $false; w = $W; l = $L; d = $D; why = 'behind' } }
        if ($n -ge 2 * $Rounds -and $z -ge $AcceptZ) { return @{ ok = $true; w = $W; l = $L; d = $D; why = "z $([Math]::Round($z, 2))" } }
        if (($state.spentMin / 60.0) -ge $Hours) { return @{ ok = $false; w = $W; l = $L; d = $D; why = 'budget' } }
    }
    @{ ok = $false; w = $W; l = $L; d = $D; why = "max rounds, z $([Math]::Round((ZOf $W $L $D), 2))" }
}

if ($state.phase -eq 'search') {
    Say "SEARCH $Spec keys: $($Keys -join ', ') | rounds $Rounds..$MaxRounds | budget $Hours h"
    $improved = $true
    while ($improved -and ($state.spentMin / 60.0) -lt $Hours) {
        $improved = $false
        foreach ($k in $Keys) {
            if (($state.spentMin / 60.0) -ge $Hours) { break }
            $step = StepOf $k
            foreach ($dir in 1, -1) {
                $moved = $false
                while ($true) {
                    $cur = if ($state.incumbent.Contains($k)) { $state.incumbent[$k] } else { $defs[$k].def }
                    $nv = if ($step -eq 1 -and ($defs[$k].hi - $defs[$k].lo) -le 1) { 1 - $cur } else { [Math]::Min($defs[$k].hi, [Math]::Max($defs[$k].lo, $cur + $dir * $step)) }
                    if ($nv -eq $cur) { break }
                    $cand = @{}; foreach ($x in $state.incumbent.Keys) { $cand[$x] = $state.incumbent[$x] }
                    if ($nv -eq $defs[$k].def) { $cand.Remove($k) } else { $cand[$k] = $nv }
                    $tkey = "$(ItemsOf $cand)|vs|$(ItemsOf $state.incumbent)"
                    if ($state.tried.Contains($tkey)) { break }
                    if (($state.spentMin / 60.0) -ge $Hours) { break }
                    $res = Eval-H2H $cand $state.incumbent "$k $cur->$nv"
                    $n = $res.w + $res.l + $res.d; $sc = Score $res.w $res.l $res.d; $ci = Wilson $sc $n
                    $state.tried[$tkey] = $res.ok
                    $state.history += [pscustomobject]@{ key = $k; from = $cur; to = $nv; w = $res.w; l = $res.l; d = $res.d; n = $n; share = [Math]::Round($sc, 3);
                        lo95 = [Math]::Round($ci[0], 3); hi95 = [Math]::Round($ci[1], 3); accepted = $res.ok; why = $res.why }
                    Say "CAND $k $cur->$nv : $($res.w)-$($res.l)-$($res.d) share $([Math]::Round($sc, 3)) [$([Math]::Round($ci[0], 3)), $([Math]::Round($ci[1], 3))] -> $(if ($res.ok) { 'ACCEPT' } else { 'reject' }) ($($res.why))"
                    if (-not $res.ok) { Save-State; break }
                    $state.incumbent = $cand; $moved = $true; $improved = $true
                    Save-State
                    if ($step -eq 1) { break }   # a flag has one move
                }
                if ($moved -or ($step -eq 1)) { break }   # a key improved upward: no need to try downward
            }
        }
    }
    $state.phase = 'validate'; Save-State
    Say "SEARCH DONE: $(ItemsOf $state.incumbent) (spent $([Math]::Round($state.spentMin)) min)"
}

# ---------------------------------------------------------------- validation (fresh rounds)
$val = @()
$valPath = Join-Path $OutDir 'validation.json'
if (Test-Path $valPath) { $val = @((Get-Content $valPath -Raw | ConvertFrom-Json) | ForEach-Object { $_ }) }   # PS 5.1: unroll the array
if ($state.phase -eq 'validate' -and -not $SkipValidation -and $state.incumbent.Count) {
    $fin = $state.incumbent; $none = @{}
    if (-not @($val | Where-Object { $_.kind -eq 'mirror' }).Count) {
        $W = 0; $L = 0; $D = 0
        for ($i = 0; $i -lt [Math]::Ceiling($ValRounds / $Rounds); $i++) {
            # alternate sides (see Eval-H2H)
            if ($i % 2) { $r = Run-Job 'validate mirror defaults A vs final B' (Mirror-Job $none $fin $Rounds) $none $fin; if ($r) { $W += $r.l; $L += $r.w; $D += $r.d } }
            else { $r = Run-Job 'validate mirror final A vs defaults B' (Mirror-Job $fin $none $Rounds) $fin $none; if ($r) { $W += $r.w; $L += $r.l; $D += $r.d } }
        }
        $val += [pscustomobject]@{ kind = 'mirror'; opp = $Spec; fw = $W; fl = $L; fd = $D; dw = 0; dl = 0; dd = 0 }
        $val | ConvertTo-Json -Depth 4 | Set-Content $valPath -Encoding utf8
    }
    foreach ($vo in $ValOpp) {
        $opp, $omask = $vo -split ' '
        if (@($val | Where-Object { $_.kind -eq 'opp' -and $_.opp -eq $vo }).Count) { continue }
        $fw = 0; $fl = 0; $fd = 0; $dw = 0; $dl = 0; $dd = 0
        for ($i = 0; $i -lt [Math]::Ceiling($ValOppRounds / $Rounds); $i++) {
            # interleaved: defaults then final, same matchup / mask
            $r = Run-Job "validate defaults vs $opp" "$Spec $opp $Rounds $Season $omask $Lanes" $none $none
            if ($r) { $dw += $r.w; $dl += $r.l; $dd += $r.d }
            $r = Run-Job "validate final vs $opp" "$Spec $opp $Rounds $Season $omask $Lanes pA=$(ItemsOf $fin)" $fin $none
            if ($r) { $fw += $r.w; $fl += $r.l; $fd += $r.d }
        }
        $val += [pscustomobject]@{ kind = 'opp'; opp = $vo; fw = $fw; fl = $fl; fd = $fd; dw = $dw; dl = $dl; dd = $dd }
        $val | ConvertTo-Json -Depth 4 | Set-Content $valPath -Encoding utf8
    }
    $state.phase = 'done'; Save-State
}
if ($state.phase -eq 'validate' -and -not $state.incumbent.Count) { $state.phase = 'done'; Save-State }   # nothing to validate
if ($script:heldSince) { Drop-Lock }

# ---------------------------------------------------------------- report
$rep = New-Object System.Collections.Generic.List[string]
$rep.Add("# Brain tuning report: $Spec ($(Get-Date -Format 'yyyy-MM-dd HH:mm'))")
$rep.Add('')
$rep.Add("Search: mirror brain vs brain, candidate vs incumbent with sides alternated per batch, $Rounds-round batches up to $MaxRounds, accept at one-sided z >= $AcceptZ. Bench time $([Math]::Round($state.spentMin / 60, 1)) h.$(if ($DryRun) { ' **DRY RUN (simulated results)**' })")
$rep.Add('')
$rep.Add('| key | default | final |')
$rep.Add('|---|---|---|')
foreach ($k in $Keys) { $f = if ($state.incumbent.Contains($k)) { $state.incumbent[$k] } else { $defs[$k].def }; $rep.Add("| $k | $($defs[$k].def) | $f$(if ($f -ne $defs[$k].def) { ' **changed**' }) |") }
$rep.Add('')
$rep.Add('## Every candidate')
$rep.Add('')
$rep.Add('| key | move | A-B-draw | share (cand) | 95% CI | decision |')
$rep.Add('|---|---|---|---|---|---|')
foreach ($h in $state.history) { $rep.Add("| $($h.key) | $($h.from) -> $($h.to) | $($h.w)-$($h.l)-$($h.d) | $($h.share) | $($h.lo95)-$($h.hi95) | $(if ($h.accepted) { 'accepted' } else { 'rejected' }) ($($h.why)) |") }
if ($val.Count) {
    $rep.Add('')
    $rep.Add('## Validation (fresh rounds, final numbers vs defaults)')
    $rep.Add('')
    $rep.Add('| matchup | final W-L-D | defaults W-L-D | win share final | win share defaults | gain | 95% CI of gain |')
    $rep.Add('|---|---|---|---|---|---|---|')
    foreach ($v in $val) {
        $nf = $v.fw + $v.fl + $v.fd; $sf = Score $v.fw $v.fl $v.fd
        if ($v.kind -eq 'mirror') {
            $ci = Wilson $sf $nf
            $rep.Add("| mirror head-to-head (final vs defaults, sides alternated) | $($v.fw)-$($v.fl)-$($v.fd) | (same duels) | $([Math]::Round($sf, 3)) | 0.5 | $([Math]::Round($sf - 0.5, 3)) | $([Math]::Round($ci[0] - 0.5, 3)) .. $([Math]::Round($ci[1] - 0.5, 3)) |")
        } else {
            $nd = $v.dw + $v.dl + $v.dd; $sd = Score $v.dw $v.dl $v.dd
            $se = [Math]::Sqrt([Math]::Max($sf * (1 - $sf), 0.01) / [Math]::Max($nf, 1) + [Math]::Max($sd * (1 - $sd), 0.01) / [Math]::Max($nd, 1))
            $g = $sf - $sd
            $rep.Add("| vs $($v.opp) | $($v.fw)-$($v.fl)-$($v.fd) | $($v.dw)-$($v.dl)-$($v.dd) | $([Math]::Round($sf, 3)) | $([Math]::Round($sd, 3)) | $([Math]::Round($g, 3)) | $([Math]::Round($g - 1.96 * $se, 3)) .. $([Math]::Round($g + 1.96 * $se, 3)) |")
        }
    }
}
$rep | Set-Content (Join-Path $OutDir 'report.md') -Encoding utf8
$items = @($state.incumbent.Keys | Sort-Object | ForEach-Object { "$Spec/$_=$($state.incumbent[$_])" }) -join ', '
# recommend only what the fresh validation backs: mirror gain > 0 with its 95% interval not below -0.02, and no
# validation opponent whose point estimate drops by more than 5 points
$verdict = 'recommended'
$vm = @($val | Where-Object { $_.kind -eq 'mirror' })
if (-not $state.incumbent.Count) { $verdict = 'nothing to change' }
elseif (-not $vm.Count) { $verdict = 'NOT validated' }
else {
    $nf = $vm[0].fw + $vm[0].fl + $vm[0].fd; $sf = Score $vm[0].fw $vm[0].fl $vm[0].fd; $ci = Wilson $sf $nf
    if ($sf -le 0.5 -or $ci[0] -lt 0.48) { $verdict = "NOT recommended (validation mirror share $([Math]::Round($sf, 3)), 95% CI from $([Math]::Round($ci[0], 3)))" }
    foreach ($v in @($val | Where-Object { $_.kind -eq 'opp' })) {
        if ((Score $v.fw $v.fl $v.fd) - (Score $v.dw $v.dl $v.dd) -lt -0.05) { $verdict = "NOT recommended (worse vs $($v.opp))" }
    }
}
Add-Content (Join-Path $OutDir 'report.md') "`r`n**Verdict: $verdict.** Items: ``$items``" -Encoding utf8
@(
    "# Suggested change (review by hand; the tuning loop never writes live config). Spec $Spec, $(Get-Date -Format s).",
    "# Verdict: $verdict. Merge with other specs' items into one BotTactics.Brain.Params line.",
    '--- mod_bot_tactics.conf',
    '+++ mod_bot_tactics.conf',
    '-BotTactics.Brain.Params = ""',
    "+BotTactics.Brain.Params = `"$items`""
) | Set-Content (Join-Path $OutDir 'suggested_config.diff') -Encoding utf8
Say "DONE report $(Join-Path $OutDir 'report.md')"
