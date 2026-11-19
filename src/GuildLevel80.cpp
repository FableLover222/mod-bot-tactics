/*
 * mod-bot-tactics - raise the random bots of ONE guild to level 80 with the full playerbots level-80 setup.
 *
 *   .bt guild80 dry <guildId> <pct>     list what would happen (no change)
 *   .bt guild80 apply <guildId> <pct>   select (once) and queue; the bots are raised as they are online
 *   .bt guild80 status                  queue state
 *   .bt guild80 stop                    drop the queue (raised bots stay raised)
 *
 * Eligible: members of the guild whose account is a random-bot account (never a real account: the owner's characters
 * and companions, addclass bots), level < 80, not in mod_arena_pool, not in an arena team. <pct> percent of the
 * eligible bots are raised; the rest (the "levelers") are picked at random with a weight of (80 - level)^2, so the
 * lowest levels are mostly kept. The pick is stored in bt_guild80 (state 0 = queued, 1 = done, 2 = kept as leveler,
 * 3 = dropped by stop).
 *
 * Raising = the same path as RandomPlayerbotMgr::RandomizeFirst with level 80: PlayerbotFactory::Randomize(false)
 * (skills, spells, PvE premade talents + glyphs, mounts, base gear from Playerbots.RandomGearItemLevelBands capped
 * by GearMaxItemLevel, enchants, gems, consumables), then reset, leave group, teleport for level. The PvP talent
 * group is built by the PvpLoadout system on demand. A queued bot that is offline is logged in (BotTactics.Guild80.
 * ForceLogin, one per 10 s); queued bots are processed one per tick when alive, out of combat, not in a battleground
 * and not grouped with a real player.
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

#include <algorithm>
#include <map>
#include <unordered_map>
#include <vector>

using namespace Acore::ChatCommands;

namespace
{
    struct Cand { uint32 guid; uint32 level; uint32 cls; std::string name; };

    std::unordered_map<uint32, uint8> g_state;   // guid -> 0 queued, 1 done, 2 kept, 3 dropped
    uint32 g_timer = 0, g_loginTimer = 0, g_done = 0;
    bool g_forceLogin = true;

    // Eligible bots of a guild (see the header). Reads the DB (world thread, fine for a GM command).
    std::vector<Cand> Eligible(uint32 guildId)
    {
        std::vector<Cand> out;
        QueryResult r = CharacterDatabase.Query(
            "SELECT c.guid, c.account, c.level, c.class, c.name FROM guild_member gm JOIN characters c ON c.guid = gm.guid "
            "WHERE gm.guildid = {} AND c.level < 80 AND c.guid NOT IN (SELECT bot_guid FROM mod_arena_pool) "
            "AND c.guid NOT IN (SELECT guid FROM arena_team_member)",
            guildId);
        if (!r)
            return out;
        do
        {
            Field* f = r->Fetch();
            if (!sPlayerbotAIConfig.IsInRandomAccountList(f[1].Get<uint32>()))
                continue;
            out.push_back({f[0].Get<uint32>(), f[2].Get<uint32>(), f[3].Get<uint32>(), f[4].Get<std::string>()});
        } while (r->NextRow());
        return out;
    }

    double Weight(uint32 level) { return double(80 - level) * double(80 - level); }

    // Weighted pick (without replacement) of `keep` levelers, weight (80-level)^2.
    std::vector<uint32> PickKeepers(std::vector<Cand> const& c, uint32 keep)
    {
        std::vector<uint32> idx(c.size());
        for (uint32 i = 0; i < idx.size(); ++i)
            idx[i] = i;
        std::vector<uint32> kept;
        while (kept.size() < keep && !idx.empty())
        {
            double total = 0;
            for (uint32 i : idx)
                total += Weight(c[i].level);
            double roll = rand_chance() / 100.0 * total;
            uint32 pick = idx.size() - 1;
            for (uint32 k = 0; k < idx.size(); ++k)
            {
                roll -= Weight(c[idx[k]].level);
                if (roll <= 0)
                {
                    pick = k;
                    break;
                }
            }
            kept.push_back(c[idx[pick]].guid);
            idx.erase(idx.begin() + pick);
        }
        return kept;
    }

    bool Raise(Player* bot)
    {
        PlayerbotAI* botAI = GET_PLAYERBOT_AI(bot);
        if (!botAI)
            return false;
        uint32 const lvlBefore = bot->GetLevel();
        sRandomPlayerbotMgr.SetValue(bot, "level", 80);
        PlayerbotFactory factory(bot, 80);
        factory.Randomize(false);
        sRandomPlayerbotMgr.ScheduleRandomize(
            bot->GetGUID().GetCounter(),
            urand(sPlayerbotAIConfig.MinRandomBotRandomizeTime, sPlayerbotAIConfig.MaxRandomBotRandomizeTime));
        botAI->Reset(true);
        if (bot->GetGroup())
            botAI->LeaveOrDisbandGroup();
        sRandomPlayerbotMgr.RandomTeleportForLevel(bot);
        LOG_INFO("module", "[Guild80] raised {} (class {}) {} -> {}", bot->GetName(), uint32(bot->getClass()), lvlBefore,
                 bot->GetLevel());
        return true;
    }

    bool Ready(Player* p)
    {
        if (!p->IsInWorld() || !p->IsAlive() || p->IsInCombat() || p->IsBeingTeleported() || p->InBattleground() ||
            p->InArena())
            return false;
        if (Group* g = p->GetGroup())
            for (GroupReference* ref = g->GetFirstMember(); ref; ref = ref->next())
                if (Player* m = ref->GetSource())
                    if (!GET_PLAYERBOT_AI(m))
                        return false;   // a real player in the group
        return true;
    }

    void Tick(uint32 diff)
    {
        g_timer += diff;
        g_loginTimer += diff;
        if (g_timer < 2000)
            return;
        g_timer = 0;
        bool loggedIn = false;
        for (auto& kv : g_state)
        {
            if (kv.second != 0)
                continue;
            Player* bot = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(kv.first));
            if (!bot)
            {
                if (g_forceLogin && !loggedIn && g_loginTimer >= 10000)
                {
                    sRandomPlayerbotMgr.AddPlayerBot(ObjectGuid::Create<HighGuid::Player>(kv.first), 0);
                    g_loginTimer = 0;
                    loggedIn = true;
                }
                continue;
            }
            if (bot->GetLevel() >= 80)
            {
                kv.second = 1;
                CharacterDatabase.Execute("UPDATE bt_guild80 SET state = 1 WHERE guid = {}", kv.first);
                continue;
            }
            if (!Ready(bot))
                continue;
            if (Raise(bot))
            {
                kv.second = 1;
                ++g_done;
                CharacterDatabase.Execute("UPDATE bt_guild80 SET state = 1, at = NOW() WHERE guid = {}", kv.first);
            }
            return;   // one raise per tick
        }
    }

    class Guild80World : public WorldScript
    {
    public:
        Guild80World() : WorldScript("BotTacticsGuild80World", {WORLDHOOK_ON_UPDATE, WORLDHOOK_ON_STARTUP}) {}

        void OnStartup() override
        {
            g_forceLogin = sConfigMgr->GetOption<bool>("BotTactics.Guild80.ForceLogin", true);
            CharacterDatabase.DirectExecute(
                "CREATE TABLE IF NOT EXISTS `bt_guild80` (`guid` INT UNSIGNED NOT NULL, `state` TINYINT NOT NULL, "
                "`level_before` TINYINT UNSIGNED NOT NULL, `at` DATETIME NULL, PRIMARY KEY (`guid`)) ENGINE=InnoDB");
            if (QueryResult r = CharacterDatabase.Query("SELECT `guid`, `state` FROM `bt_guild80`"))
                do
                {
                    Field* f = r->Fetch();
                    g_state[f[0].Get<uint32>()] = uint8(f[1].Get<int32>());
                } while (r->NextRow());
            uint32 q = 0;
            for (auto& kv : g_state)
                q += kv.second == 0;
            LOG_INFO("module", "[Guild80] {} bots in table, {} queued", g_state.size(), q);
        }

        void OnUpdate(uint32 diff) override
        {
            if (g_state.empty())
                return;
            Tick(diff);
        }
    };

    bool Run(ChatHandler* handler, uint32 guildId, uint32 pct, bool apply)
    {
        if (pct > 100)
        {
            handler->SendSysMessage("pct must be 0-100");
            return true;
        }
        std::vector<Cand> c = Eligible(guildId);
        std::vector<Cand> fresh;
        for (Cand const& x : c)
            if (!g_state.count(x.guid))
                fresh.push_back(x);
        uint32 const raise = uint32(fresh.size() * pct / 100.0 + 0.5);
        uint32 const keep = fresh.size() - raise;
        std::vector<uint32> kept = PickKeepers(fresh, keep);
        std::map<uint32, uint32> keepLv, raiseLv;
        for (Cand const& x : fresh)
            (std::find(kept.begin(), kept.end(), x.guid) != kept.end() ? keepLv : raiseLv)[x.level]++;
        std::string ks, rs;
        for (auto& kv : keepLv)
            ks += Acore::StringFormat("{}x{} ", kv.first, kv.second);
        for (auto& kv : raiseLv)
            rs += Acore::StringFormat("{}x{} ", kv.first, kv.second);
        std::string msg = Acore::StringFormat(
            "guild80 {} {}: eligible {} (new {}), raise {}, keep {}\n keep (level x n): {}\n raise: {}",
            apply ? "apply" : "dry", guildId, c.size(), fresh.size(), raise, keep, ks, rs);
        LOG_INFO("module", "[Guild80] {}", msg);
        handler->SendSysMessage(msg);
        if (apply)
        {
            uint32 online = 0;
            for (Cand const& x : fresh)
            {
                bool const k = std::find(kept.begin(), kept.end(), x.guid) != kept.end();
                g_state[x.guid] = k ? 2 : 0;
                CharacterDatabase.Execute(
                    "REPLACE INTO bt_guild80 (guid, state, level_before, at) VALUES ({}, {}, {}, NULL)", x.guid,
                    k ? 2 : 0, x.level);
                if (!k && ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(x.guid)))
                    ++online;
            }
            handler->SendSysMessage(
                Acore::StringFormat("queued {} bots ({} online now); kept {} levelers", raise, online, keep));
        }
        return true;
    }

    bool HandleDry(ChatHandler* handler, uint32 guildId, uint32 pct) { return Run(handler, guildId, pct, false); }
    bool HandleApply(ChatHandler* handler, uint32 guildId, uint32 pct) { return Run(handler, guildId, pct, true); }

    bool HandleStatus(ChatHandler* handler)
    {
        uint32 s[4] = {0, 0, 0, 0};
        for (auto& kv : g_state)
            if (kv.second < 4)
                ++s[kv.second];
        handler->SendSysMessage(
            Acore::StringFormat("Guild80: queued {} done {} kept {} dropped {} (raised since start {}), force login {}",
                                s[0], s[1], s[2], s[3], g_done, g_forceLogin ? "on" : "off"));
        return true;
    }

    bool HandleStop(ChatHandler* handler)
    {
        for (auto& kv : g_state)
            if (kv.second == 0)
                kv.second = 3;
        CharacterDatabase.Execute("UPDATE bt_guild80 SET state = 3 WHERE state = 0");
        handler->SendSysMessage("Guild80: queue dropped");
        return true;
    }
}

ChatCommandTable BotTacticsGuild80Table()
{
    return {
        {"dry", HandleDry, SEC_ADMINISTRATOR, Console::Yes},
        {"apply", HandleApply, SEC_ADMINISTRATOR, Console::Yes},
        {"status", HandleStatus, SEC_GAMEMASTER, Console::Yes},
        {"stop", HandleStop, SEC_ADMINISTRATOR, Console::Yes},
    };
}

void AddSC_bot_tactics_guild80()
{
    new Guild80World();
}
