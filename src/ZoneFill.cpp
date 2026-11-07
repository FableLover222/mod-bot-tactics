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
 * Zone cap (MaxBotsPerZone): playerbots concentrates random bots into real players' zones, and a whole
 * continent updates on one map thread. Before pulling, every real-player zone holding more online random bots
 * than the cap gets up to MaxEvictPerSweep idle bots (never within 300 yd of a real player, levels farthest
 * from the player's first) teleported to a level-matched spot in a zone without a real player, preferring
 * another map. The pull never fills a zone beyond the cap.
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
#include <cstdlib>
#include <ctime>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace Acore::ChatCommands;

namespace
{
    constexpr float NO_POP_YARDS = 150.0f;
    constexpr float EVICT_SAFE_YARDS = 300.0f;  // never evict (pop out) a bot this close to a real player

    using ZoneKey = std::pair<uint32, uint32>;  // (mapId, zoneId)
    using ZoneTotals = std::map<ZoneKey, uint32>;

    struct Config
    {
        bool enable = false;
        uint32 intervalSec = 60;
        uint32 levelBelow = 3;
        uint32 levelAbove = 3;
        uint32 targetPerFaction = 25;
        uint32 maxPerSweep = 8;
        uint32 maxBotsPerZone = 250;
        uint32 maxEvictPerSweep = 15;
        bool relevelTeleport = true;
        bool debug = false;
    };

    struct BotInfo
    {
        ObjectGuid guid;
        uint32 mapId, zoneId;
        uint8 level;
        TeamId team;
        bool eligible;   // may be pulled (not in a real-player zone)
        bool inCapital;
        bool evictable;  // in a real-player zone, idle and >= 300 yd from every real player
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

    struct LastEvict
    {
        uint32 evicted = 0;
        uint32 before = 0;
        uint32 after = 0;
        time_t when = 0;
    };

    enum class Place
    {
        Skip,    // spot unusable, try the next one
        Done,    // teleported
        Failed,  // TeleportTo refused, give up on this bot
    };

    Config cfg;
    bool g_loaded = false;
    bool g_enabled = false;
    std::map<ObjectGuid, LastMove> g_lastMove;
    std::map<ZoneKey, LastEvict> g_lastEvict;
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
        c.maxBotsPerZone = sConfigMgr->GetOption<uint32>("BotTactics.ZoneFill.MaxBotsPerZone", 250);
        c.maxEvictPerSweep = sConfigMgr->GetOption<uint32>("BotTactics.ZoneFill.MaxEvictPerSweep", 15);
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

    bool IsRandomBotMap(uint32 mapId)
    {
        return std::find(sPlayerbotAIConfig.RandomBotMaps.begin(), sPlayerbotAIConfig.RandomBotMaps.end(), mapId) !=
               sPlayerbotAIConfig.RandomBotMaps.end();
    }

    // Zone owned by the bot's enemy faction (AreaTable team: 2 = Alliance, 4 = Horde).
    bool HostileZone(Player* bot, uint32 zoneId)
    {
        AreaTableEntry const* z = sAreaTableStore.LookupEntry(zoneId);
        return z && ((z->team == 4 && bot->GetTeamId() == TEAM_ALLIANCE) ||
                     (z->team == 2 && bot->GetTeamId() == TEAM_HORDE));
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

    bool CloseToReal(uint32 mapId, float x, float y, float z, std::vector<Player*> const& reals,
                     float yards = NO_POP_YARDS)
    {
        for (Player* r : reals)
            if (r->GetMapId() == mapId && r->GetExactDist(x, y, z) < yards)
                return true;
        return false;
    }

    // Level-matched playerbots spots for the bot: quest givers + hubs (what RandomTeleportForLevel uses).
    std::vector<WorldLocation> LevelSpots(Player* bot)
    {
        std::vector<WorldLocation> locs = sTravelMgr.GetValidQuestGiverLocations(bot);
        std::vector<WorldLocation> hubs = sTravelMgr.GetTeleportLocations(bot);
        locs.insert(locs.end(), hubs.begin(), hubs.end());
        return locs;
    }

    // Checks one spot (away from real players, dry ground, level distance) and teleports the bot there.
    Place PlaceAt(Player* bot, PlayerbotAI* ai, Map* map, WorldLocation const& l, std::vector<Player*> const& reals)
    {
        uint32 mapId = l.GetMapId();
        float x = l.GetPositionX(), y = l.GetPositionY(), z = l.GetPositionZ();
        if (CloseToReal(mapId, x, y, z, reals))
            return Place::Skip;
        if (map->IsInWater(bot->GetPhaseMask(), x, y, z, bot->GetCollisionHeight()))
            return Place::Skip;
        float ground = map->GetHeight(bot->GetPhaseMask(), x, y, z + 0.5f);
        if (ground <= INVALID_HEIGHT)
            return Place::Skip;
        if (ai && !ai->StarterLevelDistanceCheck(bot, l, true))
            return Place::Skip;
        z = ground + 0.05f;

        if (bot->IsMounted())
            bot->Dismount();
        bot->GetMotionMaster()->Clear();
        if (ai)
            ai->Reset(true);
        bot->RemoveAurasWithInterruptFlags(AURA_INTERRUPT_FLAG_TELEPORTED | AURA_INTERRUPT_FLAG_CHANGE_MAP);
        if (!bot->TeleportTo(mapId, x, y, z, 0.0f))
            return Place::Failed;
        bot->SendMovementFlagUpdate();
        // Keep playerbots from moving it away again right after arrival.
        sRandomPlayerbotMgr.ScheduleTeleport(bot->GetGUID().GetCounter(),
                                             urand(sPlayerbotAIConfig.MinRandomBotTeleportInterval,
                                                   sPlayerbotAIConfig.MaxRandomBotTeleportInterval));
        return Place::Done;
    }

    // Level-matched playerbots location in (mapId, zoneId), away from real players; teleports the bot there.
    bool TeleportIntoZone(Player* bot, uint32 mapId, uint32 zoneId, std::vector<Player*> const& reals)
    {
        if (!IsRandomBotMap(mapId))
            return false;
        Map* map = sMapMgr->FindMap(mapId, 0);
        if (!map)
            return false;
        if (HostileZone(bot, zoneId))
            return false;

        std::vector<WorldLocation> locs = LevelSpots(bot);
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
            Place res = PlaceAt(bot, ai, map, l, reals);
            if (res == Place::Done)
                return true;
            if (res == Place::Failed)
                return false;
        }
        return false;
    }

    // Level-matched playerbots location in a zone without any real player (another map preferred, so the
    // crowded continent's map thread gets relief); teleports the bot there and reports the destination.
    bool TeleportOutOfZone(Player* bot, std::set<ZoneKey> const& realZones, std::vector<Player*> const& reals,
                           ZoneKey& dest)
    {
        uint32 srcMap = bot->GetMapId();
        std::vector<WorldLocation> locs = LevelSpots(bot);
        locs.erase(std::remove_if(locs.begin(), locs.end(),
                                  [](WorldLocation const& l) { return !IsRandomBotMap(l.GetMapId()); }),
                   locs.end());
        if (locs.empty())
            return false;
        Acore::Containers::RandomShuffle(locs);
        std::stable_partition(locs.begin(), locs.end(),
                              [srcMap](WorldLocation const& l) { return l.GetMapId() != srcMap; });

        PlayerbotAI* ai = GET_PLAYERBOT_AI(bot);
        uint32 checked = 0;
        for (WorldLocation const& l : locs)
        {
            if (++checked > 60)  // bound the per-bot cost (zone + height lookups)
                break;
            Map* map = sMapMgr->FindMap(l.GetMapId(), 0);
            if (!map)
                continue;
            uint32 zoneId = map->GetZoneId(PHASEMASK_NORMAL, l.GetPositionX(), l.GetPositionY(), l.GetPositionZ());
            if (!zoneId || realZones.count({l.GetMapId(), zoneId}) || HostileZone(bot, zoneId))
                continue;
            Place res = PlaceAt(bot, ai, map, l, reals);
            if (res == Place::Done)
            {
                dest = {l.GetMapId(), zoneId};
                return true;
            }
            if (res == Place::Failed)
                return false;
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

        std::set<ZoneKey> realZones;
        for (RealInfo const& r : realInfo)
            realZones.insert({r.mapId, r.zoneId});

        for (auto const& [p, ai] : botPlayers)
        {
            BotInfo b{p->GetGUID(), p->GetMapId(), p->GetZoneId(), uint8(p->GetLevel()), p->GetTeamId(), false,
                      IsCityArea(p->GetZoneId()) || IsCityArea(p->GetAreaId()), false};
            if (realZones.count({b.mapId, b.zoneId}))
                b.evictable = Movable(p, ai, realGuilds) &&
                              !CloseToReal(p->GetMapId(), p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(),
                                           reals, EVICT_SAFE_YARDS);
            else
                b.eligible = Movable(p, ai, realGuilds) &&
                             !CloseToReal(p->GetMapId(), p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(), reals);
            bots.push_back(b);
        }
    }

    ZoneTotals CountZones(std::vector<BotInfo> const& bots)
    {
        ZoneTotals totals;
        for (BotInfo const& b : bots)
            ++totals[{b.mapId, b.zoneId}];
        return totals;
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

    // Brings every real-player zone above MaxBotsPerZone back toward the cap (at most MaxEvictPerSweep bots).
    void Evict(std::vector<RealInfo> const& realInfo, std::vector<Player*> const& reals, std::vector<BotInfo>& bots,
               ZoneTotals& totals)
    {
        if (!cfg.maxBotsPerZone || !cfg.maxEvictPerSweep)
            return;

        std::set<ZoneKey> realZones;
        for (RealInfo const& r : realInfo)
            realZones.insert({r.mapId, r.zoneId});

        uint32 budget = cfg.maxEvictPerSweep;
        for (ZoneKey const& zk : realZones)
        {
            if (!budget)
                break;
            uint32 before = totals[zk];
            if (before <= cfg.maxBotsPerZone)
                continue;
            uint32 want = std::min(before - cfg.maxBotsPerZone, budget);

            // Level distance to the nearest real player's level in this zone; farthest first, ties random.
            std::vector<std::pair<BotInfo*, int>> cand;
            for (BotInfo& b : bots)
            {
                if (!b.evictable || b.mapId != zk.first || b.zoneId != zk.second)
                    continue;
                int dist = std::numeric_limits<int>::max();
                for (RealInfo const& r : realInfo)
                    if (r.mapId == zk.first && r.zoneId == zk.second)
                        dist = std::min(dist, std::abs(int(b.level) - int(r.level)));
                cand.push_back({&b, dist});
            }
            Acore::Containers::RandomShuffle(cand);
            std::stable_sort(cand.begin(), cand.end(),
                             [](std::pair<BotInfo*, int> const& a, std::pair<BotInfo*, int> const& b)
                             { return a.second > b.second; });

            uint32 got = 0, tried = 0;
            for (auto& [b, dist] : cand)
            {
                if (got >= want || tried >= want * 2 + 5)
                    break;
                Player* bot = ObjectAccessor::FindPlayer(b->guid);
                if (!bot || !bot->IsInWorld())
                    continue;
                ++tried;
                b->evictable = false;
                ZoneKey dest{0, 0};
                if (!TeleportOutOfZone(bot, realZones, reals, dest))
                {
                    if (cfg.debug)
                        LOG_INFO("module", "[ZoneFill] no spot outside real-player zones for {} (lvl {})",
                                 bot->GetName(), bot->GetLevel());
                    continue;
                }
                if (cfg.debug)
                    LOG_INFO("module", "[ZoneFill] evict {} (lvl {}, {} from player lvl) {} -> {}", bot->GetName(),
                             bot->GetLevel(), dist, ZoneName(zk.second), ZoneName(dest.second));
                --totals[zk];
                ++totals[dest];
                b->mapId = dest.first;
                b->zoneId = dest.second;
                ++got;
                --budget;
            }

            if (got)
            {
                g_lastEvict[zk] = {got, before, totals[zk], time(nullptr)};
                LOG_INFO("module", "[ZoneFill] {} (map {}): evicted {} (zone total {} -> {}, cap {})",
                         ZoneName(zk.second), zk.first, got, before, totals[zk], cfg.maxBotsPerZone);
            }
            else if (cfg.debug)
                LOG_INFO("module", "[ZoneFill] {} over cap ({} > {}) but nothing evictable ({} candidates)",
                         ZoneName(zk.second), before, cfg.maxBotsPerZone, uint32(cand.size()));
        }
    }

    void Sweep()
    {
        std::vector<RealInfo> realInfo;
        std::vector<Player*> reals;
        std::vector<BotInfo> bots;
        Snapshot(realInfo, reals, bots);
        ZoneTotals totals = CountZones(bots);

        Evict(realInfo, reals, bots, totals);

        uint32 budget = cfg.maxPerSweep;
        for (RealInfo& r : realInfo)
        {
            CountFor(r, bots);
            if (!r.valid || !budget)
                continue;

            ZoneKey zk{r.mapId, r.zoneId};
            uint32 room = std::numeric_limits<uint32>::max();
            if (cfg.maxBotsPerZone)
            {
                if (totals[zk] >= cfg.maxBotsPerZone)
                {
                    if (cfg.debug)
                        LOG_INFO("module", "[ZoneFill] {}: zone at cap ({} >= {}), no pull", ZoneName(r.zoneId),
                                 totals[zk], cfg.maxBotsPerZone);
                    continue;
                }
                room = cfg.maxBotsPerZone - totals[zk];
            }

            uint32 moved = 0;
            uint32 perFaction = std::max<uint32>(1, (cfg.maxPerSweep + 1) / 2);
            for (uint8 t = TEAM_ALLIANCE; t <= TEAM_HORDE && budget && room; ++t)
            {
                if (r.count[t] >= cfg.targetPerFaction)
                    continue;
                uint32 want = std::min({cfg.targetPerFaction - r.count[t], perFaction, budget, room});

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
                    ZoneKey src{b->mapId, b->zoneId};
                    if (totals[src])
                        --totals[src];
                    ++totals[zk];
                    b->mapId = r.mapId;
                    b->zoneId = r.zoneId;
                    ++got;
                    --budget;
                    --room;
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
        ZoneTotals totals = CountZones(bots);
        uint32 movable = 0;
        for (BotInfo const& b : bots)
            movable += b.eligible ? 1 : 0;
        handler->SendSysMessage(Acore::StringFormat(
            "|cff66ccffZone fill:|r {} | every {} s, target {}/faction, lvl -{}/+{}, max {}/sweep | cap {}/zone, "
            "evict max {}/sweep | {} random bots, {} movable",
            g_enabled ? "ON" : "OFF", cfg.intervalSec, cfg.targetPerFaction, cfg.levelBelow, cfg.levelAbove,
            cfg.maxPerSweep, cfg.maxBotsPerZone ? std::to_string(cfg.maxBotsPerZone) : std::string("off"),
            cfg.maxEvictPerSweep, uint32(bots.size()), movable));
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

        std::set<ZoneKey> realZones;
        for (RealInfo const& r : realInfo)
            realZones.insert({r.mapId, r.zoneId});
        for (ZoneKey const& zk : realZones)
        {
            uint32 evictable = 0;
            for (BotInfo const& b : bots)
                if (b.evictable && b.mapId == zk.first && b.zoneId == zk.second)
                    ++evictable;
            std::string last = "never";
            auto it = g_lastEvict.find(zk);
            if (it != g_lastEvict.end())
                last = Acore::StringFormat("{} ({} -> {}), {} min ago", it->second.evicted, it->second.before,
                                           it->second.after, uint32((now - it->second.when) / MINUTE));
            auto tot = totals.find(zk);
            handler->SendSysMessage(Acore::StringFormat(
                "Zone {} (map {}): {} random bots online, cap {}, {} evictable | last evicted: {}",
                ZoneName(zk.second), zk.first, tot != totals.end() ? tot->second : 0u,
                cfg.maxBotsPerZone ? std::to_string(cfg.maxBotsPerZone) : std::string("off"), evictable, last));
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
