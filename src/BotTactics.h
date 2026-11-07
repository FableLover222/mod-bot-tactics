/*
 * mod-bot-tactics - shared switches between the PvP gate (BotTacticsModule.cpp) and the bench.
 * World thread only.
 */

#ifndef MOD_BOT_TACTICS_H
#define MOD_BOT_TACTICS_H

#include "ObjectGuid.h"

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

    // True while the duel bench (Bench.cpp) runs; the arena bench refuses to start meanwhile.
    bool DuelBenchRunning();
}

#endif
