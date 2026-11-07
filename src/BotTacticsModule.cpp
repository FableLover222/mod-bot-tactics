/*
 * mod-bot-tactics - registration of our AI contexts into mod-playerbots and the PvP gate.
 *
 * Registration (first world tick): our strategy/trigger/action contexts are appended to the shared
 * registries of all ten class AI contexts (public statics), the same seam mod-dungeon-clear uses.
 * Gate (every second): "bt pvp" is added to a bot's combat engine only while the bot is in a PvP
 * fight (duel, battleground/arena, or its victim is a player) and the feature is enabled for it;
 * removed otherwise. ResetStrategies() drops it; the next sweep re-adds it.
 */

#include "BotTactics.h"
#include "Pvp/BtPvp.h"

#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "ScriptMgr.h"

#include "Ai/Class/Dk/DKAiObjectContext.h"
#include "Ai/Class/Druid/DruidAiObjectContext.h"
#include "Ai/Class/Hunter/HunterAiObjectContext.h"
#include "Ai/Class/Mage/MageAiObjectContext.h"
#include "Ai/Class/Paladin/PaladinAiObjectContext.h"
#include "Ai/Class/Priest/PriestAiObjectContext.h"
#include "Ai/Class/Rogue/RogueAiObjectContext.h"
#include "Ai/Class/Shaman/ShamanAiObjectContext.h"
#include "Ai/Class/Warlock/WarlockAiObjectContext.h"
#include "Ai/Class/Warrior/WarriorAiObjectContext.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"

#include <unordered_map>

using namespace Acore::ChatCommands;

namespace
{
    bool g_pvpEnabled = false;
    std::unordered_map<uint64, int> g_overrides;
    uint32 g_bots_with_pvp = 0;

    constexpr uint32 GATE_SWEEP_MS = 1000;
    char const* const PVP_STRATEGY = "bt pvp";

    template <class Ctx>
    void RegisterClass()
    {
        Ctx::sharedStrategyContexts.Add(new BtStrategyContext());
        Ctx::sharedActionContexts.Add(new BtActionContext());
        Ctx::sharedTriggerContexts.Add(new BtTriggerContext());
    }

    void LoadSettings()
    {
        g_pvpEnabled = sConfigMgr->GetOption<bool>("BotTactics.Pvp.Enable", false);
        BtPvp::Settings& s = BtPvp::Get();
        s.killWindowPct = sConfigMgr->GetOption<float>("BotTactics.Pvp.KillWindowPct", 45.0f);
        s.peelPct = sConfigMgr->GetOption<float>("BotTactics.Pvp.PeelPct", 35.0f);
        s.trinketPct = sConfigMgr->GetOption<float>("BotTactics.Pvp.TrinketPct", 60.0f);
        s.debug = sConfigMgr->GetOption<bool>("BotTactics.Debug", false);
        LOG_INFO("module", "mod-bot-tactics: pvp={} killWindow={}% peel={}% trinket={}%", g_pvpEnabled,
                 s.killWindowPct, s.peelPct, s.trinketPct);
    }

    bool InPvpFight(Player* p)
    {
        if (p->duel || p->InBattleground())
            return true;
        Unit* v = p->GetVictim();
        return p->IsInCombat() && v && v->IsPlayer();
    }

    bool WantsPvp(Player* p)
    {
        auto it = g_overrides.find(p->GetGUID().GetRawValue());
        bool enabled = it != g_overrides.end() && it->second >= 0 ? it->second == 1 : g_pvpEnabled;
        return enabled && InPvpFight(p);
    }

    void Sweep()
    {
        uint32 count = 0;
        for (auto const& [guid, p] : ObjectAccessor::GetPlayers())
        {
            if (!p || !p->IsInWorld())
                continue;
            PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
            if (!ai || IsSelfBot(p))
                continue;
            bool want = WantsPvp(p);
            bool has = ai->HasStrategy(PVP_STRATEGY, BOT_STATE_COMBAT);
            if (want && !has)
            {
                ai->ChangeStrategy(std::string("+") + PVP_STRATEGY, BOT_STATE_COMBAT);
                if (BtPvp::Get().debug)
                    LOG_INFO("module", "[BT] +bt pvp for {} (now has: {})", p->GetName(),
                             ai->HasStrategy(PVP_STRATEGY, BOT_STATE_COMBAT));
            }
            else if (!want && has)
                ai->ChangeStrategy(std::string("-") + PVP_STRATEGY, BOT_STATE_COMBAT);
            if (want)
                ++count;
        }
        g_bots_with_pvp = count;
    }
}

namespace BotTactics
{
    bool PvpEnabled() { return g_pvpEnabled; }
    void SetPvpEnabled(bool on) { g_pvpEnabled = on; }

    void SetPvpOverride(ObjectGuid guid, int state)
    {
        if (state < 0)
            g_overrides.erase(guid.GetRawValue());
        else
            g_overrides[guid.GetRawValue()] = state;
    }

    void ClearPvpOverrides() { g_overrides.clear(); }
}

class BotTacticsWorld : public WorldScript
{
public:
    BotTacticsWorld() : WorldScript("BotTacticsWorld", {WORLDHOOK_ON_UPDATE, WORLDHOOK_ON_AFTER_CONFIG_LOAD}) {}

    void OnAfterConfigLoad(bool /*reload*/) override { LoadSettings(); }

    void OnUpdate(uint32 diff) override
    {
        if (!_registered)
        {
            _registered = true;
            LoadSettings();  // OnAfterConfigLoad at startup can fire before this script exists
            RegisterClass<WarriorAiObjectContext>();
            RegisterClass<PaladinAiObjectContext>();
            RegisterClass<DruidAiObjectContext>();
            RegisterClass<DKAiObjectContext>();
            RegisterClass<HunterAiObjectContext>();
            RegisterClass<MageAiObjectContext>();
            RegisterClass<PriestAiObjectContext>();
            RegisterClass<RogueAiObjectContext>();
            RegisterClass<ShamanAiObjectContext>();
            RegisterClass<WarlockAiObjectContext>();
            LOG_INFO("module", "mod-bot-tactics: registered 'bt pvp' into all class registries of mod-playerbots.");
        }
        _sweepMs += diff;
        if (_sweepMs < GATE_SWEEP_MS)
            return;
        _sweepMs = 0;
        Sweep();
    }

private:
    bool _registered = false;
    uint32 _sweepMs = 0;
};

class BotTacticsCommand : public CommandScript
{
public:
    BotTacticsCommand() : CommandScript("BotTacticsCommand") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable btTable = {
            {"pvp", HandlePvp, SEC_GAMEMASTER, Console::Yes},
            {"status", HandleStatus, SEC_GAMEMASTER, Console::Yes},
        };
        static ChatCommandTable root = {
            {"bt", btTable},
        };
        return root;
    }

    static bool HandlePvp(ChatHandler* handler, std::string onOff)
    {
        if (onOff == "on" || onOff == "1")
            g_pvpEnabled = true;
        else if (onOff == "off" || onOff == "0")
            g_pvpEnabled = false;
        else
        {
            handler->SendSysMessage("Usage: .bt pvp on|off");
            return false;
        }
        handler->PSendSysMessage("bt pvp is now {} (applies within a second).", g_pvpEnabled ? "ON" : "OFF");
        LOG_INFO("module", "mod-bot-tactics: pvp switched {}", g_pvpEnabled ? "on" : "off");
        return true;
    }

    static bool HandleStatus(ChatHandler* handler)
    {
        BtPvp::Settings const& s = BtPvp::Get();
        handler->PSendSysMessage("bt pvp: {} | bots in a PvP fight with it now: {} | overrides: {} | killWindow {}% "
                                 "peel {}% trinket {}%",
                                 g_pvpEnabled ? "ON" : "OFF", g_bots_with_pvp, uint32(g_overrides.size()),
                                 s.killWindowPct, s.peelPct, s.trinketPct);
        LOG_INFO("module", "[BT] status: pvp={} withPvpNow={} overrides={}", g_pvpEnabled, g_bots_with_pvp,
                 uint32(g_overrides.size()));
        return true;
    }
};

void AddSC_bot_tactics_module()
{
    new BotTacticsWorld();
    new BotTacticsCommand();
}
