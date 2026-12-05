/*
 * mod-bot-tactics - a companion comes back to its master after a battleground / arena.
 *
 * A companion = an alt bot (not a random bot) whose master is a real player on the same account (same check as
 * CompanionGear.cpp). When it was in a battleground / arena map and is out of it now (the bot ends up at its own BG
 * entry point or somewhere else), and its master is online, alive, out of combat, not in a BG / arena and on an
 * open-world map (world or city, no instance), the bot is teleported next to the master after ~2 s - near the master,
 * in line of sight, like playerbots' summon. Until the master is back in such a place the bot waits.
 *
 * Switch: BotTactics.CompanionReturn.Enable (1). Log: "[CompanionReturn] <bot> -> <master>".
 */
#include "BotTactics.h"

#include "Config.h"
#include "Log.h"
#include "Map.h"
#include "MotionMaster.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "WorldSession.h"

#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "Playerbots.h"
#include "RandomPlayerbotMgr.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace
{
    constexpr uint32 kDelayMs = 2000;
    constexpr float kNearYards = 20.0f;   // already with the master: nothing to do

    std::atomic<bool> g_enable{true};
    std::mutex g_mutex;

    struct State
    {
        bool pending = false;   // was in a BG / arena, not back with the master yet
        uint32 timer = 0;
    };
    std::unordered_map<uint32, State> g_state;

    // Same rule as CompanionGear.cpp.
    bool IsCompanion(Player* bot, PlayerbotAI* ai)
    {
        Player* m = ai->GetMaster();
        if (!m || m == bot || !bot->GetSession() || !m->GetSession())
            return false;
        if (m->GetSession()->GetAccountId() != bot->GetSession()->GetAccountId())
            return false;
        if (sRandomPlayerbotMgr.IsRandomBot(bot))
            return false;
        return !GET_PLAYERBOT_AI(m) || IsSelfBot(m);
    }

    bool MasterReady(Player* m)
    {
        if (!m->IsInWorld() || m->IsBeingTeleported() || m->IsInFlight() || !m->IsAlive() || m->IsInCombat())
            return false;
        if (m->InBattleground() || m->InArena())
            return false;
        Map* map = m->GetMap();
        return map && !map->Instanceable() && !map->IsBattlegroundOrArena();
    }

    void Step(Player* bot, PlayerbotAI* ai, State& st, uint32 diff)
    {
        Map* bmap = bot->GetMap();
        bool const inBg = bot->InBattleground() || bot->InArena() || (bmap && bmap->IsBattlegroundOrArena());
        if (inBg)
        {
            st.pending = true;
            st.timer = 0;
            return;
        }
        if (!st.pending)
            return;
        Player* m = ai->GetMaster();
        if (!bot->IsInWorld() || bot->IsBeingTeleported() || !bot->IsAlive() || !m || !MasterReady(m) ||
            bot->GetVehicle())
        {
            st.timer = 0;
            return;
        }
        if (bot->GetMapId() == m->GetMapId() && bot->GetDistance(m) < kNearYards)
        {
            st.pending = false;   // already together
            return;
        }
        st.timer += diff;
        if (st.timer < kDelayMs)
            return;
        st.timer = 0;

        float const dist = std::max(1.0f, sPlayerbotAIConfig.FollowDistance);
        float x = m->GetPositionX(), y = m->GetPositionY(), z = m->GetPositionZ();
        float const base = m->GetOrientation() + float(M_PI);   // behind the master first
        for (float a = 0.0f; a <= 2.0f * float(M_PI) - 0.01f; a += float(M_PI) / 4.0f)
        {
            float const px = m->GetPositionX() + std::cos(base + a) * dist;
            float const py = m->GetPositionY() + std::sin(base + a) * dist;
            if (m->IsWithinLOS(px, py, z))
            {
                x = px;
                y = py;
                break;
            }
        }
        bot->GetMotionMaster()->Clear();
        bot->RemoveAurasWithInterruptFlags(AURA_INTERRUPT_FLAG_TELEPORTED | AURA_INTERRUPT_FLAG_CHANGE_MAP);
        bot->TeleportTo(m->GetMapId(), x, y, z, m->GetOrientation());
        st.pending = false;
        LOG_INFO("module", "[CompanionReturn] {} -> {}", bot->GetName(), m->GetName());
    }

    class CompanionReturnPlayer : public PlayerScript
    {
    public:
        CompanionReturnPlayer() : PlayerScript("BotTacticsCompanionReturnPlayer", {PLAYERHOOK_ON_UPDATE, PLAYERHOOK_ON_LOGOUT}) {}

        // The bot's own map thread (Player::Update).
        void OnPlayerUpdate(Player* player, uint32 diff) override
        {
            if (!g_enable.load(std::memory_order_relaxed) || !player)
                return;
            PlayerbotAI* ai = GET_PLAYERBOT_AI(player);
            if (!ai)
                return;
            std::lock_guard<std::mutex> l(g_mutex);
            auto it = g_state.find(player->GetGUID().GetCounter());
            if (it == g_state.end())
            {
                // Only start tracking while in a BG / arena (cheap check for every other bot).
                if (!player->InBattleground() && !player->InArena())
                    return;
                if (!IsCompanion(player, ai))
                    return;
                it = g_state.emplace(player->GetGUID().GetCounter(), State{}).first;
            }
            else if (!IsCompanion(player, ai))
            {
                g_state.erase(it);
                return;
            }
            Step(player, ai, it->second, diff);
        }

        void OnPlayerLogout(Player* player) override
        {
            std::lock_guard<std::mutex> l(g_mutex);
            g_state.erase(player->GetGUID().GetCounter());
        }
    };

    class CompanionReturnWorld : public WorldScript
    {
    public:
        CompanionReturnWorld() : WorldScript("BotTacticsCompanionReturnWorld", {WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_STARTUP}) {}
        void OnAfterConfigLoad(bool) override { Load(); }
        void OnStartup() override
        {
            Load();
            LOG_INFO("module", "[CompanionReturn] {}", g_enable ? "enabled" : "disabled");
        }
        static void Load() { g_enable = sConfigMgr->GetOption<bool>("BotTactics.CompanionReturn.Enable", false); }
    };
}

void AddSC_bot_tactics_companionreturn()
{
    new CompanionReturnPlayer();
    new CompanionReturnWorld();
}
