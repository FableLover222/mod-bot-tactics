# Stage 0 baseline: fight recorder, anomalies, scenarios (bench v62, 2026-11-09 03:17-04:00)

Build v62 is the combined 03:11 build: v61 hunter melee contact, plus the Stage 0 recorder and scenarios, plus another agent's world-PvP edits.
Commits: mod-bot-tactics 27e07d0, mod-playerbots bb273dae.

Bench settings: Nagrand Arena, season 1 gear, PvP premades, 8 lanes.

All replays are in `E:\WoW\Server\AC-bench\logs\replays\`. Each replay has an `<id>.anomalies.json` sidecar next to it for the viewer.

## How to run

| What | Command |
|---|---|
| Record | Automatic in every `.bench arena` match (`BotTactics.Recorder.Enable`, `.bench record on\|off\|status`). |
| Anomaly report | `powershell -File E:\WoW\scripts\replay_anomalies.ps1 [-Filter 'arena_2026...*'] [-Since ...] [-Out x.md]` (`-IncludeScenarios` for scn_*). |
| Scenarios | `powershell -File E:\WoW\scripts\scenarios.ps1 [-Reps 5] [-Only name,...]`, or `-EvalOnly -Since '...'` to re-score existing replays. In game: `.bench scenario list` and `.bench scenario <name> [reps] [lanes=N]`. |
| Viewer | Open `E:\WoW\build\replay\viewer.html`. Drop the `.jsonl` and its `.anomalies.json` on the page together. Space plays or pauses; the arrow keys step ±1 s. |

Detector and scenario definitions are in `E:\WoW\scripts\replay_lib.cs`.

## 1. Recorded 2v2 baseline: MM hunter + Disc priest vs Holy paladin + Arms warrior (64 matches)

| run | pvp mask | hunter+disc wins | notes |
|---|---|---|---|
| hunter+disc as side A | 0 | **3/16** | 1 timeout; first death: our side 13 times, theirs 3 |
| hunter+disc as side B | 0 | **7/16** | pal+war won 9 |
| legacy hunter+disc vs current pal+war | 4 | 4/16 | |
| current hunter+disc vs legacy pal+war | 8 | **16/16** | the legacy warrior never interrupts (0 interrupts) |
| **total, current vs current** | | **10/32 = 31%** | |

Result by brain: hunter+disc wins 4/16 when it plays the legacy brain and 16/16 when only pal+war plays legacy. In both directions the current brain beats the v22 brain. The current-vs-current matchup is the problem.

Interrupts: the warrior lands 335 of 344 Pummel attempts on an actual cast. Our side casts 0 interrupts. The MM hunter **has Silencing Shot** (the recorder shows it ready, `ik` 34490), but it never uses it on a cast in 48 matches. That is a decision gap.

### Anomaly rates (episodes per alive-minute, count in brackets)

The full table is in `E:\WoW\Server\AC-bench\logs\stage0_baseline_anomalies.md`. Empty cells are zero. A `/legacy` suffix means the unit played the v22 brain.

| class:spec | alive min | idle_in_melee | backpedal | ranged_idle | overlap_cc | cc_no_effect | cast_into_ready_int | healer_out_of_los | wasted_cc_break | caster_in_melee |
|---|---|---|---|---|---|---|---|---|---|---|
| hunter:1 | 105.8 | 0.02 (2) | **0** | **0.61 (65)** | - | 0.07 (7) | - | - | 0.20 (21) | - |
| hunter:1/legacy | 26.7 | - | 0.15 (4) | 0.41 (11) | - | - | - | - | - | - |
| priest:0 | 92.7 | **0.52 (48)** | 0.01 (1) | - | - | - | 0.13 (12) | - | 0.28 (26) | **2.61 (242)** |
| priest:0/legacy | 24.1 | - | - | - | - | - | 0.46 (11) | - | - | 1.78 (43) |
| paladin:0 | 91.1 | - | - | - | - | - | 0.42 (38) | 0.03 (3) | - | - |
| paladin:0/legacy | 32.5 | - | - | - | - | - | 0.46 (15) | 0.12 (4) | - | - |
| warrior:0 | 93.1 | - | - | - | 0.05 (5) | - | - | - | 0.31 (29) | - |

team_split_target is zero everywhere: each side has only one DPS.

Two more numbers from the sampled data:
- **`set facing` is 5,603 of the 33,715 sampled executed actions (17%).**
- The hunter has Auto Shot toggled on for 73.6 of its 105.8 alive minutes.

Neither is a detector, but both feed the assessment in section 4.

## 2. Scenario pass rates (12 scenarios × 5 runs, v62)

| scenario | pass | why it fails |
|---|---|---|
| hunter_vs_warrior_contact | 5/5 | Longest backpedal was 0.8 s; it melees or uses a gap tool within 3 s and opens to more than 8 yd. The v61 fix works. |
| hunter_vs_slowed_warrior | **0/5** | **Auto Shot is never turned on.** The hunter does keep the distance (12–17 of 16–21 moving samples are forward), but it loops `hunter kite` → `set facing` (×5) → `raptor strike` at 11.8 yd. |
| healer_under_dk | 3/5 | Twice the priest started Greater Heal (2.7 s) while Mind Freeze was ready and the DK was in range and facing it. It survived 30 s in all 5 runs, so the survival bar X = 20 s is too easy; raise it to 30 s with a harder setup. |
| cc_no_overlap | 5/5 | 0 overlaps; 2–3 hard CCs per run on the priest. |
| peel_for_healer | 3/4 | One run had no slow or CC on the warrior within 4 s. One run aborted. |
| kill_target_focus | 3/5 | The warrior and the hunter were on the same target 63% and 71% of the time in the failing runs. |
| interrupt_heal | 5/5 | Counterspell landed every run. Only 2 of the 3 scripted heals start, because the lockout blocks the third. |
| los_pillar | **0/5** | The priest (50% HP, pillar 4.5 yd away) never moves. It heals itself to about 80% in LOS of the mage. |
| no_idle_ranged | 5/5 | Largest gap 1.2–1.6 s. |
| deterrence_usage | 5/5 | Disengage at +0.45 to +1.0 s. |
| trinket_logic | 5/5 | No trinket on Cheap Shot. |
| own_cc_not_broken | 5/5 | 0 fear breaks by the hunter or its pet. This is partly vacuous: the hunter's target at the scream was its own priest, not an enemy. |

Total: **44/59 runs pass (75%)**; one run aborted.

Scenarios report: `E:\WoW\Server\AC-bench\logs\scenarios_20261109_035943.md`. That file was produced by an `-EvalOnly` re-run after I fixed the evaluator. The runner's own table, `scenarios_20261109_035922.md`, used the older rules and is not authoritative.

## 3. Top 10 concrete failures

1. **Disc priest trained by Arms for the whole match: no escape and no peel for 104 s.**
   `arena_20261109_033540_2v2_hunter1p-priest0p_vs_paladin0p-warrior0p_m8_L2.jsonl` at t=8.1 s. The warrior stays 1.5 yd away; the priest cycles self-Penance, self-Shield and wand Shoot. Overall the priest spends 2.6 episodes per minute in melee.
2. **Hunter does not start Auto Shot against a kited, Wing Clipped warrior.**
   `scn_hunter_vs_slowed_warrior_20261109_034612_m1_L1.jsonl` (all 5 runs). Its actions loop `set facing <- not facing target`.
3. **Hunter is idle at range: target in range and LOS, no shot for 10 s.**
   `arena_20261109_033540_..._m8_L1.jsonl` at t=184 s. Its last action is `set facing <- not facing target`. There are 65 such episodes (0.6 per minute).
4. **Priest casts Greater Heal into a ready Pummel at 1.5 yd** (2.7 s cast, interrupted).
   `arena_20261109_031722_..._m8_L4.jsonl` at t=85.5 s. The mirror case is `arena_20261109_032358_..._m3_L4.jsonl` at t=89.3 s.
5. **Holy paladin casts Holy Light (48782) into a ready Mind Freeze or Pummel:** 38 times (0.42 per minute).
   `arena_20261109_*` cast_into_ready_interrupt rows for paladin:0; see the anomalies report.
6. **Priest idle in melee for 5.9 s.**
   `arena_20261109_031722_..._m1_L3.jsonl` at t=90.6 s, while `psychic scream on closing melee` keeps firing without a cast. A second case: `arena_20261109_032358_..._m6_L3.jsonl` at t=109.5 s, `set facing` for 5.5 s.
7. **Priest breaks its own Psychic Scream with its own damage** (DoT or wand).
   `arena_20261109_032358_..._m5_L8.jsonl` at t=67.6 s. There are 26 own-team breaks by the priest, and 21 by the hunter on its own Scatter Shot or the priest's Scream.
8. **Warrior Intimidating Shout lands on a target that is already stunned** (Charge stun, 2.1 s left), followed by Intercept damage into its own fear.
   `arena_20261109_032358_..._m1_L7.jsonl` at t=11.7 s.
9. **Disc priest stands in the open next to a pillar at 50% HP vs a mage** and never moves to the pillar (los_pillar, all 5 runs).
   `scn_los_pillar_20261109_035355_m1_L1.jsonl`.
10. **Hunter + warrior split targets** (63% same target).
    `scn_kill_target_focus_20261109_035054_m1_L1.jsonl`. Also: in `own_cc_not_broken` the hunter's selected target at the scream was its own priest.

## 4. Assessment: primitive vs decision problems

**Primitive problems (the body: movement, casting, facing, attack mode).** These dominate the hunter and are the cheapest wins.
- **Facing.** `set facing` is 17% of all executed actions and is the most common last action in idle_in_melee and ranged_idle episodes. The bot keeps re-facing instead of acting, most likely facing then moving then facing again. One reliable "face, then cast in the same tick" primitive would remove a large share of the idle time.
- **Auto Shot / attack mode.**
  - Auto Shot is never (re)started after kiting a slowed melee (scenario 2: 0/5).
  - `raptor strike` is chosen at 11.8 yd.
  - The hunter's selected target is sometimes its own priest.
  - Needed: an explicit attack-mode state (shoot / melee / none) owned by the brain rather than by side effects of individual actions.
- **Casting while pressured.** Long heals are started into a ready interrupt at melee range: priest 0.13/min, paladin 0.42/min. This is a cast-gate primitive (it knows the enemy's interrupt cooldown, range and facing) more than a strategy problem.
- **Backpedal is fixed.** v61 hunter: 0 backpedal episodes, versus 0.15/min for the legacy hunter; scenario 1 passes 5/5.

**Decision problems (target choice, timing, coordination).** These dominate the healer and the team.
- **Healer positioning and escape.** The priest is in melee 2.6 episodes per minute, up to 104 s at a stretch. It never uses the pillar (scenario 8, 0/5). It does not ask for a peel; the hunter peels in time in only 3/4 runs. This is the biggest single cause of the losses: our side dies first 13 of 16 times in the side-A run.
- **Own-CC discipline.** 47 own-team breaks: the priest's DoTs on its own fear, the hunter's damage on Scatter or Scream, the warrior's Intercept into its own fear. The brain needs a team CC ledger, the same data the recorder already has.
- **Target coordination.** The kill target is split 30–37% of the time in the 2-DPS scenario.
- Fine today: CC overlap (0 in scenarios, 0.05/min warrior in matches), trinket on a Cheap Shot (5/5), Deterrence or Disengage at low HP (5/5), interrupting a healer (5/5), idle ranged on a passive target (5/5).

**For Stage 1:** start with the body. Build:
1. A facing+cast primitive.
2. An attack-mode owner for the hunter's Auto Shot and melee.
3. A cast gate on the enemy's interrupt readiness.

Separately, the hunter needs to start using Silencing Shot on heals.

These fix most of the hunter anomalies and the cast_into_ready_interrupt rows mechanically. Then put the brain's first decisions on Disc positioning: pillar or partner, kite the trained melee, call a peel, and add the own-CC ledger. Those decisions are what loses 22 of the 32 current-vs-current matches.

## Known recorder limitations in v62 (fixed in source, ships with the next build)

- Auto Shot and wand hits are not logged as "ok" events, because they are cast with TRIGGERED_FULL_MASK. The analysis uses the auto-repeat state from the samples instead.
- `aa` means "melee victim set" at any distance. The analysis counts it only when the target is within 6 yd. The source now records `aa` only when the victim is in melee range.
- There is no event for "cast failed before start" (a CheckCast failure). Cancels and interrupts are recorded (`cx`, with the interrupter when known).
- Decision fields hold only the last action executed in each 200 ms sample; actions in between are not kept.
