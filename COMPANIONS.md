# Companions: what changes their gear and talents (after the 2026-12-02 cleanup)

Companions = the owner's own alt characters played by playerbots (same account, not random bots).

## Gear

- **Nothing changes it automatically.** The PvP gear mirror (`BotTactics.CompanionPvpMirror.Enable`) is off: it used to
  copy the owner's gear onto companions on every arena / duel / PvP fight and fought hand-picked sets.
- `autogear` / `bis` whispers are off for alt bots (`Playerbots.AutoGearCommandAltBots = 0`): they delete all worn and
  bagged gear first.
- Changes come only from:
  - GM commands: `.bt pvpmirror setgear <bot> <slot> <itemId>` (same piece in PvP and PvE), `setgear <bot> <slot> 0`
    (clear), `delitem <bot> <itemId>` (delete bag copies), `btenchant`, `btgem`, `btgemall`, `btglyphs`;
  - trades / loot the bot equips itself as an upgrade (playerbots `AutoEquipUpgradeLoot`);
  - empty enchant / gem slots filled by `CompanionGear.cpp` (never replaces an existing enchant without `force`).

## Talents

- Talent group 0 = PvE spec, group 1 = PvP twin, swapped in for arenas / battlegrounds / duels (`PvpLoadout.h`).
- `BotTactics.PvpLoadout.SpecLock = Name:base,...` pins a companion on `<base> pve` / `<base> pvp`. A locked bot
  refuses `talents ...` whispers and the MultiBot addon (spec, talent build, maintenance); only `.bt pvpspec` changes it.
- The hourly playerbots talent repair runs for random bots only.

## Arena extras that affect everyone

- Dampening (`BotTactics.Dampening.*`): from 3:00, healing received -10% per minute; shown as Mortal Wound stacks.
- Soulwell: a bot whose arena team has a warlock (human or bot) gets that warlock's healthstone before the gates.
- Duels: both duelists' pets start the fight with full health and power.
