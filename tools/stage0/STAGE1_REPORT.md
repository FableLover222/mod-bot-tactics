# Stage 1: own PvP brain for MM hunter + Disc priest (bench v64-v67, 2026-11-09 04:00-07:30)

## Result in one paragraph

**Update after rounds 4-5 (latest first).** Recommended build: **v74** (bench only; live untouched, `BotTactics.Brain.Enable = 0`). On mixed maps (na/bem/rol) the brain hunter+disc beats current-AI HPal+Arms **123/128 = 96%** (per map 45/47, 31/31, 47/47). With the enemies forced onto the hunter it is still **31/32**. Ret+UDK **11/32** (15/32 when they focus the hunter), Disc+Sub 30/32, scenarios **55/60**. The hunter spends 10% of its alive time in melee reach (current AI 29-40%) and deals 34k dmg/min while moving (current AI 12-22k). The Disc plays pillars (proactive + pillar-to-pillar when trained) and deals about 14k dmg/min when safe. Anomaly target (-70%, Stage 0 detector) **not met**: hunter -35%, Disc -64%. v75 fixes the last scenario backpedals (contact 5/5) but loses damage in matches (HPal+Arms 86%) - not recommended. The warrior is not bugged; its Mortal Strike rate is low (~1.5/min, half rank 1), which is a playerbots Arms issue. Details: Round 5 and Round 4 sections below; the original Stage 1 paragraph follows.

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

## Round 4 (owner-approved fix round, v68-v72, 2026-11-09 11:50-15:40)

Rules: bench only, 2 rounds (round 1 = v68 + crash fix v69, round 2 = v70), plus two small follow-ups asked for during the round: the owner's "always-mobile hunter" model (folded into v70) and the coordinator's MM duel-guide items (v71) + a backpedal fix (v72). **v72 is the build of record for this round** (full measurement); v70 was also fully measured.

### What changed
- **Hunter = always mobile (owner's model).** Kiting is the default whenever an enemy melee is within 8 yd or a free (unslowed) melee is running at us from <= 13 yd. Instants go out on the move (Kill Shot, Chimera, Aimed, Arcane, Serpent/Viper Sting, Concussive, Silencing, Scatter): `Cast()` turns to a target behind us for one tick, then the kite resumes. The hunter stands only once the gap is open (>= 10 yd and the melee slowed/CC'd, or >= 14 yd) - that is when Auto Shot and Steady fire. Melee contact is a tool, not a state: Wing Clip (no cooldown) when the melee arrives unslowed, Frost Trap at our feet, Disengage once it is slowed (or vs 2 melee), Master's Call when we are slowed/rooted. The MeleeContact state is used only while rooted. Two melee: Scatter, then Freezing Arrow on the second one. Deterrence early (< 70%) vs 2 melee or a DK.
- **Guide items (video-hunter-duels-notes.md):** pre-Deterrence when a gap-closer is about to land (warrior 8-25 yd with Intercept ready, DK <= 30 yd with Death Grip ready); Rapid Fire early whenever we have space; Readiness only when Deterrence, Disengage and Scatter are all on cooldown.
- **Disc under melee:** Penance / Flash Heal are allowed next to a melee whose interrupt is on cooldown (the gate checks only interrupt readiness now); **fake cast**: when an interrupter is in reach (warrior on us, DK with Mind Freeze) the priest baits it with Mind Blast (a kick on a shadow spell locks only Shadow), then heals in the window; while trained the GCD is never left empty (Renew self, Penance/Flash self, Mind Blast filler).
- **Own CC:** no Psychic Scream on a unit carrying a DoT/bleed (Piercing Shots, Serpent Sting) unless the priest is < 40%; hunter pet goes passive while any enemy is in our CC (or a Scream is announced); any pet/guardian (Shadowfiend) hitting a CC'd unit is pulled off.
- **Stealth:** last-known position of every enemy is kept per team; a stealthed rogue/druid stays an interrupt threat around that spot for up to 10 s (Kick cooldown read the same way as for visible units).
- **Team focus:** the coach gives +80 to the target of any teammate the brain does not drive (playerbots class logic or a human).
- **Fixes:** v68 crashed the bench (`HunterTick` Kite state kept from an earlier tick with no melee -> null deref) - fixed in v69. v70 replays: the new recorder damage field `dd` collided with the existing dead flag `dd` - replay_lib now treats `dd` as dead only on lines without a position, and the field is `dmg` from v71 on. v70 showed backpedals (a kite spline left running while the hunter turned to the target for Auto Shot) - fixed in v72 (the spline is stopped before facing; Auto Shot is armed only at a stop).

### Round 4 gate (v72 = build of record; v70 for comparison)

| gate item | target | v67 (end of Stage 1) | v70 | **v72** | verdict |
|---|---|---|---|---|---|
| HPal+Arms win rate, 128 matches | >= 65% | 91/128 = 71.1% | 121/128 = 94.5% | **123/128 = 96.1%** (A 30/32, 29/32; B 32/32, 32/32) | PASS |
| Ret+UDK, 32 matches | >= 8/32 | 0/32 | 14/32 (A 5, B 9) | **18/32** (A 8/16, B 10/16) | PASS |
| Anomalies -70% (Stage 0 detector unchanged), hunter | <= 0.25/min | 0.20 + 3.20 = 3.37 | 0.54 (-35%) | **0.61 (-27%)** | FAIL |
| same, Disc | <= 1.06/min | 1.23 | 0.75 (-79%) | **0.88 (-75%)** | PASS |
| Scenarios | >= 50/60 | 44/60 | 53/60 | v70: 53/60; v72 run incomplete (bench freezes; contact 1/5, slowed 5/5 with lanes=1) | PASS on v70 (and v74: 55/60) |

Reference on the same builds (current AI, mask 0, hunter+disc side A vs HPal+Arms): v70 9/16, v72 10/16. Disc+Sub: v70 32/32, v72 31/32 (side A 15/16 with one unscored, side B 16/16).

### Anomalies per alive-minute (5 gate detectors), baseline = Stage 0 replays (current AI, 48 matches)

| unit | detector | idle_in_melee | ranged_idle | caster_in_melee | cast_into_ready_int | wasted_cc_break | sum | change |
|---|---|---|---|---|---|---|---|---|
| hunter baseline | Stage 0 | 0.02 | 0.61 | - | - | 0.20 | 0.83 | |
| hunter v70 (168 min) | Stage 0 | 0.15 | 0.37 | - | - | 0.02 | 0.54 | -35% |
| **hunter v72 (174 min)** | **Stage 0** | 0.11 | 0.47 | - | - | 0.03 | **0.61** | **-27%** |
| hunter v72 | v2 (melee-contact exemption) | 0.11 | 0.31 | - | - | 0.03 | 0.45 | -31% (baseline v2 0.65) |
| disc baseline | both | 0.52 | - | 2.61 | 0.13 | 0.28 | 3.54 | |
| disc v70 (158 min) | both | 0.28 | - | 0.42 | 0 | 0.05 | 0.75 | -79% |
| **disc v72 (168 min)** | both | 0.33 | - | 0.47 | 0 | 0.08 | **0.88** | **-75%** |

Why the hunter misses: `ranged_idle` (Stage 0) counts every >= 2 s stretch with the target in range and no Auto Shot armed / cast / successful spell. A kiting hunter with all instants on cooldown or GCD is "idle" by that definition, and since v72 Auto Shot is no longer armed during the run (arming it turned the bot backwards). `wasted_cc_break` fell from 0.20 to 0.03 (DoT-aware Scream + pets off our CC), and the old melee-contact idling (3.20/min in v67) is gone.

### Hunter mobility (owner's request; `scripts\hunter_mobility.ps1`, HPal+Arms)

| | current AI (Stage 0 v62, 64 m) | current AI (v70 build, mask 0, 16 m) | brain v67 (128 m) | brain v70 (127 m) | **brain v72 (128 m)** |
|---|---|---|---|---|---|
| alive time within 8 yd of an enemy melee | 32.3% | 39.9% | 44.1% | 16.6% | **15.2%** |
| alive time moving | 14.8% | 21.7% | 17.8% | 38.0% | **37.0%** |
| damage per minute while moving | n/a (no damage field) | 22.5k | n/a | 39.9k | **36.4k** |
| damage per minute while standing | n/a | 57.0k | n/a | 57.2k | **54.2k** |

Both owner metrics improve: time in melee reach drops from about 40% to about 15%, and damage while moving goes from 22.5k to about 36k per minute, so the hunter keeps shooting while it runs.

### Scenarios v72 (12 x 5, mask 48)

v70 (full, 4 lanes): contact 2/5, slowed 2/5 (backpedals), healer_under_dk 5/5, cc_no_overlap 5/5, peel 5/5, **kill_target_focus 5/5** (coach follows the playerbots warrior), interrupt_heal 5/5, los_pillar 4/5, no_idle 5/5, deterrence 5/5, trinket 5/5, **own_cc 5/5** -> **53/60**. v72: the 4-lane run froze the bench twice (see note); with lanes=1 only contact (1/5, still backpedals - fixed later in v75) and slowed (5/5) completed before the bench was stopped for the owner.

### Bench stability note
The bench worldserver froze in `hunter_vs_warrior_contact` right after rep 4 of 5 three times (v67 06:49, v72 15:08 and 15:23), plus once at 12:50. The 15:23 dump has the world thread spinning in `LFGMgr::GetDungeon` -> `std::map<ObjectGuid, LfgGroupData>::operator[]` (corrupted tree) from `HandleMoveWorldportAck`, the same family as below. The 12:50 freeze-detector dump shows the hung map thread in `GroupMgr::RemoveGroup` (std::map erase) under `Battleground::RemovePlayerAtLeave` <- playerbots `BGStatusAction::LeaveBG`. Bots in 4 scenario lanes leave their arenas in the same tick and disband groups from different map threads: a data race in the group store, not brain code (the brain is not on that stack). The v72 scenarios were re-run with `lanes=1` (new `scenarios.ps1 -Lanes`) to avoid it. Fix later: serialise LeaveBG / group disband (world thread) or stagger the scenario lanes.

## Round 5 (owner feedback after watching 5 bench fights; v73-v75, 2026-11-09 15:40-19:00)

Build of record: **v74** (fully measured on mixed maps). v73 = the round's features (measurement aborted, see bench notes); v75 = a kiting hysteresis fix, checked with a targeted run (below). Maps: `any` = random of Nagrand (na), Blade's Edge (bem), Ruins of Lordaeron (rol).

### What changed
- **Disc pillar play.** A spot score: LOS and <= 28 yd to the hunter, out of the enemy casters' and the enemy healer's LOS, out of melee reach, and a short walk. It samples 4 / 8 / 12 yd rings with LOS checks. When the team is safe (no one below 60%, no melee within 12 yd), the priest moves to a clearly better spot, re-evaluated every 2 s. When trained it goes pillar to pillar: it keeps the hunter in LOS, drags the melee out of its healer's LOS, and only takes spots that gain distance; if the hunter is far it runs to him. Measured on v74 gate replays: 634 proactive pillar repositions and 1,647 pillar-to-pillar kite moves in 125 matches.
- **Disc damage when safe.** Healing always runs first. With nobody below 60%, no melee within 8 yd and mana above 30%:
  - SW:P on enemies. On a melee only when Scream is more than 8 s from ready, or it is the last enemy, because a DoT breaks the fear.
  - Mind Blast, then Smite, on the kill target. Smite only with the team above 75% and standing.
  - The last enemy gets dotted and nuked.
  - In 125 gate matches: SW:P 222, Mind Blast 207 (plus 147 bait casts), Smite 169. Priest damage per minute went from about 6-12k (v72) to about 14k (v74).
- **Focus-the-hunter test.** Bench pvp mask 64 (side A) / 128 (side B) sets that side's playerbots arena kill-target mode to 3, "DPS first": a playerbots .cpp-only change in ArenaKillTargetValue plus a per-bot override in mod-bot-tactics. Check on v74 replays: in mask-96 matches the enemy warrior targets the hunter in most samples (e.g. 272 of 274).
- **Backpedal, second fix (v74).** While kiting, Auto Shot and the attack victim are dropped, because they keep the bot turned to the target on a running spline. StopMove now always stops the spline.
- **Kite hysteresis (v75).** Once kiting, the chasing melee counts as "on us" out to 12 yd, and running/standing has a 9.5/10.5 yd band. v74 still flapped Kite/Ranged at the 8 yd edge, re-arming Auto Shot every tick, so it never fired and the bot backpedalled.

### Results v74 (brain hunter+disc vs current AI, any map)

| comp | brain A | brain B | total | per map (all v74 replays of that comp) |
|---|---|---|---|---|
| HPal+Arms (gate, 128) | 30/32, 32/32 | 31/32, 30/32 | **123/128 = 96.1%** | na 45/47, bem 31/31, rol 47/47 |
| Ret+UDK (32) | 3/16 | 8/16 | **11/32** (v72 on Nagrand: 18/32) | na 3/10, bem 4/11, rol 4/11 |
| Disc+Sub (32) | 16/16 | 14/16 | 30/32 | na 14/15, bem 8/9, rol 8/8 |
| HPal+Arms, enemies focus the hunter (32) | 15/16 | 16/16 | **31/32** | na 11/12, bem 10/10, rol 10/10 |
| Ret+UDK, enemies focus the hunter (32) | 9/16 | 6/16 | **15/32** | na 6/10, bem 4/12, rol 5/10 |
| reference: current AI hunter+disc vs HPal+Arms (mask 0, A) | 4/15 scored | | | bem 3/3, na 0/3, rol 0/8 |

Ret+UDK passes the round-4 floor (>= 8/32) but is lower than v72 on Nagrand only (18/32). Part of that is the map mix, and part is the extra priest movement and damage; it stays the weak matchup.

### Anomalies v74 gate (125 replays), per alive-minute

| unit | detector | idle_in_melee | ranged_idle | caster_in_melee | cast_into_int | wasted_cc_break | sum | vs baseline |
|---|---|---|---|---|---|---|---|---|
| hunter | Stage 0 | 0.11 | 0.39 | - | - | 0.04 | 0.54 | -35% (0.83) |
| hunter | v2 | 0.11 | 0.31 | - | - | 0.04 | 0.46 | -29% (0.65) |
| disc | both | 0.51 | - | 0.65 | 0.01 | 0.11 | 1.28 | -64% (3.54); v72 was 0.88 (-75%) |

The Disc's anomaly rate rose against v72 (0.88 -> 1.28) as it moves more (pillars) and casts damage. Most of it is caster_in_melee and idle_in_melee while running pillar to pillar from a melee. The -70% anomaly target is not met for either unit in this round.

### Hunter mobility (owner metrics)

| group | within 8 yd of enemy melee | moving | dmg/min moving | dmg/min standing |
|---|---|---|---|---|
| current AI, any map (mask 0, 15 m) | 28.9% | 21.3% | 11.8k | 30.9k |
| brain v74, HPal+Arms gate (125 m) | **10.0%** | 33.5% | **33.8k** | 54.3k |
| brain v74, HPal+Arms, enemies focus hunter (32 m) | 14.7% | 34.2% | 31.4k | 43.9k |
| brain v74, Ret+UDK (32 m) | 24.0% | 51.2% | 19.2k | 33.5k |
| brain v74, Ret+UDK, enemies focus hunter (32 m) | 22.6% | 47.1% | 20.2k | 29.1k |

Under pressure (enemies forced onto the hunter), HPal+Arms still wins 31/32: the hunter stays within 8 yd of a melee only 14.7% of the time and keeps 31k damage per minute while moving. Against Ret+DK focusing him it is 15/32, in melee reach 22.6% of the time, with about 20k damage per minute while moving.

### Scenarios v74 (12 x 5, mask 48, lanes=1): **55/60**
contact 3/5 and slowed_warrior 4/5 (backpedals 4-6 s from the 8 yd Kite/Ranged flapping, fixed in v75), healer_under_dk 5/5, cc_no_overlap 5/5, peel 5/5, kill_target_focus 4/5 (one run 57%), interrupt_heal 5/5, los_pillar 5/5, no_idle_ranged 5/5, deterrence 5/5, trinket 5/5, own_cc 4/5 (one fear break by the hunter).

### v75 check (kite hysteresis)
Scenarios (lanes=1): hunter_vs_warrior_contact **5/5**, hunter_vs_slowed_warrior **5/5**, deterrence_usage 5/5, peel_for_healer 5/5. The backpedals are gone. With v74's other eight scenarios (all unchanged code paths) that projects to 58/60.

But **v75 loses in real matches**, so it is **not** recommended over v74:

| v75 (any map) | result | v74 |
|---|---|---|
| HPal+Arms (64) | 55/64 = 86% (A 29/32, B 26/32; na 16/21, bem 20/21, rol 19/22) | 123/128 = 96% |
| HPal+Arms, enemies focus hunter (32) | 27/32 | 31/32 |
| Ret+UDK, enemies focus hunter (32) | 11/32 | 15/32 |
| hunter within 8 yd of melee / dmg/min moving (HPal+Arms) | 17.4% / 20.6k | 10.0% / 33.8k |
| hunter anomalies Stage 0 (HPal+Arms) | 1.20/min | 0.54/min |

Why: the 12 yd hysteresis keeps the hunter in Kite mode (Auto Shot dropped, no attack) too long, so damage on the move falls and the melee catches it more. Next: keep the v74 thresholds for matches, and fix the 8 yd flapping differently: never interrupt an armed Auto Shot when we stop again within 1 s, and keep the hysteresis only for the move/stand decision.

### Warrior sanity check (owner question)
From the v72 gate replays (128 matches, about 115 warrior alive-minutes), spells the warrior cast:

| category | spells (count) |
|---|---|
| gap closers | Charge 210, Intercept 98 |
| CC / defensives | Intimidating Shout 89, Piercing Howl 92, Hamstring 413, Bladestorm 39, Enraged Regeneration 105, Berserker Rage 48 |
| trinket / racials | PvP trinket 21, Every Man for Himself 7, Stoneform 17, Gift of the Naaru 24, Blood Fury 25, Berserking 23 |
| damage | Heroic Strike 433, Overpower 323, Rend 312, Execute 61 |

So it is not passive or broken. It does use gap closers, defensives and its trinket. Its gear is the same season-1 PvP set as ours (ilvl 197, 'arms pvp' premade 60/11/0 with glyphs).

The real weakness is **Mortal Strike: about 1.5 casts per alive-minute** where roughly 8 are possible, and half of those casts are rank 1 (12294) instead of rank 8 (47486). The Stage 0 baseline warrior shows the same pattern (about 2.4/min, mixed ranks), so it is a playerbots Arms rotation / rank issue, not something the brain or the bench causes. It is a likely reason the Arms warrior folds so fast and is worth fixing in the playerbots warrior logic. Pummel use dropped from 151 per 32 matches to almost 0, because the Disc no longer casts into it.

### Bench notes (round 5)
- The owner's bench login at about 15:37 plus logout made playerbots log out **all bench bots every 300 s** ("Logout all bots due no real player session"; bench `Playerbots.DisabledWithoutRealPlayer = 1`). That aborted the first v74 run at 16:22 and needs a bench restart afterwards. Consider `DisabledWithoutRealPlayer = 0` on the bench.
- The scenario freeze (group/LFG map race on simultaneous arena leaves) is avoided with `lanes=1`.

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

### Next steps added in round 4

- **Owner note (do not implement yet): scale hunter defensiveness by context.** The duel-video tricks fit world PvP, duels and battlegrounds. In arena with a healer behind him the hunter can trade damage more, while pre-emptive counters still keep him out of reach. Later: alone or with no healer in LOS -> full kite-and-counter; healer close and healthy -> stand and shoot more.
- **Hunter idle while kiting (Stage 0 `ranged_idle`):** fill GCD gaps on the run (Hunter's Mark / sting refresh / Tranquilizing on a buff, pet abilities), and re-arm Auto Shot with a short stop timed to the swing timer once the melee is slowed, instead of only after the gap is open.
- **Duel-guide items kept for later** (from `guides\video-hunter-duels-notes.md`, outside this gate): pet Charge/Pin (crab) as the trap root ends; Snake Trap as an alternative to Frost Trap (and never before a Freeze - its DoTs break it); Scorpid Sting disarm vs Bladestorm / DK without a weapon proc; Freezing Arrow kept for the DK Gargoyle and Deterrence while it is up; Cower + Last Stand + Mend Pet macro when the pet is focused; vs rogue / feral: pre-Deterrence vs Bash-Cyclone and Cheap Shot openers, Flare / trap placement vs stealth; vs warlock: Silencing Shot on Fear, Tranquilizing / Scorpid vs Felhunter; vs mage: Master's Call on the Water Elemental Freeze before Deep Freeze, Deterrence when the mage is < 10 yd (Dragon's Breath / Poly), Silencing Shot on the 0.9 s Polymorph; pet passive vs paladins (Repentance / Hand) if trivial.
- **Bench stability:** serialise `LeaveBG` / group disband (or stagger scenario lanes) - see the bench stability note above.
