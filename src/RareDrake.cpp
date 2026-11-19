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
#include "Log.h"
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

    // Pending reveal: set when "reveal" finds no drake (grid not loaded after a restart); a 5 s re-scan reveals the
    // hidden drake as soon as one exists, for up to 24 h.
    bool g_pending = false;
    time_t g_pendingSince = 0;
    uint32 g_pendingTimer = 0;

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
        LOG_INFO("module", "[RareDrake] status: {}", hidden ? (g_pending ? "hidden (pending reveal)" : "hidden") : (flying ? "flying" : (g_pending ? "pending reveal" : "none spawned")));
        handler->SendSysMessage(hidden ? (g_pending ? "hidden (pending reveal)" : "hidden")
                                  : (flying ? "flying" : (g_pending ? "pending reveal" : "none spawned")));
        return true;
    }

    bool HandleReveal(ChatHandler* handler)
    {
        Creature* hidden;
        bool flying;
        Scan(hidden, flying);
        if (!hidden)
        {
            if (flying)
            {
                handler->SendSysMessage("flying");
                return true;
            }
            g_pending = true;
            g_pendingSince = time(nullptr);
            g_pendingTimer = 0;
            LOG_INFO("module", "[RareDrake] reveal: no drake in the map store yet -> pending reveal");
            handler->SendSysMessage("pending reveal");
            return true;
        }
        if (hidden->AI())
            hidden->AI()->DoAction(RD_ACTION_REVEAL);
        g_pending = false;
        LOG_INFO("module", "[RareDrake] reveal: revealed");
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

namespace
{
    class RareDrakePendingWorld : public WorldScript
    {
    public:
        RareDrakePendingWorld() : WorldScript("BotTacticsRareDrakePending", {WORLDHOOK_ON_UPDATE}) {}

        void OnUpdate(uint32 diff) override
        {
            if (!g_pending)
                return;
            g_pendingTimer += diff;
            if (g_pendingTimer < 5000)
                return;
            g_pendingTimer = 0;
            if (time(nullptr) - g_pendingSince > 24 * 3600)
            {
                g_pending = false;
                LOG_INFO("module", "[RareDrake] pending reveal expired (24 h)");
                return;
            }
            Creature* hidden;
            bool flying;
            Scan(hidden, flying);
            if (flying && !hidden)
            {
                g_pending = false;   // already revealed by someone else
                return;
            }
            if (hidden && hidden->AI())
            {
                hidden->AI()->DoAction(RD_ACTION_REVEAL);
                g_pending = false;
                LOG_INFO("module", "[RareDrake] pending reveal done: drake revealed");
            }
        }
    };
}

void AddSC_bot_tactics_raredrake()
{
    new RareDrakePendingWorld();
}
