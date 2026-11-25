/*
 * mod-bot-tactics - shared switches between the PvP gate (BotTacticsModule.cpp) and the bench.
 * World thread only.
 */

#ifndef MOD_BOT_TACTICS_H
#define MOD_BOT_TACTICS_H

#include "ObjectGuid.h"
#include <string>

class Player;

namespace BotTactics
{
    // Global switch for the "bt pvp" strategy (config BotTactics.Pvp.Enable, or .bt pvp on|off).
    bool PvpEnabled();
    void SetPvpEnabled(bool on);

    // Per-bot override used by the bench: 1 = force on, 0 = force off, -1 = follow the global switch.
    void SetPvpOverride(ObjectGuid guid, int state);
    void ClearPvpOverrides();
    // Current override (-1 = none). War-bands skip bots another subsystem (bench, gate duels) has overridden.
    int GetPvpOverride(ObjectGuid guid);

    // Bench test option: force the playerbots arena kill-target mode for one bot (3 = DPS first), -1 = none.
    void SetTargetModeOverride(ObjectGuid guid, int mode);

    // True while the duel bench (Bench.cpp) runs; the arena bench refuses to start meanwhile.
    bool DuelBenchRunning();

    // True for a fighter (or its pet) of a running duel-bench lane. Safe on map threads. War-bands' forceActiveHook
    // counts these too: always active, no world-PvP odds roll (v101: world-fight rounds idled 150 s).
    bool DuelBenchFighter(Player* bot);

    // Duel / arena bench fighter setup (after EquipSeason): removes spells of talents the character does not have,
    // its non-passive auras and every spare weapon / armor item in its bags, so each fighter fights in exactly the
    // season set on every bench. Returns a log line.
    std::string NormalizeBenchFighter(Player* p);

    // v114 bench gear pinning. ClearBenchBags (before EquipSeason): destroys every weapon / armor item in the bags.
    // A unique item there (Medallion of the Alliance ilvl 200, maxcount 1) blocked EquipSeason's pick, which then fell
    // back to the ilvl 128 medallion. PinBenchGear (after EquipSeason): the first fighter of `key` (spec + premade +
    // season) in a run is the reference; every later one gets exactly its items, enchants and gems, so racial-driven
    // scorer ties (Triumph vs Victory neck / cloak, ring order) can't differ. ResetBenchGearPins at each bench start.
    uint32 ClearBenchBags(Player* p);
    std::string PinBenchGear(Player* p, std::string const& key);
    void ResetBenchGearPins();

    // War-band empowerment for other subsystems (WarBands.cpp, world thread, alive bot out of combat): raises the bot
    // to `level` quietly (no level-up packet / OnPlayerLevelChanged, so no teleport for level), learns the spells and
    // talents its level-up handler would, re-rolls its gear with the random-bot settings. Returns a log fragment.
    std::string RaiseRandomBot(Player* p, uint8 level);

    // True while the bot is a war-band member (any band state). Any thread (locked copy of the member set).
    bool IsWarbandMember(ObjectGuid guid);
}

#endif
