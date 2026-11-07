/*
 * mod-bot-tactics - duel preparation and anti-stealth for bots (used by the gate duels, also stand-alone for any
 * bot a real player challenges). World thread only unless noted.
 */

#ifndef MOD_BOT_TACTICS_DUEL_PREP_H
#define MOD_BOT_TACTICS_DUEL_PREP_H

#include "ObjectGuid.h"

class Player;

namespace DuelPrep
{
    enum class Kind : uint8
    {
        PlayerChallenged, // a real player challenged the bot: accept is held back while it prepares
        BotChallenger,    // the bot challenges a real player (gate challenger mode)
        Gate,             // gate bot-vs-bot pair: prep before the request is even cast
    };

    // BotTactics.Gate.Prep.Enable
    bool Enabled();

    // Start (or restart) a prep session: dismount / stand / root, self buffs from BotTactics.Gate.Prep.<Class>,
    // "late:" entries during the countdown, anti-stealth answers once the duel runs.
    void Begin(Player* bot, Player* opponent, Kind kind);
    // Stop the session (unroot, AI unfrozen). Safe for bots without a session.
    void End(ObjectGuid bot, char const* why);

    // Early (pre-request / pre-accept) entries all done or impossible; true when there is no session.
    bool EarlyDone(ObjectGuid bot);
    // The session is delaying the accept of a real player's challenge (the gate must not force it).
    bool HoldsAccept(ObjectGuid bot);
    // Cap of the gate pre-request prep phase (BotTactics.Gate.Prep.MaxSecs).
    uint32 MaxPrepMs();

    // Equip the best usable PvP medallion (on-use spell 42292) in a trinket slot if the bot has none.
    // Returns true when the bot has one afterwards.
    bool EnsurePvpTrinket(Player* bot);
}

#endif
