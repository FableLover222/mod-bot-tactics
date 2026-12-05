/*
 * mod-bot-tactics - raid-ready gear for INVITED bots.
 *
 * A random bot or an addclass bot (never the owner's own alt bots / companions) that stands in a group with a real
 * player (no PlayerbotAI, or a self-bot) and is inside a level-80 heroic 5-man or a T7 raid map (Naxxramas 533,
 * Onyxia 249, Obsidian Sanctum 615, Eye of Eternity 616, Vault of Archavon 624) is re-geared ONCE to a random
 * target item level through the playerbots factory (autogear path: epic quality, spec-appropriate, enchants + gems),
 * never above Playerbots.GearMaxItemLevel. The roll is weighted (BotTactics.InviteGear.Bands = "200:60,207:30,213:10").
 *
 * Memory: table bt_invitegear (guid, ilvl) in the characters DB. A recorded bot is not touched again unless its
 * current average item level fell below BotTactics.InviteGear.Redo (195); it then gets its recorded target again
 * (no re-roll). A target below the lowest current band (recorded in an older phase) is rolled again.
 * Only bots below the target are changed (never a downgrade). Out of combat, alive, world thread,
 * one bot per sweep tick (every 5 s).
 *
 * GM test: .bt invitegear test <botname> [ilvl]   (same code path, no group / map checks)
 *          .bt invitegear status
 */
#include "BotTactics.h"

#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "DatabaseEnv.h"
#include "Group.h"
#include "Log.h"
#include "Map.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "Random.h"
#include "ScriptMgr.h"
#include "StringFormat.h"

#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "PlayerbotFactory.h"
#include "Playerbots.h"
#include "RandomPlayerbotMgr.h"

#include <unordered_map>

using namespace Acore::ChatCommands;

namespace
{
    struct Cfg
    {
        bool enable = true;
        std::vector<std::pair<uint32, uint32>> bands;
        uint32 redo = 195;
        uint32 sweepMs = 5000;
    };
    Cfg g_cfg;
    std::unordered_map<uint32, uint32> g_done;   // guid low -> target ilvl (mirror of bt_invitegear)
    uint32 g_timer = 0;
    uint32 g_regeared = 0;

    void LoadConfig()
    {
        g_cfg.enable = sConfigMgr->GetOption<bool>("BotTactics.InviteGear.Enable", false);
        g_cfg.redo = sConfigMgr->GetOption<uint32>("BotTactics.InviteGear.Redo", 195);
        g_cfg.bands.clear();
        std::string const s = sConfigMgr->GetOption<std::string>("BotTactics.InviteGear.Bands", "200:60,207:30,213:10");
        for (std::string const& token : split(s, ','))
        {
            std::vector<std::string> kv = split(token, ':');
            if (kv.size() != 2)
                continue;
            uint32 const ilvl = uint32(std::strtoul(kv[0].c_str(), nullptr, 10));
            uint32 const w = uint32(std::strtoul(kv[1].c_str(), nullptr, 10));
            if (ilvl && w)
                g_cfg.bands.emplace_back(ilvl, w);
        }
        if (g_cfg.bands.empty())
            g_cfg.bands = {{200, 60}, {207, 30}, {213, 10}};
    }

    uint32 RollBand()
    {
        uint32 total = 0;
        for (auto const& b : g_cfg.bands)
            total += b.second;
        uint32 r = urand(0, total - 1);
        uint32 ilvl = g_cfg.bands.back().first;
        for (size_t i = 0; i < g_cfg.bands.size(); ++i)
        {
            auto const& b = g_cfg.bands[i];
            if (r < b.second)
            {
                // owner 2026-12-01 (ICC): a random item level inside the band (up to just below the next band), not
                // only the band steps
                ilvl = b.first;
                if (i + 1 < g_cfg.bands.size() && g_cfg.bands[i + 1].first > b.first)
                    ilvl = urand(b.first, g_cfg.bands[i + 1].first - 1);
                break;
            }
            r -= b.second;
        }
        uint32 const hard = PlayerbotFactory::GearMaxItemLevel();
        if (hard && ilvl > hard)
            ilvl = hard;
        return ilvl;
    }

    // 603 Ulduar (phase 2), 649 Trial of the Crusader (phase 3), 631 Icecrown Citadel + 724 Ruby Sanctum (phase 4)
    bool IsRaidMap(uint32 id)
    {
        return id == 533 || id == 249 || id == 615 || id == 616 || id == 624 || id == 603 || id == 649 || id == 631 ||
               id == 724;
    }

    bool InGearMap(Player* bot)
    {
        Map* map = bot->GetMap();
        if (!map || !map->IsDungeon())
            return false;
        if (IsRaidMap(map->GetId()))
            return true;
        return map->IsNonRaidDungeon() && map->IsHeroic() && bot->GetLevel() >= 80;
    }

    bool IsInvitedBot(Player* bot)
    {
        if (!bot || !GET_PLAYERBOT_AI(bot) || IsSelfBot(bot))
            return false;
        return sRandomPlayerbotMgr.IsRandomBot(bot) || sRandomPlayerbotMgr.IsAddclassBot(bot);
    }

    uint32 AvgIlvl(Player* bot)
    {
        PlayerbotAI* ai = GET_PLAYERBOT_AI(bot);
        return ai ? ai->GetEquipGearScore(bot) : 0;
    }

    void Remember(Player* bot, uint32 ilvl)
    {
        g_done[bot->GetGUID().GetCounter()] = ilvl;
        CharacterDatabase.Execute("REPLACE INTO `bt_invitegear` (`guid`, `ilvl`, `at`) VALUES ({}, {}, NOW())",
                                  bot->GetGUID().GetCounter(), ilvl);
    }

    // Returns true when the bot was re-geared (it is only changed when below the target). Never a downgrade: the old
    // set is remembered by entry and put back (then re-enchanted) when the new set does not raise the average.
    bool Regear(Player* bot, uint32 target, char const* why, uint32* before, uint32* after)
    {
        uint32 const cur = AvgIlvl(bot);
        if (before)
            *before = cur;
        if (after)
            *after = cur;
        if (!bot->IsAlive() || bot->IsInCombat())
            return false;
        if (cur + 2 >= target)
            return false;
        struct Old { uint8 slot; uint32 entry; int32 prop; };
        std::vector<Old> old;
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
            if (Item* it = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                old.push_back({slot, it->GetEntry(), it->GetItemRandomPropertyId()});
        PlayerbotFactory::DestroyEquippedGear(bot);
        PlayerbotFactory::AutoGear(bot, 4, target, /*incremental*/ false, sPlayerbotAIConfig.TwoRoundsGearInit);
        uint32 now = AvgIlvl(bot);
        char const* tag = why;
        if (now <= cur)
        {
            PlayerbotFactory::DestroyEquippedGear(bot);
            for (Old const& o : old)
            {
                if (o.slot == EQUIPMENT_SLOT_BODY || o.slot == EQUIPMENT_SLOT_TABARD)
                    continue;
                uint16 dest = 0;
                if (bot->CanEquipNewItem(o.slot, dest, o.entry, false) != EQUIP_ERR_OK)
                    continue;
                if (Item* eq = bot->EquipNewItem(dest, o.entry, true))
                    if (o.prop)
                    {
                        bot->_ApplyItemMods(eq, eq->GetSlot(), false);
                        eq->SetItemRandomProperties(o.prop);
                        bot->_ApplyItemMods(eq, eq->GetSlot(), true);
                    }
            }
            if (bot->GetLevel() >= sPlayerbotAIConfig.MinEnchantingBotLevel)
            {
                PlayerbotFactory f(bot, bot->GetLevel(), 4, 0);
                f.ApplyEnchantAndGemsNew();
            }
            now = AvgIlvl(bot);
            tag = "kept old set (no gain)";
            if (now < cur)
                LOG_WARN("module", "[InviteGear] {} restore incomplete ({} -> {})", bot->GetName(), cur, now);
        }
        if (after)
            *after = now;
        if (now > cur)
            ++g_regeared;
        LOG_INFO("module", "[InviteGear] {} -> ilvl {} (band {}, was {}, {})", bot->GetName(), now, target, cur, tag);
        return now > cur;
    }

    void Process(Player* bot)
    {
        uint32 const low = bot->GetGUID().GetCounter();
        auto it = g_done.find(low);
        // a target recorded in an older phase (below the lowest current band) is rolled again
        uint32 lowest = 0;
        for (auto const& b : g_cfg.bands)
            if (!lowest || b.first < lowest)
                lowest = b.first;
        if (it != g_done.end() && it->second < lowest)
        {
            g_done.erase(it);
            it = g_done.end();
        }
        uint32 const target = it != g_done.end() ? it->second : RollBand();
        Regear(bot, target, it != g_done.end() ? "redo" : "invite", nullptr, nullptr);
        if (it == g_done.end())
            Remember(bot, target);
    }

    void Sweep()
    {
        for (Player* real : sRandomPlayerbotMgr.GetPlayers())
        {
            if (!real || !real->IsInWorld())
                continue;
            Group* g = real->GetGroup();
            if (!g)
                continue;
            for (GroupReference* ref = g->GetFirstMember(); ref; ref = ref->next())
            {
                Player* m = ref->GetSource();
                if (!m || m == real || !m->IsInWorld() || !m->IsAlive() || m->IsInCombat() || m->IsBeingTeleported())
                    continue;
                if (!IsInvitedBot(m) || m->GetLevel() < 80 || !InGearMap(m))
                    continue;
                auto it = g_done.find(m->GetGUID().GetCounter());
                if (it != g_done.end() && AvgIlvl(m) >= g_cfg.redo)
                    continue;
                Process(m);
                return;  // one bot per tick
            }
        }
    }

    class InviteGearWorld : public WorldScript
    {
    public:
        InviteGearWorld()
            : WorldScript("BotTacticsInviteGearWorld",
                          {WORLDHOOK_ON_UPDATE, WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_STARTUP})
        {
        }

        void OnAfterConfigLoad(bool /*reload*/) override { LoadConfig(); }

        void OnStartup() override
        {
            LoadConfig();
            CharacterDatabase.DirectExecute(
                "CREATE TABLE IF NOT EXISTS `bt_invitegear` (`guid` INT UNSIGNED NOT NULL, `ilvl` SMALLINT UNSIGNED "
                "NOT NULL, `at` DATETIME NOT NULL, PRIMARY KEY (`guid`)) ENGINE=InnoDB");
            if (QueryResult r = CharacterDatabase.Query("SELECT `guid`, `ilvl` FROM `bt_invitegear`"))
                do
                {
                    Field* f = r->Fetch();
                    g_done[f[0].Get<uint32>()] = f[1].Get<uint32>();
                } while (r->NextRow());
            LOG_INFO("module", "[InviteGear] {} ({} bots remembered)", g_cfg.enable ? "enabled" : "disabled",
                     g_done.size());
        }

        void OnUpdate(uint32 diff) override
        {
            if (!g_cfg.enable)
                return;
            g_timer += diff;
            if (g_timer < g_cfg.sweepMs)
                return;
            g_timer = 0;
            Sweep();
        }
    };

    bool HandleStatus(ChatHandler* handler)
    {
        handler->SendSysMessage(Acore::StringFormat("InviteGear: {} | {} bots remembered | {} re-geared since start",
                                                     g_cfg.enable ? "ON" : "OFF", g_done.size(), g_regeared));
        return true;
    }

    bool HandleTest(ChatHandler* handler, std::string name, Optional<uint32> ilvlArg)
    {
        Player* bot = ObjectAccessor::FindPlayerByName(name);
        if (!bot || !GET_PLAYERBOT_AI(bot))
        {
            handler->SendSysMessage("bot not found online");
            return true;
        }
        uint32 target = ilvlArg ? *ilvlArg : RollBand();
        uint32 const hard = PlayerbotFactory::GearMaxItemLevel();
        if (hard && target > hard)
            target = hard;
        uint32 before = 0, after = 0;
        bool const did = Regear(bot, target, "test", &before, &after);
        if (did)
            Remember(bot, target);
        LOG_INFO("module", "[InviteGear] test {}: target {} avg ilvl {} -> {}{}", bot->GetName(), target, before, after,
                 did ? "" : " (unchanged: not below target, dead or in combat)");
        handler->SendSysMessage(Acore::StringFormat("{} (class {}): target {} avg ilvl {} -> {}{}", bot->GetName(),
                                                     uint32(bot->getClass()), target, before, after,
                                                     did ? "" : " (not below target, unchanged)"));
        return true;
    }
}

// Sub-table of ".bt" (registered in BotTacticsModule.cpp).
ChatCommandTable BotTacticsInviteGearTable()
{
    return {
        {"test", HandleTest, SEC_ADMINISTRATOR, Console::Yes},
        {"status", HandleStatus, SEC_GAMEMASTER, Console::Yes},
    };
}

void AddSC_bot_tactics_invitegear()
{
    new InviteGearWorld();
}
