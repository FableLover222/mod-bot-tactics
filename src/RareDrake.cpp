/*
 * mod-bot-tactics - owner house rule for the hidden Storm Peaks rare drake.
 *
 * The core script npc_time_lost_proto_drake (zone_storm_peaks.cpp) hides a fresh spawn of Vyragosa (32630) /
 * Time-Lost Proto-Drake (32491) on map 571 (invisible, immune, idle) for 0-16 h before it starts flying. After a
 * live restart the owner rolls a 50/50 die whether to reveal it early:
 *
 *   .bt raredrake status   -> "hidden" | "flying" | "none spawned"   (never says which drake)
 *   .bt raredrake reveal   -> reveals the hidden one (calls AI()->DoAction(1) = ACTION_TLPD_REVEAL)
 *
 * SEC_ADMINISTRATOR, console allowed. Looks at the spawned (alive) drakes of map 571 only.
 */
#include "Chat.h"
#include "CommandScript.h"
#include "Creature.h"
#include "CreatureAI.h"
#include "Map.h"
#include "MapMgr.h"
#include "ScriptMgr.h"

using namespace Acore::ChatCommands;

namespace
{
    constexpr uint32 RD_MAP = 571;
    constexpr uint32 RD_VYRAGOSA = 32630;
    constexpr uint32 RD_PROTO = 32491;
    constexpr int32 RD_ACTION_REVEAL = 1;   // ACTION_TLPD_REVEAL in zone_storm_peaks.cpp

    // Hidden = still in the core script's ArmHiddenState (SetImmuneToAll(true)); revealed ones are not immune.
    void Scan(Creature*& hidden, bool& flying)
    {
        hidden = nullptr;
        flying = false;
        Map* map = sMapMgr->FindMap(RD_MAP, 0);
        if (!map)
            return;
        for (auto const& kv : map->GetCreatureBySpawnIdStore())
        {
            Creature* c = kv.second;
            if (!c || !c->IsInWorld() || !c->IsAlive())
                continue;
            if (c->GetEntry() != RD_VYRAGOSA && c->GetEntry() != RD_PROTO)
                continue;
            if (c->IsImmuneToAll())
            {
                if (!hidden)
                    hidden = c;
            }
            else
                flying = true;
        }
    }
}

namespace
{
    bool HandleStatus(ChatHandler* handler)
    {
        Creature* hidden;
        bool flying;
        Scan(hidden, flying);
        handler->SendSysMessage(hidden ? "hidden" : (flying ? "flying" : "none spawned"));
        return true;
    }

    bool HandleReveal(ChatHandler* handler)
    {
        Creature* hidden;
        bool flying;
        Scan(hidden, flying);
        if (!hidden)
        {
            handler->SendSysMessage(flying ? "flying" : "none spawned");
            return true;
        }
        if (hidden->AI())
            hidden->AI()->DoAction(RD_ACTION_REVEAL);
        handler->SendSysMessage("revealed");
        return true;
    }
}

// Sub-table of ".bt" (registered in BotTacticsModule.cpp: ".bt raredrake reveal|status").
ChatCommandTable BotTacticsRareDrakeTable()
{
    return {
        {"reveal", HandleReveal, SEC_ADMINISTRATOR, Console::Yes},
        {"status", HandleStatus, SEC_ADMINISTRATOR, Console::Yes},
    };
}
