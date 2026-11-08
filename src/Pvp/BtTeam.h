/*
 * mod-bot-tactics - war-band team plan shared with "bt pvp" (BtPvp / BtCcChain).
 *
 * The war-band coordinator (WarBands.cpp, world thread) publishes one plan per ENGAGED band: the band focus
 * (team kill target), the off target to crowd-control (the prey healer while he is not the focus, else the prey
 * member most dangerous to the band), the members allowed to CC it, the prey member hitting the band's healer and
 * the member that peels it, the opener and burst windows and the prey list. Map threads (bot AI updates) read a
 * shared_ptr snapshot under a mutex and resolve every guid with ObjectAccessor::GetPlayer(*bot, guid) (map-local),
 * so nothing here is ever dereferenced across threads.
 *
 * Observations (map threads -> coordinator): damage dealt TO members of an engaged band and healing cast BY its
 * prey are recorded by a UnitScript (OnDamage / ModifyHealReceived) under the same mutex, only for guids of the
 * published plans, and read back by the coordinator on the world thread (RecentDamage / RecentHeals).
 */

#ifndef MOD_BOT_TACTICS_TEAM_H
#define MOD_BOT_TACTICS_TEAM_H

#include "Define.h"

#include <memory>
#include <vector>

class Player;

namespace BtTeam
{
    struct Info
    {
        uint32 bandId = 0;
        uint64 focus = 0;          // raw guid: band kill target (0 = none)
        uint64 ccTarget = 0;       // raw guid: off target the ccBots crowd-control (0 = none / off)
        uint64 peelTarget = 0;     // raw guid: prey member on the band's healer
        uint64 peeler = 0;         // raw guid: member that peels it
        uint64 openerUntilMs = 0;  // GameTime ms: stun chain on the focus allowed at any HP until then
        uint64 burstUntilMs = 0;   // GameTime ms: offensive cooldowns on the focus until then ("bt burst")
        float healerCcPct = 80.0f; // CC the off target while the focus is at or below this HP% ...
        bool ccAnyHp = false;      // ... or at any focus HP (kill order healer_first)
        bool stunFocusAnyHp = false;  // stun / silence chain on the focus at any HP (the focus is the enemy healer)
        bool chain = true;         // band CC chain (BotTactics.Warband.Team.CcChain; independent of the arena switches)
        std::vector<uint64> ccBots;   // members allowed to CC the off target (empty = nobody)
        std::vector<uint64> members;  // all band members
        std::vector<uint64> prey;     // prey group (enemy players the band fights)
    };

    // Map threads: the plan of the band 'bot' belongs to (engaged bands only), or null.
    std::shared_ptr<Info const> Get(Player* bot);
    // World thread (coordinator).
    void Publish(Info info);
    void Withdraw(uint32 bandId);
    // World thread: damage (decayed, half-life ~5 s) the prey player 'attacker' did to members of band 'bandId';
    // heals (count, decayed with a ~10 s half-life) the prey player 'healer' cast on other players.
    float RecentDamage(uint32 bandId, uint64 attacker);
    float RecentHeals(uint64 healer);

    inline bool Contains(std::vector<uint64> const& v, uint64 g)
    {
        for (uint64 x : v)
            if (x == g)
                return true;
        return false;
    }
}

#endif
