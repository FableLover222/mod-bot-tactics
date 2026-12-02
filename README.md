# mod-bot-tactics

An AzerothCore (WotLK 3.3.5a) module that sits on top of [mod-playerbots](https://github.com/mod-playerbots/mod-playerbots)
and makes bots play PvP like people: arenas, duels, battlegrounds and world PvP.

Requires the mod-playerbots fork of AzerothCore and mod-playerbots itself.

## What it does

- **PvP brain** (`src/brain/`): per-spec arena / duel logic for every class and spec (target choice, kill windows,
  control chains, peels, interrupts with human reaction times, line-of-sight and pillar play, trinket use,
  healer mana management). Tunable through `BotTactics.Brain.Params` (see `src/brain/Params.h`).
- **PvP loadout** (`PvpLoadout.h`): bots keep a PvE talent group and a PvP twin; the twin is swapped in for
  arenas / battlegrounds. `BotTactics.PvpLoadout.SpecLock` pins named bots on one spec.
- **Gear for companions** (`PvpMirror.cpp`, `SelfEnchant.cpp`, `InviteGear.cpp`, `CompanionGear.cpp`): PvP / PvE sets,
  enchants and gems, raid-appropriate gear for invited bots.
- **Arena extras**: optional healing dampening (`ArenaDampening.cpp`), arena food, bans.
- **Benches** (`Bench.cpp`, `ArenaBench.cpp`, `BgBench.cpp`): `.bench duel` / `.bench arena` run bot-vs-bot series and
  write CSV results; `FightRecorder` writes per-match replays (JSONL).
- **World life**: gate duels, city crowds, war bands, raid helpers.

## Configuration

Copy `conf/mod_bot_tactics.conf.dist` to your server's `configs/modules/mod_bot_tactics.conf`. Every option is documented
there.

## GM commands (selection)

`.bt pvploadout <bot> [status|pvp|pve|auto]`, `.bt pvpspec <bot> <premade>`,
`.bt pvpmirror setgear|setpvp|delitem ...`, `.bench duel ...`, `.bench arena ...`.

## License

GNU GPL v2 or later, like AzerothCore and mod-playerbots (see `LICENSE`).
