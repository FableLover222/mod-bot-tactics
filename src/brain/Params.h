/*
 * mod-bot-tactics - PvP brain: tunable numbers (self-tuning registry).
 *
 * Each X(ID, "key", default, lo, hi) is one number the brain used to hard-code (HP thresholds for defensives, trinket
 * timing, rage dumps ...). The code reads it through Pm(c, PRM_ID); the default is the old literal, so nothing changes
 * unless a value is overridden. Overrides are clamped to [lo, hi].
 *
 * Value sets (rows per spec slot = class * 3 + talent tab, so a role-layer number can differ per spec):
 *   0  config: BotTactics.Brain.Params (default empty), e.g. "warrior:0/melee.defminor_hp_warrior=55, arms.hs_rage=50"
 *      (an item without "class:tab/" applies to every spec)
 *   1  duel bench side A, 2 duel bench side B: ".bench duel ... pA=<items> pB=<items>" (a copy of set 0 plus the
 *      items; items comma-separated, key=value or key:value). Only bench fighters are mapped to sets 1 / 2.
 * The optimizer (tools/tune.py) parses this list for keys and defaults - keep one X(...) per line.
 */

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>

// clang-format off
#define BRAIN_PARAMS(X) \
    /* core: PvP trinket / racials / potions (BreakCc, RacialSustain) */ \
    X(CORE_TRINKET_MIN_CC_MS,   "core.trinket_min_cc_ms",    2000, 500, 8000)  /* hard CC left before any break */ \
    X(CORE_TRINKET_HP,          "core.trinket_hp",             65,   0, 100)   /* break when below this HP% */ \
    X(CORE_TRINKET_LONG_CC_MS,  "core.trinket_long_cc_ms",   5000, 2000, 12000) /* ... or the CC lasts longer */ \
    X(CORE_TRINKET_SHORT_CC_MS, "core.trinket_short_cc_ms",  2500, 1000, 6000) /* short CC: keep it ... */ \
    X(CORE_TRINKET_SHORT_HP,    "core.trinket_short_hp",       50,   0, 100)   /* ... while HP >= this */ \
    X(CORE_TRINKET_HOLD_CC_MS,  "core.trinket_hold_cc_ms",   6000, 2000, 12000) /* hold vs enemy trinket up up to */ \
    X(CORE_POTION_HP,           "core.potion_hp",              35,   0, 100)   /* heal item when attacked */ \
    X(CORE_POTION_HP_ANY,       "core.potion_hp_any",          25,   0, 100)   /* heal item always */ \
    X(CORE_NAARU_HP,            "core.naaru_hp",               65,   0, 100) \
    X(CORE_STONEFORM_HP,        "core.stoneform_hp",           60,   0, 100) \
    X(CORE_TRINKET_CHAIN,       "core.trinket_chain",           0,   0, 3)     /* Disc R3 bits: 1 healers, 2 everyone - stun chains (Core.h BreakCc): hold the trinket in an opener stun (Cheap Shot / Pounce) while its caster's finisher stun (Kidney Shot / Maim) is ready, above trinket_chain_hp with a free partner; break a Kidney Shot / Maim or a stun from a bursting enemy below 85% */ \
    X(CORE_TRINKET_CHAIN_HP,    "core.trinket_chain_hp",       40,   0, 100)   /* ... the opener stun is broken below this HP after all */ \
    X(CORE_NO_TRINKET_SAP,      "core.no_trinket_sap",          1,   0, 1)     /* hotfix 2026-11-18: never trinket / native-break a Sap, wait it out */ \
    X(CORE_TRINKET_DESPERATE_HP, "core.trinket_desperate_hp",   0,   0, 100)   /* Core.h BreakCc: below this HP with an enemy (or its pet) on us, any hard CC with 0.5 s+ left is broken (0 = off) */ \
    X(CORE_KITE_TO_HEALER,      "core.kite_to_healer",          0,   0, 1)     /* RoleRanged.h: a ranged DPS kites a melee on it toward our healer, in her sight (Core.h HealerKitePoint; mage.peel bit 8 for mages) */ \
    X(RSHAM_LUST_OPEN,          "rsham.lust_open",              0,   0, 1)     /* SpecShamanResto.h: arena Heroism / Bloodlust as soon as our DPS are in the fight (Icy Veins Shadowplay: the first 40 s) */ \
    X(RSHAM_PEEL_ANY,           "rsham.peel_any",               0,   0, 1)     /* SpecShamanResto.h rsham.r5 bit 256: the peel (Frost Shock / Earthbind / Hex) goes to the teammate with a melee on it and the lowest HP, not a fixed partner */ \
    X(CORE_DEADZONE_HUNTER_ONLY, "core.deadzone_hunter_only",  0,   0, 1)     /* RoleRanged.h: the "out of dead zone" step only for hunters (3.3.5: only Auto Shot / Steady Shot have a minimum range) */ \
    X(WARLOCK_CIRCLE_HP,        "warlock.circle_hp",           60,   0, 100)   /* SpecWarlockAffliction.h WAF_CIRCLE: Demonic Circle teleport away from a melee on us below this HP (also when it is snared / rooted / its gap closer is down) */ \
    X(WARLOCK_CIRCLE_GATE,      "warlock.circle_gate",          0,   0, 1)     /* Prebuff.h: the Demonic Circle is placed at the gate in the arena preparation (so it is far away when a melee reaches us) */ \
    X(CORE_STEALTH_AOE_FIX,     "core.stealth_aoe_fix",         1,   0, 1)     /* hotfix 2026-11-18: no AoE hunt at duel start, capped per stealth episode, mana >= 30% */ \
    X(CORE_STEALTH_AOE_MAX,     "core.stealth_aoe_max",          3,   1, 6)     /* ... max AoE attempts per stealth episode (mage MF_STEALTH, Vanish AoE) */ \
    X(MAGE_IB_STEALTH_MS,       "mage.iceblock_stealth_ms",   5000,   0, 10000) /* hotfix 2026-11-18: leave Ice Block after this long in a duel vs a stealth class (0 = off) */ \
    X(CORE_NO_DUEL_POTIONS,     "core.no_duel_potions",         1,   0, 1)     /* hotfix 2026-11-18: no potion / injector / non-warlock healthstone in a duel (bandages ok) */ \
    X(CORE_NO_DUEL_LOH,         "core.no_duel_loh",             1,   0, 1)     /* hotfix 2026-11-18: no Lay on Hands in a duel */ \
    X(CORE_HEROISM_MIN_ENEMIES, "core.heroism_min_enemies",     3,   0, 10)    /* hotfix 2026-11-18: open world / duel: Heroism / Bloodlust only vs >= this many enemies (0 = off) */ \
    X(CORE_PROF_USE,            "core.prof_use",                1,   0, 1)     /* professions 2026-11-18: Engineering gloves / Nitro Boosts / frag bomb+belt stun / Lifeblood (Professions.h) */ \
    X(CORE_STEALTH_BLIND,       "core.stealth_blind",           0,   0, 1)     /* bench handicap: a stealthed duel opponent is never detected (it gets its opener) */ \
    /* melee role layer (RoleMelee.h) */ \
    X(MELEE_UNATTACKED_HP,      "melee.unattacked_hp",         30,   0, 100)   /* survival also when not attacked */ \
    X(MELEE_IMMUNE_HP,          "melee.immune_hp",             35,   0, 100) \
    X(MELEE_SELFSAVE_HP,        "melee.selfsave_hp",           18,   0, 100) \
    X(MELEE_DEFMAJOR_HP,        "melee.defmajor_hp",           40,   0, 100) \
    X(MELEE_DEFMINOR_HP_WAR,    "melee.defminor_hp_warrior",   60,   0, 100)   /* Enraged Regeneration */ \
    X(MELEE_DEFMINOR_HP,        "melee.defminor_hp",           50,   0, 100) \
    X(MELEE_ANTIMAGIC_HP,       "melee.antimagic_hp",          50,   0, 100) \
    X(MELEE_ANTIMAGIC_HP_MM,    "melee.antimagic_hp_magicmelee", 65, 0, 100)   /* vs a DK / Ret on us */ \
    X(MELEE_PEEL_START_HP,      "melee.peel_start_hp",         85,   0, 100)   /* our healer below this: peel */ \
    X(MELEE_PEEL_PROTECT_HP,    "melee.peel_protect_hp",       40,   0, 100) \
    X(MELEE_PEEL_PRESSURE_HP,   "melee.peel_pressure_hp",      65,   0, 100)   /* swap onto the healer's attacker */ \
    X(MELEE_PEEL_CD_MS,         "melee.peel_cd_ms",          1200, 0, 5000) \
    X(MELEE_KILLWINDOW_HP,      "melee.killwindow_hp",         45,   0, 100) \
    X(MELEE_BURST_TGT_HP,       "melee.burst_tgt_hp",          90,   0, 101)   /* burst once the target is below */ \
    X(MELEE_GAP_MIN_YD,         "melee.gap_min_yd",             8,   5, 25) \
    X(MELEE_LOSSWAP_MS,         "melee.losswap_ms",          3000, 500, 10000) \
    X(MELEE_ROOT_TRINKET_MS,    "melee.root_trinket_ms",     2000, 0, 8000)    /* root left vs a kiter: trinket it */ \
    X(MELEE_DEADZONE_MS,        "melee.deadzone_ms",         2500, 0, 10000)   /* snared out of reach this long */ \
    X(MELEE_ROOT_MEDAL_TGT_HP,  "melee.root_medal_tgt_hp",     30,   0, 100) \
    X(MELEE_SNARE_SELF_HP,      "melee.snare_self_hp",         35,   0, 100)   /* below: snare even a melee on us */ \
    X(MELEE_HEALERCC_WALK_YD,   "melee.healercc_walk_yd",      12,   0, 30) \
    /* healer role layer (RoleHealer.h) */ \
    X(HEALER_KITE_HP_DUEL,      "healer.kite_hp_duel",         75,   0, 100)   /* kite a slowed melee below this */ \
    X(HEALER_KITE_HP_WORLD,     "healer.kite_hp_world",        50,   0, 100) \
    X(HEALER_STAND_HEAL,        "healer.stand_heal",            0,   0, 1)     /* Disc R3: SelfSurvive - no kiting of a melee in contact that cannot be outrun (we are snared, or it is not slowed): stand and cast below healer.stand_hp */ \
    X(HEALER_STAND_HP,          "healer.stand_hp",             80,   0, 101)   /* ... below this own HP (above it the pillar walk stays) */ \
    X(HEALER_CASTER_MOVE_HP,    "healer.caster_move_hp",       70,   0, 100) \
    X(HEALER_DMG_MANA,          "healer.dmg_mana",             30,   0, 100)   /* mana% kept for heals before damage */ \
    X(HEALER_DMG_SAFE_HP,       "healer.dmg_safe_hp",          60,   0, 100)   /* lowest ally HP for damage */ \
    X(HEALER_FINISH_HP,         "healer.finish_hp",            35,   0, 100) \
    /* Arms warrior (SpecWarriorArms.h) */ \
    X(ARMS_RETAL_HP,            "arms.retal_hp",               70,   0, 100) \
    X(ARMS_RETAL_1V1,           "arms.retal_1v1",               1,   0, 1)     /* Retaliation at once in a 1v1 */ \
    X(ARMS_INTIM_HP,            "arms.intim_hp",               35,   0, 100)   /* defensive Intimidating Shout */ \
    X(ARMS_DISARM_SELF_HP,      "arms.disarm_self_hp",         40,   0, 100) \
    X(ARMS_DISARM_TGT_HP,       "arms.disarm_tgt_min_hp",      20,   0, 100) \
    X(ARMS_DISARM_HEALER_HP,    "arms.disarm_healer_hp",       60,   0, 100) \
    X(ARMS_HS_RAGE,             "arms.hs_rage",                40,  10, 100)   /* Heroic Strike rage dump */ \
    X(ARMS_REND_MIN_HP,         "arms.rend_min_hp",            25,   0, 100) \
    X(ARMS_BLOODRAGE_RAGE,      "arms.bloodrage_rage",         20,   0, 100) \
    X(ARMS_BLOODRAGE_HP,        "arms.bloodrage_min_hp",       50,   0, 100) \
    X(ARMS_BATTLE_BACK_MS,      "arms.battle_back_ms",       3000, 1200, 10000) \
    X(ARMS_BATTLE_BACK_RAGE,    "arms.battle_back_rage",       25,   0, 100) \
    X(ARMS_THROW_MIN_YD,        "arms.throw_min_yd",            8,   5, 30) \
    X(ARMS_EXECUTE_HP,          "arms.execute_hp",             20,   0, 20) \
    X(ARMS_SUDDEN_DEATH,        "arms.sudden_death",            0,   0, 1)     /* Arms R1: Execute on a Sudden Death proc (52437) at any target HP, between Mortal Strikes */ \
    X(ARMS_DODGE_PLAY,          "arms.dodge_play",              0,   0, 3)     /* Arms R1 bits: 1 Overpower ahead of Mortal Strike while the target has Evasion or the MS debuff has >= 3 s left, 2 no Disarm / Bladestorm into Evasion (Bladestorm also not into Hand of Protection) */ \
    X(ARMS_SHATTER_SWAP,        "arms.shatter_swap",            0,   0, 1)     /* Arms R1: battle stance + Bloodrage for Shattering Throw when an enemy sits in Divine Shield / Ice Block and we are in berserker stance or short of rage */ \
    X(ARMS_STANCE_KEEP,         "arms.stance_keep",             0,   0, 1)     /* Arms R2: the rage a stance swap keeps is computed like the core does (Stance Mastery + Tactical Mastery from the spell / talent maps) instead of from hardcoded ids - lets Disarm (20 rage, defensive) and Shattering Throw (25) swap; Arms leaves defensive stance again */ \
    X(ARMS_CASTER_LOCK,         "arms.caster_lock",             0,   0, 7)     /* Arms R2 bits: 1 Pummel any cast >= 1 s of a non-melee enemy (school lock, was only heals / CC / casts >= 1.8 s), 2 Piercing Howl on an unsnared target within 9 yd that is out of melee reach, 4 Bladestorm as a root break next to a caster target */ \
    X(ARMS_MS_UPTIME,           "arms.ms_uptime",               0,   0, 1)     /* Arms R2: vs a target that heals (healer / paladin / priest / druid / shaman) rage is reserved for Mortal Strike when it is ready within 1.5 s: no Heroic Strike / Rend / Overpower / Sudden Death Execute / Hamstring on a standing target / berserker swap for Recklessness that would leave < 30 rage */ \
    X(ARMS_R3,                  "arms.r3",                      0,   0, 1023)    /* Arms R3 bits (RoleMelee.h AR_*, FABLE_R3.md), acting only while the target is a non-melee: 1 no second gap closer within 3 s of the first unless the target is 12+ yd away again, 2 Heroic Strike only as a real dump (65+ rage, or 50+ with Mortal Strike 3+ s away) and rage is kept for a Mortal Strike that is ready within 1.5 s, 4 Bladestorm / Recklessness not into a damage reduction (Pain Suppression, Divine Protection, Icebound Fortitude, Shield Wall, Barkskin, Deterrence), Bladestorm right after a Mortal Strike, 8 Overpower ahead of everything on a casting target (Unrelenting Assault) and a Taste for Blood Overpower waits up to 5 s for the cast of a caster, 16 unused (Disarm timing: measured worse, and Disarm only concerns melee targets), 32 Hamstring on a target that stands in melee only with rage to spare, 64 vs a mage no medallion on a root (kept for Deep Freeze / Polymorph), 128 no Heroic Throw during / right after a gap closer, 256 no swap out of battle stance for a spell the running global cooldown still blocks, 512 Intimidating Shout on a lone caster that kites us inside 8 yd while we are snared */ \
    X(ARMS_REFLECT,             "arms.reflect",                 0,   0, 3)     /* Arms R3 bits (SpecWarriorArms.h ArmsReflect): 1 Spell Reflection - one-hander + shield from the bags are equipped for it (1.5 s global cooldown each way) on a CC cast at us, or on a nuke while the target is out of reach / we are below 60%; the two-hander comes back when the reflect is used up, 2 the brain adds the one-hander + shield (51521 / 51533) to the bags when missing (bench; on live a loadout matter) */ \
    /* anti-restealth (AntiRestealth.h): bit 1 = DoT / instant hit on an escaping rogue or cat druid, bit 2 = AoE on a vanish */ \
    X(CORE_ANTI_RESTEALTH,      "core.anti_restealth",          0,   0, 3) \
    X(PROT_STUNS,               "warrior.prot_stuns",           0,   0, 255)   /* Prot stun use (SpecWarriorProt.h PS_*) */ \
    /* Unholy death knight (SpecDkUnholy.h) */ \
    X(UDK_RAISEDEAD_YD,         "udk.raisedead_yd",            10,   0, 40)    /* re-raise the ghoul with the target beyond */ \
    X(UDK_DEATHPACT_HP,         "udk.deathpact_hp",            30,   0, 100) \
    X(UDK_LICHBORNE_HP,         "udk.lichborne_hp",            40,   0, 100)   /* Lichborne + Death Coil self heal below */ \
    X(UDK_LICHBORNE_RP,         "udk.lichborne_rp",            40,   0, 100)   /* ... with this much runic power */ \
    X(UDK_COIL_SELF_HP,         "udk.coil_self_hp",            60,   0, 100) \
    X(UDK_COIL_CAP_RP,          "udk.coil_cap_rp",             80,  30, 130)   /* Death Coil at this runic power */ \
    X(UDK_COIL_RANGE_RP,        "udk.coil_range_rp",           40,  40, 130)   /* ... or this, out of melee */ \
    X(UDK_COIL_DUMP_RP,         "udk.coil_dump_rp",            40,  40, 130)   /* filler dump */ \
    X(DK_FABLE_VARIANT,         "dk.fable_variant",             0,   0, 511)   /* Fable variant: 0 off, 1 all, else bits (SpecDkUnholy.h UF_*) */ \
    X(DK_R1,                    "dk.r1",                        0,   0, 127)   /* Death knight R1 bits (SpecDkUnholy.h DR_*, FABLE_DK_R1.md): 1 Death Grip kept while Chains of Ice can do the job (not as the opener vs a caster / hunter), pull when rooted, 2 no medallion on a root / snare, 4 Anti-Magic Shell when frozen by a mage with Deep Freeze ready, 8 Unholy: Summon Gargoyle at the first 60 runic power (no Death Coil before it), 16 Icebound Fortitude inside a stun, 32 Unholy: ghoul Leap + Gnaw on casts, 64 Frost: Death Strike below 85% */ \
    /* Retribution paladin (SpecPaladinRet.h) */ \
    X(RET_PLEA_MANA,            "ret.plea_mana",               35,   0, 100)   /* Divine Plea below this mana % */ \
    X(RET_FLASH_AOW_HP,         "ret.flash_aow_hp",            60,   0, 100)   /* Art of War Flash of Light below */ \
    X(RET_SACRIFICE_ALLY_HP,    "ret.sacrifice_ally_hp",       35,   0, 100) \
    X(RET_SACRIFICE_SELF_HP,    "ret.sacrifice_self_hp",       60,   0, 100) \
    X(RET_HAMMER_HP,            "ret.hammer_hp",               20,   0, 20) \
    X(RET_FABLE,                "ret.fable",                    0,   0, 127)   /* Ret R1 bits (SpecPaladinRet.h RF_*, FABLE_RET_R1.md): 1 under our Divine Shield Holy Light / Flash of Light below ret.bubble_heal_hp, 2 1v1 Repentance below ret.window_heal_hp and heals while it lasts, 4 Avenging Wrath once the bubble is used (Forbearance / cooldown), 8 Hammer of Justice before the kill window (hurt, enemy burst, a CC / heal cast, our Avenging Wrath) and heals under it, 16 a root is answered with Hand of Freedom / Cleanse (the GCD is waited out), not the medallion; no medallion on a snare vs a mage, 32 Sacred Shield whenever we are attacked + in the duel countdown, 64 Avenging Wrath with the bubble still ready when our Hammer of Justice holds the target and we are above 80% */ \
    X(RET_BUBBLE_HEAL_HP,       "ret.bubble_heal_hp",          85,   0, 100)   /* ret.fable bit 1: heal under Divine Shield below this */ \
    X(RET_WINDOW_HEAL_HP,       "ret.window_heal_hp",          55,   0, 100)   /* ret.fable bits 2 / 8: stun / Repentance to heal below this */ \
    /* Holy paladin R1 (SpecPaladinHoly.h, FABLE_HPAL_R1.md), all off until A/B */ \
    X(HPAL_BEACON,              "hpal.beacon",                  0,   0, 7)     /* Holy paladin R1 bits: 1 a Beacon of Light that was stripped (Dispel Magic / Purge) is not re-bought for hpal.beacon_lock_s, 2 in a 2v2 Beacon only while both of us are under pressure, on the one with more HP (heals go to the other), 4 Sacred Shield on whoever is attacked, re-cast 10 s after a strip at the earliest, kept up between heals */ \
    X(HPAL_BEACON_LOCK_S,       "hpal.beacon_lock_s",          40,   0, 120)   /* ... bit 1: seconds without a new Beacon after a strip */ \
    X(HPAL_CLEANSE,             "hpal.cleanse",                 0,   0, 7)     /* Holy paladin R1 bits: 1 a poison whose owner is still on the target (Wound / Crippling / Deadly Poison of a rogue in reach) stays on, any other non-CC Cleanse at most every hpal.cleanse_gap_s, 2 snares are Hand of Freedom's job (no Cleanse for a snare; a root only while Hand of Freedom is down), 4 Unstable Affliction on the target: Cleanse only a hard CC and only above 50% own HP */ \
    X(HPAL_CLEANSE_GAP_S,       "hpal.cleanse_gap_s",           6,   0, 60)    /* ... bit 1 */ \
    X(HPAL_MANA,                "hpal.mana",                    0,   0, 7)     /* Holy paladin R1 bits: 1 Divine Plea early (below hpal.plea_mana, team above hpal.plea_safe_hp, no enemy burst cooldown), 2 Divine Illumination when the healing starts, Holy Light under it, 4 below hpal.topup_mana no top-up Flash of Light above 85% and no damage spells (target above 25%) */ \
    X(HPAL_PLEA_MANA,           "hpal.plea_mana",              80,   0, 100)   /* ... bit 1 */ \
    X(HPAL_PLEA_SAFE_HP,        "hpal.plea_safe_hp",           65,   0, 100)   /* ... bit 1: lowest ally above this */ \
    X(HPAL_TOPUP_MANA,          "hpal.topup_mana",             60,   0, 100)   /* ... bit 4 */ \
    X(HPAL_GUARD,               "hpal.guard",                   0,   0, 7)     /* Holy paladin R1 bits (an enemy with a burst cooldown is on the partner, partner below hpal.guard_hp): 1 Hand of Sacrifice at once (not only below 45%), 4 Hammer of Justice on the burster; 2 Hand of Protection on a hard-CC'd partner below 50% with only physical attackers on it (not only below 30%) */ \
    X(HPAL_GUARD_HP,            "hpal.guard_hp",               85,   0, 100)   /* ... bits 1 and 4 */ \
    /* unused-abilities audit 2026-11-17 (UNUSED_ABILITIES.md): 1 = cast it, 0 = the behaviour before (off until A/B) */ \
    X(ARCANE_POM,               "arcane.pom",                   0,   0, 1)     /* Presence of Mind -> instant Arcane Blast */ \
    X(ENH_FIRE_ELE,             "enh.fire_elemental",           0,   0, 1)     /* Fire Elemental Totem as burst */ \
    X(ENH_FABLE,                "enh.fable",                    0,   0, 31)    /* Enhancement R1 bits (SpecShamanEnh.h EF_*, FABLE_ENH_R1.md): 1 Grounding Totem on cooldown while a caster / hunter has us as its target (the air slot stays Grounding's: no Windfury Totem vs such a target), 2 earth slot by comp: Earthbind at our feet when snared and out of reach (Earthen Power takes the snares off), Tremor ahead of a warrior's Intimidating Shout, no Strength of Earth over a Tremor / Earthbind we need, Tremor re-drop limit, 4 instant Ghost Wolf between shocks on a kiting ranged target (left for a Wind Shear, on a root, after 6 s), 8 Stoneclaw Totem as a shield under attack below 80% (needs Glyph of Stoneclaw Totem), 16 Shamanistic Rage at 75%, Maelstrom heal below 60% (35% while the target is below 30%) */ \
    /* Shaman R1 (FABLE_SHAMAN_R1.md), all off until A/B */ \
    X(SHAMAN_NO_DEADZONE,       "shaman.no_deadzone",           0,   0, 1)     /* Shaman R1: no "out of dead zone" step for a shaman (it has no minimum range): a non-melee enemy glued to us (Holy paladin) is fought standing */ \
    X(SHAMAN_CURE,              "shaman.cure",                  0,   0, 3)     /* Shaman R1 bits: 1 Cure Toxins when Cleanse Spirit is not known (Elemental): a CC poison / disease on a teammate at once, any other one on ourselves at most every 10 s, 2 Cleansing Totem while a poison or disease sits on a teammate within 30 yd */ \
    X(SHAMAN_ELE_FIRE_ELE,      "shaman.fire_elemental",        0,   0, 1)     /* Shaman R1: Elemental drops Fire Elemental Totem once the fight is on (target below 85% or we are attacked), never next to a breakable CC of ours */ \
    X(SHAMAN_TEAM_HEX,          "shaman.team_hex",              0,   0, 1)     /* Shaman R1, team fights: Hex the free enemy healer (else the free off-target) at any time when the cast is safe, not only while the kill target is below 50% */ \
    X(SHAMAN_ELE_ARENA,         "shaman.ele_arena",             0,   0, 15)     /* Arena R2, Elemental in a team fight with a healer of ours alive (SpecShamanEle.h EA_*, FABLE_ARENA_R2.md): 1 stand and cast under any melee (it kited the whole 2v2 match: 84 kite moves, 0.7 Lightning Bolts, 0 Lava Bursts), shaman utility inside, 2 Purge on a magic absorb shield / heal buff of the enemy we are killing, 4 Hex on the other enemy when no kick reaches the cast, 8 Heroism / Bloodlust once the fight is on */ \
    X(SHAMAN_RESTO2,            "shaman.resto2",                0,   0, 255)     /* Arena R2, Restoration in a team fight (SpecShamanResto.h RS2_*; needs shaman.resto_brain=1): 1 mana (Frost Shock peel only for a partner below 45% / ourselves below 60%, no top-up heals, damage spells only above 70% mana, Healing Wave as the main heal between 35% and 75%), 2 Purge on the absorb shield / heal over time / Prayer of Mending of the enemy our partner hits, 4 Hex on the enemy healer nobody hits, 8 stand and cast while somebody is below 80% (no distance / peek / pillar walks of the healer layer), 16 Earth Shield stays on the partner a melee is on, 32 Heroism / Bloodlust when the partner is on its target, 64 Windfury + Strength of Earth totems next to a fighting melee partner, 128 step into Wind Shear range and sight of the enemy healer */ \
    X(SHAMAN_RESTO_BRAIN,       "shaman.resto_brain",           0,   0, 1)     /* Shaman R1: 1 = the brain drives a Restoration shaman (SpecShamanResto.h); 0 = no spec row, it plays the playerbots AI as before. Per spec: "shaman:2/shaman.resto_brain=1" */ \
    X(SHAMAN_RESTO,             "shaman.resto",                15,   0, 31)    /* Restoration bits (SpecShamanResto.h RS_*; only with shaman.resto_brain=1): 1 Earth Shield with one holder and re-cast limits, 2 heal choice (Riptide early, Healing Wave on Tidal Waves, Chain Heal only when it can jump, Wind Shear on any heal), 4 totems by comp (Tremor ahead of a warlock / priest fear, Grounding for a long cast at us), 8 mana (Mana Tide at shaman.resto_tide_mana, Cleanse Spirit and shock limits, Water Shield upkeep), 16 Ghost Wolf away from a slowed melee. 0 = the file as recovered from 136f586 */ \
    X(SHAMAN_RESTO_NS_HP,       "shaman.resto_ns_hp",          35,   0, 100)   /* Restoration: Nature's Swiftness + Healing Wave on an ally below this HP */ \
    X(SHAMAN_RESTO_TIDE_MANA,   "shaman.resto_tide_mana",      50,   0, 100)   /* Restoration, shaman.resto bit 8: Mana Tide Totem below this mana (without the bit: 35) */ \
    X(SHAMAN_RESTO3,            "shaman.resto3",                0,   0, 255)    /* Restoration R1 2026-11-24 bits (SpecShamanResto.h RS3_*, RSHAM_R1.md; needs shaman.resto_brain=1): 1 no Water Shield over our own Earth Shield (the two replace each other on the shaman: 3 + 2 casts per match under a rogue), 2 Grounding Totem kept up while an enemy with spell CC / a caster is in reach and looks at one of us (every 16 s, above 20% mana), 4 Cleanse Spirit only for a real control (no snare, no poison that a rogue puts back with every hit; Wound Poison only on a target below 50%, every 12 s), 8 team fight mana: Frost Shock peel only for a partner below 45% / ourselves below 60%, no top-up heals, damage spells only above 70% mana (shaman.resto2 bit 1 without its Healing Wave rule), 16 Stoneclaw Totem as an absorb shield under attack below 75% (Glyph of Stoneclaw Totem, in the PvP premade); not over a Tremor Totem that a fear team makes us need unless we are below 40%, 32 Purge any enemy buff worth it (absorb shield, heal over time, Prayer of Mending, the Spellsteal list) every 4 s with the team above 60% and mana above 35%, 64 arena: no walk toward the enemy (offense peek, Wind Shear step) while an enemy is alive but unseen (a rogue in stealth), 128 arena opener (RSHAM R3): while an enemy is unseen Earth Shield goes on us; a partner Sapped by the unseen rogue: back off from the partner (the rogue is next to it and comes for us), Stoneclaw shield (glyph) or Earthbind at our feet, Riptide on us */ \
    X(SHAMAN_RESTO_MANA_FLOOR,  "shaman.resto_mana_floor",      0,   0, 100)   /* RSHAM R3, Restoration with shaman.resto_brain=1 (SpecShamanResto.h RShamOffOk): in a team fight while an enemy healer lives, damage spells (Flame Shock, Lava Burst, Lightning Bolt, Earth Shock, the trained shocks) and buff Purges need own mana above this % unless the target is below 35%; a Purge of an absorb shield on the kill target / partner's target is kept above 35%. Also no offense while an arena enemy is unseen. 0 = off (the Disc disc.mana_floor idea) */ \
    X(SHAMAN_RESTO4,            "shaman.resto4",                0,   0, 1023)   /* RSHAM R4 bits, Restoration with shaman.resto_brain=1 (SpecShamanResto.h RS4_*, RSHAM_R4.md): 1 Water Shield kept up in a team fight (recast once gone with the lowest ally above 60%, refreshed at 1 orb with everyone above 80%), 2 Mana Spring Totem kept within 28 yd in a team fight (team above 70%, every 12 s at most), 4 trained below 60%: Stoneclaw shield below 45%, own Riptide, Earth Shield on us and held there; no Tremor ahead of a fear, kept-up Grounding, Purge or healer Hex, 8 Cleanse Spirit also a damaging disease / curse (Devouring Plague, Curse of Agony, DK diseases) every 5 s above 30% mana (needs shaman.resto3 bit 4), 16 heal economy: Healing Wave on Tidal Waves 35-70%, no Lesser Healing Wave above 65% on a target with our Riptide and under one enemy, Riptide below 75%, 32 Purge economy: the resto3 bit 32 Purge only for an absorb shield (kill target, partner target, healer) or a heal buff on our target every 6 s, 64 the absorb shield on the partner's target Purged at once (1.5 s apart, team above 50%, mana above 15%), 128 arena: under a melee (8 yd) below 90% stand and heal - no pillar / slowed-melee kite (RoleHealer.h), 256 the bait for a ready melee kick is a Lava Burst at the kicker instead of a Lesser Healing Wave fake cast (all heals and totems are Nature: a kicked LHW locked everything for 4 s), 512 Ghost Wolf (SHAMAN_DPS_R1.md, SpecShamanEnh.h ShamWolf, as ele.r1 bit 16) */ \
    X(HUNTER_FABLE_VARIANT,     "hunter.fable_variant",         0,   0, 65535) /* MM bits (SpecHunterMM.h / RoleRanged.h HF_*), 0 = off */ \
    X(HUNTER_R1,                "hunter.r1",                    0,   0, 127)   /* Hunter R1 bits, all three specs (RoleRanged.h HR_*, FABLE_HUNTER_R1.md): 1 healer as the duel target: Viper Sting is the sting (no Serpent Sting over it), Chimera Shot late in it, 2 Silencing Shot waits for the heal of a healer below 60%, 4 Freezing Arrow on a Shadowfiend, 8 Deterrence stands and faces a melee it cannot outrun, 16 Readiness not into a running Deterrence / above 70%, 32 no Wing Clip over our own Wing Clip (Disengage does not wait for more slow), 64 the role-layer bits 16-8192 of hunter.fable_variant act for BM / SV too */ \
    X(HUNTER_R3,                "hunter.r3",                    0,   0, 63)    /* Hunter R3 bits, all three specs (RoleRanged.h H3_*, FABLE_R3.md): 1 1v1 vs a caster whose spells reach 30 yd (Discipline / Holy priest, Holy paladin, Restoration druid / shaman): fight from beyond its range (our shots reach 35-41 yd), step back when it comes closer than 31.5 yd, Concussive Shot on it, 2 Feign Death under a harmful cast at us (the cast is lost; stand up at once), 4 Rapid Fire / Readiness not into Pain Suppression, 8 Aspect of the Viper from 30% mana while a healer is the target (back at 60%), 16 Scatter Shot / Disengage when a priest with Psychic Scream ready comes within 12 yd, 32 1v1 vs a caster: Freezing Arrow on it when it stands still without our damage over time (not below 45%), Viper Sting into the trap */ \
    X(HUNTER_VS_MELEE,          "hunter.vs_melee",              0,   0, 63)    /* Hunter anti-melee bits, all three specs (RoleRanged.h HM_*, HunterVsMelee): 1 the melee on us gets our short hold (MM Scatter Shot, BM Intimidation, SV Wyvern Sting), pet and shots off it, step out (Disengage / Master's Call / walk), Freezing Arrow on it (Freezing Trap at our feet when it stands on us), 2 Deterrence when our health fell 18% in 3 s with a melee within 6 yd or right after a loss of control with the melee on us, facing it, 4 Master's Call on ourselves when snared / rooted with a melee within 8 yd, then Wing Clip / Frost Trap / Disengage back to range, 8 no stand-and-Raptor-Strike ("cannot outrun") while an escape is ready - only when all are on cooldown, 16 pet onto the melee on us (Pin / Web / Venom Web Spray / Sonic Blast on it, BM Intimidation as a peel), 32 arena: Flare while a never-seen enemy is in stealth (between us and our healer) and on the spot a stealthed enemy vanished */ \
    X(DRUID_FERAL,              "druid.feral",                  0,   0, 63)    /* Feral R1 bits (SpecDruidFeral.h FR_*, FABLE_FERAL_R1.md): 1 Cat Form + Prowl inside the duel countdown (opener), 2 Feral Charge is not spent on the stealth approach, 4 a root is shifted off, never trinketed, 8 Maim at 1+ points into Retaliation, 16 Cyclone under our own stun when hurt, then heals, 32 Barkskin inside a stun / Berserk out of a fear */ \
    /* Druid R1, Restoration / Balance (SpecDruidResto.h RD_*, SpecDruidBalance.h BA_*, FABLE_DRUID_RB_R1.md), all off until A/B */ \
    X(DRUID_RESTO,              "druid.resto",                  0,   0, 31)    /* Restoration R1 bits: 1 Abolish Poison never onto its own running buff, a poison whose owner is still on the target stays on, at most one per druid.resto_poison_gap_s (a poison CC on the partner always), 2 mana in a team fight: Lifebloom only on a target below druid.resto_lb_hp (or under an enemy burst cooldown), damage spells only above druid.resto_dmg_mana, no top-up Nourish below 60% mana, 4 trained in a team fight: Lifebloom on ourselves too, Nature's Swiftness is always followed by its Healing Touch (below 70%), 8 the fake cast is a Starfire (Arcane) at the kicker, stopped early - never a Nourish (a kick on it locks every heal), 16 Barkskin inside a stun / fear while attacked */ \
    X(DRUID_RESTO_POISON_GAP_S, "druid.resto_poison_gap_s",     8,   0, 60)    /* ... bit 1 */ \
    X(DRUID_RESTO_LB_HP,        "druid.resto_lb_hp",           85,   0, 101)   /* ... bit 2 */ \
    X(DRUID_RESTO_DMG_MANA,     "druid.resto_dmg_mana",        70,   0, 100)   /* ... bit 2 (without the bit: 40) */ \
    X(DRUID_BALANCE,            "druid.balance",                0,   0, 31)    /* Balance R1 bits: 1 Force of Nature also with a melee on us and into a target below 60%, 2 Barkskin inside a stun / fear while attacked, 4 snared under a melee that is not: stand and cast (Wrath while its kick is down, instants otherwise) instead of the kite, 8 (needs 4) Starfire as fake cast into its ready kick, stopped early, 16 roots / snares shifted off Moonkin to Moonkin in one GCD (a snare only when the shift opens a gap) */ \
    X(DRUID_FORMS,              "druid.forms",                  0,   0, 7)     /* Druid forms (Prebuff.h, SpecDruidResto.h), all trees: 1 battleground in progress, out of combat, an enemy player within 60 yd and no form: Moonkin / Cat / Tree of Life again (the brain is off out of combat in a BG and the playerbots non-combat strategies never shift), 2 Restoration in an ARENA: Cat Form + Prowl in the preparation, kept after the gates open until someone is hurt, an enemy is within 25 yd or 20 s passed (then Tree of Life), 4 Restoration stays in Tree of Life in team fights (no Moonfire / Wrath / Roots offense that leaves the form, it re-enters the tree at once) unless one enemy is left */ \
    X(HEALER_UNSEEN_FIX,        "healer.unseen_fix",            0,   0, 1)     /* Druid R1, every healer (RoleHealer.h LastHealerLeft): an arena enemy that is alive but was never seen (a rogue in stealth since the gates) counts - no "2v1 on the last healer" walk at the enemy healer in the first seconds */ \
    /* Fury warrior (SpecWarriorFury.h) */ \
    X(FURY_INTIM_HP,            "fury.intim_hp",               35,   0, 100) \
    X(FURY_DISARM_SELF_HP,      "fury.disarm_self_hp",         40,   0, 100) \
    X(FURY_DISARM_TGT_HP,       "fury.disarm_tgt_min_hp",      20,   0, 100) \
    X(FURY_HS_RAGE,             "fury.hs_rage",                50,  10, 100) \
    X(FURY_BLOODRAGE_RAGE,      "fury.bloodrage_rage",         20,   0, 100) \
    X(FURY_BLOODRAGE_HP,        "fury.bloodrage_min_hp",       50,   0, 100) \
    X(FURY_ZERKER_BACK_MS,      "fury.zerker_back_ms",       3000, 1200, 10000) \
    X(FURY_ZERKER_RAGE,         "fury.zerker_rage",            25,   0, 100) \
    X(FURY_THROW_MIN_YD,        "fury.throw_min_yd",            8,   5, 30) \
    X(FURY_EXECUTE_HP,          "fury.execute_hp",             20,   0, 20) \
    X(FURY_FABLE,               "fury.fable",                   0,   0, 63)    /* Fury R1 bits (SpecWarriorFury.h FF_*, FABLE_FURY_R1.md): 1 battle stance (+ Bloodrage) for Shattering Throw on Divine Shield / Ice Block, 2 Heroic Fury only on a root or to reset Intercept and no medallion on a mage root (kept for Deep Freeze), 4 Intimidating Shout on a caster we cannot reach inside 8 yd, 8 Recklessness only in the kill window and berserker stance right after the Charge, 16 Berserker Rage as rage when no fear class is around, 32 no Disarm into Evasion / on a shapeshifted druid */ \
    /* mage layer (SpecMageFrost.h MageReflexes) */ \
    X(MAGE_PEEL_FIRST,          "mage.peel_first",              1,   0, 1)     /* instant peel before Blink */ \
    X(MAGE_ROOT_BLINK_MELEE,    "mage.root_blink_melee",        0,   0, 1)     /* out-of-root Blink only vs melee */ \
    X(MAGE_FABLE_VARIANT,       "mage.fable_variant",           0,   0, 65535) /* mage bits (SpecMageFrost.h MF_*), 0 = off */ \
    X(MAGE_TEAM_CC,             "mage.team_cc",                 0,   0, 3)     /* Frost R2, team fights: 1 = Polymorph the free enemy healer at any time (not only in the kill window), 2 = elemental Freeze + Deep Freeze on the enemy healer, Deep Freeze kept for it */ \
    X(MAGE_COLDSNAP_HOLD,       "mage.coldsnap_hold",           0,   0, 1)     /* Frost R2: Cold Snap is kept for after the first Ice Block (Ice Block -> Cold Snap -> Ice Block), not spent on a Frost Nova at full health */ \
    X(MAGE_ICEBLOCK_FIX,        "mage.iceblock_fix",            0,   0, 3)     /* Frost R3: 1 = the Ice Block leave-early rules also run while the block (a stun aura) makes us "controlled", 2 = exit sequence after the block (Ice Barrier at once, Cold Snap when Barrier is down, Arcane Explosion pulses for a stealthed enemy, Frost Nova held) */ \
    X(MAGE_KICK_RESPECT,        "mage.kick_respect",            0,   0, 1)     /* Frost R3: snared with a melee we cannot leave and its Kick ready: a Fireball bait first, then (un-kicked) Frostbolts instead of no cast at all */ \
    X(MAGE_MANA_ECO,            "mage.mana_eco",                0,   0, 7)     /* Frost R2: 1 = no Mana Shield with a healer of ours alive or below 60% mana, 2 = no plain Fire Blast / Ice Lance filler into a target a free enemy healer tops up, 4 = conjure a mana gem out of combat (owner 3v3 2026-11-25) */ \
    X(MAGE_AF,                  "mage.af",                      0,   0, 31)    /* Arcane / Fire R1 bits (SpecMageFire.h AF_*, FABLE_MAGE_AF_R1.md): 1 stand and cast under a melee we cannot leave (Fire: Scorch, Arcane: Arcane Blast; one bait cast into a ready kick), 2 Fire: Scorch instead of a 3.5 s Fireball under fire, 4 duel vs a healer: Counterspell waits for a cast of the healing school below 80%, 8 Fire: Living Bomb not re-bought after two dispels, Arcane: Slow at most every 8 s, 16 Mana Shield dropped below 40% mana */ \
    X(LOCK_FEAR_WINDOW,         "lock.fear_window",             1,   0, 1)     /* warlock plays its own Fear window */ \
    X(WARLOCK_FABLE_VARIANT,    "warlock.fable_variant",        0,   0, 65535) /* Affliction bits (SpecWarlockAffliction.h AF_*), 0 = off */ \
    X(LOCK_DEMO_FIX,            "lock.demo_fix",                1,   0, 7)     /* Demo Meta layer: 1 = Shadow Cleave is queued once per swing and the rotation keeps casting (it spammed the queue every tick and starved the spells: world warlock:1 vs warrior:0 18/32), 2, 4 = reserved */ \
    X(LOCK_VANISH_FIX,          "lock.vanish_fix",              7,   0, 7)     /* warlock: a rogue we no longer see (Vanish) is not swung at: queued Shadow Cleave cancelled + AttackStop (1), pets too (2), Immolation Aura (AoE that ignores stealth: 50590 broke 30 of 49 Vanishes in the Demo bench) off for 2.5 s after he vanished (4) */ \
    X(WARLOCK_R1,               "warlock.r1",                   0,   0, 63)    /* Warlock R1 bits, all three trees (SpecWarlockAffliction.h LR_*, FABLE_WARLOCK_R1.md): 1 a ready kick no longer ends the stand-and-cast rule (warlock.fable_variant 2048 / 4096): fake cast of the other school first, then the casts and Fear are free for 9 s, 2 Fear cast inside our own Death Coil / Howl of Terror to land as it ends, 4 our stun on the target (Shadowfury, Felguard Intercept) is a cast window, 8 Felhunter instead of Succubus when the enemy team has a healer, 16 Curse of Tongues on an enemy healer that is not the kill target, 32 healthstone made before the fight */ \
    X(WARLOCK_R2,               "warlock.r2",                   0,   0, 127)    /* Arena R2 bits, Affliction / Destruction (SpecWarlockAffliction.h LR2_*, FABLE_ARENA_R2.md): 1 the matchup demon really comes out in the arena preparation (Destruction fought with the Imp of the old AI: 0 Spell Locks / Seductions) - Felhunter vs a healer team (with bit 64: Succubus for a Destruction warlock with Improved Succubus), 2 Seduction on the enemy healer that is not the kill target, 4 Fear on that healer whenever the cast is safe (not only with the kill target below 50%), 8 Curse of Agony instead of Curse of Exhaustion in a team fight with our healer alive / on a melee we stand under, 16 Drain Mana on the enemy healer as the filler while our DoTs run and we are not hurt, 32 team fight: no fake cast before the casts under a melee (the kick came 0.56 times per match) */ \
    /* our own CC window, every role (CcWindow.h) */ \
    X(CC_WINDOW,                "cc.window",                    1,   0, 1)     /* bandage / heal / rebuff / position */ \
    X(CC_FINISH_HP,             "cc.finish_hp",                20,   0, 100)   /* kill through our CC below this */ \
    X(CC_CAST_LEAD_MS,          "cc.cast_lead_ms",           1200,   0, 4000)  /* casters: rotation before the end */ \
    X(CC_MELEE_LEAD_MS,         "cc.melee_lead_ms",           300,   0, 3000)  /* melee: attack before the end */ \
    /* rogue, all three trees (SpecRogue.h; per tree: rogue:0/ assa, rogue:1/ combat, rogue:2/ sub) */ \
    X(ROGUE_PREMED_MAX_CP,      "rogue.premed_max_cp",          3,   0, 5)     /* Premeditation at <= this many points */ \
    X(ROGUE_SAP_POOL_ENERGY,    "rogue.sap_pool_energy",       70,   0, 100)   /* Sap own target to pool below this */ \
    X(ROGUE_SPRINT_STEALTH_YD,  "rogue.sprint_stealth_yd",     12,   5, 30)    /* Sprint in the stealth approach beyond */ \
    X(ROGUE_SPRINT_CHASE_YD,    "rogue.sprint_chase_yd",       10,   5, 30)    /* Sprint after a runner beyond */ \
    X(ROGUE_STEALTH_MIN_YD,     "rogue.stealth_min_yd",         6,   0, 30)    /* re-Stealth out of combat beyond */ \
    X(ROGUE_EVASION_HP,         "rogue.evasion_hp",            60,   0, 100) \
    X(ROGUE_VANISH_HP,          "rogue.vanish_hp",             30,   0, 100)   /* defensive Vanish below ... */ \
    X(ROGUE_VANISH_MARGIN,      "rogue.vanish_lose_margin",    10, -50, 50)    /* ... while target HP > ours + this */ \
    X(ROGUE_CLOAK_DOT_HP,       "rogue.cloak_dot_hp",          40,   0, 100) \
    X(ROGUE_RETAL_CHASE_MS,     "rogue.retal_chase_ms",      1500, 0, 6000)    /* walk behind a Retaliation this long */ \
    X(ROGUE_REOPEN_ENERGY,      "rogue.reopen_energy",         60,   0, 100)   /* offensive Vanish re-open: energy */ \
    X(ROGUE_REOPEN_TGT_HP,      "rogue.reopen_tgt_min_hp",     25,   0, 100) \
    X(ROGUE_REOPEN_SELF_HP,     "rogue.reopen_self_min_hp",    30,   0, 100) \
    X(ROGUE_BLIND_HP,           "rogue.blind_hp",              40,   0, 100)   /* Blind reset below ... */ \
    X(ROGUE_BLIND_MARGIN,       "rogue.blind_margin",          15, -50, 50)    /* ... target HP > ours + this */ \
    X(ROGUE_DISMANTLE_TGT_HP,   "rogue.dismantle_tgt_min_hp",  20,   0, 100) \
    X(ROGUE_PREP_HP,            "rogue.prep_hp",               55,   0, 100) \
    X(ROGUE_DANCE_ENERGY,       "rogue.dance_energy",          50,   0, 100)   /* Shadow Dance / pool for it */ \
    X(ROGUE_KIDNEY_CP,          "rogue.kidney_cp",              4,   1, 5) \
    X(ROGUE_KIDNEY_CP_KW,       "rogue.kidney_cp_kw",           2,   1, 5)     /* in the kill window */ \
    X(ROGUE_KIDNEY_STUN_MS,     "rogue.kidney_stun_left_ms",  400,   0, 3000)  /* chain Kidney when the stun has < this */ \
    X(ROGUE_FINISH_CP,          "rogue.finish_cp",              5,   2, 5) \
    X(ROGUE_FINISH_EXEC_HP,     "rogue.finish_exec_hp",        20,   0, 100)   /* finish at 2+ points below this HP */ \
    X(ROGUE_KIDNEY_HOLD_MS,     "rogue.kidney_hold_ms",      2000,   0, 10000) /* hold points if Kidney is back within */ \
    X(ROGUE_KIDNEY_HOLD_TGT_HP, "rogue.kidney_hold_tgt_hp",    35,   0, 100) \
    X(ROGUE_SND_MIN_TGT_HP,     "rogue.snd_min_tgt_hp",        40,   0, 100) \
    X(ROGUE_SND_EARLY_CP,       "rogue.snd_early_cp",           2,   1, 5) \
    X(ROGUE_ADRENALINE_ENERGY,  "rogue.adrenaline_energy",     40,   0, 100) \
    X(ROGUE_SPREE_TGT_HP,       "rogue.spree_tgt_hp",          70,   0, 100) \
    X(ROGUE_FABLE,              "rogue.fable",                  0,   0, 127)    /* Rogue R1 bits (SpecRogue.h RGF_*, FABLE_ROGUE_R1.md): 1 one poison imbue per call (the second no longer cancels the first: Assassination gets its Deadly Poison in the first duel), 2 no strike inside the opener stun that leaves less than the Kidney Shot energy at its end, 4 magic root / held snare vs a kiter: Cloak of Shadows instead of the medallion, 8 Evasion below 85% in a 1v1, 16 Cold Blood only with Envenom / Eviscerate, 32 no opener into Divine Shield / Ice Block (wait behind it in stealth), 64 Assassination: Rupture + Hunger for Blood before Slice and Dice */ \
    /* Discipline priest (SpecPriestDisc.h) */ \
    X(DISC_PAINSUP_HP,          "disc.painsup_hp",             35,   0, 100)   /* Pain Suppression on the low ally */ \
    X(DISC_DESPERATE_HP,        "disc.desperate_hp",           45,   0, 100) \
    X(DISC_SHIELD_SELF_HP,      "disc.shield_self_hp",         90,   0, 101)   /* PW:S self with a melee on us */ \
    X(DISC_SHIELD_STEALER_HP,   "disc.shield_stealer_hp",      92,   0, 101)   /* PW:S self at range vs a Spellsteal mage */ \
    X(DISC_DISPEL_DOTS_HP,      "disc.dispel_dots_hp",         70,   0, 100)   /* self dispel at 1 magic DoT below */ \
    X(DISC_DISPEL_LONEDOT_HP,   "disc.dispel_lonedot_hp",      45,   0, 100)   /* ... a lone non-priest/lock DoT only below */ \
    X(DISC_DISEASE_HP,          "disc.disease_hp",             90,   0, 101)   /* Abolish Disease self */ \
    X(DISC_RENEW_SELF_HP,       "disc.renew_self_hp",          97,   0, 101)   /* trained by melee */ \
    X(DISC_SWD_TGT_HP,          "disc.swd_tgt_hp",             30,   0, 100)   /* SW:Death execute */ \
    X(DISC_BAIT_HP,             "disc.bait_hp",                70,   0, 100)   /* Mind Blast into a ready interrupt above */ \
    X(DISC_BURN_MIN_MANA,       "disc.burn_min_mana",          40,   0, 100)   /* Mana Burn only above this own mana % */ \
    X(DISC_PENANCE_HP,          "disc.penance_hp",             50,   0, 100) \
    X(DISC_PENANCE_KICK_HP,     "disc.penance_kick_hp",        60,   0, 100)   /* Penance through a ready interrupt */ \
    X(DISC_FLASH_HP_HD,         "disc.flash_hp_healerduel",    55,   0, 100) \
    X(DISC_FLASH_HP,            "disc.flash_hp",               70,   0, 100) \
    X(DISC_TOPUP_PENANCE_HP,    "disc.topup_penance_hp",       80,   0, 100)   /* not healer duel / arena eff */ \
    X(DISC_TOPUP_FLASH_HP,      "disc.topup_flash_hp",         85,   0, 100) \
    X(DISC_OFFENSE_SAFE_HP,     "disc.offense_safe_hp",        75,   0, 101)   /* trained: offense when self + low above */ \
    X(DISC_FIEND_MANA,          "disc.fiend_mana",             55,   0, 100)   /* Shadowfiend below this mana % */ \
    X(DISC_TEAM,                "disc.team",                    0,   0, 1048575) /* TEMP Disc teammate arms (SpecPriestDisc.h TX_*) */ \
    X(DISC_KILL_ASSIST,         "disc.kill_assist",             0,   0, 1)     /* Disc R1: offensive GCDs ahead of top-up heals while the kill target is low and the team is safe (SpecPriestDisc.h DiscKillAssist) */ \
    X(DISC_ASSIST_TGT_HP,       "disc.assist_tgt_hp",          40,   0, 100)   /* ... kill target below this (team >= 75%); below 25% the team floor is assist_safe_hp */ \
    X(DISC_ASSIST_SAFE_HP,      "disc.assist_safe_hp",         55,   0, 100)   /* ... lowest ally HP for the execute phase (target < 25%) */ \
    X(DISC_GUARD,               "disc.guard",                   0,   0, 15)    /* Disc bits: 1 (R1) PW:S + Pain Suppression on a hard-CC'd ally under attack, 2 (R1) the same under an enemy burst cooldown (wider list), 4 (R2, redone) we are CC'd and the partner is in danger: Pain Suppression on it through our own stun (glyph), else the PvP trinket, 8 (R2) stun answer: cancel our damage cast, PW:S / Prayer of Mending / Renew / Penance on the CC'd partner at once, Pain Suppression only below guard_stun_ps_hp unless the attacker has a burst cooldown up */ \
    X(DISC_GUARD_PS_HP,         "disc.guard_ps_hp",            70,   0, 100)   /* ... Pain Suppression below this ally HP */ \
    X(DISC_GUARD_STUN_PS_HP,    "disc.guard_stun_ps_hp",       50,   0, 100)   /* ... guard bit 8: Pain Suppression on a CC'd ally with no enemy burst cooldown on it only below this HP */ \
    X(DISC_MANA_ECO,            "disc.mana_eco",                0,   0, 63)    /* Disc bits: 1 (R1) no filler damage (Smite / Holy Fire / Mind Blast / spread DoTs) below eco_filler_mana in a team fight, 2 (R1) Shadowfiend ahead of non-critical heals, 4 (R2) heal order: Penance ahead of Flash Heal whenever a heal is needed, Prayer of Mending / Renew ahead of Flash Heal above 50%, 8 (R2) no bait Mind Blast below eco_filler_mana, 16 (R2) Power Infusion never on a melee / non-mana partner, on ourselves while healing a low ally, 32 (R2) Mana Burn on the enemy healer ahead of Smite / Holy Fire / Mind Blast filler */ \
    X(DISC_ECO_FILLER_MANA,     "disc.eco_filler_mana",        75,   0, 100)   /* ... filler damage only above this own mana % */ \
    X(DISC_REGEN,               "disc.regen",                   0,   0, 7)     /* Disc R2 bits: 1 Hymn of Hope in a safe window (cancelled when the window ends), 2 drink out of combat in a safe window, 4 mana potion (never in an arena) */ \
    X(DISC_REGEN_MANA,          "disc.regen_mana",             50,   0, 100)   /* ... below this own mana % */ \
    X(DISC_REGEN_SAFE_HP,       "disc.regen_safe_hp",          75,   0, 100)   /* ... every ally at or above this HP to start */ \
    X(DISC_REGEN_ABORT_HP,      "disc.regen_abort_hp",         55,   0, 100)   /* ... an ally below this HP ends the Hymn / the drink */ \
    X(DISC_FOCUS,               "disc.focus",                   0,   0, 7)     /* Disc R3 bits (a melee is on us): 1 Psychic Scream first (ahead of PW:S, no announce delay) below focus_scream_hp / under its burst / right after our trinket, 2 self-heal order: PW:S, Penance, Desperate Prayer below focus_desperate_hp, Renew, Inner Focus + Flash Heal, 4 Pain Suppression on ourselves below focus_ps_hp before the next stun (its finisher stun ready and our trinket down, or its burst cooldown), Power Infusion on ourselves only right before a Penance */ \
    X(DISC_FOCUS_SCREAM_HP,     "disc.focus_scream_hp",        75,   0, 101)   /* ... bit 1 */ \
    X(DISC_FOCUS_DESPERATE_HP,  "disc.focus_desperate_hp",     60,   0, 100)   /* ... bit 2 */ \
    X(DISC_FOCUS_PS_HP,         "disc.focus_ps_hp",            55,   0, 100)   /* ... bit 4 */ \
    /* Shadow priest R1 (SpecPriestShadow.h, FABLE_SPRIEST_R1.md), off until A/B */ \
    X(SHADOW_SPREAD,            "shadow.spread",                0,   0, 3)     /* SpecPriestShadow.h ShadowRotation: 1 Vampiric Touch on the other enemy DPS while free to cast, 2 the enemy healer gets no second SW:Pain (our warlock's Fear on it) */ \
    X(SHADOW_FADE,              "shadow.fade",                  0,   0, 1)     /* SpecPriestShadow.h ShadowMaintain: with Improved Shadowform, Fade when a melee is on us and we are snared / rooted (it removes them) */ \
    X(SHADOW_FABLE,             "shadow.fable",                 0,   0, 4095)    /* Shadow R1 bits (SF_*): 2048 PW:Shield on a teammate under attack below 70% (SF_ALLYSHIELD), 1024 Dispersion (SF_DISP) also inside a fear / horror / disorient when the spell allows it, 1 stand and cast under a melee we cannot leave (snared / rooted / it is as fast) and no dead-zone step, 2 no spell into Cloak of Shadows / Anti-Magic Shell / Spell Reflection, 4 PW:Shield up before the hits (any HP, and while a stealthed opponent is around), 8 Dispersion inside a stun under attack (below 70%) and silenced below 50%, 16 Holy fake cast (Mass Dispel, stopped) into a ready Kick / Counterspell, 32 Mass Dispel on Divine Shield / Ice Block, 64 guard: PW:Shield on a teammate under a melee / below 60% (healer first), Psychic Horror on the melee on our healer, no offensive Dispel Magic meanwhile (SPRIEST_R2), 128 our healer trained by a melee: walk into Psychic Scream reach of it and Scream it off, 256 kill window (any enemy DPS below 40%): Psychic Horror, else Silence, on the enemy healer, 512 cast-time spells (Vampiric Touch, Mind Blast, Mind Flay) held only by a ready interrupt or a melee that is on us, not by any melee nearby */ \
    X(SHADOW_DISP_HP,           "shadow.disp_hp",              28,   0, 100)   /* SpecPriestShadow.h ShadowMaintain: Dispersion below this HP while attacked (owner night 2026-11-27: the trained priest went 55% -> dead in 10 s kiting, Dispersion at 28% came too late) */ \
    /* Holy priest R1 (SpecPriestHoly.h, FABLE_HPRIEST_R1.md), off until A/B */ \
    X(HPRIEST_MANA,             "hpriest.mana",                 0,   0, 15)    /* Holy priest R1 bits: 1 no paid bait Mind Blast (a stopped Flash Heal is the fake cast), 2 Shadowfiend ahead of non-critical heals below hpriest.fiend_mana, 4 Hymn of Hope in a safe window below hpriest.hymn_mana, cancelled when the window ends, 8 team fight: no filler damage (Holy Fire / Smite / Mind Blast / DoTs) below hpriest.filler_mana unless the target is below 35% */ \
    X(HPRIEST_FIEND_MANA,       "hpriest.fiend_mana",          65,   0, 100)   /* ... bit 2 */ \
    X(HPRIEST_HYMN_MANA,        "hpriest.hymn_mana",           50,   0, 100)   /* ... bit 4 */ \
    X(HPRIEST_FILLER_MANA,      "hpriest.filler_mana",         70,   0, 100)   /* ... bit 8 */ \
    X(HPRIEST_HEAL,             "hpriest.heal",                 0,   0, 7)     /* Holy priest R1 bits: 1 Circle of Healing only for two hurt allies (one target: only below 45% with Renew already on it and no cast possible), 2 Greater Heal at 2+ Serendipity stacks in the Flash Heal slot below 60%, Inner Focus before it, 4 above 50% Prayer of Mending and Renew before Flash Heal, no top-up Flash Heal below 60% mana in a team fight */ \
    X(HPRIEST_GS,               "hpriest.gs",                   0,   0, 1)     /* Holy priest R1: Guardian Spirit while we can still heal into it - below hpriest.gs_hp on an attacked ally, below hpriest.gs_burst_hp when the attacker has a burst cooldown up or the ally is hard-CC'd (before: below 28% only) */ \
    X(HPRIEST_GS_HP,            "hpriest.gs_hp",               40,   0, 100) \
    X(HPRIEST_GS_BURST_HP,      "hpriest.gs_burst_hp",         55,   0, 100) \
    X(HPRIEST_CLEANSE,          "hpriest.cleanse",              0,   0, 3)     /* Holy priest R1 bits: 1 Abolish Disease on the ally a death knight is on (2+ diseases, or 1 below 80%), 2 Dispel Magic takes a magic snare off a melee partner that is out of reach of its target (Chains of Ice, Frostbolt, Frost Shock), at most every 6 s */ \
    X(BG_FOCUS,                 "bg.focus",                     0,   0, 3)     /* BG R1: objective-aware focus in battlegrounds (Core.h BgFocusTarget); team mask 1 Alliance side, 2 Horde side, 3 both */ \
    X(TEAM_KILL_WINDOW,         "team.kill_window",             0,   0, 1)    /* arena R1: CC the enemy healer when the kill target is low, burst while it is CC'd (Team.h) */ \
    X(TEAM_WINDOW_HP,           "team.window_hp",              50,   0, 100)   /* kill target below this opens the window */ \
    X(TEAM_DEF_TRADE,           "team.def_trade",               0,   0, 1)     /* arena R1: personal defensive early while our healer is hard-CC'd (Team.h) */ \
    X(TEAM_DEF_TRADE_HP,        "team.def_trade_hp",           70,   0, 100)   /* ... below this HP with an enemy on us */ \
    X(TEAM_SHOUT_RUN,           "team.shout_run",               0,   0, 1)     /* arena R1b, warrior (RoleMelee.h HealerCcSwap): the Intimidating Shout on the enemy healer is delivered with Charge / Intercept (8-25 yd) instead of a walk the snared warrior never finishes (1185 walks, 9 Shouts in 192 mirror matches) */ \
    X(TEAM_SHOUT_HP,            "team.shout_hp",               45,   0, 101)   /* ... kill target below this starts the run (melee.killwindow_hp is 45) */ \
    X(TEAM_FOCUS_HEALER,        "team.focus_healer",            0,   0, 63)    /* arena R1b, coach kill target = the enemy healer (Team.h TeamCoachAdjust); bits by the class of our brain DPS: 1 warrior, 2 death knight, 4 paladin, 8 rogue, 16 druid / shaman, 32 ranged */ \
    X(DISC_TEAM_DISPEL,         "disc.team_dispel",             0,   0, 1)     /* arena R1b, Disc: Dispel Magic on the kill target a teammate is hitting when it carries heal buffs (PW:Shield, Renew, Prayer of Mending, Divine Aegis, HoTs, Earth Shield ...) - before: only cooldown buffs */ \
    X(DISC_TEAM_DISPEL_MANA,    "disc.team_dispel_mana",       35,   0, 100)   /* ... only above this own mana % */ \
    X(DISC_TEAM_DISPEL_GAP_MS,  "disc.team_dispel_gap_ms",   3000,   0, 20000) /* ... at most one per this many ms */ \
    X(DISC_BURN_STEP,           "disc.burn_step",               0,   0, 1)     /* arena R1b, Disc with disc.mana_eco bit 32 (RoleHealer.h): team safe - step into Mana Burn range (30 yd) of the enemy healer; the two healers stand 30-45 yd apart, so the burn never had a target in reach */ \
    X(HEALER_KICK_TRADE,        "healer.kick_trade",            0,   0, 7)     /* arena R1c bits (RoleHealer.h; set per spec, meant for healers without instant heals): 1 a needed heal is cast through a ready melee kick instead of being cancelled every time (the kick then is on cooldown), 2 Holy paladin: Aura Mastery first, 4 Holy paladin: Divine Shield as the heal window when the partner is below healer.kick_shield_hp */ \
    X(HEALER_KICK_TRADE_HP,     "healer.kick_trade_hp",        65,   0, 100)   /* ... lowest ally below this */ \
    X(HEALER_KICK_SHIELD_HP,    "healer.kick_shield_hp",       40,   0, 100)   /* ... bit 4: partner below this */ \
    X(MG_MODE,                  "mg.mode",                      0,   0, 255)   /* mind games (MindGames.h, MINDGAMES_R1.md) bits: 1 healers roll real / fake / hold into a ready kick, 2 DPS casters the same, 4 kick timing roll early / late / save / skip by importance, 8 enemy fake casts push our kicks late, 16 an enemy that kicks our casts faster than a fake can stop them gets mostly holds (mg.fast_n / mg.fast_keep), 32 human kicker: an early kick waits mg.hreact_min_ms .. mg.hreact_max_ms and a kick already on its way goes out at a cast that stopped mg.commit_min_ms .. mg.commit_max_ms before it (a fake can bait it), 128 log rolls to Server.log */ \
    X(MG_REAL_W,                "mg.real_w",                   35,   0, 100)   /* bits 1/2: weight of a real cast into the kick */ \
    X(MG_FAKE_W,                "mg.fake_w",                   40,   0, 100)   /* ... of a fake cast (start, stop fake_min..max ms in while the kicker still reaches us) */ \
    X(MG_HOLD_W,                "mg.hold_w",                   25,   0, 100)   /* ... of no cast (the old rule) */ \
    X(MG_URGENT_HP,             "mg.urgent_hp",                40,   0, 100)   /* bit 1: lowest ally below this - a healer never holds */ \
    X(MG_URGENT_REAL,           "mg.urgent_real",               0,   0, 1)     /* MindGames.h (owner 2026-11-27 night): below mg.urgent_hp a healer never fakes either - the heal is real (Resto shaman faked 18x in the last 8 s of a dying teammate) */ \
    X(MG_FAKE_MIN_MS,           "mg.fake_min_ms",             300, 100, 1500)  /* fake cast stopped this far in, at the earliest */ \
    X(MG_FAKE_MAX_MS,           "mg.fake_max_ms",             700, 100, 2000)  /* ... at the latest */ \
    X(MG_LATE_W,                "mg.late_w",                   30,   0, 100)   /* bit 4: % of the kicks that wait for the end of the cast */ \
    X(MG_SAVE_W,                "mg.save_w",                   45,   0, 100)   /* bit 4: % pass-and-save on a filler (half on importance 1, a sixth on 2, none on 3) */ \
    X(MG_SKIP_W,                "mg.skip_w",                   10,   0, 100)   /* bit 4: % no kick at all on a filler (same scaling) */ \
    X(MG_FAKE_LATE,             "mg.fake_late",                15,   0, 50)    /* bit 8: +late % per fake cast seen from that enemy (up to 5) */ \
    X(MG_BIG_HP,                "mg.big_hp",                   50,   0, 101)   /* bit 4: a heal on a target below this is always kicked */ \
    X(MG_FILLER_HP,             "mg.filler_hp",                85,   0, 101)   /* bit 4: a heal on a target at / above this is a filler */ \
    X(MG_REACT_MIN_MS,          "mg.react_min_ms",            100,   0, 1000)  /* bit 4: an early kick waits this long after the cast start, at least */ \
    X(MG_REACT_MAX_MS,          "mg.react_max_ms",            350,   0, 1500)  /* ... at most */ \
    X(MG_LATE_MIN_MS,           "mg.late_min_ms",             300, 300, 1500)  /* bit 4: a late kick when this much of the cast is left, at least */ \
    X(MG_LATE_MAX_MS,           "mg.late_max_ms",             600, 300, 2000)  /* ... at most */ \
    X(MG_FAST_N,                "mg.fast_n",                    2,   1, 20)    /* mg.mode bit 16: an enemy that kicked this many of our casts before mg.fake_min_ms of them had passed is a fast kicker (a fake cannot beat it) */ \
    X(MG_FAST_KEEP,             "mg.fast_keep",                20,   0, 100)   /* bit 16: % of the real / fake weights kept against a fast kicker (the rest goes to hold) */ \
    X(MG_HREACT_MIN_MS,         "mg.hreact_min_ms",           250,   0, 1500)  /* mg.mode bit 32: an early kick waits this long after the cast start, at least (human reaction; replaces mg.react_min_ms) */ \
    X(MG_HREACT_MAX_MS,         "mg.hreact_max_ms",           550,   0, 2000)  /* ... at most (replaces mg.react_max_ms) */ \
    X(MG_COMMIT_MIN_MS,         "mg.commit_min_ms",           150,   0, 1000)  /* bit 32: a kick due this soon after the cast stopped still goes out (wasted), at least ... */ \
    X(MG_COMMIT_MAX_MS,         "mg.commit_max_ms",           250,   0, 1000)  /* ... at most (rolled per cast) */ \
    X(HEALER_DUEL_CLOSE,        "healer.duel_close",            0,   0, 1)     /* R3 (RoleHealer.h): a healer alone against one non-melee enemy that stands beyond 26 yd / out of sight walks in while above 50% health (it only closed in on healers; the answer to hunter.r3 bit 1) */ \
    X(CORE_SHARED_CD_FIX,       "core.shared_cd_fix",           0,   0, 1)     /* arena R1c: the brain keeps the real 5 min cooldown of Recklessness / Retaliation / Shield Wall (the core resets each to the 12 s shared category cooldown when another one is cast; Core.h SharedCdHeld) */ \
    X(CORE_LEDGE_DROP,          "core.ledge_drop",              0,   0, 1)     /* a chase stuck >= 2.5 s on a ledge above its target (no navmesh link for the drop) jumps down onto the ground under the target (Core.h LedgeDrop; Dalaran Sewers DK 2026-11-24) */ \
    X(CORE_FORCED_MOVE,        "core.forced_move",             0,   0, 1)     /* R3: no movement order / stop while the core moves us on a forced spline (Charge, Intercept, Feral Charge, Disengage, knockback, Death Grip pull) - MotionMaster::Clear() ended it after one tick (Core.h ForcedMove) */ \
    X(CORE_NITRO_MELEE_ESCAPE,  "core.nitro_melee_escape",      1,   0, 1)     /* R3: 0 = a melee bot no longer fires Nitro Boosts as a low-HP escape from a melee on it (R3 cells: with 0 Arms won 11 of 96 duels vs an Unholy DK, with the escape 23 of 92 - the default 1 stays; kept as a switch only) */ \
    X(CORE_NITRO_DUEL,          "core.nitro_duel",              1,   0, 1)     /* R3: 0 = no Nitro Boosts in a duel (5% backfire = launched out of the duel area; with core.forced_move the launch is real) */ \
    X(TEAM_FOCUS_SYNC,          "team.focus_sync",              0,   0, 100)   /* arena R1c, teams with two DPS (3v3 / 5v5): coach score bonus for an enemy melee that sits on one of our ranged DPS - our melee comes back to it, both hit the same enemy (Team.h TeamCoachAdjust); 40 = more than the sticky term */ \
    X(TEAM_NO_OFFDOT,           "team.no_offdot",               0,   0, 1)     /* arena R1c, Disc (SpecPriestDisc.h DiscDamage): no SW:Pain on an enemy that is not the kill target while a teammate has a breakable CC (mage, rogue, hunter, warlock, Ret, shaman, druid) */ \
    X(TEAM_BURST_HOLD,          "team.burst_hold",              0,   0, 100)   /* arena R1d, melee (RoleMelee.h): the kit's burst cooldowns wait while the enemy healer is free and above this mana % (0 = off; before: on contact, Bladestorm 11 s into the fight) */ \
    X(TEAM_BURST_HOLD_HP,       "team.burst_hold_hp",          30,   0, 100)   /* ... released when the kill target is below this */ \
    X(TEAM_BURST_HOLD_S,        "team.burst_hold_s",           80,   0, 600)   /* ... or this many seconds after the first melee contact */ \
    X(TEAM_LEASH,               "team.leash",                   0,   0, 1)     /* arena cohesion (Cohesion.h): a DPS bot (brain or old AI) with a living healer walks back when it is beyond team.leash_yd from the healer (or out of its sight beyond 20 yd) - unless its victim is below 25% or the healer has been in hard CC for > 4 s */ \
    X(TEAM_LEASH_YD,            "team.leash_yd",               36,  20, 60)    /* ... leash length */ \
    X(TEAM_LEASH_STOP_YD,       "team.leash_stop_yd",          28,  10, 50)    /* ... the walk back ends inside this with sight of the healer */ \
    X(TEAM_HEALER_RANGE,        "team.healer_range",            0,   0, 1)     /* arena cohesion: a healer (any spec, brain or old AI) walks to its most hurt teammate when that one is beyond team.healer_yd or out of sight beyond 18 yd (not while a melee is on it / casting / another ally in reach is below 55%) */ \
    X(TEAM_HEALER_YD,           "team.healer_yd",              38,  20, 60)    /* ... */ \
    X(TEAM_HEAL_SKIP_IMMUNE,    "team.heal_skip_immune",        0,   0, 1)     /* healer layer: the lowest-ally heal target skips a teammate in Ice Block / Divine Shield (heals fail on it; the healer idled until the block ended) - it heals the next one, or itself, or goes on to damage */ \
    X(CORE_CLOAK_IMMUNE,        "core.cloak_immune",            1,   0, 1)     /* Cloak of Shadows (31224) counts as spell immunity for the priest Disc damage casts and anti-restealth (SpellImmune, Core.h); 0 = old */ \
    X(CORE_TRINKET_FIX,         "core.trinket_fix",             0,   0, 3)     /* BreakCc bits: 1 a CC that ends on damage is not trinketed while a hostile DoT ticks on us (it breaks by itself), 2 an enemy healer that only has us targeted is not a second attacker */ \
    X(HEALER_DUEL_FIX,          "healer.duel_fix",              0,   0, 1)     /* healer duel / "last enemy" mode needs the enemy team to have no unseen (stealthed / vanished) member alive */ \
    X(CORE_AR_FIX,              "core.ar_fix",                  3,   0, 3)     /* anti-restealth fix for EVERY class (AntiRestealth.h), bits as disc.ar_fix: 1 no "runs" cast while the rogue fights an ally, 2 mana floor (disc.ar_mana_hit / disc.ar_mana_dot) */ \
    X(DISC_AR_FIX,              "disc.ar_fix",                  0,   0, 3)     /* anti-restealth bits: 1 no "runs" cast while the rogue fights an ally (its victim, or an ally within 8 yd while it is in combat), 2 mana floor (disc.ar_mana_hit / disc.ar_mana_dot) */ \
    X(DISC_AR_MANA_HIT,         "disc.ar_mana_hit",            40,   0, 100)   /* ... bit 2: cast-time anti-restealth hits (Mind Blast, Holy Fire) only above this own mana % */ \
    X(DISC_AR_MANA_DOT,         "disc.ar_mana_dot",            20,   0, 100)   /* ... bit 2: any anti-restealth cast only above this own mana % */ \
    X(DISC_MANA_FLOOR,          "disc.mana_floor",              0,   0, 100)   /* Disc: while an enemy healer lives (not in a plain 1v1), the offensive filler (Mind Blast, Devouring Plague, Holy Fire, Smite, offensive Penance, SW:Pain on a non-kill target) needs own mana above this % unless the target is below 35% HP; 0 = off (disc.mana_eco bit 1 is the older, team-fight-only version) */ \
    X(DISC_MANA_FLOOR_BURN,     "disc.mana_floor_burn",         0,   0, 100)   /* ... Mana Burn needs own mana above this % (0 = off), on top of its target-mana rules */ \
    X(DISC_OOM_DUEL,            "disc.oom_duel",                0,   0, 1)     /* Disc endgame: last of our team, or only healers left on both sides, and own mana below disc.oom_mana: PW:S on self first, then SW:Pain / Penance / SW:Death on the enemy and the wand; no Prayer of Mending / Flash Heal on a target above disc.oom_heal_hp */ \
    X(DISC_OOM_MANA,            "disc.oom_mana",               15,   0, 100)   /* ... below this own mana % */ \
    X(DISC_OOM_HEAL_HP,         "disc.oom_heal_hp",            50,   0, 100)   /* ... below this HP: Penance on the ally / self, then Flash Heal */ \
    X(HPAL_HL_HP,             "hpal.hl_hp",                  70,   0, 101)   /* hpal.cds bit 8: Holy Light instead of Flash of Light for an ally below this HP % */ \
    X(HPAL_HL_MANA,             "hpal.hl_mana",                25,   0, 100)   /* ... while our mana is above this % */ \
    X(HPAL_CDS,                 "hpal.cds",                     0,   0, 15)     /* arena R1e, Holy paladin bits (owner's guide): 1 Divine Sacrifice while the partner is attacked below 60% (85% under a burst cooldown), 2 Righteous Fury kept up (Improved Righteous Fury), 4 Avenging Wrath as a healing cooldown once Divine Shield is used up, 8 Holy Light instead of Flash of Light for an ally below 70% while mana is above 25% */ \
    X(CTL_MODE,                 "ctl.mode",                     0,   0, 15)    /* arena control (Control.h) bits: 1 enemy healer CC for a kill window, 2 peel CC, 4 healers step in to peel, 8 chain the healer CC */ \
    X(CTL_OFF_HP,               "ctl.off_hp",                  70,   0, 101)   /* bit 1: kill target below this opens a window (or it is stunned, or a teammate bursts) */ \
    X(CTL_OFF_KILL_HP,          "ctl.off_kill_hp",             40,   0, 101)   /* bit 1: short CCs (Coil, HoJ, Scatter, Horror, Silence, Gouge) below this, in a stun or a burst */ \
    X(CTL_OFF_SAFE_HP,          "ctl.off_safe_hp",             60,   0, 100)   /* bit 1: a healer's own offensive CC only with every ally above this */ \
    X(CTL_CHAIN_HP,             "ctl.chain_hp",                85,   0, 101)   /* bit 8: next CC on the enemy healer as the last one ends, kill target below this */ \
    X(CTL_PEEL_HP,              "ctl.peel_hp",                 60,   0, 101)   /* bit 2: a DPS (or we) below this with an enemy on it */ \
    X(CTL_PEEL_HEAL_HP,         "ctl.peel_heal_hp",            85,   0, 101)   /* bit 2: our healer below this with an enemy on it */ \
    X(CTL_PEEL_KILL_HP,         "ctl.peel_kill_hp",            45,   0, 101)   /* bit 2: breakable peel CC on our kill target below this (also: victim our healer < peel_heal_hp, or we heal) */ \
    X(CTL_R3,                   "ctl.r3",                       0,   0, 31)    /* CONTROL_R3 (Control.h), works with or without ctl.mode: 1 go gate - the enemy healer CC only when it converts (kill target < ctl.go_hp, or < ctl.go_burst_hp with our stun / burst), a free damage dealer in reach, full DR; 2 go commit - the enemy healer in hard CC: our DPS bursts + stuns the kill target, our healer damages it; 4 healer go - our healer CCs the enemy healer in a go (walks up to ctl.go_walk_yd for Psychic Scream / HoJ); 8 DR chain - the next healer CC only at full DR; 16 class rules - Deep Freeze (Fingers of Frost) in the table, no fear onto a DoT */ \
    X(CTL_GO_HP,                "ctl.go_hp",                   40,   0, 101)   /* ctl.r3: kill target below this = go */ \
    X(CTL_GO_BURST_HP,          "ctl.go_burst_hp",             65,   0, 101)   /* ctl.r3: kill target below this = go with our stun on it / our burst (running, or ready with bit 2) */ \
    X(CTL_GO_SAFE_HP,           "ctl.go_safe_hp",              55,   0, 101)   /* ctl.r3 bits 2 / 4: our healer joins the go (damage / CC) only with every ally above this */ \
    X(CTL_GO_WALK_YD,           "ctl.go_walk_yd",              18,   0, 30)    /* ctl.r3 bit 4: our healer walks at most this far for a short-reach healer CC */ \
    X(CTL_PEEL_REACH_FIRST,     "ctl.peel_reach_first",         0,   0, 1)     /* Control.h CtlPeel: every peel CC castable from where we stand first (Psychic Horror, Death Coil, Fear), the walk into a short reach (Scream, Howl) only after (bench 2026-11-29: 0 Psychic Horror peels on the warlock's attackers) */ \
    X(CTL_PEEL_LONG_HP,        "ctl.peel_long_hp",             0,   0, 100)   /* Fable S8 review 2026-11-29: Horror / Coil went out at a median 17-19 s with the team above 80% and were on cooldown in 97% of our first-death windows; a peel CC with a cooldown of 90 s or more (Control.h CtlPeel) goes out only with the victim below this (20 more while the attacker bursts), and the Horror / Coil self-peel lines are capped at it (Core.h LongPeelLine); 0 = off */ \
    X(CTL_WHY_LOG,             "ctl.why_log",                  0,   0, 1)     /* diagnostics: Control.h CtlPeel logs, once per 8 s per bot, why no peel CC went out (victim below 60%; per spell the CtlTry line that refused it) */ \
    X(CTL_WALK_YD,             "ctl.walk_yd",                  8,   0, 20)    /* walk at most this far into the reach of a CC */
// A second X-list (mage.peel, MAGE_PEEL_R1.md); expanded after BRAIN_PARAMS at both sites below. (The C2018 "unknown
// character 0x5c" of gate builds mp1 / mp2 was a literal "\n" in a warlock.r3 line, not the list length.)
#define BRAIN_PARAMS_2(X) \
    X(MAGE_PEEL,                "mage.peel",                    0,   0, 31)    /* MAGE_PEEL_R1.md (SpecMageFrost.h MagePeel) bits: 1 peel a melee off a pressed teammate without breakable CC - Water Elemental Freeze (root), then Deep Freeze (stun); 2 walk-in Frost Nova for our healer below mage.peel_nova_hp; 4 Cone of Cold / Frostbolt slow when no root is left; 8 kite a melee on us toward our healer (her sight and range, Core.h HealerKitePoint); 16 Deep Freeze on a frozen melee while the root is still on */ \
    X(MAGE_PEEL_HEAL_HP,        "mage.peel_heal_hp",           85,   0, 101)   /* mage.peel bits 1 / 4: our healer below this with a melee on her */ \
    X(MAGE_PEEL_HP,             "mage.peel_hp",                60,   0, 101)   /* mage.peel bits 1 / 4: another teammate below this with a melee on it */ \
    X(MAGE_PEEL_NOVA_HP,        "mage.peel_nova_hp",           50,   0, 101)   /* mage.peel bit 2: our healer below this - walk in and Frost Nova the melee on her */ \
    X(MAGE_PEEL_WALK_YD,        "mage.peel_walk_yd",            6,   0, 15)    /* mage.peel bit 2: walk at most this far beyond Frost Nova reach for it */ \
    X(MAGE_PEEL_KITE_MIN,       "mage.peel_kite_min",           0,   0, 30)    /* mage.peel bit 8: 0 = pull to 12 yd of our healer; > 0 = stay this far .. 30 yd from her, in her sight (MAGE_PEEL_R1.md) */ \
    X(DISC_TRAINED,             "disc.trained",                 0,   0, 63)    /* HEALER_SURVIVAL_R1.md (SpecPriestDisc.h DiscTrained*), team fight, a free enemy melee on us: 1 no damage / enemy dispels, PW:S on ourselves first; 2 early self defensives (Pain Suppression, Psychic Scream through DoTs, Desperate Prayer); 4 the Scream also for a melee on a teammate in reach; 8 (any fight) no Dispel Magic on a unit with Unstable Affliction - it silences us; an ally's hard CC still gets it; 16 (TEAM3V3_PURE_BLUE_R1) no bait Mind Blast while trained (the DiscEmergency fake cast bypassed bit 1); 32 with bit 8: an ally carrying Unstable Affliction is dispelled only for a magic stun / fear / horror / Polymorph / charm with 4 s+ left (not a silence) */ \
    X(DISC_TRAINED_PS_HP,       "disc.trained_ps_hp",          50,   0, 101)   /* disc.trained bit 2: Pain Suppression on ourselves below this (+15 with two melee on us) */ \
    X(DISC_TRAINED_SCREAM_HP,   "disc.trained_scream_hp",      90,   0, 101)   /* disc.trained bit 2: Psychic Scream the melee on us below this */ \
    X(DISC_TRAINED_DP_HP,       "disc.trained_dp_hp",          60,   0, 101)   /* disc.trained bit 2: Desperate Prayer below this */ \
    X(CORE_CLOAK_AOE,           "core.cloak_aoe",               1,   0, 1)     /* DISC_DUEL_R1.md (Core.h AoeAllResist, every class): no harmful magic AoE centred on us (Psychic Scream, Frost Nova, Howl of Terror ...) when every enemy player in its reach has Cloak of Shadows / a full immunity / is immune to it; 0 = old */ \
    X(DISC_DUEL,                "disc.duel",                    0,   0, 7)     /* DISC_DUEL_R1.md (SpecPriestDisc.h DiscDuelStep), 1v1 vs one enemy melee: 1 Psychic Scream on cooldown (in reach, not into Cloak / immunity / our CC, DR at most half, through our own DoTs, no announce delay); 2 his Cloak of Shadows ends within 1 s and the Scream is ready by then: keep the GCD free for it; 4 a stealth class: SW:Pain on him before Hymn of Hope (no restealth during the channel) */ \
    X(DISC_DUEL_HOLD_HP,        "disc.duel_hold_hp",           40,   0, 101)   /* disc.duel bit 2: hold the GCD only above this own HP */ \
    X(MAGE_VS_HEALER,           "mage.vs_healer",               0,   0, 15)    /* HEALER_SURVIVAL_R1.md (SpecMageFrost.h MVH_*), the last enemy is a healer: 1 step out of its 10 yd (HoJ, Judgement) while it is slowed / rooted; 2 Polymorph it for Evocation below mage.vsh_mana; 4 Deep Freeze held until it is below mage.vsh_df_hp or its trinket is down; 8 Spellsteal its Divine Plea / Sacred Shield / Hand of Freedom at any mana */ \
    X(MAGE_VSH_MANA,            "mage.vsh_mana",               35,   0, 100)   /* mage.vs_healer bit 2: Polymorph + Evocation below this mana */ \
    X(MAGE_VSH_DF_HP,           "mage.vsh_df_hp",              60,   0, 101)   /* mage.vs_healer bit 4: Deep Freeze on the last enemy healer only below this */ \
    X(WARLOCK_R3,               "warlock.r3",                   0,   0, 1023)  /* WARLOCK_R2.md (SpecWarlockAffliction.h LR3_*): 1 kite while an instant DoT is due, 2 Fear picks (clean healer, full DR; peel our healer), 4 Coil / Howl peels, 8 Spell Lock on heals that matter, 16 healthstone then potion, 32 safe Life Tap, 64 enemy healer kept clean, 128 no re-curse for 10 s after a decurse, 256 kite only while our Shadow school is kick-locked, 512 the peels of 2 / 4 also for any teammate under a melee (not only our healer) */ \
    X(WARLOCK_PET_R,            "warlock.pet_r",                0,   0, 7)     /* Fable S8 review 2026-11-29 (felhunter with real cooldowns): 1 the felhunter acts while the warlock is in CC (BrainImpl.h Controlled branch: LockPet), 2 Devour Magic may take a magic CC off the warlock himself, 4 Spell Lock without a cast: a 3 s silence on the free enemy healer while another enemy is below 35% */ \
    X(WARLOCK_UA_FIRST,         "warlock.ua_first",             0,   0, 7)     /* Fable Disc review 2026-11-29 (UA on 10-30% of dispelled targets, backlash 0.15-0.97/match): with an enemy magic dispeller (priest / paladin) alive, 1 Unstable Affliction before the instant DoTs on the main target, 2 UA also on the second-target DoT loop, 4 a paladin counts as the dispeller, a priest does not */ \
    X(TEAM_DISPEL_MUST,         "team.dispel_must",             0,   0, 1)     /* Fable Disc review 2026-11-29 (our SP offensive dispel 0.0-0.1/match, Pain Suppression in no list): StealWorth takes Pain Suppression / HoP / Wrath / BL / PI / HoF / Innervate / HoS at any buff ratio, PW:S below 70%; the priest's 8 s lean limit does not hold for Pain Suppression / PW:S */ \
    X(CORE_TRINKET_CLEAVE_HP,   "core.trinket_cleave_hp",       0,   0, 100)   /* Fable 2026-11-30 (Core.h BreakCc; warlock trinketed the first Kidney at 60%+ with our healer free, median 13 s, died inside the cooldown): 2+ enemies on us, a finisher stun or a long CC break the CC only below this HP, with our healer CC'd / dead, a partner low or a bursting stunner; 0 = off */ \
    X(MG_URGENT_JUKE,           "mg.urgent_juke",               0,   0, 1)     /* Fable 2026-11-30 (MindGames.h; vs DK teams 79% of urgent real heals into a ready kick were kicked): below mg.urgent_hp the first roll per ready kick is one fake (at most one per 3 s), then real */ \
    X(WARLOCK_CIRCLE_R,         "warlock.circle_r",             0,   0, 7)     /* Fable 2026-11-30 (SpecWarlockAffliction.h; the circle out of Teleport range 12.5 of 15.5 free low s per match): 2 re-place a circle over 34 yd away while no melee is within 8 yd, 4 vs a priest healer + a melee "to range" stops at 34 yd from the circle while Teleport is ready (another enemy in range or a step back); bit 1 reserved */ \
    X(WARLOCK_WOTF,             "warlock.wotf",                 0,   0, 1)     /* 2026-11-30 (S8 seat split: Horde seat 44% vs Alliance 23%, Undead WotF breaks our Fears): 1 a ready Will of the Forsaken counts as a free fear break in LockFreeBreak, so the cast Fear peel / chain / healer Fear skips an Undead with it ready */ \
    X(SHADOW_ALLYSHIELD_HP,     "shadow.allyshield_hp",        70,   0, 101)   /* 2026-11-30 SF_ALLYSHIELD (shadow.fable 2048): a hit teammate below this HP gets PW:Shield (101 = at any HP; our healer under a melee always) */ \
    X(WARLOCK_SFURY_GO,         "warlock.sfury_go",             0,   0, 101)   /* LSD_PREP.md (Fable 2026-12-01): Destruction Shadowfury as the go stun on the kill target (not only on a melee on us) when it is below this HP or the enemy healer is in CC / gone; the stun window then casts Chaos Bolt / Conflagrate into it (0 = off) */ \
    X(CTL_HORROR_DISARM,        "ctl.horror_disarm",            0,   0, 1)     /* FERAL_REVIEW.md test 2 (Control.h CtlPeel): Psychic Horror (3 s horror + 10 s main-hand / ranged disarm) on another attacker of the same victim when the chosen one is a druid in Cat / Bear form (the disarm does nothing to it) */ \
    X(CORE_DS_PIPE_BAN,         "core.ds_pipe_ban",             1,   0, 1)     /* Core.h DalaranPipeBan (owner 2026-12-02): after the gates no bot stays in a Dalaran start pipe - walk to the tip, jump down toward the middle (every bot, default on) */ \
    X(CORE_NO_ENEMY_MOVE,       "core.no_enemy_move",           1,   0, 1)     /* Core.h NoEnemyMove (owner 2026-12-02): arena after the gates, no enemy visible, no stealthed teammate: walk to our side's spot by the middle pillar (playerbots' arena spots) instead of standing at the start (every bot, default on) */ \
    X(SHADOW_POT_MANA,          "shadow.pot_mana",              0,   0, 100)   /* SpecPriestShadow.h ShadowMaintain (owner 2026-12-02, Pure OOM at 92 s, never drank): an arena mana potion below this own mana % (0 = off) */ \
    X(TEAM_RANGED_FOCUS,       "team.ranged_focus",            0,   0, 100)   /* RSHAM_DK_REVIEW.md test 1 (Core.h coach): teams without brain melee keep the kill target with this sticky score instead of 20, and an enemy DK DPS above 35% gets -20 while another enemy DPS lives (0 = off) */ \
    X(ROGUE_OWNER,            "rogue.owner",                 0,   0, 63)    /* ROGUE_OWNER_R1.md (SpecRogue.h RGO_*), play like the owner's Assassination rogue: 1 stealth kept until the opener lands (the 6 s give-up counts time in reach, not the run-in), 2 an unseen arena enemy: wait in stealth by our healer and open on the stealther, 4 Assassination: Envenom before Slice and Dice, 8 Kidney Shot only in a kill window (target low / enemy healer in CC / no healer), 16 Evasion early in team fights too, 32 no Kick on a healer's damage cast */ \
    X(ROGUE_OWNER_KIDNEY_HP,    "rogue.owner_kidney_hp",       60,   0, 101)   /* rogue.owner bit 8: Kidney Shot on a target below this (or with the enemy healer in CC / gone) */ \
    X(ROGUE_OWNER_WAIT_MS,      "rogue.owner_wait_ms",      20000,   0, 60000) /* rogue.owner bit 2: longest stealth wait for an unseen enemy (ms since the wait began) */ \
    X(FERAL_CTL,                "feral.ctl",                    0,   0, 63)    /* FERAL_CTL_R1.md (FeralCtl.h FC_*), Feral arena control: 1 proc Cyclone on the enemy healer in the kill window, 2 keep the proc for it (no Roots, an expiring proc still used), 4 proc Cyclone on the peeler, 8 Maim with the healer in CC, 16 Bear Form for Feral Charge / Bash on a heal, 32 hold the plain stun Maim while the healer is free */ \
    X(FERAL_CTL_HP,             "feral.ctl_hp",                60,   0, 101)   /* feral.ctl bit 1: kill target below this = kill window (also stunned / burst); bit 16: below this + 25 */ \
    X(FERAL_CTL_PEEL_HP,        "feral.ctl_peel_hp",           65,   0, 101)   /* feral.ctl bit 4: Cyclone the enemy DPS on our healer below this */ \
    X(FERAL_DEF,                "feral.def",                    0,   0, 7)     /* DEF_FERAL_WARRIOR_R1.md (FeralCtl.h FeralDef, FDF_*), low-HP survival: 1 Dire Bear Form + Enrage + Frenzied Regeneration (+ Survival Instincts, Barkskin) below feral.def_hp while attacked, back to Cat once it is over; 2 in that bear, Bash the melee on us; 4 only with physical pressure (a melee in 8 yd / a hunter on us) */ \
    X(FERAL_DEF_HP,             "feral.def_hp",                40,   0, 101)   /* feral.def bit 1: go bear below this */ \
    X(FERAL_DEF_BACK_HP,        "feral.def_back_hp",           60,   0, 101)   /* feral.def bit 1: Frenzied Regeneration over - back to Cat above this (or after 14 s) */ \
    X(ARMS_DEF,                 "arms.def",                     0,   0, 31)    /* DEF_FERAL_WARRIOR_R1.md (SpecWarriorArms.h ArmsDef, AD_*): 1 no Recklessness below 80% or with 2+ enemies on us; 2 Intervene to our healer / a teammate below arms.def_hp; 4 Defensive Stance held below arms.def_hp while attacked; 8 Shield Wall (one-hander + shield from the bags) below arms.def_wall_hp; 16 put a one-hander + shield into the bags (bench kit) */ \
    X(ARMS_DEF_HP,              "arms.def_hp",                 40,   0, 101)   /* arms.def bits 2 / 4 */ \
    X(ARMS_DEF_WALL_HP,         "arms.def_wall_hp",            35,   0, 101)   /* arms.def bit 8 */ \
    X(HUNTER_MELEE,             "hunter.melee",                 0,   0, 15)    /* HUNTER_MELEE_R1.md (RoleRanged.h HMM_*), all hunter specs: 1 fight a melee we cannot outrun face to face (not only once every escape is down), 2 the swing itself (face into the 120 deg swing arc, Raptor Strike not re-queued, Mongoose Bite, Counterattack, Wing Clip kept up), 4 Freezing Trap at our feet before Frost Trap, 8 Feign Death to drop the melee when low with Disengage / Deterrence down */ \
    X(CORE_HEAL_WALK_FIX,       "core.heal_walk_fix",           0,   0, 1)     /* HEALWALK_GEAR_R1.md (Cohesion.h, W5): a healer does not start / stops a team.healer_range walk while its hurt teammate (below core.heal_walk_hp) is within core.heal_walk_yd and in sight - the heal layer casts instead (before: walked on to 28 yd, no heal on the way); "another ally in reach below 55%" also counts out to core.heal_walk_yd */ \
    X(CORE_HEAL_WALK_HP,        "core.heal_walk_hp",           90,   0, 101)   /* core.heal_walk_fix: the walk goal is heal-worthy below this HP% */ \
    X(CORE_HEAL_WALK_YD,        "core.heal_walk_yd",           39,  20, 40)    /* core.heal_walk_fix: heal reach (GetDistance, edge to edge; 40 yd heals) */ \
    X(ELE_R1,                   "ele.r1",                       0,   0, 63)    /* SHAMAN_DPS_R1.md, Elemental (SpecShamanEle.h ER1_*): 1 Wind Shear kept for heals / CC (no kick on a healer's damage cast, RoleRanged.h ShamKickSave), 2 Elemental Mastery only into a ready Lava Burst on our Flame Shock target (not as the ranged layer's opener burst), 4 Thunderstorm peel for our healer (a free melee on her within its 10 yd), 8 team fight: no Flame Shock on the enemy healer while our Hex can be used on it (the DoT blocks the Hex), 16 Ghost Wolf (SpecShamanEnh.h ShamWolf, arena only): out of combat at the gate while walking with nobody in reach, or one straight escape run to our healer (healer: to the partner) more than 15 yd away from a slowed / rooted / controlled melee out of melee range, no free enemy caster within 40 yd, mana >= 40%, below 85%; 32 Grounding kept up vs a Death Knight with Death Grip ready within 35 yd while a teammate is within 20 yd (LSD_REVIEW.md) */ \
    X(ENH_R1,                   "enh.r1",                       0,   0, 127)    /* SHAMAN_DPS_R1.md, Enhancement (SpecShamanEnh.h NR1_*): 1 Wind Shear kept for heals / CC (RoleMelee.h MeleeInterrupt), 2 totem economy: a Tremor that a fear team needs stays (no Strength of Earth over it, re-drop 10 s apart unless somebody is feared), 4 Maelstrom 5: instant Hex on the free enemy healer in a kill window, instant Healing Wave on our healer below 40%, 8 Shamanistic Rage below 80% under attack or while stunned with an enemy on us, 16 Heroism once the team fight is on (in melee, target below 80% or the enemy healer in hard CC), 32 Purge economy: a defensive buff is purged only with no Stormstrike / Lava Lash / Earth Shock ready, on Hand of Freedom / Protection, or on a target below 50%, 64 Ghost Wolf (SpecShamanEnh.h ShamWolf, arena only): out of combat at the gate while walking with nobody in reach, or one straight escape run to our healer (healer: to the partner) more than 15 yd away from a slowed / rooted / controlled melee out of melee range, no free enemy caster within 40 yd, mana >= 40%, below 50%; the gap closer on a runner gets the mana guard in combat */ \
    X(CORE_RACIAL,              "core.racial",                  0,   0, 63)    /* Racial.h (owner 2026-11-26): racial actives in a fight, bits 1 Shadowmeld dodges a CC / 1.5 s+ cast at us, 2 Arcane Torrent on a heal / CC / long cast within 8 yd and on the enemy healer in the kill window, 4 War Stomp (same + a melee on a non-melee below 60%), 8 Blood Fury / Berserking for ranged and healers, 16 Escape Artist for ranged and healers, 32 Stoneform off a bleed / poison / disease under a melee below 85% */ \
    X(CORE_TRINKET_TRAIN_HOLD,  "core.trinket_train_hold",      0,   0, 1)     /* SPRIEST_R2 (Core.h BreakCc): a healer above 80% keeps the medallion through a stun of 3 s or less even with 2+ enemies on it (no partner low, no stun chain) */ \
    X(ROGUE_SAP_REACT_MS,       "rogue.sap_react_ms",           0,   0, 3000)  /* SpecRogue.h RogueSapReady (owner 2026-11-27): a Sap target must have been in Sap range this long first (+0-50% per bot and target); bots sapped 0.2-0.4 s after reach. 0 = off */ \
    X(CORE_REACH_UP,            "core.reach_up",                1,   0, 1)     /* Core.h ReachUp (owner 2026-12-02, Blade's Edge bridge): a chase target 3.5+ yd above us, no height gained for 2.5 s -> a full long path (the ramp round) followed as one spline (every bot, default on) */ \
    X(CORE_ARENA_UNSTUCK,       "core.arena_unstuck",           1,   0, 1)     /* Core.h ArenaUnstuck (owner 2026-11-27, Dalaran Sewers start ledge): a bot that has not moved for 5 s with its nearest teammate 15+ yd away and 2.5-25 yd below jumps down next to it (every bot, every arena; default on) */ \
    X(TEAM_CC_CHAIN,          "team.cc_chain",                0,   0, 1)     /* TeamChain.h (owner 2026-11-27): an enemy that just broke our CC with its medallion / EMFH / WotF gets the next CC from one teammate with its CC ready (Polymorph, Fear, Hex, Cyclone, Repentance, Horror ...), DR allowed, not on our kill target */ \
    X(TEAM_CC_CHAIN_REACT_MS,   "team.cc_chain_react_ms",     600,   0, 3000)  /* team.cc_chain: earliest reaction after the enemy's break (human-like) */ \
    X(TEAM_CC_CHAIN_WINDOW_MS,  "team.cc_chain_window_ms",   3500, 500, 10000) /* team.cc_chain: latest moment after the break */ \
    X(TEAM_LOCK,                "team.lock",                    0,   0, 63)    /* HEALER_LOCKDOWN_DESIGN.md (Fable): 1 the lone enemy healer is kept clean (no DoT / damage from us), 2 it is not our kill target while an enemy DPS lives, 4 Hex -> Fear -> half Fear cycle on it (TeamChain.h TeamLockdown), 32 v3 (Fable review q20): Cast() refuses any damage spell on the kept-clean healer (Corruption / Flame Shock / Devouring Plague leaked from other rules), two enemies on a teammate stop the cycle only below 70%, the older warlock healer Fear yields only while the cycle can act */ \
    X(CORE_PILLAR_KITE,         "core.pillar_kite",             0,   0, 15)    /* PILLAR_KITE_DESIGN.md (Fable 2026-11-29): 1 anchor at a pillar (not built yet), 2 orbit (not built yet), 4 rule C - a ranged DPS (not hunter) with a melee on it it cannot outrun and no gap stands and casts instead of running, 8 healer - Reposition band 36 yd while a partner is trained, no keep-distance step unless a melee has us as victim within 8 yd */ \
    X(CORE_PET_CD,              "core.pet_cd",                  0,   0, 1)     /* Fable 2026-11-29: the brain casts pet spells with pet->CastSpell, which never starts the creature cooldown (the core adds it in PetHandler.cpp / PetAI.cpp), so Gnaw (60 s) came every ~4 s and Devour Magic ignored its 8 s; 1 = start the cooldown after each brain pet cast (BtPetCast, Core.h) */ \
    X(CORE_PK_REACH,            "core.pk_reach",               18,   0, 40)    /* core.pillar_kite: a pillar whose edge is within this of us is used for the orbit */ \
    X(CORE_PK_ANCHOR_WALK,      "core.pk_anchor_walk",         25,   0, 40)    /* core.pillar_kite bit 1: walk at most this far to the anchor pillar */ \
    X(CORE_PK_BAND,             "core.pk_band",               2.5,   1, 8)     /* core.pillar_kite: ring radius = pillar radius + this */ \
    X(CORE_PK_HEALER_MAX,       "core.pk_healer_max",          30,  10, 40)    /* core.pillar_kite: a ring point must be within this of our healer and in her sight */ \
    X(TEAM_PET_PEEL_HP,       "team.pet_peel_hp",             0,   0, 100)   /* bench 2026-11-29 (DK ghoul Gnaw in 205 of 232 Resto shaman deaths): a warlock Fears an enemy pet in melee on our healer below this HP (Death Coil 25 points lower); 0 = off (TeamChain.h TeamPetPeel) */ \
    X(TEAM_DISPEL_LEAN,       "team.dispel_lean",             0,   0, 1)     /* Fable 2026-11-29: Earth Shield loses one charge per dispel (SPELL_ATTR7_DISPEL_REMOVES_CHARGES), so our Shadow priest spent 40% of his casts vs Ret/DK/RSham on it; 1 = the priest, felhunter and RSham offensive dispels skip Earth Shield, Sacred Shield and Nature's Swiftness, take Bloodlust / Heroism, and the priest dispels at most once per 8 s unless Wrath, Bloodlust or Protection is up */ \
    X(TEAM_SOULWELL,           "team.soulwell",                0,   0, 1)     /* owner 2026-11-28: in the arena preparation a warlock gives every teammate without a Fel Healthstone the one its Soulwell makes (Prebuff.h; humans too) */ \
    X(TEAM_TREMOR_KILL,        "team.tremor_kill",             0,   0, 1)     /* Fable review q23: a warlock's demon kills an enemy Tremor Totem within 30 yd of an enemy (Core.h TeamTremorKill), then back to its work */ \
    X(TEAM_TREMOR_FEAR,        "team.tremor_fear",             0,   0, 1)     /* Fable review q20 (a Fear on a Resto shaman held 1.0 s of 8): no Fear / Psychic Scream on an enemy within 30 yd of an enemy Tremor Totem (warlock healer Fear, the lockdown Fear, the lockdown Scream) */ \
    X(TEAM_LOCK_PEEL_HP,        "team.lock_peel_hp",           45,   0, 100)   /* team.lock: below this HP on a teammate (or two enemies on one) the lockdown waits - peels first */ \
    X(TEAM_OPENER_HOLD,         "team.opener_hold",             0,   0, 1)     /* Calls.h TeamOpenerHold (owner 2026-11-27): arena, a stealthed real player on our team and nobody of ours in combat yet (first 60 s): the team waits out of the enemies' sight (a pillar spot) so he gets his Sap / opener */ \
    X(CORE_CAST_VICTIM,         "core.cast_victim",             0,   0, 1)     /* (SpecMageFrost.h MeleeEta) casters: only a melee that is on us (victim / target) holds or cancels a cast-time spell, not any free melee nearby - Mage, Warlock, Shadow, Elemental, Balance */ \
    X(CORE_KITE_VICTIM,         "core.kite_victim",             0,   0, 1)     /* SPRIEST_R2.md (RoleRanged.h): a ranged bot kites only a melee that is on it (victim / target), not any free melee within 8 yd (Shadow priests ran from the melee training their warlock) */ \
    X(TEAM_FOLLOW_HUMAN,        "team.follow_human",            0,   0, 2)     /* TEAM3V3_PURE_BLUE_R1.md (Core.h UpdateCoach), arena: 1 the coach's kill target = the real player's target once it has held team.follow_ms (not while it is immune, in our breakable CC, out of reach, or the player is CC'd / has no target); 2 = 1 plus bench test mode: a brain melee DPS of our team stands in for the human */ \
    X(TEAM_FOLLOW_MS,           "team.follow_ms",            1000, 200, 3000)  /* team.follow_human: the human's target must hold this long before the team switches */ \
    X(DISC_PRESS,               "disc.press",                   0,   0, 7)     /* TEAM3V3_PURE_BLUE_R1.md (SpecPriestDisc.h DiscPress*), team fight, any teammate under pressure (2+ enemies on it, or below disc.press_hp with one): 1 heal first - no damage spell, Mana Burn, wand, offensive dispel or bait, Shadowfiend only below disc.press_fiend_mana; 2 Psychic Scream when 2+ enemy melee units (pets count: the DK ghoul) are on us below disc.press_scream_hp; 4 Fear Ward back on cooldown in combat vs a fear comp (priest / warlock / warrior with Intimidating Shout), on the pressed teammate a fearer is next to, else on ourselves */ \
    X(DISC_PRESS_HP,            "disc.press_hp",               70,   0, 101)   /* disc.press: a teammate below this with one enemy on it is under pressure */ \
    X(DISC_PRESS_FIEND_MANA,    "disc.press_fiend_mana",       30,   0, 101)   /* disc.press bit 1: Shadowfiend under pressure only below this own mana */ \
    X(DISC_PRESS_SCREAM_HP,     "disc.press_scream_hp",        80,   0, 101)   /* disc.press bit 2 */ \
    X(MAGE_TEAM,                "mage.team",                    0,   0, 3)     /* TEAM3V3_PURE_BLUE_R1.md (SpecMageFrost.h MageTeamPeel): 1 peel the enemy bursting on a teammate (Avenging Wrath, Recklessness, Death Wish, Bladestorm-free burst list) or the melee training our pressed healer (DK + ghoul): Deep Freeze when frozen, else elemental Freeze, Polymorph (no DoT, nobody of ours on it), Frost Nova in reach; 2 keep Deep Freeze for that peel while a teammate is under melee pressure (no shatter / kill-window Deep Freeze unless the target is below 25%) */ \
    X(RSHAM_R6,                 "rsham.r6",                     0,   0, 63)      /* RSHAM_MANA_DESIGN.md (Fable 2026-11-29), SpecShamanResto.h: 1 heal first - a teammate below rsham.heal_first_hp and a heal castable: no Frost Shock / Earthbind / Purge / Earth Shield / Hex / kept-up Grounding / Mana Spring / Water Shield / Lust, Cleanse only a real control; 2 Healing Wave on Tidal Waves up to rsham.hw_tw_hp; 4 no Cleanse of Wound Poison / DK diseases / DoTs with anyone below 60%; 8 Grounding kept up vs a Feral within 30 yd whoever it targets (FERAL_REVIEW.md); 16 Nature's Swiftness only when the Healing Wave can go out now - not silenced / school-locked (RSHAM_DK_REVIEW.md test 3) */ \
    X(RSHAM_HEAL_FIRST_HP,      "rsham.heal_first_hp",         50,   0, 100)     /* rsham.r6 bit 1 */ \
    X(RSHAM_HW_TW_HP,           "rsham.hw_tw_hp",              75,   0, 100)     /* rsham.r6 bit 2 */ \
    X(RSHAM_R5,                "rsham.r5",                     0,   0, 511)     /* RSHAM_R5.md, Restoration with shaman.resto_brain=1 (SpecShamanResto.h RS5_*), team fights: 1 Runic Mana Potion / Injector below rsham.pot_mana (own HP 50%+, not in hard CC; both brain healers carry one and never drank it in an arena), 2 Earth Shield stays on the partner (on us only below rsham.es_self_hp with the partner above 70%) and goes back on it as soon as it is gone, 4 Purge a key magic buff on an enemy in 30 yd (Hand of Protection / Freedom, Power Infusion, Innervate, Divine Plea, Fear Ward) every 3 s, also below shaman.resto_mana_floor */ \
    X(RSHAM_POT_MANA,           "rsham.pot_mana",              45,   0, 100)   /* rsham.r5 bit 1: the mana potion below this own mana % */ \
    X(RSHAM_ES_SELF_HP,         "rsham.es_self_hp",            35,   0, 101)   /* rsham.r5 bit 2: Earth Shield on ourselves only below this own HP % with the partner above 70% */ \
    X(DISC_ARENA_POT,           "disc.arena_pot",               0,   0, 1)     /* RSHAM_R5.md (SpecPriestDisc.h DiscRegen): the disc.regen mana potion also in an arena, below disc.arena_pot_mana, own HP above 50%, in combat; needs disc.regen != 0 (any bit) and works only below disc.regen_mana */ \
    X(DISC_ARENA_POT_MANA,      "disc.arena_pot_mana",         45,   0, 100)   /* disc.arena_pot: below this own mana % */ \
    X(TEAM_HEALER_REACH,        "team.healer_reach",            0,   0, 3)     /* LSD_REVIEW.md section 2 (Fable 2026-12-01; LSD vs Shadowplay: 20 of 22 timeouts, both ranged DPS at their spawn point all match, the enemy Resto shaman a median 64 yd away - 0 Hex, 0 Fear, 0 Shadowfury, 0 kicks on him in 22 matches). Arena bits, every ranged DPS (RoleRanged.h HealerReachStep): 1 team safe (everybody above team.healer_reach_hp, no melee on us or free within 15 yd, our healer free) and the lone enemy healer is in sight, is not the kill target and stands beyond the reach of our ready healer CC (kit ccHealer, else the interrupt): step to a spot inside that reach that keeps the kill target in range and our healer within 38 yd and in sight (team.leash and "to healer los" allow those 38 yd meanwhile); 2 (Cohesion.h) our healer follows a teammate on that step to 24 yd while nobody is below team.healer_reach_hp */ \
    X(TEAM_HEALER_REACH_HP,     "team.healer_reach_hp",        70,   0, 101)   /* team.healer_reach: every teammate at or above this HP */
// clang-format on

namespace BrainImpl
{
    enum Prm : uint16
    {
#define BRAIN_PRM_ENUM(id, key, def, lo, hi) PRM_##id,
        BRAIN_PARAMS(BRAIN_PRM_ENUM)
        BRAIN_PARAMS_2(BRAIN_PRM_ENUM)
#undef BRAIN_PRM_ENUM
        PRM_COUNT
    };

    struct PrmDef
    {
        char const* key;
        float def, lo, hi;
    };

    PrmDef const PRM_DEFS[PRM_COUNT] = {
#define BRAIN_PRM_DEF(id, key, def, lo, hi) {key, float(def), float(lo), float(hi)},
        BRAIN_PARAMS(BRAIN_PRM_DEF)
        BRAIN_PARAMS_2(BRAIN_PRM_DEF)
#undef BRAIN_PRM_DEF
    };

    constexpr uint32 PRM_SETS = 3;       // 0 config, 1 bench side A, 2 bench side B
    constexpr uint32 PRM_SLOTS = 12 * 3; // class (1-11) * 3 + talent tab
    std::atomic<float> g_prm[PRM_SETS][PRM_SLOTS][PRM_COUNT];
    std::mutex g_prmLock;                          // writers + g_prmSide
    std::unordered_map<uint64, uint8> g_prmSide;   // bench fighter -> set 1 / 2
    std::atomic<bool> g_anyPrmSide{false};
    std::string g_prmText[PRM_SETS];               // the items each set was built from (reports)

    inline uint32 PrmSlot(uint8 cls, uint8 tab) { return std::min<uint32>(uint32(cls) * 3 + std::min<uint8>(tab, 2), PRM_SLOTS - 1); }

    // Per-spec defaults: validated tuning results that hold for one spec only (a role-layer key keeps its X(...)
    // default for every other spec). S(CLASS, talent tab, ID, value) - tools/tune.ps1 reads these lines too.
    // clang-format off
#define BRAIN_SPEC_DEFAULTS(S) \
    /* tuning 2026-11-16: burst below 80% (was 90%). Fresh mirror vs 90: 75-53 + 70-58 = 145-111 (56.6%, 95% CI 50.5-62.6%); \
       vs old-AI UDK 56-8 vs 50-14, vs old-AI Ret 56-8 vs 56-8 and 56-8 vs 54-10, vs brain Fury 39-25 vs 41-23 */ \
    S(WARRIOR, 0, MELEE_BURST_TGT_HP,    80) \
    /* tuning 2026-11-16: Enraged Regeneration below 50% (was 60%). Fresh mirror vs 60: 112-80 (58.3%, CI 51.3-65.1%); \
       vs old-AI Ret 32-32 vs 23-41, vs brain Arms 16-48 vs 16-48 */ \
    S(WARRIOR, 1, MELEE_DEFMINOR_HP_WAR, 50) \
    /* tuning 2026-11-17: Shadowfiend below 65% mana (was 55%). Disc mirror 106-22, vs brain Frost mage 32-32 vs 26-38; \
       validation 32 duels per cell, 55 vs 65: Ret 7 vs 9, Blood DK 1 vs 0, Feral 5 vs 5, Assassination 32 vs 32 */ \
    S(PRIEST, 0, DISC_FIEND_MANA, 65)
    // clang-format on

    struct PrmSpecDef
    {
        uint8 cls, tab;
        uint16 id;
        float v;
    };

    PrmSpecDef const PRM_SPEC_DEFS[] = {
#define BRAIN_PRM_SDEF(cls, tab, id, v) {uint8(CLASS_##cls), uint8(tab), uint16(PRM_##id), float(v)},
        BRAIN_SPEC_DEFAULTS(BRAIN_PRM_SDEF)
#undef BRAIN_PRM_SDEF
    };

    // built-in default of key i for spec slot s (X(...) default unless a per-spec default applies)
    float PrmDefault(uint32 s, uint32 i)
    {
        for (PrmSpecDef const& d : PRM_SPEC_DEFS)
            if (d.id == i && PrmSlot(d.cls, d.tab) == s)
                return d.v;
        return PRM_DEFS[i].def;
    }

    // set == fromSet: reset to the built-in defaults; else copy fromSet
    void PrmFill(uint32 set, uint32 fromSet)
    {
        for (uint32 s = 0; s < PRM_SLOTS; ++s)
            for (uint32 i = 0; i < PRM_COUNT; ++i)
                g_prm[set][s][i].store(set == fromSet ? PrmDefault(s, i) : g_prm[fromSet][s][i].load(std::memory_order_relaxed),
                                       std::memory_order_relaxed);
    }

    struct PrmInit
    {
        PrmInit()
        {
            for (uint32 set = 0; set < PRM_SETS; ++set)
                PrmFill(set, set);
        }
    } const g_prmInit;

    int PrmIndex(std::string const& key)
    {
        for (uint32 i = 0; i < PRM_COUNT; ++i)
            if (key == PRM_DEFS[i].key)
                return int(i);
        return -1;
    }

    int PrmClassId(std::string const& n)
    {
        static struct
        {
            char const* name;
            int id;
        } const names[] = {{"warrior", 1}, {"paladin", 2}, {"hunter", 3}, {"rogue", 4}, {"priest", 5}, {"dk", 6},
                           {"deathknight", 6}, {"shaman", 7}, {"mage", 8}, {"warlock", 9}, {"druid", 11}};
        for (auto const& c : names)
            if (n == c.name)
                return c.id;
        if (!n.empty() && std::all_of(n.begin(), n.end(), ::isdigit))
            return std::atoi(n.c_str());
        return -1;
    }

    // Applies "[class:tab/]key=value" items (comma / semicolon / space separated) to `set`. Returns "" or an error.
    std::string PrmApply(uint32 set, std::string const& text)
    {
        std::string item, err;
        auto one = [&](std::string it)
        {
            if (it.empty())
                return;
            std::transform(it.begin(), it.end(), it.begin(), ::tolower);
            int slot = -1;
            size_t sl = it.find('/');
            if (sl != std::string::npos)
            {
                std::string spec = it.substr(0, sl);
                it = it.substr(sl + 1);
                size_t col = spec.find(':');
                int cls = PrmClassId(spec.substr(0, col));
                int tab = col == std::string::npos ? -1 : std::atoi(spec.substr(col + 1).c_str());
                if (cls < 1 || cls > 11 || tab < 0 || tab > 2)
                {
                    err += " bad spec '" + spec + "'";
                    return;
                }
                slot = int(PrmSlot(uint8(cls), uint8(tab)));
            }
            size_t eq = it.find_first_of("=:");
            if (eq == std::string::npos)
            {
                err += " no value in '" + it + "'";
                return;
            }
            std::string key = it.substr(0, eq);
            int idx = PrmIndex(key);
            if (idx < 0)
            {
                err += " unknown key '" + key + "'";
                return;
            }
            char* end = nullptr;
            std::string vs = it.substr(eq + 1);
            float v = std::strtof(vs.c_str(), &end);
            if (vs.empty() || !end || *end)
            {
                err += " bad value '" + vs + "'";
                return;
            }
            v = std::clamp(v, PRM_DEFS[idx].lo, PRM_DEFS[idx].hi);
            for (uint32 s = 0; s < PRM_SLOTS; ++s)
                if (slot < 0 || int(s) == slot)
                    g_prm[set][s][idx].store(v, std::memory_order_relaxed);
        };
        for (char ch : text)
        {
            if (ch == ',' || ch == ';' || ch == ' ' || ch == '\t')
            {
                one(item);
                item.clear();
            }
            else
                item += ch;
        }
        one(item);
        return err;
    }

    // Row of numbers for this bot (bench side set or config) and spec; cheap when no bench fighter is mapped.
    std::atomic<float> const* PrmRow(uint64 guid, uint8 cls, uint8 tab)
    {
        uint32 set = 0;
        if (g_anyPrmSide.load(std::memory_order_relaxed))
        {
            std::lock_guard<std::mutex> lock(g_prmLock);
            auto it = g_prmSide.find(guid);
            if (it != g_prmSide.end())
                set = it->second;
        }
        return g_prm[set][PrmSlot(cls, tab)];
    }

    // Values of `set` that differ from the built-in (per-spec) defaults (any slot), "key=value ..." ("defaults" when none).
    std::string PrmReport(uint32 set)
    {
        std::string out;
        for (uint32 i = 0; i < PRM_COUNT; ++i)
        {
            bool diff = false;
            float v = PRM_DEFS[i].def;
            for (uint32 s = 0; s < PRM_SLOTS && !diff; ++s)
            {
                float x = g_prm[set][s][i].load(std::memory_order_relaxed);
                if (x != PrmDefault(s, i))
                {
                    diff = true;
                    v = x;
                }
            }
            if (!diff)
                continue;
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%g", v);
            out += (out.empty() ? "" : " ") + std::string(PRM_DEFS[i].key) + "=" + buf;
        }
        return out.empty() ? "defaults" : out;
    }
}  // namespace BrainImpl
