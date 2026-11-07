/*
 * mod-bot-tactics - war-band team plan shared with "bt pvp" (BtPvp / BtCcChain).
 *
 * The war-band coordinator (WarBands.cpp, world thread) publishes one plan per ENGAGED band: the band focus
 * (team kill target), the prey group's healer (CC target), the members allowed to CC that healer, the prey
 * member hitting the band's healer and the member that peels it, the opener window and the prey list. Map
 * threads (bot AI updates) read a shared_ptr snapshot under a mutex and resolve every guid with
 * ObjectAccessor::GetPlayer(*bot, guid) (map-local), so nothing here is ever dereferenced across threads.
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
        uint64 healer = 0;         // raw guid: prey group healer to control (0 = none / off)
        uint64 peelTarget = 0;     // raw guid: prey member on the band's healer
        uint64 peeler = 0;         // raw guid: member that peels it
        uint64 openerUntilMs = 0;  // GameTime ms: stun chain on the focus allowed at any HP until then
        float healerCcPct = 80.0f; // CC the healer while the focus is at or below this HP%
        std::vector<uint64> ccBots;   // members allowed to CC the healer (empty = nobody)
        std::vector<uint64> members;  // all band members
        std::vector<uint64> prey;     // prey group (enemy players the band fights)
    };

    // Map threads: the plan of the band 'bot' belongs to (engaged bands only), or null.
    std::shared_ptr<Info const> Get(Player* bot);
    // World thread (coordinator).
    void Publish(Info info);
    void Withdraw(uint32 bandId);

    inline bool Contains(std::vector<uint64> const& v, uint64 g)
    {
        for (uint64 x : v)
            if (x == g)
                return true;
        return false;
    }
}

#endif
