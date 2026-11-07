/*
 * mod-bot-tactics - zone fill.
 *
 * Every BotTactics.ZoneFill.IntervalSec the world thread counts the online random bots around each real
 * player's level in his zone (per faction). When a faction is below TargetPerFaction, idle random bots of
 * that faction and level range are pulled in from zones without real players (capitals first).
 *
 * The bots are teleported directly (not via sRandomPlayerbotMgr.ScheduleTeleport): a scheduled teleport only
 * runs on the bot's next "update" event (1-5 min), only while its travel target is idle, can be pre-empted by
 * a randomize, and RandomTeleportForLevel picks a banker city 25% of the time and *any* real-player zone
 * otherwise. Here the destination is a level-matched playerbots location (quest givers + hubs, the same lists
 * RandomTeleportForLevel uses) inside the player's zone, at least 150 yd from every real player.
 *
 * Bots re-levelled by >= 2 levels (bracket re-levels go through PlayerbotFactory -> Player::GiveLevel ->
 * OnPlayerLevelChanged) get a ScheduleTeleport(5-60 s) so playerbots relocates them for their new level.
 * The hook may fire from a map thread, so it only queues the guid; the world thread schedules it.
 *
 * World thread only; guids are stored, never Player*.
 */

#include "BotTactics.h"

#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "Containers.h"
#include "DBCStores.h"
#include "Log.h"
#include "Map.h"
#include "MapMgr.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "Random.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "StringFormat.h"

#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "Playerbots.h"
#include "RandomPlayerbotMgr.h"
#include "TravelMgr.h"

#include <algorithm>
#include <ctime>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

using namespace Acore::ChatCommands;

namespace
{
    constexpr float NO_POP_YARDS = 150.0f;

    struct Config
    {
        bool enable = false;
        uint32 intervalSec = 60;
        uint32 levelBelow = 3;
        uint32 levelAbove = 3;
        uint32 targetPerFaction = 25;
        uint32 maxPerSweep = 8;
        bool relevelTeleport = true;
        bool debug = false;
    };

    struct BotInfo
    {
        ObjectGuid guid;
        uint32 mapId, zoneId;
        uint8 level;
        TeamId team;
        bool eligible;  // may be moved
        bool inCapital;
    };

    struct RealInfo
    {
        ObjectGuid guid;
        std::string name;
        uint32 mapId, zoneId;
        uint8 level;
        bool valid;  // outdoor, not busy, not in a city
        uint32 count[2];
    };

    struct LastMove
    {
        uint32 zoneId = 0;
        uint32 moved = 0;
        time_t when = 0;
    };

    Config cfg;
    bool g_loaded = false;
    bool g_enabled = false;
    std::map<ObjectGuid, LastMove> g_lastMove;
    std::mutex g_relevelLock;
    std::vector<ObjectGuid> g_relevelQueue;

    void LoadConfig()
    {
        Config c;
        c.enable = sConfigMgr->GetOption<bool>("BotTactics.ZoneFill.Enable", false);
        c.intervalSec = std::max<uint32>(10, sConfigMgr->GetOption<uint32>("BotTactics.ZoneFill.IntervalSec", 60));
        c.levelBelow = sConfigMgr->GetOption<uint32>("BotTactics.ZoneFill.LevelBelow", 3);
        c.levelAbove = sConfigMgr->GetOption<uint32>("BotTactics.ZoneFill.LevelAbove", 3);
        c.targetPerFaction = sConfigMgr->GetOption<uint32>("BotTactics.ZoneFill.TargetPerFaction", 25);
        c.maxPerSweep = sConfigMgr->GetOption<uint32>("BotTactics.ZoneFill.MaxPerSweep", 8);
        c.relevelTeleport = sConfigMgr->GetOption<bool>("BotTactics.ZoneFill.RelevelTeleport", true);
        c.debug = sConfigMgr->GetOption<bool>("BotTactics.Debug", false);
        cfg = c;
        g_enabled = c.enable;
        g_loaded = true;
    }

    std::string ZoneName(uint32 id)
    {
        AreaTableEntry const* a = sAreaTableStore.LookupEntry(id);
        return a ? a->area_name[0] : Acore::StringFormat("zone {}", id);
    }

    bool IsCityArea(uint32 id)
    {
        AreaTableEntry const* a = sAreaTableStore.LookupEntry(id);
        return a && (a->IsSanctuary() || (a->flags & AREA_FLAG_CAPITAL));
    }

    bool Outdoors(Player* p)
    {
        Map* map = p->GetMap();
        return map && !map->Instanceable() && !map->IsBattlegroundOrArena();
    }

    bool InRange(uint8 botLevel, uint8 playerLevel)
    {
        return botLevel + cfg.levelBelow >= playerLevel && botLevel <= playerLevel + cfg.levelAbove;
    }

    // A random bot nobody else is using (war-bands, bench, gate duels, groups, guild/arena team of a real player).
    bool Movable(Player* p, PlayerbotAI* ai, std::set<uint32> const& realGuilds)
    {
        if (ai->GetMaster() || p->GetGroup() || BotTactics::GetPvpOverride(p->GetGUID()) >= 0)
            return false;
        if (!p->IsAlive() || p->IsInCombat() || p->duel || p->HasUnitState(UNIT_STATE_ROOT) || p->GetTransport())
            return false;
        if (p->IsBeingTeleported() || p->IsInFlight() || p->InBattleground() || p->InArena() ||
            p->InBattlegroundQueue() || p->IsUsingLfg() || !Outdoors(p))
            return false;
        if (p->GetGuildId() && realGuilds.count(p->GetGuildId()))
            return false;
        for (uint8 slot = 0; slot < 3; ++slot)
            if (p->GetArenaTeamId(slot))
                return false;
        if (ai->HasStrategy("stay", BOT_STATE_NON_COMBAT))  // gate duels crowd
            return false;
        return true;
    }

    bool CloseToReal(uint32 mapId, float x, float y, float z, std::vector<Player*> const& reals)
    {
        for (Player* r : reals)
            if (r->GetMapId() == mapId && r->GetExactDist(x, y, z) < NO_POP_YARDS)
                return true;
        return false;
    }

    // Level-matched playerbots location in (mapId, zoneId), away from real players; teleports the bot there.
    bool TeleportIntoZone(Player* bot, uint32 mapId, uint32 zoneId, std::vector<Player*> const& reals)
    {
        if (std::find(sPlayerbotAIConfig.RandomBotMaps.begin(), sPlayerbotAIConfig.RandomBotMaps.end(), mapId) ==
            sPlayerbotAIConfig.RandomBotMaps.end())
            return false;
        Map* map = sMapMgr->FindMap(mapId, 0);
        if (!map)
            return false;
        if (AreaTableEntry const* z = sAreaTableStore.LookupEntry(zoneId))
            if ((z->team == 4 && bot->GetTeamId() == TEAM_ALLIANCE) || (z->team == 2 && bot->GetTeamId() == TEAM_HORDE))
                return false;

        std::vector<WorldLocation> locs = sTravelMgr.GetValidQuestGiverLocations(bot);
        std::vector<WorldLocation> hubs = sTravelMgr.GetTeleportLocations(bot);
        locs.insert(locs.end(), hubs.begin(), hubs.end());
        locs.erase(std::remove_if(locs.begin(), locs.end(),
                                  [&](WorldLocation const& l)
                                  {
                                      return l.GetMapId() != mapId ||
                                             sMapMgr->GetZoneId(PHASEMASK_NORMAL, l) != zoneId;
                                  }),
                   locs.end());
        if (locs.empty())
            return false;
        Acore::Containers::RandomShuffle(locs);

        PlayerbotAI* ai = GET_PLAYERBOT_AI(bot);
        for (WorldLocation const& l : locs)
        {
            float x = l.GetPositionX(), y = l.GetPositionY(), z = l.GetPositionZ();
            if (CloseToReal(mapId, x, y, z, reals))
                continue;
            if (map->IsInWater(bot->GetPhaseMask(), x, y, z, bot->GetCollisionHeight()))
                continue;
            float ground = map->GetHeight(bot->GetPhaseMask(), x, y, z + 0.5f);
            if (ground <= INVALID_HEIGHT)
                continue;
            if (ai && !ai->StarterLevelDistanceCheck(bot, l, true))
                continue;
            z = ground + 0.05f;

            if (bot->IsMounted())
                bot->Dismount();
            bot->GetMotionMaster()->Clear();
            if (ai)
                ai->Reset(true);
            bot->RemoveAurasWithInterruptFlags(AURA_INTERRUPT_FLAG_TELEPORTED | AURA_INTERRUPT_FLAG_CHANGE_MAP);
            if (!bot->TeleportTo(mapId, x, y, z, 0.0f))
                return false;
            bot->SendMovementFlagUpdate();
            // Keep playerbots from moving it away again right after arrival.
            sRandomPlayerbotMgr.ScheduleTeleport(bot->GetGUID().GetCounter(),
                                                 urand(sPlayerbotAIConfig.MinRandomBotTeleportInterval,
                                                       sPlayerbotAIConfig.MaxRandomBotTeleportInterval));
            return true;
        }
        return false;
    }

    // One pass over all players: real players, their zones/guilds, and every online random bot.
    void Snapshot(std::vector<RealInfo>& realInfo, std::vector<Player*>& reals, std::vector<BotInfo>& bots)
    {
        std::set<uint32> realGuilds;
        std::vector<std::pair<Player*, PlayerbotAI*>> botPlayers;
        for (auto const& [guid, p] : ObjectAccessor::GetPlayers())
        {
            if (!p || !p->IsInWorld())
                continue;
            PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
            if (!ai)
            {
                reals.push_back(p);
                if (p->GetGuildId())
                    realGuilds.insert(p->GetGuildId());
                bool valid = Outdoors(p) && !p->IsInFlight() && !p->IsBeingTeleported() && !p->InBattleground() &&
                             !p->InArena() && !IsCityArea(p->GetZoneId()) && !IsCityArea(p->GetAreaId());
                realInfo.push_back({p->GetGUID(), p->GetName(), p->GetMapId(), p->GetZoneId(), uint8(p->GetLevel()),
                                    valid, {0, 0}});
            }
            else if (!IsSelfBot(p) && sRandomPlayerbotMgr.IsRandomBot(p))
                botPlayers.push_back({p, ai});
        }

        std::set<std::pair<uint32, uint32>> realZones;
        for (RealInfo const& r : realInfo)
            realZones.insert({r.mapId, r.zoneId});

        for (auto const& [p, ai] : botPlayers)
        {
            BotInfo b{p->GetGUID(), p->GetMapId(), p->GetZoneId(), uint8(p->GetLevel()), p->GetTeamId(), false,
                      IsCityArea(p->GetZoneId()) || IsCityArea(p->GetAreaId())};
            b.eligible = !realZones.count({b.mapId, b.zoneId}) && Movable(p, ai, realGuilds) &&
                         !CloseToReal(p->GetMapId(), p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(), reals);
            bots.push_back(b);
        }
    }

    void CountFor(RealInfo& r, std::vector<BotInfo> const& bots)
    {
        r.count[0] = r.count[1] = 0;
        for (BotInfo const& b : bots)
            if (b.mapId == r.mapId && b.zoneId == r.zoneId && InRange(b.level, r.level) && b.team <= TEAM_HORDE)
                ++r.count[b.team];
    }

    void ProcessRelevelQueue()
    {
        std::vector<ObjectGuid> queue;
        {
            std::lock_guard<std::mutex> lock(g_relevelLock);
            queue.swap(g_relevelQueue);
        }
        for (ObjectGuid const& g : queue)
        {
            Player* p = ObjectAccessor::FindPlayer(g);
            PlayerbotAI* ai = p ? GET_PLAYERBOT_AI(p) : nullptr;
            if (!ai || ai->GetMaster() || p->GetGroup() || BotTactics::GetPvpOverride(g) >= 0)
                continue;
            uint32 sec = urand(5, 60);
            sRandomPlayerbotMgr.ScheduleTeleport(g.GetCounter(), sec);
            if (cfg.debug)
                LOG_INFO("module", "[ZoneFill] {} re-levelled to {}: teleport scheduled in {} s", p->GetName(),
                         p->GetLevel(), sec);
        }
    }

    void Sweep()
    {
        std::vector<RealInfo> realInfo;
        std::vector<Player*> reals;
        std::vector<BotInfo> bots;
        Snapshot(realInfo, reals, bots);

        uint32 budget = cfg.maxPerSweep;
        for (RealInfo& r : realInfo)
        {
            CountFor(r, bots);
            if (!r.valid || !budget)
                continue;

            uint32 moved = 0;
            uint32 perFaction = std::max<uint32>(1, (cfg.maxPerSweep + 1) / 2);
            for (uint8 t = TEAM_ALLIANCE; t <= TEAM_HORDE && budget; ++t)
            {
                if (r.count[t] >= cfg.targetPerFaction)
                    continue;
                uint32 want = std::min({cfg.targetPerFaction - r.count[t], perFaction, budget});

                std::vector<BotInfo*> cand;
                for (BotInfo& b : bots)
                    if (b.eligible && b.team == t && InRange(b.level, r.level))
                        cand.push_back(&b);
                Acore::Containers::RandomShuffle(cand);
                std::stable_sort(cand.begin(), cand.end(),
                                 [](BotInfo const* a, BotInfo const* b) { return a->inCapital && !b->inCapital; });

                uint32 got = 0, tried = 0;
                for (BotInfo* b : cand)
                {
                    if (got >= want || tried >= want * 4)
                        break;
                    Player* bot = ObjectAccessor::FindPlayer(b->guid);
                    if (!bot || !bot->IsInWorld())
                        continue;
                    ++tried;
                    b->eligible = false;
                    if (!TeleportIntoZone(bot, r.mapId, r.zoneId, reals))
                    {
                        if (cfg.debug)
                            LOG_INFO("module", "[ZoneFill] no spot for {} (lvl {}) in {}", bot->GetName(),
                                     bot->GetLevel(), ZoneName(r.zoneId));
                        continue;
                    }
                    if (cfg.debug)
                        LOG_INFO("module", "[ZoneFill] {} (lvl {}) {} -> {}", bot->GetName(), bot->GetLevel(),
                                 ZoneName(b->zoneId), ZoneName(r.zoneId));
                    b->mapId = r.mapId;
                    b->zoneId = r.zoneId;
                    ++got;
                    --budget;
                }
                moved += got;
            }

            if (moved)
            {
                uint32 a = r.count[TEAM_ALLIANCE], h = r.count[TEAM_HORDE];
                CountFor(r, bots);
                g_lastMove[r.guid] = {r.zoneId, moved, time(nullptr)};
                LOG_INFO("module", "[ZoneFill] {} (lvl {}) in {}: A {}->{} H {}->{} (target {}), moved {}", r.name,
                         r.level, ZoneName(r.zoneId), a, r.count[TEAM_ALLIANCE], h, r.count[TEAM_HORDE],
                         cfg.targetPerFaction, moved);
            }
            else if (cfg.debug && (r.count[0] < cfg.targetPerFaction || r.count[1] < cfg.targetPerFaction))
                LOG_INFO("module", "[ZoneFill] {} (lvl {}) in {}: A {} H {} below target, nothing movable", r.name,
                         r.level, ZoneName(r.zoneId), r.count[0], r.count[1]);
        }
    }
}

class BotTacticsZoneFillWorld : public WorldScript
{
public:
    BotTacticsZoneFillWorld() : WorldScript("BotTacticsZoneFillWorld", {WORLDHOOK_ON_UPDATE, WORLDHOOK_ON_AFTER_CONFIG_LOAD}) {}

    void OnAfterConfigLoad(bool /*reload*/) override { LoadConfig(); }

    void OnUpdate(uint32 diff) override
    {
        if (!g_loaded)
            LoadConfig();
        if (!g_enabled)
        {
            std::lock_guard<std::mutex> lock(g_relevelLock);
            g_relevelQueue.clear();
            return;
        }
        ProcessRelevelQueue();
        _ms += diff;
        if (_ms < cfg.intervalSec * IN_MILLISECONDS)
            return;
        _ms = 0;
        Sweep();
    }

private:
    uint32 _ms = 0;
};

class BotTacticsZoneFillPlayer : public PlayerScript
{
public:
    BotTacticsZoneFillPlayer() : PlayerScript("BotTacticsZoneFillPlayer", {PLAYERHOOK_ON_LEVEL_CHANGED}) {}

    // May run on a map thread (bot AI update): only queue, the world thread schedules the teleport.
    void OnPlayerLevelChanged(Player* player, uint8 oldLevel) override
    {
        if (!g_enabled || !cfg.relevelTeleport || !player)
            return;
        int diff = int(player->GetLevel()) - int(oldLevel);
        if (diff > -2 && diff < 2)
            return;
        if (!GET_PLAYERBOT_AI(player) || !sRandomPlayerbotMgr.IsRandomBot(player))
            return;
        std::lock_guard<std::mutex> lock(g_relevelLock);
        g_relevelQueue.push_back(player->GetGUID());
    }
};

class BotTacticsZoneFillCommand : public CommandScript
{
public:
    BotTacticsZoneFillCommand() : CommandScript("BotTacticsZoneFillCommand") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable zfTable = {
            {"status", HandleStatus, SEC_GAMEMASTER, Console::Yes},
            {"on", HandleOn, SEC_GAMEMASTER, Console::Yes},
            {"off", HandleOff, SEC_GAMEMASTER, Console::Yes},
        };
        static ChatCommandTable root = {
            {"zonefill", zfTable},
        };
        return root;
    }

    static bool HandleStatus(ChatHandler* handler)
    {
        std::vector<RealInfo> realInfo;
        std::vector<Player*> reals;
        std::vector<BotInfo> bots;
        Snapshot(realInfo, reals, bots);
        uint32 movable = 0;
        for (BotInfo const& b : bots)
            movable += b.eligible ? 1 : 0;
        handler->SendSysMessage(Acore::StringFormat(
            "|cff66ccffZone fill:|r {} | every {} s, target {}/faction, lvl -{}/+{}, max {}/sweep | {} random bots, {} movable",
            g_enabled ? "ON" : "OFF", cfg.intervalSec, cfg.targetPerFaction, cfg.levelBelow, cfg.levelAbove,
            cfg.maxPerSweep, uint32(bots.size()), movable));
        time_t now = time(nullptr);
        for (RealInfo& r : realInfo)
        {
            CountFor(r, bots);
            std::string last = "never";
            auto it = g_lastMove.find(r.guid);
            if (it != g_lastMove.end())
                last = Acore::StringFormat("{} to {}, {} min ago", it->second.moved, ZoneName(it->second.zoneId),
                                           uint32((now - it->second.when) / MINUTE));
            handler->SendSysMessage(Acore::StringFormat("{} | {} | lvl {} | A {} H {} in range{} | last moved: {}",
                                                        r.name, ZoneName(r.zoneId), r.level, r.count[TEAM_ALLIANCE],
                                                        r.count[TEAM_HORDE], r.valid ? "" : " (skipped: city/instance/flight)",
                                                        last));
        }
        return true;
    }

    static bool HandleOn(ChatHandler* handler)
    {
        g_enabled = true;
        LOG_INFO("module", "[ZoneFill] switched on by command");
        handler->SendSysMessage("Zone fill ON.");
        return true;
    }

    static bool HandleOff(ChatHandler* handler)
    {
        g_enabled = false;
        LOG_INFO("module", "[ZoneFill] switched off by command");
        handler->SendSysMessage("Zone fill OFF.");
        return true;
    }
};

void AddSC_bot_tactics_zonefill()
{
    new BotTacticsZoneFillWorld();
    new BotTacticsZoneFillPlayer();
    new BotTacticsZoneFillCommand();
}
