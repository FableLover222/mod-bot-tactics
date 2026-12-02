# mod-bot-tactics

**Smarter PvP bots for AzerothCore (WotLK 3.3.5a): arenas, duels, battlegrounds and world PvP.**

Created by **FableLover222** (2026). Released to the community under the GNU GPL v2 or later; see
[Credits and license](#credits-and-license).

mod-bot-tactics sits on top of [mod-playerbots](https://github.com/mod-playerbots/mod-playerbots). It replaces the
bots' PvP combat with a "brain" written per class and spec. The goal is bots that play like people, not like rotation
bots.

---

## What you get

### PvP brain (`src/brain/`)
- Logic for every class and spec: kill targets and kill windows, crowd-control chains and diminishing returns, peels,
  interrupts with human reaction times, line-of-sight and pillar play, trinket and defensive use, and healer mana
  management.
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
- **Felhunter autopilot** for players: `.petauto on`. Your felhunter Spell Locks heals and crowd control, and Devours
  magic crowd control off you and your party.
- Pets start every duel at full health and power.

### Testing tools
- **Benches**: `.bench duel ...` and `.bench arena ...` run bot-vs-bot series and write CSV results.
- **Replays**: `FightRecorder` writes per-match replays (JSONL, 200 ms samples) for analysis.

### World life (each part can be switched off)
Gate duels, city crowds, war bands, zone filling, raid helpers, guild and quest helpers.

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
| `.petauto on` / `.petauto off` | player | felhunter autopilot for your own pet |
| `.bt pvploadout <bot> [status\|pvp\|pve\|auto]` | GM | show or force a bot's talent set |
| `.bt pvpspec <bot> <premade>` | admin | set a bot's spec (for example `resto pvp`) |
| `.bt pvpmirror setgear <bot> <slot> <itemId>` | admin | put an item into a bot's PvP and PvE sets (`0` clears) |
| `.bt pvpmirror delitem <bot> <itemId>` | admin | delete bag copies of an item (worn items are kept) |
| `.btenchant` `.btgem` `.btgemall` `.btglyphs` | admin | enchants, gems and glyphs on a bot |
| `.bt arenakick <character> <2\|3\|5>` | admin | remove a member from an arena team |
| `.bench duel ...` / `.bench arena ...` | admin | bot-vs-bot test series |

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
