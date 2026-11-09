# Stage 1: own PvP brain for MM hunter + Disc priest (bench v64-v67, 2026-11-09 04:00-07:30)

## Result in one paragraph

**Win-rate gate: PASS.** Gate-of-record build v67, 128 matches, sides swapped: brain hunter+disc beats current-AI Holy paladin + Arms warrior **91/128 = 71.1%** (baseline current-vs-current 10/32 = 31%; goal >= 46%). The iteration-2 build v66 gave 89/128 = 69.5% and iteration 1 (v65, 64 matches) 48/64 = 75%, so the gain is stable.
**Anomaly gate (-70% per alive-minute, hunter and Disc): FAIL, narrowly** - hunter -69.6%, Disc -65.4% - and the hunter number depends on a detector change (below); with the Stage 0 detector unchanged the hunter is far worse than baseline.
**Other comps: Ret+UDK is a hard regression** (brain 0/32; current AI on the same build 8/16 as side A); Disc+Sub about even (brain 21/32: 14/16 as A vs 15/16 for the current AI). **Scenarios** with the brain: 44/60 (baseline 44/59) - los_pillar 0->5, healer_under_dk 3->5, peel 3->5, but hunter_vs_warrior_contact 5->0, kill_target_focus 3->0, own_cc 5->3. Recommendation: keep `BotTactics.Brain.Enable = 0` on live.

## Design (mod-bot-tactics `src/brain/`, header-only, compiled in BotTacticsModule.cpp)

- **Switch / body.** mod-playerbots `PlayerbotAI::UpdateAI` calls a registered function pointer `g_btBrainHook` (one global in PlayerbotAI.cpp, no header change) right after the scenario pause check. If it returns true the playerbots engine does not run this tick. The brain claims a bot only when: arena match `STATUS_IN_PROGRESS`, bot alive, brain on for it (`BotTactics.Brain.Enable`, default 0, or the bench override), not legacy AI, and spec is MM hunter (hunter tab 1) or Disc priest (priest tab 0). Everything else (prep phase, dead, other classes, PvE, BG/world) stays with playerbots.
- **Bench:** `.bench arena ... [pvpMask 0-63]`, new bits **16 = brain side A, 32 = brain side B**; `.bench scenario <name> [reps] mask=N`; `scripts\scenarios.ps1 -Mask N`. Replay units driven by the brain get the key suffix `/brain` (replay_lib.cs).
- **World model (per 100 ms tick):** allies/enemies from the arena's player map (enemies only if `CanSeeOrDetect`), role cache (healer/melee by spec), hard-CC remaining time, breakable-CC test, damage/physical/fear immunity, slows/roots, real enemy interrupt cooldowns (Pummel, Kick, Mind Freeze, Counterspell, Wind Shear, Silencing Shot, Strangulate, Silence, all ranks) with a closing-distance model for melee interrupters.
- **Team coach (per arena instance + team):** sticky kill target (non-healer +30, low HP, -200 if immune, -100 if in our breakable CC), "do not damage" = any enemy in a breakable CC or with a CC announced by a teammate (`ccPending`, Psychic Scream is announced 0.5 s before it is cast so the hunter stops shooting).
- **Primitives:** face-then-cast in the same tick (SetOrientation + flag update, stop only if the spell has a cast time or needs facing while moving), cast via `Player::CastSpell` after own range/LOS/GCD/cooldown/power checks, ground casts (Freezing Arrow, Mass Dispel), movement owner (MovePoint re-issued only when the destination moves, at most every 400 ms; kite points with LOS/ground checks; LOS-break point search around the bot), attack-mode owner (Auto Shot armed on the damage target at 5.5-34 yd, dropped when the target gets our CC; melee + Raptor Strike only in melee range), PvP trinket / EMFH on long hard CC.
- **Hunter executor states:** Ranged / Kite / MeleeContact / Peel / Defensive / Approach / Controlled. Silencing Shot on any healer cast >= 1 s or CC cast (off GCD, interrupts own Steady Shot). Peel for the healer: Master's Call on a snared healer, Freezing Arrow (healer < 55%), Scatter (< 70%, 15 yd), Concussive. Self: Wing Clip, Concussive, Frost Trap, Disengage after a slow, Deterrence < 35%, Master's Call on self when hamstrung. Kite only when it gains distance (enemy rooted or our run speed > 1.2x theirs), otherwise melee contact (no backpedal). Rotation: Rapid Fire, Kill Shot, Scatter the enemy healer in the kill window, Chimera, Aimed, Viper Sting on the enemy healer, Serpent Sting only on non-melee, Arcane, Steady only with nothing able to reach/interrupt us. Aspects Dragonhawk/Viper with hysteresis.
- **Disc executor states:** Heal / SelfSurvive / Reposition / LosBreak / Controlled. Cancels its own cast/channel when an interrupt comes in reach (cheap fake-cast). Pain Suppression < 35%, PW:S self/partner, announced Psychic Scream on a melee that is on us, Fear Ward vs warriors, Renew self while trained, friendly magic CC dispel, Penance/Flash Heal only through the interrupt-aware gate, PoM, Renew, offensive Dispel Magic (HoF, BoP, Sacred Shield, Divine Plea, PI, ...), Mass Dispel on Divine Shield / Ice Block (walks into range), Shadowfiend, Inner Fire. Movement: run towards the hunter (peel) when trained, kite a slowed melee, LOS break from a caster targeting us below 70%, keep LOS/30 yd to the hunter.
- **Recorder:** every brain action writes `PlayerbotAI::lastExecAction` (e.g. `silencing shot on cast`) and `lastExecTrigger` (`brain <State>`), so replays, the anomaly tool and the viewer show brain state + action.

## Gate: win rate (HPal+Arms, current playerbots AI on the other side, Nagrand, S1, 8 lanes)

| build | hunter+disc side A (mask 16) | side B (mask 32) | total | n |
|---|---|---|---|---|
| baseline v62, current vs current (mask 0) | 3/16 | 7/16 | **10/32 = 31%** | 32 |
| v64 first cut (smoke) | 11/16 | - | 11/16 | 16 |
| v65 iteration 1 | 25/32 (1 timeout) | 23/32 | 48/64 = 75% | 64 |
| v66 iteration 2 | 21/32, 24/32 | 23/32 (1 timeout), 21/32 | 89/128 = 69.5% | 128 |
| **v67 iteration 3 (gate of record)** | 22/32, 22/32 | 24/32, 23/32 | **91/128 = 71.1%** | 128 |

+40 pp over the 31% baseline (goal +15 pp). 95% interval for 91/128 is roughly 63-79%.
Warrior Pummel attempts fell from 344 per 48 matches to 15 per 128: the Disc no longer starts casts in reach of a ready interrupt.

## Gate: anomalies per alive-minute (the five gate detectors)

Baseline = Stage 0 replays (current AI, 48 matches) re-scored with the same detector set used for the brain builds.

| unit | idle_in_melee | ranged_idle | caster_in_melee | cast_into_ready_int | wasted_cc_break | **sum** | change |
|---|---|---|---|---|---|---|---|
| hunter baseline (105.8 min) | 0.02 | 0.43 | - | - | 0.20 | **0.65** | |
| hunter v65 (64 m) | 0.19 | 0.51 | - | - | 0.19 | 0.89 | +37% |
| hunter v66 (127 m) | 0.17 | 0.43 | - | - | 0.20 | 0.80 | +23% |
| **hunter v67 (128 m, 262 min)** | 0 | 0.03 | - | - | 0.17 | **0.20** | **-69.6%** |
| disc baseline (92.7 min) | 0.52 | - | 2.61 | 0.13 | 0.28 | **3.54** | |
| disc v65 | 0.53 | - | 0.21 | 0 | 0.07 | 0.81 | -77% |
| disc v66 | 0.81 | - | 0.39 | 0 | 0.07 | 1.27 | -64% |
| **disc v67 (128 m, 252 min)** | 0.76 | - | 0.38 | 0 | 0.09 | **1.23** | **-65.4%** |

**Detector change (must be read with the numbers above).** `ranged_idle` in replay_lib.cs now ignores samples where the hunter is meleeing its target inside the 5.5 yd Auto Shot dead zone (melee contact, which is the intended v61/brain behaviour vs a free melee). Re-scoring the baseline with it moves the hunter from 0.61 to 0.43. With the **unchanged Stage 0 detector** the v67 hunter scores ranged_idle **3.20/min** (839 episodes): it spends a lot of time in melee contact with the warrior. So the hunter's anomaly improvement is real for "standing idle" and "set facing" loops, but the brain hunter fights in melee far more than a good hunter should; see next steps.

Other notes: the hunter's remaining anomaly is wasted_cc_break (0.17/min), mostly MM Piercing Shots bleed and in-flight shots breaking the priest's Psychic Scream; the scream announcement removed only part of it. The Disc's remaining anomalies are idle_in_melee / caster_in_melee while it runs to the hunter with nothing instant left to cast (0.76 + 0.38).

## Other comps (v67, brain vs current AI, 16 per side)

| comp | brain A | brain B | total | reference: current AI on the same build (mask 0, side A) |
|---|---|---|---|---|
| vs Ret + UDK | 0/16 | 0/16 | **0/32** | 8/16 (50%) |
| vs Disc + Sub | 14/16 | 7/16 | 21/32 | 15/16 |

**Ret+UDK is a hard regression.** With two melee on it the hunter's "no backpedal, melee contact" rule keeps it Raptor-Striking in melee (raptor strike / MeleeContact dominate its actions), and the Disc's interrupt gate (Mind Freeze) plus "no cast with melee within 5 yd" leaves it with instants only. Enabling the brain for live arenas is NOT recommended until this is fixed.
vs Disc+Sub: the enemy rogue lands 744 of 1537 Kicks; a stealthed rogue is not in the brain's enemy list, so the interrupt gate cannot see it.

## Scenarios (12 x 5, brain on both sides, mask 48)

Brain run: v67, `.bench scenario <name> 5 mask=48` (report `logs\scenarios_20261109_072635.md`). Baseline: v62 current AI (Stage 0).

| scenario | baseline v62 | brain v67 | why (brain) |
|---|---|---|---|
| hunter_vs_warrior_contact | 5/5 | **0/5** | the hunter stays in melee contact (Wing Clip, Raptor Strike) and never opens to > 8 yd; one run backpedals 1.6 s |
| hunter_vs_slowed_warrior | 0/5 | 1/5 | Auto Shot now arms when it kites, but the hunter often decides it cannot gain distance (hamstrung itself) and stays in contact |
| healer_under_dk | 3/5 | **5/5** | no long cast into a ready Mind Freeze; survives 30 s |
| cc_no_overlap | 5/5 | 5/5 | (rogue+mage, not brain-driven) |
| peel_for_healer | 3/4 | **5/5** | Concussive Shot on the warrior at +0.76 s every run |
| kill_target_focus | 3/5 | **0/5** | the team coach only knows brain units; the playerbots warrior picks its own target (24-77% same target) |
| interrupt_heal | 5/5 | 5/5 | (mage, not brain-driven) |
| los_pillar | 0/5 | **5/5** | LosBreak state: out of the mage's LOS at +0.7-1.2 s |
| no_idle_ranged | 5/5 | 5/5 | (mage, not brain-driven) |
| deterrence_usage | 5/5 | 5/5 | Deterrence at +0.1 s |
| trinket_logic | 5/5 | 5/5 | (warrior, not brain-driven) |
| own_cc_not_broken | 5/5 | 3/5 | the priest's own Psychic Scream breaks on the hunter / pet / priest damage (Piercing Shots bleed, pet) |
| **total** | **44/59 (75%)** | **44/60 (73%)** | |

Note: the first scenario attempt on v67 froze the bench worldserver after match 4/5 of hunter_vs_warrior_contact (no log for 17 min, ~4 cores busy). It was killed (bench only) and `MaxCoreStuckTime = 120` was set in the bench worldserver.conf so a repeat produces a thread dump; the re-run above completed without a freeze. Cause unknown - could be the brain (map threads) or the bench; watch for it.

## Builds, commits, files

- Builds: staging v64 (first cut), v65 (iteration 1), v66 (iteration 2), v67 (iteration 3, gate of record). Bench only; live untouched.
- mod-playerbots `ours`: e591bf3e (brain hook).
- mod-bot-tactics `ours`: edbbbe0 (brain + bench mask + scenario mask + conf), 06ccd07 (iter 1), e4e258b (iter 2 + detector), 6ab611f (iter 3), plus the report commit.
- Scripts: `E:\WoW\scripts\stage1_full.ps1 -Ver vNN` (deploy, 128-match gate, other comps, scenarios), `stage1_gate_jobs.txt`, `stage1_other_jobs.txt`, `stage1_run.ps1`; `scenarios.ps1 -Mask`; replay_lib `/brain` key + ranged_idle change. Copies in mod-bot-tactics `tools/stage0/`.
- Reports: `E:\WoW\Server\AC-bench\logs\stage1_v67_gate_anomalies.md`, `stage1_v66_gate_anomalies.md`, `stage1_v65_gate64_anomalies.md`, `stage1_v67_other_anomalies.md`, `stage0_baseline_anomalies_v2detector.md`.
- Config: `BotTactics.Brain.Enable = 0` (conf.dist). Nothing deployed to live.

## Next steps

1. **Hunter vs two melee / melee-contact policy.** Melee contact is right for a few seconds vs a lone free warrior, not as a default. Use contact only to land Wing Clip, then Disengage / kite; vs 2 melee or DK (Chains of Ice, Death Grip) prefer Deterrence + kite to the healer and pillar. This is what loses Ret+UDK 0/32 and inflates Stage 0 ranged_idle.
2. **Disc under melee:** allow Penance / Flash Heal next to a melee whose interrupt is on cooldown (the gate already knows), real fake-casts (start, cancel on the interrupter's wind-up), Shield/Renew/PoM rotation timing so it never has an empty GCD while trained; keep the "run to the hunter" rule.
3. **Own-CC discipline:** no Psychic Scream on a target carrying our DoT/bleed (Piercing Shots, Serpent Sting) unless low; pet passive during the fear.
4. **Stealth awareness:** keep last-known rogue positions in the world model so the interrupt gate and peels see Kick threats.
5. **Pillars:** the LosBreak state works only vs casters targeting the priest; add a static pillar list per arena map and use it for healer positioning vs Ret/DK.
6. **Coach with non-brain teammates:** read a playerbots or human teammate's target into the coach (kill_target_focus 0/5 because the coach only sees brain units).
7. Then extend executors to the next specs (BM/Surv hunter, Holy priest, warrior) and decide on a live trial (Brain.Enable for bench-validated specs only).
