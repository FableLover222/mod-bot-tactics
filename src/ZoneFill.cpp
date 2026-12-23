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
 * Spread (SpreadSpots = 1): playerbots' own spots are quest givers and inns, so a zone filled from them is a
 * handful of clumps at the hubs (Borean Tundra, 2026-11-08: 296 of 356 bots within 150 yd of a quest giver /
 * inn / flight master, 46% of them in 7 cells of 150 yd). Arrivals now go to level-matched mob spawn points
 * of the zone (normal, hostile or neutral, looted, not within TownYards of an inn / flight master / quest
 * giver), picked uniformly over the spawns so bots end up where the mobs are; HubSharePct of arrivals still
 * go to a hub. No 150-yd cell gets more than CellCap bots (HubCellCap for a cell with a hub). A bot placed on
 * a mob spot gets the new-rpg status GO_GRIND to that spot (-> WANDER_RANDOM = grinding there) once its
 * teleport has completed. The relocate pass moves idle bots (>= 300 yd from every real player) out of
 * over-cap cells and out of hubs while more than HubMaxPct of the zone's bots stand at hubs - this also
 * spreads the bots playerbots itself teleports into a real player's zone (RandomBotConcentrateInPlayerZone).
 * Placed bots are protected from eviction for ProtectMinutes.
 *
 * Bots re-levelled by >= 2 levels (bracket re-levels go through PlayerbotFactory -> Player::GiveLevel ->
 * OnPlayerLevelChanged) get a ScheduleTeleport(5-60 s) so playerbots relocates them for their new level.
 * The hook may fire from a map thread, so it only queues the guid; the world thread schedules it.
 *
 * Rescue (own switch Rescue.Enable, default off, independent of ZoneFill.Enable): playerbots' brackets re-level
 * random bots in place (Grizzly Hills 2026-11-16: bots pulled in at 71-77 re-rolled to 41-62 and left among
 * level 73 mobs). The scheduled teleport above is soft: it runs only on the bot's next update event, only while
 * its travel target is idle, a dead bot takes the revive branch instead, and RandomTeleport silently does nothing
 * while a real player stands within 150 yd (it logs the destination first). A bot that dies there revives at its
 * corpse again and again (its "death count" only grows on spirit-healer teleports, so FindCorpse's 5-death escape
 * never fires). Every 10 s the world thread therefore checks every online random bot in the open world (no master,
 * no group, not bench / war-band / gate duels, not in a real player's guild): RescueLevelGap or more levels under
 * its zone's low end (10th percentile of the zone's mob spot levels), RescueDeaths open-world deaths within
 * RescueDeathMinutes, or re-levelled within the last 3 min to more than LevelBelow under the zone -> it is moved:
 * playerbots' own teleport for level (Revive = resurrect + grind spot for level when dead), and when that did not
 * move it, a level-matched quest giver / hub (the same lists) outside its zone, away from real players.
 *
 * World thread only; guids are stored, never Player*.
 */

#include "BotTactics.h"

#include "BattlefieldMgr.h"
#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "Containers.h"
#include "DBCStores.h"
#include "Log.h"
#include "Map.h"
#include "MapMgr.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Timer.h"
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
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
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
        // spread
        bool spreadSpots = true;
        uint32 hubSharePct = 15;
        uint32 spotLevelSpread = 2;
        float townYards = 120.0f;
        float cellYards = 150.0f;
        uint32 cellCap = 12;
        uint32 hubCellCap = 20;
        uint32 hubMaxPct = 30;
        uint32 relocatePerSweep = 20;
        uint32 protectMinutes = 30;
        bool rpgGrind = true;
        // rescue
        bool rescueEnable = false;
        uint32 rescueLevelGap = 8;
        uint32 rescueDeaths = 3;
        uint32 rescueDeathMinutes = 10;
        uint32 rescueMaxPerPass = 10;
    };

    struct BotInfo
    {
        ObjectGuid guid;
        uint32 mapId, zoneId;
        float x, y;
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

    // --- spread spots (world thread only) ---
    struct Spot
    {
        float x, y, z;
        uint8 level;
    };
    struct TownPt
    {
        float x, y, r;  // r: exclusion radius for mob spots
    };
    using BucketKey = std::pair<int32, int32>;
    constexpr float TOWN_BUCKET = 200.0f;
    struct MapSpots
    {
        float townYards = -1.0f;                                // built with this TownYards
        std::map<uint32, std::vector<Spot>> byZone;             // zoneId -> mob spots
        std::map<BucketKey, std::vector<TownPt>> towns;         // 200-yd buckets of hub npcs
        std::map<uint32, uint8> zoneMin;                        // zoneId -> p10 mob spot level (>= 30 spots)
    };
    std::map<uint32, MapSpots> g_spots;  // mapId ->

    using CellKey = std::tuple<uint32, int32, int32>;  // (mapId, cx, cy)
    using CellCounts = std::map<CellKey, uint32>;

    std::map<ObjectGuid, time_t> g_placed;  // bots placed by zone fill (eviction protection)
    struct PendingGrind
    {
        ObjectGuid guid;
        WorldPosition pos;
        time_t when;
    };
    std::vector<PendingGrind> g_pendingGrind;

    // --- rescue (world thread; g_deathQueue is filled from map threads under g_deathLock) ---
    constexpr time_t RESCUE_COOLDOWN = 10 * MINUTE;  // a rescued bot is left alone this long
    constexpr time_t RELEVEL_CHECK = 3 * MINUTE;     // a re-levelled bot is checked against its zone this long
    std::mutex g_deathLock;
    std::vector<ObjectGuid> g_deathQueue;
    std::map<ObjectGuid, std::vector<time_t>> g_deaths;  // recent open-world deaths per bot
    std::map<ObjectGuid, time_t> g_relevelCheck;         // re-levelled bot -> check until
    std::map<ObjectGuid, time_t> g_rescued;              // bot -> no new rescue before
    uint32 g_rescueCount = 0;
    std::string g_lastRescue;
    time_t g_lastRescueAt = 0;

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
        c.spreadSpots = sConfigMgr->GetOption<bool>("BotTactics.ZoneFill.SpreadSpots", true);
        c.hubSharePct = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("BotTactics.ZoneFill.HubSharePct", 15));
        c.spotLevelSpread = sConfigMgr->GetOption<uint32>("BotTactics.ZoneFill.SpotLevelSpread", 2);
        c.townYards = std::clamp(sConfigMgr->GetOption<float>("BotTactics.ZoneFill.TownYards", 120.0f), 0.0f, 200.0f);
        c.cellYards = std::max(50.0f, sConfigMgr->GetOption<float>("BotTactics.ZoneFill.CellYards", 150.0f));
        c.cellCap = std::max<uint32>(1, sConfigMgr->GetOption<uint32>("BotTactics.ZoneFill.CellCap", 12));
        c.hubCellCap = std::max<uint32>(1, sConfigMgr->GetOption<uint32>("BotTactics.ZoneFill.HubCellCap", 20));
        c.hubMaxPct = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("BotTactics.ZoneFill.HubMaxPct", 30));
        c.relocatePerSweep = sConfigMgr->GetOption<uint32>("BotTactics.ZoneFill.RelocatePerSweep", 20);
        c.protectMinutes = sConfigMgr->GetOption<uint32>("BotTactics.ZoneFill.ProtectMinutes", 30);
        c.rpgGrind = sConfigMgr->GetOption<bool>("BotTactics.ZoneFill.RpgGrind", true);
        c.rescueEnable = sConfigMgr->GetOption<bool>("BotTactics.ZoneFill.Rescue.Enable", false);
        c.rescueLevelGap = sConfigMgr->GetOption<uint32>("BotTactics.ZoneFill.RescueLevelGap", 8);
        c.rescueDeaths = sConfigMgr->GetOption<uint32>("BotTactics.ZoneFill.RescueDeaths", 3);
        c.rescueDeathMinutes = sConfigMgr->GetOption<uint32>("BotTactics.ZoneFill.RescueDeathMinutes", 10);
        c.rescueMaxPerPass = sConfigMgr->GetOption<uint32>("BotTactics.ZoneFill.RescueMaxPerPass", 10);
        cfg = c;
        g_enabled = c.enable;
        g_loaded = true;
    }

    bool RescueDeathsOn() { return cfg.rescueDeaths && cfg.rescueDeathMinutes && cfg.rescueMaxPerPass; }
    bool RescueOn() { return cfg.rescueEnable && (cfg.rescueLevelGap || RescueDeathsOn()) && cfg.rescueMaxPerPass; }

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

    BucketKey TownBucket(float x, float y)
    {
        return {int32(std::floor(x / TOWN_BUCKET)), int32(std::floor(y / TOWN_BUCKET))};
    }

    bool InTown(std::map<BucketKey, std::vector<TownPt>> const& buckets, float x, float y)
    {
        BucketKey b = TownBucket(x, y);
        for (int32 dx = -1; dx <= 1; ++dx)
            for (int32 dy = -1; dy <= 1; ++dy)
            {
                auto it = buckets.find({b.first + dx, b.second + dy});
                if (it == buckets.end())
                    continue;
                for (TownPt const& t : it->second)
                    if ((t.x - x) * (t.x - x) + (t.y - y) * (t.y - y) < t.r * t.r)
                        return true;
            }
        return false;
    }

    // Mob spawn points of one map, per zone. Built once per map (and again after TownYards changes).
    MapSpots const* GetMapSpots(uint32 mapId)
    {
        auto found = g_spots.find(mapId);
        if (found != g_spots.end() && found->second.townYards == cfg.townYards)
            return &found->second;
        Map* map = sMapMgr->FindMap(mapId, 0);
        if (!map)
            return nullptr;

        uint32 start = getMSTime();
        MapSpots ms;
        ms.townYards = cfg.townYards;
        std::vector<std::pair<CreatureData const*, CreatureTemplate const*>> mobs;
        std::map<BucketKey, std::vector<TownPt>> elites;  // elite spawns (camps, dungeon entrances): 40 yd
        for (auto const& [spawnId, d] : sObjectMgr->GetAllCreatureData())
        {
            if (d.mapid != mapId || !(d.phaseMask & PHASEMASK_NORMAL) || !(d.spawnMask & 1))
                continue;
            CreatureTemplate const* t = sObjectMgr->GetCreatureTemplate(d.id);
            if (!t)
                continue;
            if (!t->npcflag && t->rank != CREATURE_ELITE_NORMAL && t->rank != CREATURE_ELITE_RARE)
            {
                elites[TownBucket(d.posX, d.posY)].push_back({d.posX, d.posY, 40.0f});
                continue;
            }
            if (t->npcflag & (UNIT_NPC_FLAG_INNKEEPER | UNIT_NPC_FLAG_FLIGHTMASTER))
            {
                if (cfg.townYards > 0.0f)
                    ms.towns[TownBucket(d.posX, d.posY)].push_back({d.posX, d.posY, cfg.townYards});
                continue;
            }
            if (t->npcflag & UNIT_NPC_FLAG_QUESTGIVER)
            {
                if (cfg.townYards > 0.0f)
                    ms.towns[TownBucket(d.posX, d.posY)].push_back({d.posX, d.posY, cfg.townYards * 0.5f});
                continue;
            }
            // Grind targets: what playerbots' grind spot cache accepts, plus hostile/neutral to players.
            if (t->npcflag || !t->lootid || t->rank != CREATURE_ELITE_NORMAL || t->type == CREATURE_TYPE_CRITTER ||
                t->maxlevel < t->minlevel || t->maxlevel - t->minlevel >= 3 || d.spawntimesecs >= 1000 ||
                (t->unit_flags & (UNIT_FLAG_IMMUNE_TO_PC | UNIT_FLAG_NOT_SELECTABLE | 4096)) ||
                !t->Movement.IsGroundAllowed())  // flyers / swimmers: spawn in the air or in water
                continue;
            FactionTemplateEntry const* ft = sFactionTemplateStore.LookupEntry(t->faction);
            if (!ft || !(ft->IsHostileToPlayers() || ft->IsNeutralToAll()))
                continue;
            mobs.push_back({&d, t});
        }

        struct Rej
        {
            uint32 town = 0, elite = 0, city = 0, water = 0, ground = 0;
        };
        std::map<uint32, Rej> rej;
        uint32 kept = 0;
        for (auto const& [d, t] : mobs)
        {
            uint32 zoneId = map->GetZoneId(PHASEMASK_NORMAL, d->posX, d->posY, d->posZ);
            if (!zoneId)
                continue;
            Rej& r = rej[zoneId];
            if (InTown(ms.towns, d->posX, d->posY))
            {
                ++r.town;
                continue;
            }
            if (InTown(elites, d->posX, d->posY))
            {
                ++r.elite;
                continue;
            }
            uint32 areaId = map->GetAreaId(PHASEMASK_NORMAL, d->posX, d->posY, d->posZ);
            if (!areaId || IsCityArea(areaId) || IsCityArea(zoneId))
            {
                ++r.city;
                continue;
            }
            if (map->IsInWater(PHASEMASK_NORMAL, d->posX, d->posY, d->posZ, 2.0f))
            {
                ++r.water;
                continue;
            }
            // standing on walkable ground (not a spawn hanging over a cliff / in a ceiling)
            float ground = map->GetHeight(PHASEMASK_NORMAL, d->posX, d->posY, d->posZ + 2.0f);
            if (ground <= INVALID_HEIGHT || std::fabs(ground - d->posZ) > 4.0f)
            {
                ++r.ground;
                continue;
            }
            ms.byZone[zoneId].push_back({d->posX, d->posY, ground, uint8((t->minlevel + t->maxlevel + 1) / 2)});
            ++kept;
        }
        for (auto const& [zoneId, spots] : ms.byZone)
        {
            if (spots.size() < 30)
                continue;
            std::vector<uint8> lv;
            lv.reserve(spots.size());
            for (Spot const& s : spots)
                lv.push_back(s.level);
            std::sort(lv.begin(), lv.end());
            ms.zoneMin[zoneId] = lv[lv.size() / 10];
        }
        LOG_INFO("module", "[ZoneFill] map {}: {} mob spots in {} zones ({} grind spawns) in {} ms", mapId, kept,
                 uint32(ms.byZone.size()), uint32(mobs.size()), GetMSTimeDiffToNow(start));

        // per-zone coverage: spots, level range, 250-yd cells with a spot, rejections
        for (auto const& [zoneId, r] : rej)
        {
            auto it = ms.byZone.find(zoneId);
            std::vector<Spot> const empty;
            std::vector<Spot> const& spots = it != ms.byZone.end() ? it->second : empty;
            std::set<std::pair<int32, int32>> cells250;
            std::vector<uint8> lv;
            for (Spot const& s : spots)
            {
                cells250.insert({int32(std::floor(s.x / 250.0f)), int32(std::floor(s.y / 250.0f))});
                lv.push_back(s.level);
            }
            std::sort(lv.begin(), lv.end());
            auto pct = [&lv](uint32 p) { return lv.empty() ? 0u : uint32(lv[std::min<size_t>(lv.size() - 1, lv.size() * p / 100)]); };
            LOG_INFO("module",
                     "[ZoneFill] map {} {} ({}): {} spots, lvl {}-{} (p10 {}, p50 {}, p90 {}), {} cells of 250 yd | "
                     "rejected: town {}, elite {}, city {}, water {}, off-ground {}",
                     mapId, ZoneName(zoneId), zoneId, uint32(spots.size()), pct(0), lv.empty() ? 0u : uint32(lv.back()),
                     pct(10), pct(50), pct(90), uint32(cells250.size()), r.town, r.elite, r.city, r.water, r.ground);
        }
        g_spots[mapId] = std::move(ms);
        return &g_spots[mapId];
    }

    // Wintergrasp (or any battlefield zone) while its battle runs.
    bool BattleRunning(uint32 zoneId)
    {
        Battlefield* bf = sBattlefieldMgr->GetBattlefieldToZoneId(zoneId);
        return bf && bf->IsWarTime();
    }

    CellKey CellOf(uint32 mapId, float x, float y)
    {
        return {mapId, int32(std::floor(x / cfg.cellYards)), int32(std::floor(y / cfg.cellYards))};
    }

    // A 150-yd cell holding an inn / flight master / quest giver.
    bool IsHubCell(CellKey const& c)
    {
        MapSpots const* ms = GetMapSpots(std::get<0>(c));
        if (!ms)
            return false;
        float x0 = std::get<1>(c) * cfg.cellYards, y0 = std::get<2>(c) * cfg.cellYards;
        float x1 = x0 + cfg.cellYards, y1 = y0 + cfg.cellYards;
        BucketKey b0 = TownBucket(x0, y0), b1 = TownBucket(x1, y1);
        for (int32 bx = b0.first; bx <= b1.first; ++bx)
            for (int32 by = b0.second; by <= b1.second; ++by)
            {
                auto it = ms->towns.find({bx, by});
                if (it == ms->towns.end())
                    continue;
                for (TownPt const& t : it->second)
                    if (t.x >= x0 && t.x < x1 && t.y >= y0 && t.y < y1)
                        return true;
            }
        return false;
    }

    uint32 CellCapOf(CellKey const& c) { return IsHubCell(c) ? cfg.hubCellCap : cfg.cellCap; }

    CellCounts CountCells(std::vector<BotInfo> const& bots)
    {
        CellCounts cells;
        for (BotInfo const& b : bots)
            ++cells[CellOf(b.mapId, b.x, b.y)];
        return cells;
    }

    // Checks one spot (away from real players, dry ground, level distance) and teleports the bot there.
    // grind: queue the new-rpg status GO_GRIND to the arrival point (applied once the teleport is done).
    Place PlaceAt(Player* bot, PlayerbotAI* ai, Map* map, WorldLocation const& l, std::vector<Player*> const& reals,
                  bool grind = false)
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
        g_placed[bot->GetGUID()] = time(nullptr);
        if (grind && cfg.rpgGrind && ai)
            g_pendingGrind.push_back({bot->GetGUID(), WorldPosition(mapId, x, y, z), time(nullptr)});
        return Place::Done;
    }

    // A level-matched mob spot in (mapId, zoneId) in a cell below CellCap; teleports the bot there.
    bool TeleportToSpread(Player* bot, uint32 mapId, uint32 zoneId, std::vector<Player*> const& reals,
                          CellCounts& cells, uint32& tooFull)
    {
        Map* map = sMapMgr->FindMap(mapId, 0);
        MapSpots const* ms = map ? GetMapSpots(mapId) : nullptr;
        if (!ms)
            return false;
        auto zit = ms->byZone.find(zoneId);
        if (zit == ms->byZone.end())
            return false;

        std::vector<Spot const*> cand;
        int lvl = int(bot->GetLevel());
        for (uint32 spread = cfg.spotLevelSpread; cand.empty() && spread <= cfg.spotLevelSpread + 2; spread += 2)
            for (Spot const& s : zit->second)
                if (std::abs(int(s.level) - lvl) <= int(spread))
                    cand.push_back(&s);
        if (cand.empty())
            return false;

        PlayerbotAI* ai = GET_PLAYERBOT_AI(bot);
        for (uint32 tries = 0; tries < 30; ++tries)
        {
            Spot const* s = cand[urand(0, uint32(cand.size()) - 1)];
            // a few yards off the spawn point so the bot does not stand inside the mob
            float ang = frand(0.0f, 2.0f * float(M_PI)), dist = frand(5.0f, 12.0f);
            float x = s->x + std::cos(ang) * dist, y = s->y + std::sin(ang) * dist;
            CellKey ck = CellOf(mapId, x, y);
            if (cells[ck] >= cfg.cellCap)
            {
                ++tooFull;
                continue;
            }
            Place res = PlaceAt(bot, ai, map, WorldLocation(mapId, x, y, s->z + 10.0f), reals, true);
            if (res == Place::Done)
            {
                ++cells[ck];
                return true;
            }
            if (res == Place::Failed)
                return false;
        }
        return false;
    }

    // Applies GO_GRIND to bots placed on mob spots once their teleport is done (a far teleport's ack resets
    // the AI, rpg status included).
    void ProcessPendingGrind()
    {
        if (g_pendingGrind.empty())
            return;
        time_t now = time(nullptr);
        std::vector<PendingGrind> keep;
        for (PendingGrind const& pg : g_pendingGrind)
        {
            Player* p = ObjectAccessor::FindPlayer(pg.guid);
            PlayerbotAI* ai = p ? GET_PLAYERBOT_AI(p) : nullptr;
            if (!ai || now - pg.when > 120 || ai->GetMaster() || p->GetGroup())
                continue;
            if (!p->IsInWorld() || p->IsBeingTeleported())
            {
                keep.push_back(pg);
                continue;
            }
            if (p->GetMapId() != pg.pos.GetMapId() || p->GetExactDist2d(pg.pos.GetPositionX(), pg.pos.GetPositionY()) > 50.0f)
                continue;  // moved elsewhere meanwhile
            ai->rpgInfo.ChangeToGoGrind(WorldPosition(p));
        }
        g_pendingGrind.swap(keep);
    }

    // Level-matched playerbots location in (mapId, zoneId), away from real players; teleports the bot there.
    bool TeleportToHub(Player* bot, Map* map, uint32 mapId, uint32 zoneId, std::vector<Player*> const& reals,
                       CellCounts& cells)
    {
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
            CellKey ck = CellOf(mapId, l.GetPositionX(), l.GetPositionY());
            if (cfg.spreadSpots && cells[ck] >= CellCapOf(ck))
                continue;
            Place res = PlaceAt(bot, ai, map, l, reals);
            if (res == Place::Done)
            {
                ++cells[ck];
                return true;
            }
            if (res == Place::Failed)
                return false;
        }
        return false;
    }

    // Spot in (mapId, zoneId) away from real players: a mob spot (spread) or, HubSharePct of the time or when
    // no mob spot fits, a level-matched playerbots location (quest giver / hub). Teleports the bot there.
    bool TeleportIntoZone(Player* bot, uint32 mapId, uint32 zoneId, std::vector<Player*> const& reals,
                          CellCounts& cells)
    {
        if (!IsRandomBotMap(mapId))
            return false;
        Map* map = sMapMgr->FindMap(mapId, 0);
        if (!map)
            return false;
        if (HostileZone(bot, zoneId) || BattleRunning(zoneId))
            return false;

        if (!cfg.spreadSpots)
            return TeleportToHub(bot, map, mapId, zoneId, reals, cells);
        uint32 tooFull = 0;
        if (urand(1, 100) <= cfg.hubSharePct)
            return TeleportToHub(bot, map, mapId, zoneId, reals, cells) ||
                   TeleportToSpread(bot, mapId, zoneId, reals, cells, tooFull);
        return TeleportToSpread(bot, mapId, zoneId, reals, cells, tooFull) ||
               TeleportToHub(bot, map, mapId, zoneId, reals, cells);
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
            BotInfo b{p->GetGUID(), p->GetMapId(), p->GetZoneId(), p->GetPositionX(), p->GetPositionY(),
                      uint8(p->GetLevel()), p->GetTeamId(), false,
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
            if (RescueOn())
                g_relevelCheck[g] = time(nullptr) + RELEVEL_CHECK;  // RescuePass moves it at once if under its zone
            if (!g_enabled || !cfg.relevelTeleport)
                continue;
            uint32 sec = urand(5, 60);
            sRandomPlayerbotMgr.ScheduleTeleport(g.GetCounter(), sec);
            if (cfg.debug)
                LOG_INFO("module", "[ZoneFill] {} re-levelled to {}: teleport scheduled in {} s", p->GetName(),
                         p->GetLevel(), sec);
        }
    }

    // Brings every real-player zone above MaxBotsPerZone back toward the cap (at most MaxEvictPerSweep bots).
    bool Protected(ObjectGuid const& g, time_t now)
    {
        auto it = g_placed.find(g);
        return it != g_placed.end() && now - it->second < time_t(cfg.protectMinutes) * MINUTE;
    }

    void Evict(std::vector<RealInfo> const& realInfo, std::vector<Player*> const& reals, std::vector<BotInfo>& bots,
               ZoneTotals& totals, CellCounts& cells)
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

            // Level distance to the nearest real player's level in this zone; farthest first, then bots in the
            // most crowded cells (hubs), ties random. Bots zone fill placed recently are kept.
            time_t now = time(nullptr);
            std::vector<std::pair<BotInfo*, int>> cand;
            std::map<BotInfo*, uint32> crowd;
            for (BotInfo& b : bots)
            {
                if (!b.evictable || b.mapId != zk.first || b.zoneId != zk.second || Protected(b.guid, now))
                    continue;
                int dist = std::numeric_limits<int>::max();
                for (RealInfo const& r : realInfo)
                    if (r.mapId == zk.first && r.zoneId == zk.second)
                        dist = std::min(dist, std::abs(int(b.level) - int(r.level)));
                cand.push_back({&b, dist});
                crowd[&b] = cells[CellOf(b.mapId, b.x, b.y)];
            }
            Acore::Containers::RandomShuffle(cand);
            std::stable_sort(cand.begin(), cand.end(),
                             [&crowd](std::pair<BotInfo*, int> const& a, std::pair<BotInfo*, int> const& b)
                             {
                                 if (a.second != b.second)
                                     return a.second > b.second;
                                 return crowd[a.first] > crowd[b.first];
                             });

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
                {
                    uint32& c = cells[CellOf(b->mapId, b->x, b->y)];
                    if (c)
                        --c;
                }
                b->x = bot->GetTeleportDest().GetPositionX();
                b->y = bot->GetTeleportDest().GetPositionY();
                ++cells[CellOf(dest.first, b->x, b->y)];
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

    // Spreads the bots of each real-player zone: idle bots (>= 300 yd from every real player) leave cells above
    // their cap, and hub cells while more than HubMaxPct of the zone's bots stand in them; each goes to a
    // level-matched mob spot of the same zone (at most RelocatePerSweep bots in total).
    void Relocate(std::vector<RealInfo> const& realInfo, std::vector<Player*> const& reals, std::vector<BotInfo>& bots,
                  CellCounts& cells)
    {
        if (!cfg.spreadSpots || !cfg.relocatePerSweep)
            return;
        std::set<ZoneKey> realZones;
        for (RealInfo const& r : realInfo)
            realZones.insert({r.mapId, r.zoneId});

        uint32 budget = cfg.relocatePerSweep;
        time_t now = time(nullptr);
        for (ZoneKey const& zk : realZones)
        {
            if (!budget)
                break;
            if (!IsRandomBotMap(zk.first) || !GetMapSpots(zk.first) || BattleRunning(zk.second))
                continue;

            // the zone's cells with their movable bots
            std::map<CellKey, std::vector<BotInfo*>> movable;
            std::set<CellKey> zoneCells;
            uint32 zoneBots = 0;
            for (BotInfo& b : bots)
            {
                if (b.mapId != zk.first || b.zoneId != zk.second)
                    continue;
                ++zoneBots;
                CellKey ck = CellOf(b.mapId, b.x, b.y);
                zoneCells.insert(ck);
                if (b.evictable && !Protected(b.guid, now))
                    movable[ck].push_back(&b);
            }
            if (!zoneBots)
                continue;
            std::map<CellKey, bool> hub;
            uint32 hubBots = 0;
            for (CellKey const& ck : zoneCells)
            {
                hub[ck] = IsHubCell(ck);
                if (hub[ck])
                    hubBots += cells[ck];
            }
            uint32 hubAllowed = zoneBots * cfg.hubMaxPct / 100;

            uint32 moved = 0, fromHub = 0, failed = 0, tooFull = 0;
            auto moveOne = [&](CellKey const& ck) -> bool
            {
                std::vector<BotInfo*>& list = movable[ck];
                while (!list.empty())
                {
                    BotInfo* b = list.back();
                    list.pop_back();
                    b->evictable = false;
                    Player* bot = ObjectAccessor::FindPlayer(b->guid);
                    if (!bot || !bot->IsInWorld())
                        continue;
                    if (!TeleportToSpread(bot, zk.first, zk.second, reals, cells, tooFull))
                    {
                        if (++failed >= 10)
                            return false;
                        continue;
                    }
                    uint32& c = cells[ck];
                    if (c)
                        --c;
                    if (hub[ck] && hubBots)
                        --hubBots;
                    b->x = bot->GetTeleportDest().GetPositionX();
                    b->y = bot->GetTeleportDest().GetPositionY();
                    ++moved;
                    --budget;
                    return true;
                }
                return false;
            };

            // 1) cells above their cap, most crowded first
            std::vector<CellKey> order(zoneCells.begin(), zoneCells.end());
            std::sort(order.begin(), order.end(),
                      [&cells](CellKey const& a, CellKey const& b) { return cells[a] > cells[b]; });
            for (CellKey const& ck : order)
            {
                uint32 cap = hub[ck] ? cfg.hubCellCap : cfg.cellCap;
                while (budget && failed < 10 && cells[ck] > cap && moveOne(ck))
                    fromHub += hub[ck] ? 1 : 0;
            }
            // 2) hubs while they hold more than HubMaxPct of the zone, always from the most crowded hub cell
            while (budget && failed < 10 && hubBots > hubAllowed)
            {
                CellKey best;
                uint32 bestN = 0;
                for (CellKey const& ck : order)
                    if (hub[ck] && !movable[ck].empty() && cells[ck] > bestN)
                    {
                        best = ck;
                        bestN = cells[ck];
                    }
                if (!bestN || !moveOne(best))
                    break;
                ++fromHub;
            }

            if (moved || cfg.debug)
                LOG_INFO("module",
                         "[ZoneFill] {} (map {}): spread {} bots ({} from hubs) to mob spots | hub bots {} / {} "
                         "allowed of {} | {} failed, {} full-cell picks",
                         ZoneName(zk.second), zk.first, moved, fromHub, hubBots, hubAllowed, zoneBots, failed,
                         tooFull);
        }
    }

    // Low end of a zone's level range: 10th percentile of its mob spot levels. 0 = unknown (map not loaded, a city,
    // fewer than 30 spots).
    uint8 ZoneMinLevel(uint32 mapId, uint32 zoneId)
    {
        MapSpots const* ms = GetMapSpots(mapId);
        if (!ms)
            return 0;
        auto it = ms->zoneMin.find(zoneId);
        return it != ms->zoneMin.end() ? it->second : 0;
    }

    // A random bot nobody else is using, in the open world. Unlike Movable() it may be dead (that is the point)
    // and may be in an arena team; never a bot with a master, in any group (a real player's or a war-band), owned
    // by the bench / war-bands / gate duels, or in a real player's guild.
    bool Rescuable(Player* p, PlayerbotAI* ai, std::set<uint32> const& realGuilds)
    {
        if (ai->GetMaster() || p->GetGroup() || BotTactics::GetPvpOverride(p->GetGUID()) >= 0)
            return false;
        if (p->duel || p->GetTransport() || p->IsBeingTeleported() || p->IsInFlight())
            return false;
        if (p->InBattleground() || p->InArena() || p->InBattlegroundQueue() || p->IsUsingLfg() || !Outdoors(p) ||
            !IsRandomBotMap(p->GetMapId()))
            return false;
        if (p->GetGuildId() && realGuilds.count(p->GetGuildId()))
            return false;
        if (p->IsAlive() && (p->IsInCombat() || p->HasUnitState(UNIT_STATE_ROOT)))
            return false;  // caught on a later pass (dead or out of combat)
        if (p->IsAlive() && ai->HasStrategy("stay", BOT_STATE_NON_COMBAT))
            return false;
        return true;
    }

    // Moves the bot to a spot for its level. First playerbots' own path: Revive (clears the dead / revive events,
    // resurrects, RandomTeleportGrindForLevel) for a dead bot, RandomTeleportForLevel for a living one. That path
    // does nothing while a real player is within 150 yd of the bot (or when no location passes its filters), so if
    // the bot is not teleporting afterwards it goes to a level-matched quest giver / hub (the same lists) outside
    // its current zone, at least 150 yd from every real player.
    bool RescueTeleport(Player* bot, PlayerbotAI* ai, std::vector<Player*> const& reals, std::string& how,
                        ZoneKey& dest)
    {
        ZoneKey src{bot->GetMapId(), bot->GetZoneId()};
        if (bot->isDead())
        {
            sRandomPlayerbotMgr.Revive(bot);
            how = "playerbots revive + teleport for level";
        }
        else
        {
            sRandomPlayerbotMgr.RandomTeleportForLevel(bot);
            how = "playerbots teleport for level";
        }
        if (bot->isDead())
            return false;
        if (bot->IsBeingTeleported())
        {
            WorldLocation const& d = bot->GetTeleportDest();
            dest = {d.GetMapId(), sMapMgr->GetZoneId(PHASEMASK_NORMAL, d)};
            sRandomPlayerbotMgr.ScheduleTeleport(bot->GetGUID().GetCounter(),
                                                 urand(sPlayerbotAIConfig.MinRandomBotTeleportInterval,
                                                       sPlayerbotAIConfig.MaxRandomBotTeleportInterval));
            return true;
        }

        std::vector<WorldLocation> locs = LevelSpots(bot);
        locs.erase(std::remove_if(locs.begin(), locs.end(),
                                  [](WorldLocation const& l) { return !IsRandomBotMap(l.GetMapId()); }),
                   locs.end());
        Acore::Containers::RandomShuffle(locs);
        uint32 checked = 0;
        for (WorldLocation const& l : locs)
        {
            if (++checked > 60)  // bound the per-bot cost (zone + height lookups)
                break;
            Map* map = sMapMgr->FindMap(l.GetMapId(), 0);
            if (!map)
                continue;
            uint32 zoneId = map->GetZoneId(PHASEMASK_NORMAL, l.GetPositionX(), l.GetPositionY(), l.GetPositionZ());
            if (!zoneId || ZoneKey{l.GetMapId(), zoneId} == src || HostileZone(bot, zoneId))
                continue;
            Place res = PlaceAt(bot, ai, map, l, reals);
            if (res == Place::Done)
            {
                dest = {l.GetMapId(), zoneId};
                how = "zone fill level spot";
                return true;
            }
            if (res == Place::Failed)
                return false;
        }
        return false;
    }

    // Every 10 s: random bots far under their zone's level, re-levelled under it, or dying again and again are
    // moved to a spot for their level (at most RescueMaxPerPass per pass).
    void RescuePass()
    {
        time_t now = time(nullptr);
        {
            std::vector<ObjectGuid> q;
            {
                std::lock_guard<std::mutex> lock(g_deathLock);
                q.swap(g_deathQueue);
            }
            for (ObjectGuid const& g : q)
                g_deaths[g].push_back(now);
        }
        time_t window = time_t(cfg.rescueDeathMinutes) * MINUTE;
        for (auto it = g_deaths.begin(); it != g_deaths.end();)
        {
            auto& v = it->second;
            v.erase(std::remove_if(v.begin(), v.end(), [&](time_t t) { return now - t >= window; }), v.end());
            it = v.empty() ? g_deaths.erase(it) : std::next(it);
        }
        for (auto it = g_rescued.begin(); it != g_rescued.end();)
            it = now >= it->second ? g_rescued.erase(it) : std::next(it);
        for (auto it = g_relevelCheck.begin(); it != g_relevelCheck.end();)
            it = now >= it->second ? g_relevelCheck.erase(it) : std::next(it);

        std::set<uint32> realGuilds;
        std::vector<Player*> reals;
        std::vector<std::pair<Player*, PlayerbotAI*>> bots;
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
            }
            else if (!IsSelfBot(p) && sRandomPlayerbotMgr.IsRandomBot(p))
                bots.push_back({p, ai});
        }

        uint32 budget = cfg.rescueMaxPerPass;
        for (auto const& [p, ai] : bots)
        {
            if (!budget)
                break;
            ObjectGuid g = p->GetGUID();
            if (g_rescued.count(g))
                continue;

            std::string why;
            auto d = g_deaths.find(g);
            bool relevel = g_relevelCheck.count(g) > 0;
            if (RescueDeathsOn() && d != g_deaths.end() && d->second.size() >= cfg.rescueDeaths)
                why = Acore::StringFormat("{} deaths in {} min", uint32(d->second.size()), cfg.rescueDeathMinutes);
            else if (cfg.rescueLevelGap || relevel)
            {
                if (!Outdoors(p) || !IsRandomBotMap(p->GetMapId()))
                    continue;
                uint8 zmin = ZoneMinLevel(p->GetMapId(), p->GetZoneId());
                if (!zmin)
                    continue;
                int below = int(zmin) - int(p->GetLevel());
                if (cfg.rescueLevelGap && below >= int(cfg.rescueLevelGap))
                    why = Acore::StringFormat("{} levels under the zone (mobs {}+)", below, zmin);
                else if (relevel && below > int(cfg.levelBelow))
                    why = Acore::StringFormat("re-levelled to {} levels under the zone (mobs {}+)", below, zmin);
                else
                {
                    if (relevel && p->IsAlive())
                        g_relevelCheck.erase(g);  // its zone fits the new level
                    continue;
                }
            }
            else
                continue;

            if (!Rescuable(p, ai, realGuilds))
                continue;

            std::string name = p->GetName();
            uint8 level = p->GetLevel();
            bool dead = p->isDead();
            uint32 srcZone = p->GetZoneId();
            std::string how;
            ZoneKey dest{0, 0};
            if (!RescueTeleport(p, ai, reals, how, dest))
            {
                g_rescued[g] = now + MINUTE;  // try again in a minute
                LOG_INFO("module", "[ZoneFill] rescue {} (lvl {}{}, {}) in {}: no spot for its level", name, level,
                         dead ? ", dead" : "", why, ZoneName(srcZone));
                continue;
            }
            --budget;
            ++g_rescueCount;
            g_deaths.erase(g);
            g_relevelCheck.erase(g);
            g_rescued[g] = now + RESCUE_COOLDOWN;
            g_lastRescue = Acore::StringFormat("{} (lvl {}{}, {}) {} -> {}", name, level, dead ? ", dead" : "", why,
                                               ZoneName(srcZone), ZoneName(dest.second));
            g_lastRescueAt = now;
            LOG_INFO("module", "[ZoneFill] rescue {} (lvl {}{}, {}): {} -> {} ({})", name, level, dead ? ", dead" : "",
                     why, ZoneName(srcZone), ZoneName(dest.second), how);
        }
    }

    void Sweep()
    {
        std::vector<RealInfo> realInfo;
        std::vector<Player*> reals;
        std::vector<BotInfo> bots;
        Snapshot(realInfo, reals, bots);
        ZoneTotals totals = CountZones(bots);
        CellCounts cells = CountCells(bots);

        Evict(realInfo, reals, bots, totals, cells);
        Relocate(realInfo, reals, bots, cells);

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
                    if (!TeleportIntoZone(bot, r.mapId, r.zoneId, reals, cells))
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
                    {
                        uint32& c = cells[CellOf(b->mapId, b->x, b->y)];
                        if (c)
                            --c;
                    }
                    b->x = bot->GetTeleportDest().GetPositionX();
                    b->y = bot->GetTeleportDest().GetPositionY();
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
        bool rescue = RescueOn();
        if (!g_enabled && !rescue)
        {
            {
                std::lock_guard<std::mutex> lock(g_relevelLock);
                g_relevelQueue.clear();
            }
            std::lock_guard<std::mutex> lock(g_deathLock);
            g_deathQueue.clear();
            return;
        }
        ProcessRelevelQueue();
        if (rescue)
        {
            _rescueMs += diff;
            if (_rescueMs >= 10 * IN_MILLISECONDS)
            {
                _rescueMs = 0;
                RescuePass();
            }
        }
        if (!g_enabled)
            return;
        _grindMs += diff;
        if (_grindMs >= 1000)
        {
            _grindMs = 0;
            ProcessPendingGrind();
        }
        _ms += diff;
        if (_ms < cfg.intervalSec * IN_MILLISECONDS)
            return;
        _ms = 0;
        Sweep();
        // forget placements older than the protection window
        time_t now = time(nullptr);
        for (auto it = g_placed.begin(); it != g_placed.end();)
            it = now - it->second >= time_t(cfg.protectMinutes) * MINUTE ? g_placed.erase(it) : std::next(it);
    }

private:
    uint32 _ms = 0;
    uint32 _grindMs = 0;
    uint32 _rescueMs = 0;
};

class BotTacticsZoneFillPlayer : public PlayerScript
{
public:
    BotTacticsZoneFillPlayer() : PlayerScript("BotTacticsZoneFillPlayer", {PLAYERHOOK_ON_LEVEL_CHANGED}) {}

    // May run on a map thread (bot AI update): only queue, the world thread schedules the teleport.
    void OnPlayerLevelChanged(Player* player, uint8 oldLevel) override
    {
        if (!player || (!(g_enabled && cfg.relevelTeleport) && !RescueOn()))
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

// Open-world deaths of bots for the rescue's death counter. Runs on map threads: only queues the guid.
class BotTacticsZoneFillUnit : public UnitScript
{
public:
    BotTacticsZoneFillUnit() : UnitScript("BotTacticsZoneFillUnit", true, {UNITHOOK_ON_UNIT_DEATH}) {}

    void OnUnitDeath(Unit* unit, Unit* /*killer*/) override
    {
        if (!unit || !RescueOn() || !RescueDeathsOn())
            return;
        Player* p = unit->ToPlayer();
        if (!p || !GET_PLAYERBOT_AI(p))
            return;
        Map* map = p->GetMap();
        if (!map || map->Instanceable())
            return;
        std::lock_guard<std::mutex> lock(g_deathLock);
        g_deathQueue.push_back(p->GetGUID());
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
            {"spread", HandleSpread, SEC_GAMEMASTER, Console::Yes},
            {"spots", HandleSpots, SEC_GAMEMASTER, Console::Yes},
            {"rescue", HandleRescue, SEC_GAMEMASTER, Console::Yes},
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
        handler->SendSysMessage(Acore::StringFormat(
            "Rescue: {} | {} levels under the zone, {} deaths in {} min, max {}/10 s | rescued {} | last: {}",
            RescueOn() ? "ON" : "OFF", cfg.rescueLevelGap, cfg.rescueDeaths, cfg.rescueDeathMinutes,
            cfg.rescueMaxPerPass, g_rescueCount,
            g_lastRescueAt ? Acore::StringFormat("{}, {} min ago", g_lastRescue, uint32((now - g_lastRescueAt) / MINUTE))
                           : std::string("never")));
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

    // Rebuilds the mob spot set of a map (default: the player's map, from the console 571) and logs the
    // per-zone coverage table to the server log.
    static bool HandleSpots(ChatHandler* handler, Optional<uint32> mapArg)
    {
        Player* self = handler->GetSession() ? handler->GetSession()->GetPlayer() : nullptr;
        uint32 mapId = mapArg ? *mapArg : (self ? self->GetMapId() : 571u);
        g_spots.erase(mapId);
        MapSpots const* ms = GetMapSpots(mapId);
        if (!ms)
        {
            handler->SendSysMessage(Acore::StringFormat("Map {} is not loaded.", mapId));
            return true;
        }
        uint32 n = 0;
        for (auto const& [z, v] : ms->byZone)
            n += uint32(v.size());
        handler->SendSysMessage(Acore::StringFormat(
            "Map {}: {} mob spots in {} zones; per-zone coverage written to the server log ([ZoneFill] map {} ...).",
            mapId, n, uint32(ms->byZone.size()), mapId));
        return true;
    }

    // Where the random bots of each real-player zone stand and what they do (also written to the log).
    static bool HandleSpread(ChatHandler* handler)
    {
        std::vector<RealInfo> realInfo;
        std::vector<Player*> reals;
        std::vector<BotInfo> bots;
        Snapshot(realInfo, reals, bots);
        CellCounts cells = CountCells(bots);
        std::set<ZoneKey> zones;
        Player* self = handler->GetSession() ? handler->GetSession()->GetPlayer() : nullptr;
        if (self)
            zones.insert({self->GetMapId(), self->GetZoneId()});
        else
            for (RealInfo const& r : realInfo)
                zones.insert({r.mapId, r.zoneId});

        auto say = [handler](std::string const& s)
        {
            handler->SendSysMessage(s);
            LOG_INFO("module", "[ZoneFill] {}", s);
        };
        // NewRpgStatus order
        static char const* const rpgNames[] = {"idle",  "goGrind", "goCamp", "wanderRnd(grind)", "wanderNpc",
                                               "quest", "flight",  "rest",   "oPvP",             "gather"};
        time_t now = time(nullptr);
        for (ZoneKey const& zk : zones)
        {
            uint32 total = 0, active = 0, combat = 0, dead = 0, hubBots = 0, nearReal = 0, placed = 0;
            uint32 rpg[RPG_STATUS_END] = {};
            std::map<CellKey, uint32> zc;
            for (BotInfo const& b : bots)
            {
                if (b.mapId != zk.first || b.zoneId != zk.second)
                    continue;
                Player* p = ObjectAccessor::FindPlayer(b.guid);
                PlayerbotAI* ai = p ? GET_PLAYERBOT_AI(p) : nullptr;
                if (!ai)
                    continue;
                ++total;
                active += ai->AllowActive(ALL_ACTIVITY) ? 1 : 0;
                combat += p->IsInCombat() ? 1 : 0;
                dead += p->IsAlive() ? 0 : 1;
                placed += Protected(b.guid, now) ? 1 : 0;
                NewRpgStatus st = ai->rpgInfo.GetStatus();
                if (st < RPG_STATUS_END)
                    ++rpg[st];
                nearReal += CloseToReal(p->GetMapId(), p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(),
                                        reals, 250.0f) ? 1 : 0;
                ++zc[CellOf(b.mapId, b.x, b.y)];
            }
            std::vector<std::pair<CellKey, uint32>> sorted(zc.begin(), zc.end());
            std::sort(sorted.begin(), sorted.end(),
                      [](auto const& a, auto const& b) { return a.second > b.second; });
            uint32 over = 0;
            for (auto const& [ck, n] : sorted)
            {
                bool hub = IsHubCell(ck);
                if (hub)
                    hubBots += n;
                if (n > (hub ? cfg.hubCellCap : cfg.cellCap))
                    ++over;
            }
            MapSpots const* ms = GetMapSpots(zk.first);
            uint32 spots = 0;
            if (ms)
                if (auto it = ms->byZone.find(zk.second); it != ms->byZone.end())
                    spots = uint32(it->second.size());

            say(Acore::StringFormat(
                "{} (map {}): {} bots | active {} | in combat {} | dead {} | within 250 yd of a real player {} | "
                "in hub cells {} | {} cells of {:.0f} yd, {} over cap | placed by zone fill (last {} min) {} | "
                "{} mob spots",
                ZoneName(zk.second), zk.first, total, active, combat, dead, nearReal, hubBots, uint32(sorted.size()),
                cfg.cellYards, over, cfg.protectMinutes, placed, spots));
            std::string r = "rpg:";
            for (uint32 i = 0; i < RPG_STATUS_END && i < 10; ++i)
                r += Acore::StringFormat(" {} {}", rpgNames[i], rpg[i]);
            say(r);
            std::string top = "top cells:";
            for (size_t i = 0; i < sorted.size() && i < 12; ++i)
            {
                CellKey const& ck = sorted[i].first;
                top += Acore::StringFormat(" ({:.0f},{:.0f}){}={}", (std::get<1>(ck) + 0.5f) * cfg.cellYards,
                                           (std::get<2>(ck) + 0.5f) * cfg.cellYards, IsHubCell(ck) ? "H" : "",
                                           sorted[i].second);
            }
            say(top);
        }
        return true;
    }

    // Runs a rescue pass now (results in the server log, "[ZoneFill] rescue ...").
    static bool HandleRescue(ChatHandler* handler)
    {
        if (!RescueOn())
        {
            handler->SendSysMessage("Rescue is off (BotTactics.ZoneFill.Rescue.Enable).");
            return true;
        }
        uint32 before = g_rescueCount;
        RescuePass();
        handler->SendSysMessage(Acore::StringFormat("Rescue pass: {} bots moved (see [ZoneFill] rescue in the log).",
                                                    g_rescueCount - before));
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
    new BotTacticsZoneFillUnit();
    new BotTacticsZoneFillCommand();
}
