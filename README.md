# mod-bot-tactics

**Smarter PvP bots for AzerothCore (WotLK 3.3.5a): arenas, duels, battlegrounds and world PvP.**

Created by **FableLover222** (2026). Released to the community under the GNU GPL v2 or later; see
[Credits and license](#credits-and-license).

mod-bot-tactics sits on top of [mod-playerbots](https://github.com/mod-playerbots/mod-playerbots). It replaces the
bots' PvP combat with a "brain" written per class and spec. The goal is bots that play like people, not like rotation
bots.

## At a glance

| | |
|---|---|
| Classes and specs | all 10 classes, 27 specs, each with its own PvP logic |
| Size | about 62,000 lines of C++ in this module; 792 commits over four repositories |
| Tuning | about 400 documented parameters (`src/brain/Params.h`), global or per spec |
| Fixes outside the module | 150+ fixes to mod-playerbots' class AI and 20+ to the AzerothCore core (below) |
| Tested by | thousands of bot-vs-bot duels and 2v2 / 3v3 / 5v5 arena matches on automated benches |

Results from bot-vs-bot 3v3 benches: MM Hunter / DK / Disc beats Shadowplay about 97% of the time and LSD about 85%;
Feral / Rogue / Disc beats Shadowplay about 90%; Shadowplay wins about 45% across nine top melee comps; LSD about 46%
overall (31% -> 51% against DK teams after one Grounding Totem change). Bot teams play roughly at an 1800-rated human
level, depending on the comp.

---

## What was broken before (and is fixed here)

Out of the box, playerbots were not able to play PvP. A lot of the work went into the class AI and the core
underneath it, not only into new logic. Some of what was broken:

### Spells bots never cast, or cast wrong (mod-playerbots fork)
- **Rank 1 talent spells at level 80.** Bots that learned an ability from a talent kept rank 1 forever: Mortal Strike,
  Holy Shock and Penance did a fraction of their damage and healing. They now get every trainer rank.
- **Core attacks not used on cooldown:** Mortal Strike and Bloodthirst; Obliterate, Frost Strike and Heart Strike;
  Stormstrike and Lava Lash. Blood death knights cast Icy Touch over Heart Strike and Death Strike.
- **Crowd control that never went out:** paladin Hammer of Justice and Repentance, druid Bash, rogue Hunger for Blood
  (in the brain). Fury warriors never used Intercept as a stun interrupt.
- **Broken defensives:** Anti-Magic Shell, Hand of Protection, Icebound Fortitude (its trigger looked for a stun flag
  that does not exist in the DBC). Lay on Hands and Divine Shield were cast under Forbearance and failed.
- **Cooldowns ignored:** Deep Freeze was spammed; Raise Dead was recast every GCD because the core resets its cooldown;
  the felhunter's Spell Lock was recast after 8 seconds instead of 24.
- **About 40 class AI bugs** in one audit: wrong spell and aura names, triggers and actions that were never registered,
  defensives "used" while stunned, wrong targets.
- **Wasted casts:** spells cast out of range or without power, death knight spells without ready runes, pet spells and
  harmful spells in Shadowform, and items the server refuses (potions in arenas).
- **PvP decisions:** three target selectors pulled every bot in different directions (now one kill target);
  interrupts were spent on a healer's damage spells instead of its heals; minor chills were dispelled; Arms warriors
  burned rage on Cleave and Thunder Clap instead of Mortal Strike in 2v2; trinkets were wasted on Sap and short roots.
- **Duels:** bots buffed or healed their duel opponent, drank potions and used Lay on Hands mid-duel, and mounted in
  the middle of a fight.

### AzerothCore core fixes (core fork, see `CORE_CHANGES.md` there)
- **Cloak of Shadows** did not resist spells already in flight, and a spell hit cancelled its avoidance.
- **Vanish** could be broken by damage in its first half second.
- A **shared category cooldown** could shorten a longer cooldown that was already running.
- **Charge** sent two movement splines; **Glyph of Earth Shield** gave +44% instead of +20%; **Shadow Embrace** lost
  its duration on players; **Conjure Flame Orb** could not be interrupted at all.
- **Duels:** a duelist killed by their own spell or pet really died; summons and reflected DoTs killed players after a
  duel ended.
- **Dalaran Sewers:** bots have no client, so they never fired the pipe and out-of-arena triggers.
- **Crashes:** aura iterator invalidation, a use-after-free when bot inventories saved, an invalid formation pointer,
  a druid form cast with no AI, and a startup crash in the command table.
- **Dungeons:** bots no longer walk through walls, floors and closed doors.

---

## What you get

### PvP brain (`src/brain/`)
- Logic for every class and spec: kill targets and kill windows, crowd-control chains and diminishing returns, peels,
  interrupts with human reaction times, line-of-sight and pillar play, trinket and defensive use, and healer mana
  management.
- **Mind games:** fake casts that bait interrupts, with randomized human reaction times, so bots do not feel scripted;
  kicks are read from the enemy's cooldowns.
- **Stealth and immunities:** anti-restealth play for every class, no casts or wands into Cloak of Shadows or other
  immunities, no snares into snare immunity, opener holds against stealth teams.
- **Class craft:** Ice Block exit rules, Fireball bait before Frostbolt, warrior stance dancing without flapping,
  Grounding and Tremor totems on time, Ghost Wolf before the gates, hunter kiting on the auto-shot swing, healers that
  cast through a melee kick when the heal matters more.
- Team play: a shared kill target, CC calls, healer protection, and Soulwell healthstones for the warlock's team.
- Arena specifics:
  - opener holds for stealth teams;
  - no waiting at the start when no enemy is visible;
  - Dalaran start pipes handled;
  - chasing a target onto bridges and ledges.
- Everything is tunable through `BotTactics.Brain.Params`. Every parameter is documented in `src/brain/Params.h`.

### Bots as companions
- **PvP loadout** (`PvpLoadout.h`): each bot keeps a PvE talent set and a PvP twin, switched in for arenas,
  battlegrounds and duels. `BotTactics.PvpLoadout.SpecLock` pins chosen bots on one spec.
- **Gear tools** (GM): put an exact item into a bot's set, add enchants and gems, set glyphs, delete junk. See
  [`COMPANIONS.md`](COMPANIONS.md) for what can and cannot change a companion's gear and talents.

### Arena extras
- **Dampening** (optional; it is not in retail WotLK): from 3:00, healing received drops 10% per minute. It shows as a
  stacking debuff.
- Pets start every duel at full health and power.
- **Experimental, not working reliably:** a felhunter autopilot for players (`.petauto on`) meant to Spell Lock heals
  and crowd control and Devour Magic off the party. In tests it does not behave well yet; treat it as a starting point.

### Testing tools
- **Benches**: `.bench duel ...` and `.bench arena ...` run bot-vs-bot series and write CSV results.
- **Replays**: `FightRecorder` writes per-match replays (JSONL, 200 ms samples) for analysis.

### PvE helpers
- **Dangerous-cast interrupts:** listed boss and trash casts (Conjure Flame Orb and others) are interrupted by any bot
  that can reach the caster, one bot per cast.
- **Raid helpers for bot raids** (RaidEase, each part switchable): Naxxramas (Patchwerk soakers, Grobbulus injections,
  Gluth tank swap, Heigan dance, Thaddius polarity), AQ40 (Twins, Huhuran, C'Thun, Viscidus), Ulduar (Thorim, Algalon)
  and Trial of the Crusader (Anub'arak).

### World life (each part can be switched off)
Gate duels, city crowds, war bands, zone filling, guild and quest helpers.

---

## Requirements

All four repositories below are needed. The bots use hooks that exist only in these forks.

| Repository | Branch | What it is |
|---|---|---|
| `FableLover222/azerothcore-wotlk` | `fable` | AzerothCore (mod-playerbots fork) with the small core changes this needs |
| `FableLover222/mod-playerbots` | `fable` | mod-playerbots with the hooks used here |
| `FableLover222/mod-bot-tactics` | `main` | this module |
| `FableLover222/mod-arena-roster` | `main` | bot arena teams on the ladder (mod-bot-tactics uses its gear code) |

Step-by-step build and setup: **[INSTALL.md](INSTALL.md)**.

---

## Configuration

Copy `conf/mod_bot_tactics.conf.dist` to your server's `configs/modules/mod_bot_tactics.conf`. Every option is
explained in the file. The most useful switches:

| Option | What it does |
|---|---|
| `BotTactics.Brain.Enable` | the PvP brain on or off |
| `BotTactics.Brain.Params` | brain tuning (space-separated `key=value`, per spec `class:tab/key=value`) |
| `BotTactics.PvpLoadout.*` | PvE / PvP talent sets, spec lock |
| `BotTactics.Dampening.*` | arena healing dampening |
| `BotTactics.CompanionPvpMirror.Enable` | old automatic PvP gear mirror for companions (off by default) |

## Commands

| Command | Who | What |
|---|---|---|
| `.bt pvploadout <bot> [status\|pvp\|pve\|auto]` | GM | show or force a bot's talent set |
| `.bt pvpspec <bot> <premade>` | admin | set a bot's spec (for example `resto pvp`) |
| `.bt pvpmirror setgear <bot> <slot> <itemId>` | admin | put an item into a bot's PvP and PvE sets (`0` clears) |
| `.bt pvpmirror delitem <bot> <itemId>` | admin | delete bag copies of an item (worn items are kept) |
| `.btenchant` `.btgem` `.btgemall` `.btglyphs` | admin | enchants, gems and glyphs on a bot |
| `.bt arenakick <character> <2\|3\|5>` | admin | remove a member from an arena team |
| `.bench duel ...` / `.bench arena ...` | admin | bot-vs-bot test series |
| `.petauto on` / `.petauto off` | player | experimental felhunter autopilot (see Arena extras; not reliable yet) |

---

## Status

This project is handed over to the community as it is. It runs a full 3.3.5a server with thousands of bots, but there
is no support promise. Pull requests and forks are welcome.

## Credits and license

- **mod-bot-tactics** and **mod-arena-roster**: Copyright (C) 2026 FableLover222.
- Built on [AzerothCore](https://www.azerothcore.org) and
  [mod-playerbots](https://github.com/mod-playerbots/mod-playerbots). Their authors keep their copyrights.

Licensed under the **GNU General Public License v2 or later** (see `LICENSE`), the same license as AzerothCore and
mod-playerbots. In short:
- you may use, change and share it;
- if you share it, or a changed version, you must keep the copyright notices and credit, and publish your full source
  under the same license;
- you may not take the code closed-source or claim it as only your own work.

See [`NOTICE`](NOTICE).
