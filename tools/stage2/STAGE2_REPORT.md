# Stage 2: role brain (ranged / healer / melee layers + class data), first melee specs

**Status: round 1 stopped early (PC shutdown).** Gates NOT met yet. Recommended build for hunter + Disc stays **v74**; v80 (latest code, committed) is built but **not measured**. Melee brain (Stage 2 specs) is **experimental**: off unless bench mask 256/512 or `BotTactics.Brain.Melee = 1`.

## Design

Owner direction: no hand-written brain per class. Behaviour lives in **role layers**, the class-specific part is
**data** (ability tables) plus a short rotation hook.

mod-bot-tactics `src/brain/` (header-only, compiled in BotTacticsModule.cpp):

| file | what |
|---|---|
| `Core.h` | switches, world model (allies / enemies / roles / hard CC / breakable CC / immunities / interrupt threats incl. stealth memory), primitives (face-then-cast, movement owner, chase, LOS / kite / pillar point search, attack-mode owner, pets, PvP trinket), team coach (kill target, our-CC set) |
| `ClassData.h` | `Kit` per spec: interrupts, healer CC, short CC, ground CC, stun, ranged / melee / AoE snares, gap closers, grip, escape, freedom (self / ally), immunity, major / minor defensive, anti-magic, anti-fear, ally protect / save, burst, immunity break, disarm, reset, melee filler; enemy gap-closer table (for pre-immunity) |
| `RoleRanged.h` | ranged layer (from the MM hunter): interrupt reflex, pre-immunity vs gap closers, reset rule, peel for the healer, self-peel while kiting, always-mobile kite / stand model, range / LOS / healer LOS, dead-zone step-out. Spec hooks: rotation (moving / standing), filler, upkeep, attack mode |
| `RoleHealer.h` | healer layer (from the Disc): fake cast (bait school), cancel on interrupt threat, state (Heal / SelfSurvive / LosBreak / Reposition), pillar spot score, pillar to pillar, LOS break, immunity-break walk, safe-damage gate. Spec hooks: emergency, heal, utility, damage |
| `RoleMelee.h` | **new** melee layer (below) |
| `Spec*.h` | MM hunter, Disc priest, Arms warrior, Unholy DK, Ret paladin: kit + hooks only |
| `BrainImpl.h` | spec registry (class + tab -> role, stage), hook entry |

Melee layer, per 100 ms tick: interrupt any enemy heal / CC cast in reach (Pummel, Mind Freeze, Strangulate);
anti-fear before a ready Psychic Scream within 10 yd or a fear cast (Berserker Rage, Lichborne; Berserker Rage also
breaks an active fear); survival (immunity < 22%, major defensive < 40%, self heal < 45% with an enrage first,
Anti-Magic Shell vs a cast coming at us); peel for our healer (enemy melee on it and the healer < 65% or two on it:
save / Hand of Protection / freedom / short CC / snare / grip, and a 4 s swap onto the attacker when the healer is
< 45%); kill window (target < 45%): CC the enemy healer (Intimidating Shout only when the kill target is > 12 yd
from the healer, Strangulate, Repentance, Hammer of Justice; walks up to 12 yd to it), burst (Bladestorm,
Recklessness, Gargoyle, Avenging Wrath), Shattering Throw on a bubble; stick (Charge / Intercept, Death Grip on a
runner, freedom when snared, keep the target snared, chase with pathing; a kill target out of LOS for 3 s while
another enemy is close and visible = local swap for 5 s); then the spec rotation. Warrior stance-bound spells switch
stance first. The coach scores reach for brain melee teams (distance + LOS from our melee).

Specs this round: **Arms warrior** (MS on cooldown at max rank, Overpower, Rend, Execute, Heroic Strike dump,
Sweeping Strikes, Disarm, Bloodrage, Battle Shout), **Unholy DK** (diseases, Scourge / Blood Strike, Death Coil,
Bone Shield, Horn, ghoul Gnaw on casts / kill window, Death Pact, ERW), **Ret paladin** (seal, Judgement, Crusader
Strike, Divine Storm, Hammer of Wrath, Art of War Exorcism / Flash of Light, Cleanse partner CC, Hand of Sacrifice,
Divine Plea).

Switches: Stage 2 specs are claimed only with bench mask **256 (A) / 512 (B)** on top of 16 / 32 (override 2), or
`BotTactics.Brain.Melee = 1` with `Brain.Enable = 1` (both default 0; live untouched). Masks 16 / 32 alone keep the
Stage 1 meaning (hunter + Disc only), so the scenarios and the old gate jobs are unchanged.

## Results (bench, any maps = na/bem/rol, old AI = current playerbots incl. the other agent's class fixes as of each build; WIP diffstat per build in `E:\WoW\build\staging\vNN_playerbots_wip.txt`)

| build | job | result | note |
|---|---|---|---|
| v77 (smoke) | brain Ret+UDK vs old Ret+UDK, A | 3/8 | first build of the melee layer |
| v77 (smoke) | brain Arms+Disc vs old Arms+Disc, A | 3/8 (2 timeouts) | |
| v78 | **Ret+UDK mirror, brain A (mask 272)** | **15/32** | |
| v78 | **Ret+UDK mirror, brain B (mask 544)** | **5/32** | total **20/64 = 31%** (gate >= 70%: FAIL) |
| v78 | Arms+Disc mirror, brain A | 2/16 (3 timeouts) | old-AI warrior now casts MS 4.1-4.4/min at max rank (other agent's fix) |
| v78 | Arms+Disc mirror, brain B | 4/16 (3 timeouts) | total 6/32 |
| v78 | hunter+Disc vs HPal+Arms, Ret+UDK, Disc+Sub | not finished | run stopped to deploy v80 |
| v79 | - | built, not deployed | superseded by v80 |
| v80 | full list + scenarios | built, **not run** (bench lock held by the other agent from 20:39, then shutdown) | |

No regression measurement exists for the refactor: v76/v77/v78 hunter+Disc jobs never ran to completion. The refactor itself
was written as a 1:1 move of the v74 logic (diff-checked by hand), but the v77+ healer / hunter / coach changes alter
hunter+Disc behaviour and are unmeasured. **Do not switch the recommended hunter+Disc build away from v74 until v80 (or a
refactor-only build) passes HPal+Arms >= 93% and Disc+Sub >= 28/32.** Scenarios (>= 50/60) also not run on any Stage 2 build.

### Why the melee brain lost (replay analysis of v78)
Ret+UDK mirror (64 replays):
- Our Ret died first in 37 of 44 losses. Every kill in the mirror was a Ret.
- Avenging Wrath at "target < 90%" left the 30 s marker (61987), which locked Divine Shield. Lay on Hands was gated
  on a condition that was never true. In 55 Ret deaths there were 0 Divine Shield, 0 Lay on Hands and 0 Divine
  Protection.
- The Ret spent 25% of its GCDs on Cleanse: two diseases counted as "cleanse", and the Unholy DK re-applies them at once.
- Ret dmg/min was 46k vs the old Ret's 57k. The ghoul did 4.4k vs 8.2k (no Claw).
- Hammer of Justice, Repentance and Strangulate were never cast. They existed only in the peel / healer-CC paths, and
  the comp has no healer.
- The old side opens on our Ret 85% of the time, while we hit its DK 63% of the time (IBF / AMS / Lichborne / Pact).
- Uptime and idling were fine: our units were in melee range 61-76% of the time, GCD gaps were 2%, and target
  swaps were 2.2/min.

Arms+Disc mirror (32 replays):
- 6 timeouts were thrown wins. The enemy warrior died, then our warrior froze 15-31 yd from the enemy priest, out of
  LOS, for 2-4 min. `Chase()` never re-issued a chase that could not path.
- Our priest died first in 9 losses. The interrupt gate blocked every Penance / Flash while a warrior with Pummel
  stood next to it, so it cast 0 Penance in its last 15 s. Penance was 1.7/min vs the old priest's 4.0/min.
- When our warrior died first, our priest spent 22% of the time on "keep distance" from the Hamstrung enemy
  warrior instead of healing.
- Heroic Strike was re-queued and cancelled ~148 times/min (only 5.8 landed). The warrior made 4.9 stance swaps/min.
- Peeling was good: with the enemy warrior on our priest, ours was next to it 73% of the time (old AI: 15%).

### Fixed in v79 / v80 (committed in 0e97521, unmeasured)
- **Ret:**
  - Divine Shield < 35% when not locked
  - Lay on Hands on itself when the bubble is locked or on cooldown
  - Avenging Wrath only in the kill window
  - Sacred Shield
  - no disease Cleanse
- **Kill window and CC:**
  - stun the kill target in the kill window (HoJ)
  - CC the off-target when the enemy has no healer (Repentance / Strangulate)
- **DK:**
  - Blood presence if it has none
  - ghoul Claw and Ghoul Frenzy
  - Lichborne + Death Coil self heal
  - Death and Decay
  - no Gnaw into IBF
- **Coach:** non-healer paladin +10, +25 with its bubble locked; DK in IBF -25.
- **Arms:**
  - Pummel goes through the stance dance
  - Heroic Strike only when none is queued
  - Retaliation
  - earlier Enraged Regeneration
  - battle stance again after 3 s
  - peel when our healer is < 85%, and swap onto its attacker when it is < 65%
- **Chase:** re-issued after 1.2 s without movement.
- **Healer (affects Disc with a hunter too):**
  - Penance through a ready interrupt below 35%
  - "keep distance" only with the team above 60%
  - walks to the last enemy when it is out of LOS

### hunter + Disc vs Ret+UDK changes (v77+, unmeasured)
From the v74 replay analysis (38 losses), the priest died first in 33 of them, kiting two melee it could not outrun
and casting only 23% of the time. v77+ changes:
- **Priest, when trained by two melee or snared:** stands and casts, with Pain Suppression < 55% and Scream allowed
  on a DoT'd melee when two are on it.
- **Priest, offensive Dispel Magic:** gated (it was 6.5/min, mostly on the Ret).
- **Hunter:** peels the attacker it is not killing.
- **Coach:** stickier kill target, +35 (was +20).

## Next steps
1. Run v80, which is already in `E:\WoW\build\staging\v80`: `E:\WoW\scripts\stage2_run.ps1 -Ver v80 -JobsFile E:\WoW\scripts\stage2_v76_jobs.txt -Scenarios`.
   - This gives the melee mirror, Arms+Disc, the hunter+Disc regression set and the 12x5 scenarios with lanes=1.
   - If hunter+Disc regresses, bisect: refactor only (commit 23f1ded) vs the v77 healer / coach changes.
2. If the Ret+UDK mirror is still < 70%:
   - Ret: HoF on itself while trained, Hand of Sacrifice on the DK
   - DK: AMS / Anti-Magic Zone, a better Death Coil vs Scourge Strike runic power plan
   - kill-target opener: both melee on the enemy Ret, stun with HoJ, Gnaw the DK
3. Arms: stance discipline (stay in battle stance, berserker only for Intercept / Pummel when worth it), Execute
   priority, Disarm the enemy warrior's burst.
4. Rogue (Sub / Assa) kit + rotation (next meta melee).
5. Bench: the shared bench lock was held by the other agent for long stretches. A short queue / turn rule per hour
   would help both agents.

## Commits (mod-bot-tactics `ours`)
- 2209e6e revert v75 kite hysteresis (back to the v74 hunter)
- 23f1ded refactor into role layers + class data, melee role (Arms / Unholy / Ret), bench mask 256/512, conf
  `BotTactics.Brain.Melee` (default 0)
- 0e97521 v77-v80 fixes (above; experimental, unmeasured)

## Scripts
- `E:\WoW\scripts\stage2_run.ps1`: deploy plus jobs plus scenarios, each under bench.lock
- `stage2_actions.ps1`: casts per alive-minute and brain actions per spec, brain vs old
- `stage2_v76_jobs.txt`: the full Stage 2 job list
- `stage2_smoke_jobs.txt`
- `E:\__Cache\Temp\claude\6d7734d651a102fc\6e3e5945-2dec-4d19-b63e-bf1c914e6777\scratchpad\build_ver.ps1`: builds under build.lock and copies the result to staging
- replay analysis scripts in the same scratchpad, under `retudk\` and `melee\`