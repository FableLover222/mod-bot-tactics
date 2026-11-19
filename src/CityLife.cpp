/*
 * mod-bot-tactics - city life: big cities never look dead.
 *
 * A reserve of random bots per city (BotTactics.CityLife.Cities, e.g. "stormwind:40,dalaran:40") hangs out there
 * whether or not a real player is near. Each one is "claimed": it is taken from the random-bot pool (a bot already
 * standing in the city first, else one teleported in at a city spot no real player can see), stays StayMinMinutes to
 * StayMaxMinutes, then walks to a flight master and leaves (teleported out by playerbots' own teleport for level once
 * no real player sees it); new ones arrive at most ArrivalsPerMinute per city, so the crowd changes over time.
 *
 * While claimed, the bot's playerbots engine does not run (the g_btBrainHook is chained: the hook returns "handled"
 * for a claimed bot that is alive, out of combat and not dueling). It is scripted from the world thread instead:
 * walk / run / ride (ground mount, legs over MountYards) to a city spot - auctioneer, banker, mailbox, vendor, trainer,
 * innkeeper, flight master, battlemaster, stable master; the spots are read from the creature / gameobject spawns of
 * the city zone at start-up, so any capital works - stand there a while facing the npc, sit at the inn, emote, and
 * now and then two bots standing together exchange a line of small talk (only when a real player is within 40 yd).
 * With no real player in the city (quiet mode) the bots only move every QuietFactor times as often and never mount,
 * emote or talk, so the cost is a few path calculations per second for the whole city.
 *
 * Ownership (nothing else uses these bots while claimed): the bt pvp override is set to 0 (zone fill, war-bands,
 * gate duels and the stand-in all skip bots with an override), the random bot manager's teleport and randomize
 * events are pushed past the stay, and playerbots' level brackets leave them alone (keepLevelHook chained). Only
 * random-bot accounts are claimed: never a bot with a master, in a group, in a real player's guild or arena team,
 * near a real player (300 yd) or in a real player's zone outside the city, in the gate duel area, held by "stay"
 * or a root, in combat, dead, in a BG / queue / LFG / instance.
 * Released at once (its own AI takes over where it stands): combat, death, a duel, a group / guild / trade invite,
 * a BG queue, a master, another subsystem's override, a teleport out of the city by someone else, logout. A released
 * bot is not claimed again for 30 min. Faction cities take only their faction; Dalaran and Shattrath take both, and
 * a bot never visits an npc hostile to its faction.
 *
 * World thread only, except the two hooks (map threads, read-only under a shared lock).
 */

#include "BotTactics.h"

#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "Containers.h"
#include "DBCStores.h"
#include "GameObjectData.h"
#include "Log.h"
#include "Map.h"
#include "MapMgr.h"
#include "MotionMaster.h"
#include "MoveSpline.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "Random.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "StringFormat.h"

#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "Playerbots.h"
#include "RandomPlayerbotMgr.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <ctime>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

// Defined in mod-playerbots PlayerbotAI.cpp (also used by the PvP brain, which installs itself first).
extern bool (*g_btBrainHook)(Player* bot, PlayerbotAI* ai, uint32 elapsed);

using namespace Acore::ChatCommands;

namespace
{
    constexpr float TWO_PI = 6.2831853f;

    // ------------------------------------------------------------------------------------------------ cities
    enum class Side : uint8
    {
        Alliance,
        Horde,
        Both,
    };

    struct CityDef
    {
        char const* key;
        char const* name;
        uint32 mapId;
        uint32 zoneId;
        float cx, cy, radius;  // bounding circle for the spawn scan (the zone id decides)
        Side side;
        uint8 minLevel, maxLevel;
        // Dalaran: its streets are ADT ground of Crystalsong Forest (zone 2817) and only the buildings report zone 4395, so
        // the zone id alone flips in and out while a bot walks about. innerR > 0: also "in the city" = within innerR yards
        // of the centre and minZ..maxZ high (the forest floor is far below the floating city).
        float innerR = 0, minZ = 0, maxZ = 0;
    };

    // clang-format off
    constexpr CityDef CITY_DEFS[] = {
        {"stormwind",    "Stormwind",     0, 1519, -8700.0f,   650.0f, 650.0f, Side::Alliance, 10, 80},
        {"ironforge",    "Ironforge",     0, 1537, -4880.0f,  -980.0f, 350.0f, Side::Alliance, 10, 80},
        {"darnassus",    "Darnassus",     1, 1657,  9900.0f,  2300.0f, 450.0f, Side::Alliance, 10, 80},
        {"exodar",       "The Exodar",  530, 3557, -3950.0f, -11650.0f, 350.0f, Side::Alliance, 10, 80},
        {"orgrimmar",    "Orgrimmar",     1, 1637,  1650.0f, -4400.0f, 450.0f, Side::Horde,    10, 80},
        {"undercity",    "Undercity",     0, 1497,  1620.0f,   250.0f, 300.0f, Side::Horde,    10, 80},
        {"thunderbluff", "Thunder Bluff", 1, 1638, -1250.0f,    70.0f, 400.0f, Side::Horde,    10, 80},
        {"silvermoon",   "Silvermoon",  530, 3487,  9650.0f, -7300.0f, 450.0f, Side::Horde,    10, 80},
        {"shattrath",    "Shattrath",   530, 3703, -1850.0f,  5400.0f, 450.0f, Side::Both,     62, 80},
        {"dalaran",      "Dalaran",     571, 4395,  5800.0f,   650.0f, 500.0f, Side::Both,     74, 80, 330.0f, 520.0f, 780.0f},
    };
    // clang-format on
    constexpr size_t CITY_COUNT = sizeof(CITY_DEFS) / sizeof(CITY_DEFS[0]);

    enum PoiKind : uint8
    {
        POI_AUCTION,
        POI_BANK,
        POI_MAIL,
        POI_VENDOR,
        POI_TRAINER,
        POI_INN,
        POI_FLIGHT,
        POI_BATTLEMASTER,
        POI_STABLE,
        POI_KINDS
    };
    constexpr char const* POI_NAMES[POI_KINDS] = {"auction", "bank", "mail", "vendor", "trainer",
                                                  "inn", "flight", "battlemaster", "stable"};
    constexpr uint32 POI_WEIGHT[POI_KINDS] = {18, 16, 14, 14, 10, 10, 5, 6, 3};
    constexpr uint32 POI_DWELL_MIN[POI_KINDS] = {30, 20, 15, 15, 20, 60, 10, 20, 15};  // seconds
    constexpr uint32 POI_DWELL_MAX[POI_KINDS] = {120, 75, 45, 60, 60, 300, 30, 60, 40};
    constexpr uint32 POI_CAP[POI_KINDS] = {5, 5, 3, 3, 2, 6, 3, 3, 2};  // bots heading to / standing at one spot

    struct Poi
    {
        PoiKind kind;
        float x, y, z, o;
        bool isGo;
        bool okA, okH;  // npc not hostile to that faction
        uint32 entry;
    };

    struct City
    {
        CityDef const* def = nullptr;
        uint32 target = 0;
        uint8 minLevel = 1, maxLevel = 80;
        std::vector<Poi> pois;
        bool built = false;
        float tokens = 0.0f;              // arrival budget
        uint32 arrivals = 0, departures = 0, releases = 0;
        uint32 realsIn = 0;               // real players in the city (last tick)
        uint32 lastChatMs = 0;
    };

    // ------------------------------------------------------------------------------------------------ config
    struct Config
    {
        bool enable = false;
        std::string cities = "stormwind:40,dalaran:40";
        uint32 tickMs = 1000;
        uint32 stayMin = 15, stayMax = 45;  // minutes
        float arrivalsPerMinute = 8.0f;
        uint32 quietFactor = 3;
        float hiddenYards = 150.0f;
        float realNearYards = 300.0f;
        uint32 highLevel = 70;
        uint32 highPct = 60;
        uint32 maxClassPct = 25;
        bool mounts = true;
        bool emotes = true;
        bool chatter = true;
        uint32 chatterPct = 20;
        float mountYards = 110.0f;
        uint32 logMinutes = 5;
        bool debug = false;
        uint32 gateMap = 0;
        float gateX = -9090.0f, gateY = 395.0f, gateYards = 250.0f;
    };

    Config cfg;
    bool g_loaded = false;
    bool g_enabled = false;
    std::vector<City> g_cities;

    // ------------------------------------------------------------------------------------------------ bots
    enum class St : uint8
    {
        Arriving,  // teleport in progress
        Idle,      // picks the next spot when untilMs is reached
        Moving,
        AtPoi,
        Leaving,   // walking to the exit spot
        Exiting,   // at the exit, waiting until no real player sees it
    };

    struct Bot
    {
        ObjectGuid guid;
        uint32 city = 0;
        St st = St::Arriving;
        int32 poi = -1;
        float tx = 0, ty = 0, tz = 0;
        float sx = 0, sy = 0;  // position at the start of the leg
        uint32 untilMs = 0;
        uint32 legStartMs = 0;
        uint8 stuck = 0;
        uint8 legs = 0;
        bool sitting = false;
        bool inPlace = false;
        uint32 mount = 0;  // 0 = not looked up, UINT32_MAX = none
        time_t claimedAt = 0;
        time_t stayUntil = 0;
        uint8 level = 0;
        uint8 cls = 0;
        TeamId team = TEAM_NEUTRAL;
        bool brought = false;  // teleported in by us (not already standing in the city)
        uint8 outTicks = 0;    // consecutive ticks outside the city zone
        uint8 rescues = 0;     // times it was put back at its last good spot
        bool hasGood = false;
        uint32 gMap = 0;
        float gX = 0, gY = 0, gZ = 0;  // last position seen inside the city zone
    };

    // Where a bot we teleported in came from (kept after the release so the cleanup command can send it home).
    struct Origin
    {
        uint32 map = 0;
        float x = 0, y = 0, z = 0, o = 0;
        time_t at = 0;
    };
    // A bot waiting to be sent out of a city (released while still in it, or picked by the cleanup command).
    struct OutBot
    {
        ObjectGuid guid;
        CityDef const* def = nullptr;  // the city it has to leave
        uint32 sinceMs = 0;
    };
    std::map<ObjectGuid, Origin> g_origin;
    std::map<ObjectGuid, OutBot> g_out;
    uint32 g_outAcc = 0;
    uint32 g_sentOut = 0;  // sent out of a city by the out queue
    uint32 g_diagN = 0;

    std::map<ObjectGuid, Bot> g_bots;
    std::map<ObjectGuid, time_t> g_cool;  // released bots: not claimed again before
    uint32 g_clockMs = 0;
    uint32 g_tickAcc = 0;
    uint32 g_recruitAcc = 0;
    uint32 g_logAcc = 0;

    struct PendingSay
    {
        ObjectGuid guid;
        std::string text;
        uint32 atMs;
    };
    std::vector<PendingSay> g_says;

    // cost probe
    uint64 g_tickUsSum = 0;
    uint32 g_tickN = 0;
    uint32 g_tickUsMax = 0;
    uint64 g_lastTickUsAvg = 0;
    uint32 g_lastTickUsMax = 0;

    // ------------------------------------------------------------------------------------------------ hooks
    std::shared_mutex g_setLock;
    std::unordered_set<uint64> g_set;
    std::atomic<uint32> g_setN{0};
    std::atomic<bool (*)(Player*, PlayerbotAI*, uint32)> g_prevBrain{nullptr};
    std::atomic<bool (*)(Player*)> g_prevKeep{nullptr};

    bool InSet(Player* p)
    {
        if (!g_setN.load(std::memory_order_relaxed))
            return false;
        std::shared_lock<std::shared_mutex> lock(g_setLock);
        return g_set.count(p->GetGUID().GetRawValue()) != 0;
    }

    void SetAdd(ObjectGuid g)
    {
        std::unique_lock<std::shared_mutex> lock(g_setLock);
        g_set.insert(g.GetRawValue());
        g_setN = uint32(g_set.size());
    }

    void SetRemove(ObjectGuid g)
    {
        std::unique_lock<std::shared_mutex> lock(g_setLock);
        g_set.erase(g.GetRawValue());
        g_setN = uint32(g_set.size());
    }

    // Map threads. A claimed bot that is alive, out of combat and not dueling: its playerbots engine is skipped.
    bool CityBrainHook(Player* bot, PlayerbotAI* ai, uint32 elapsed)
    {
        if (InSet(bot) && bot->IsAlive() && !bot->IsInCombat() && !bot->duel)
            return true;
        auto prev = g_prevBrain.load(std::memory_order_relaxed);
        return prev ? prev(bot, ai, elapsed) : false;
    }

    // Level brackets leave claimed bots alone.
    bool CityKeepLevelHook(Player* bot)
    {
        if (InSet(bot))
            return true;
        auto prev = g_prevKeep.load(std::memory_order_relaxed);
        return prev ? prev(bot) : false;
    }

    // World thread, every tick: (re)chain behind whatever is installed (the brain installs itself on its first tick,
    // war-bands set keepLevelHook on theirs).
    void InstallHooks()
    {
        if (g_btBrainHook != &CityBrainHook)
        {
            g_prevBrain = g_btBrainHook;
            g_btBrainHook = &CityBrainHook;
        }
        if (PlayerbotAI::keepLevelHook != &CityKeepLevelHook)
        {
            g_prevKeep = PlayerbotAI::keepLevelHook;
            PlayerbotAI::keepLevelHook = &CityKeepLevelHook;
        }
    }

    // ------------------------------------------------------------------------------------------------ helpers
    std::string Lower(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        return s;
    }

    std::string Trim(std::string const& s)
    {
        size_t a = s.find_first_not_of(" \t");
        size_t b = s.find_last_not_of(" \t");
        return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    }

    void LoadConfig()
    {
        Config c;
        c.enable = sConfigMgr->GetOption<bool>("BotTactics.CityLife.Enable", false);
        c.cities = sConfigMgr->GetOption<std::string>("BotTactics.CityLife.Cities", c.cities);
        c.tickMs = std::max<uint32>(250, sConfigMgr->GetOption<uint32>("BotTactics.CityLife.TickMs", 1000));
        c.stayMin = std::max<uint32>(1, sConfigMgr->GetOption<uint32>("BotTactics.CityLife.StayMinMinutes", 15));
        c.stayMax = std::max(c.stayMin, sConfigMgr->GetOption<uint32>("BotTactics.CityLife.StayMaxMinutes", 45));
        c.arrivalsPerMinute =
            std::max(0.1f, sConfigMgr->GetOption<float>("BotTactics.CityLife.ArrivalsPerMinute", 8.0f));
        c.quietFactor = std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.CityLife.QuietFactor", 3), 1, 20);
        c.hiddenYards = std::max(60.0f, sConfigMgr->GetOption<float>("BotTactics.CityLife.HiddenYards", 150.0f));
        c.realNearYards = sConfigMgr->GetOption<float>("BotTactics.CityLife.RealNearYards", 300.0f);
        c.highLevel = sConfigMgr->GetOption<uint32>("BotTactics.CityLife.HighLevel", 70);
        c.highPct = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("BotTactics.CityLife.HighPct", 60));
        c.maxClassPct = std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.CityLife.MaxClassPct", 25), 10, 100);
        c.mounts = sConfigMgr->GetOption<bool>("BotTactics.CityLife.Mounts", true);
        c.emotes = sConfigMgr->GetOption<bool>("BotTactics.CityLife.Emotes", true);
        c.chatter = sConfigMgr->GetOption<bool>("BotTactics.CityLife.Chatter", true);
        c.chatterPct = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("BotTactics.CityLife.ChatterPct", 20));
        c.mountYards = sConfigMgr->GetOption<float>("BotTactics.CityLife.MountYards", 110.0f);
        c.logMinutes = sConfigMgr->GetOption<uint32>("BotTactics.CityLife.LogMinutes", 5);
        c.debug = sConfigMgr->GetOption<bool>("BotTactics.CityLife.Debug", false);
        c.gateMap = sConfigMgr->GetOption<uint32>("BotTactics.Gate.MapId", 0);
        c.gateX = sConfigMgr->GetOption<float>("BotTactics.Gate.X", -9090.0f);
        c.gateY = sConfigMgr->GetOption<float>("BotTactics.Gate.Y", 395.0f);
        cfg = c;
        g_enabled = c.enable;
        g_loaded = true;
    }

    // "stormwind:40,dalaran:40:74-80" -> cities (kept: spots already built for a city that stays)
    void ParseCities()
    {
        std::vector<City> next;
        std::stringstream ss(cfg.cities);
        std::string item;
        while (std::getline(ss, item, ','))
        {
            item = Lower(Trim(item));
            if (item.empty())
                continue;
            std::vector<std::string> parts;
            std::stringstream is(item);
            std::string part;
            while (std::getline(is, part, ':'))
                parts.push_back(Trim(part));
            CityDef const* def = nullptr;
            for (CityDef const& d : CITY_DEFS)
                if (parts[0] == d.key)
                    def = &d;
            if (!def)
            {
                LOG_ERROR("module", "[CityLife] unknown city '{}' in BotTactics.CityLife.Cities", parts[0]);
                continue;
            }
            City c;
            c.def = def;
            c.target = parts.size() > 1 ? uint32(std::strtoul(parts[1].c_str(), nullptr, 10)) : 40;
            c.minLevel = def->minLevel;
            c.maxLevel = def->maxLevel;
            if (parts.size() > 2)
            {
                size_t dash = parts[2].find('-');
                if (dash != std::string::npos)
                {
                    c.minLevel = uint8(std::clamp<unsigned long>(std::strtoul(parts[2].substr(0, dash).c_str(), nullptr, 10), 1, 80));
                    c.maxLevel = uint8(std::clamp<unsigned long>(std::strtoul(parts[2].substr(dash + 1).c_str(), nullptr, 10), c.minLevel, 80));
                }
            }
            for (City& old : g_cities)
                if (old.def == def && old.built)
                {
                    c.pois = std::move(old.pois);
                    c.built = true;
                }
            next.push_back(std::move(c));
        }
        g_cities = std::move(next);
    }

    PoiKind KindOf(uint32 npcflag, bool& ok)
    {
        ok = true;
        if (npcflag & UNIT_NPC_FLAG_AUCTIONEER)
            return POI_AUCTION;
        if (npcflag & UNIT_NPC_FLAG_BANKER)
            return POI_BANK;
        if (npcflag & UNIT_NPC_FLAG_INNKEEPER)
            return POI_INN;
        if (npcflag & UNIT_NPC_FLAG_FLIGHTMASTER)
            return POI_FLIGHT;
        if (npcflag & UNIT_NPC_FLAG_BATTLEMASTER)
            return POI_BATTLEMASTER;
        if (npcflag & UNIT_NPC_FLAG_STABLEMASTER)
            return POI_STABLE;
        if (npcflag & (UNIT_NPC_FLAG_TRAINER_CLASS | UNIT_NPC_FLAG_TRAINER_PROFESSION))
            return POI_TRAINER;
        if (npcflag & (UNIT_NPC_FLAG_VENDOR_MASK | UNIT_NPC_FLAG_VENDOR_FOOD | UNIT_NPC_FLAG_REPAIR))
            return POI_VENDOR;
        ok = false;
        return POI_VENDOR;
    }

    bool InCircle(CityDef const& d, uint32 mapId, float x, float y)
    {
        if (mapId != d.mapId)
            return false;
        float dx = x - d.cx, dy = y - d.cy;
        return dx * dx + dy * dy <= d.radius * d.radius;
    }

    // City spots from the spawn tables (creatures with a service npc flag, mailboxes), inside the city zone.
    void BuildPois(City& c)
    {
        c.pois.clear();
        c.built = true;
        CityDef const& d = *c.def;
        uint32 counts[POI_KINDS] = {};
        for (auto const& [spawnId, data] : sObjectMgr->GetAllCreatureData())
        {
            if (!InCircle(d, data.mapid, data.posX, data.posY) || !(data.phaseMask & PHASEMASK_NORMAL) ||
                data.movementType != 0)
                continue;
            CreatureTemplate const* t = sObjectMgr->GetCreatureTemplate(data.id);
            if (!t || t->HasFlagsExtra(CREATURE_FLAG_EXTRA_TRIGGER) || (t->unit_flags & UNIT_FLAG_NOT_SELECTABLE))
                continue;
            bool ok = false;
            PoiKind kind = KindOf(t->npcflag | data.npcflag, ok);
            if (!ok)
                continue;
            if (sMapMgr->GetZoneId(PHASEMASK_NORMAL, data.mapid, data.posX, data.posY, data.posZ) != d.zoneId)
                continue;
            FactionTemplateEntry const* ft = sFactionTemplateStore.LookupEntry(t->faction);
            Poi p{kind, data.posX, data.posY, data.posZ, data.orientation, false,
                  !ft || !ft->IsHostileToAlliancePlayers(), !ft || !ft->IsHostileToHordePlayers(), data.id};
            if (d.side == Side::Alliance)
                p.okH = false;
            else if (d.side == Side::Horde)
                p.okA = false;
            if (!p.okA && !p.okH)
                continue;
            c.pois.push_back(p);
            ++counts[kind];
        }
        for (auto const& [spawnId, data] : sObjectMgr->GetAllGOData())
        {
            if (!InCircle(d, data.mapid, data.posX, data.posY) || !(data.phaseMask & PHASEMASK_NORMAL))
                continue;
            GameObjectTemplate const* t = sObjectMgr->GetGameObjectTemplate(data.id);
            if (!t || t->type != GAMEOBJECT_TYPE_MAILBOX)
                continue;
            if (sMapMgr->GetZoneId(PHASEMASK_NORMAL, data.mapid, data.posX, data.posY, data.posZ) != d.zoneId)
                continue;
            c.pois.push_back({POI_MAIL, data.posX, data.posY, data.posZ, data.orientation, true,
                              d.side != Side::Horde, d.side != Side::Alliance, data.id});
            ++counts[POI_MAIL];
        }
        std::string s;
        for (uint32 k = 0; k < POI_KINDS; ++k)
            s += Acore::StringFormat(" {} {}", POI_NAMES[k], counts[k]);
        LOG_INFO("module", "[CityLife] {}: {} spots:{}", d.name, uint32(c.pois.size()), s);
    }

    bool PoiOk(Poi const& p, TeamId team) { return team == TEAM_ALLIANCE ? p.okA : p.okH; }

    bool Hidden(uint32 mapId, float x, float y, float z, std::vector<Player*> const& reals, float yards)
    {
        for (Player* r : reals)
            if (r->IsInWorld() && r->GetMapId() == mapId && r->GetExactDist(x, y, z) < yards)
                return false;
        return true;
    }

    bool InCityDef(Player* p, CityDef const& d)
    {
        if (p->GetMapId() != d.mapId)
            return false;
        if (p->GetZoneId() == d.zoneId)
            return true;
        if (d.innerR <= 0.0f)
            return false;
        float dx = p->GetPositionX() - d.cx, dy = p->GetPositionY() - d.cy;
        return dx * dx + dy * dy <= d.innerR * d.innerR && p->GetPositionZ() >= d.minZ && p->GetPositionZ() <= d.maxZ;
    }

    bool InCity(Player* p, City const& c) { return InCityDef(p, *c.def); }

    uint32 NowMs() { return g_clockMs; }

    uint32 MountSpell(Player* p)
    {
        uint32 best = UINT32_MAX;
        for (auto const& [id, ps] : p->GetSpellMap())
        {
            if (!ps || ps->State == PLAYERSPELL_REMOVED || !ps->Active)
                continue;
            SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
            if (!si || !si->HasAura(SPELL_AURA_MOUNTED) || si->HasAura(SPELL_AURA_MOD_INCREASE_MOUNTED_FLIGHT_SPEED) ||
                si->HasAura(SPELL_AURA_FLY) || si->HasAura(SPELL_AURA_MOD_INCREASE_FLIGHT_SPEED))
                continue;
            if (!si->HasAura(SPELL_AURA_MOD_INCREASE_MOUNTED_SPEED))
                continue;
            best = id;
            if (urand(0, 1))  // a bit of variety between bots with several mounts
                break;
        }
        return best;
    }

    void Dismount(Player* p)
    {
        if (p->IsMounted())
        {
            p->RemoveAurasByType(SPELL_AURA_MOUNTED);
            p->Dismount();
        }
    }

    void StandUp(Player* p, Bot& b)
    {
        if (b.sitting)
        {
            p->SetStandState(UNIT_STAND_STATE_STAND);
            b.sitting = false;
        }
    }

    uint32 Occupancy(uint32 city, int32 poi)
    {
        uint32 n = 0;
        for (auto const& [g, b] : g_bots)
            if (b.city == city && b.poi == poi && (b.st == St::Moving || b.st == St::AtPoi || b.st == St::Leaving ||
                                                   b.st == St::Exiting))
                ++n;
        return n;
    }

    // Weighted pick of the next spot; spots in path range (250 yd) are preferred.
    int32 PickPoi(City const& c, uint32 cityIdx, Player* p, Bot const& b, bool exitOnly)
    {
        std::vector<std::pair<int32, uint32>> cand;
        uint32 total = 0;
        for (size_t i = 0; i < c.pois.size(); ++i)
        {
            Poi const& poi = c.pois[i];
            if (!PoiOk(poi, b.team) || int32(i) == b.poi)
                continue;
            if (exitOnly && poi.kind != POI_FLIGHT)
                continue;
            uint32 w = exitOnly ? 10 : POI_WEIGHT[poi.kind];
            if (poi.kind == POI_TRAINER && b.level < 10)
                w /= 2;
            float dist = p->GetExactDist2d(poi.x, poi.y);
            if (!exitOnly && dist > 250.0f)
                w = std::max<uint32>(1, w / 3);
            if (!exitOnly && Occupancy(cityIdx, int32(i)) >= POI_CAP[poi.kind])
                continue;
            if (!w)
                continue;
            cand.push_back({int32(i), w});
            total += w;
        }
        if (cand.empty())
            return -1;
        uint32 r = urand(0, total - 1);
        for (auto const& [i, w] : cand)
        {
            if (r < w)
                return i;
            r -= w;
        }
        return cand.back().first;
    }

    // A standing spot a few yards in front of the npc (its spawn facing), on the ground.
    bool StandSpot(Player* p, Poi const& poi, float& x, float& y, float& z)
    {
        Map* map = p->GetMap();
        if (!map)
            return false;
        for (int tries = 0; tries < 4; ++tries)
        {
            float ang = poi.isGo ? frand(0.0f, TWO_PI) : poi.o + frand(-0.7f, 0.7f);
            float dist = poi.isGo ? frand(1.8f, 2.6f) : frand(2.5f, 4.0f);
            x = poi.x + dist * std::cos(ang);
            y = poi.y + dist * std::sin(ang);
            float ground = map->GetHeight(p->GetPhaseMask(), x, y, poi.z + 2.0f, true, 6.0f);
            if (ground > INVALID_HEIGHT && std::fabs(ground - poi.z) < 3.0f)
            {
                z = ground + 0.05f;
                return true;
            }
        }
        x = poi.x;
        y = poi.y;
        z = poi.z;
        return true;
    }

    void StartLeg(Player* p, Bot& b, bool quiet)
    {
        b.sx = p->GetPositionX();
        b.sy = p->GetPositionY();
        b.legStartMs = NowMs();
        float dist = p->GetExactDist(b.tx, b.ty, b.tz);
        ForcedMovement fm = FORCED_MOVEMENT_RUN;
        if (dist < 70.0f && urand(0, 99) < 35)
            fm = FORCED_MOVEMENT_WALK;
        if (!quiet && cfg.mounts && dist > cfg.mountYards && b.level >= 20 && !p->IsMounted() && p->IsOutdoors() &&
            urand(0, 99) < 70)
        {
            if (!b.mount)
                b.mount = MountSpell(p);
            if (b.mount != UINT32_MAX)
                p->CastSpell(p, b.mount, true);
        }
        p->GetMotionMaster()->MovePoint(0, b.tx, b.ty, b.tz, fm, 0.0f, 0.0f, true, false);
    }

    bool GoTo(Player* p, Bot& b, City const& c, int32 poiIdx, bool quiet)
    {
        if (poiIdx < 0)
            return false;
        float x, y, z;
        if (!StandSpot(p, c.pois[poiIdx], x, y, z))
            return false;
        StandUp(p, b);
        b.poi = poiIdx;
        b.tx = x;
        b.ty = y;
        b.tz = z;
        b.stuck = 0;
        b.legs = 0;
        StartLeg(p, b, quiet);
        return true;
    }

    // ------------------------------------------------------------------------------------------------ chatter
    struct Line
    {
        char const* a;
        char const* b;
    };
    constexpr Line LINES[] = {
        {"Anyone know if the AH has cheap frostweave today?", "Prices are crazy, check again tonight."},
        {"LF1M heroic, need a healer.", "Sorry, only DPS this week."},
        {"Did you see the duels at the gate?", "Yeah, someone was on a huge win streak."},
        {"Off to farm some herbs, wish me luck.", "Good luck, watch out for gankers."},
        {"Finally got my epic mount!", "Nice, grats!"},
        {"The bank line is slow today.", "Always is around this time."},
        {"Anybody up for a dungeon later?", "Maybe after I repair, my gear is red."},
        {"Where is the best place to level now?", "Questing up north is the fastest."},
        {"That raid last night was rough.", "We'll get him next time."},
        {"Need anything crafted? I have the patterns.", "Maybe, I'll whisper you later."},
        {"Is the battleground queue long?", "A few minutes, not too bad."},
        {"Who wants to go fishing?", "Ha, maybe on the weekend."},
        {"Repairs cost me a fortune again.", "Tell me about it."},
        {"Wintergrasp starts soon, are you going?", "Wouldn't miss it."},
        {"Hey, long time no see!", "Hey! Been busy levelling my alt."},
        {"Anyone selling bandages?", "Check the AH, there were some."},
        {"I need a new weapon so badly.", "Run some heroics, something will drop."},
        {"What a day...", "You can say that again."},
    };
    constexpr uint32 EMOTES[] = {EMOTE_ONESHOT_TALK,  EMOTE_ONESHOT_BOW,   EMOTE_ONESHOT_WAVE,
                                 EMOTE_ONESHOT_CHEER, EMOTE_ONESHOT_LAUGH, EMOTE_ONESHOT_POINT,
                                 EMOTE_ONESHOT_QUESTION, EMOTE_ONESHOT_EXCLAMATION, EMOTE_ONESHOT_YES,
                                 EMOTE_ONESHOT_NO};

    Language LangOf(Player* p) { return p->GetTeamId() == TEAM_ALLIANCE ? LANG_COMMON : LANG_ORCISH; }

    void MaybeChat(Player* p, Bot& b, City& c, std::vector<Player*> const& reals)
    {
        if (!cfg.chatter || NowMs() - c.lastChatMs < 45000 || urand(0, 99) >= cfg.chatterPct)
            return;
        if (Hidden(p->GetMapId(), p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(), reals, 40.0f))
            return;
        for (auto& [g, o] : g_bots)
        {
            if (g == b.guid || o.city != b.city || o.team != b.team || (o.st != St::AtPoi && o.st != St::Idle))
                continue;
            Player* q = ObjectAccessor::FindPlayer(g);
            if (!q || !q->IsInWorld() || q->GetMapId() != p->GetMapId() || q->GetExactDist(p) > 10.0f)
                continue;
            Line const& l = LINES[urand(0, uint32(sizeof(LINES) / sizeof(LINES[0])) - 1)];
            p->SetFacingToObject(q);
            p->Say(l.a, LangOf(p));
            p->HandleEmoteCommand(EMOTE_ONESHOT_TALK);
            g_says.push_back({g, l.b, NowMs() + urand(2500, 5000)});
            o.untilMs = std::max(o.untilMs, NowMs() + 8000);
            b.untilMs = std::max(b.untilMs, NowMs() + 8000);
            c.lastChatMs = NowMs();
            if (cfg.debug)
                LOG_INFO("module", "[CityLife] {} chat: {} -> {}", c.def->name, p->GetName(), q->GetName());
            return;
        }
    }

    void FlushSays()
    {
        for (auto it = g_says.begin(); it != g_says.end();)
        {
            if (NowMs() < it->atMs)
            {
                ++it;
                continue;
            }
            Player* q = ObjectAccessor::FindPlayer(it->guid);
            if (q && q->IsInWorld() && g_bots.count(it->guid))
            {
                q->Say(it->text, LangOf(q));
                q->HandleEmoteCommand(EMOTE_ONESHOT_TALK);
            }
            it = g_says.erase(it);
        }
    }

    // ------------------------------------------------------------------------------------------------ claim / release
    char const* StName(St s)
    {
        switch (s)
        {
            case St::Arriving: return "arriving";
            case St::Idle: return "idle";
            case St::Moving: return "walking";
            case St::AtPoi: return "at a spot";
            case St::Leaving: return "leaving";
            case St::Exiting: return "exiting";
        }
        return "?";
    }

    void QueueOut(ObjectGuid guid, CityDef const* def)
    {
        if (g_out.count(guid))
            return;
        OutBot o;
        o.guid = guid;
        o.def = def;
        o.sinceMs = NowMs();
        g_out[guid] = o;
        g_cool[guid] = time(nullptr) + 30 * MINUTE;
    }

    // sendBack: a bot we teleported in is sent out of the city again (to where it came from) instead of being left
    // standing there on its normal AI - only for reasons that say nothing about the bot being busy elsewhere.
    void Release(Bot& b, std::string const& why, bool teleportOut, bool sendBack = false)
    {
        SetRemove(b.guid);
        if (BotTactics::GetPvpOverride(b.guid) == 0)
            BotTactics::SetPvpOverride(b.guid, -1);
        g_cool[b.guid] = time(nullptr) + 30 * MINUTE;
        City& c = g_cities[b.city];
        Player* p = ObjectAccessor::FindConnectedPlayer(b.guid);
        if (p)  // back to the normal teleport-for-level rhythm
            sRandomPlayerbotMgr.ScheduleTeleport(b.guid.GetCounter(),
                                                 urand(sPlayerbotAIConfig.MinRandomBotTeleportInterval,
                                                       sPlayerbotAIConfig.MaxRandomBotTeleportInterval));
        if (p && p->IsInWorld() && !p->IsBeingTeleported())
        {
            StandUp(p, b);
            if (!p->IsInCombat() && p->IsAlive() && !p->duel)
            {
                p->GetMotionMaster()->Clear();
                p->StopMoving();
                if (PlayerbotAI* ai = GET_PLAYERBOT_AI(p))
                    ai->Reset(true);
                if (teleportOut)
                {
                    Dismount(p);
                    sRandomPlayerbotMgr.RandomTeleportForLevel(p);
                }
            }
        }
        if (teleportOut)
        {
            ++c.departures;
            g_origin.erase(b.guid);
        }
        else
        {
            ++c.releases;
            if (sendBack && b.brought)
                QueueOut(b.guid, c.def);
        }
        if (cfg.debug || !teleportOut)
            LOG_INFO("module", "[CityLife] {}: {} released ({}), stayed {} min", c.def->name,
                     p ? p->GetName() : b.guid.ToString(), why, uint32((time(nullptr) - b.claimedAt) / MINUTE));
    }

    struct Reals
    {
        std::vector<Player*> all;
        std::set<std::pair<uint32, uint32>> zones;  // (map, zone) of real players
        std::set<uint32> guilds;
    };

    Reals GetReals()
    {
        Reals r;
        for (Player* p : sRandomPlayerbotMgr.GetPlayers())  // the real players (never bots)
            if (p && p->IsInWorld())
                r.all.push_back(p);
        for (Player* p : r.all)
        {
            r.zones.insert({p->GetMapId(), p->GetZoneId()});
            if (p->GetGuildId())
                r.guilds.insert(p->GetGuildId());
        }
        return r;
    }

    // Is the bot free to be moved by us (not busy with something else)?
    bool FreeToSend(Player* p)
    {
        PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
        return ai && p->IsInWorld() && !p->IsBeingTeleported() && !p->IsInFlight() && p->IsAlive() &&
               !p->IsInCombat() && !p->duel && !p->GetGroup() && !p->GetGroupInvite() && !ai->GetMaster() &&
               !p->GetTradeData() && !p->InBattleground() && !p->InArena() && !p->InBattlegroundQueue() &&
               !p->IsUsingLfg() && !p->GetTransport() && BotTactics::GetPvpOverride(p->GetGUID()) <= 0;
    }

    // Back to where it came from (else playerbots' own teleport for level).
    void SendOut(Player* p)
    {
        Origin const* o = nullptr;
        auto it = g_origin.find(p->GetGUID());
        if (it != g_origin.end())
            o = &it->second;
        p->GetMotionMaster()->Clear();
        p->StopMoving();
        Dismount(p);
        p->SetStandState(UNIT_STAND_STATE_STAND);
        if (PlayerbotAI* ai = GET_PLAYERBOT_AI(p))
            ai->Reset(true);
        bool done = false;
        if (o)
        {
            p->RemoveAurasWithInterruptFlags(AURA_INTERRUPT_FLAG_TELEPORTED | AURA_INTERRUPT_FLAG_CHANGE_MAP);
            done = p->TeleportTo(o->map, o->x, o->y, o->z + 0.5f, o->o);
        }
        if (!done)
            sRandomPlayerbotMgr.RandomTeleportForLevel(p);
        g_origin.erase(p->GetGUID());
        sRandomPlayerbotMgr.ScheduleTeleport(p->GetGUID().GetCounter(),
                                             urand(sPlayerbotAIConfig.MinRandomBotTeleportInterval,
                                                   sPlayerbotAIConfig.MaxRandomBotTeleportInterval));
        ++g_sentOut;
    }

    // Runs even while city life is off: nobody stays behind. At most 2 bots per second; waits (up to 90 s) until no
    // real player sees the bot, gives up after 15 min.
    void ProcessOut(uint32 elapsed)
    {
        if (g_out.empty())
            return;
        g_outAcc += elapsed;
        if (g_outAcc < 1000)
            return;
        g_outAcc = 0;
        Reals reals = GetReals();
        uint32 budget = 2;
        for (auto it = g_out.begin(); it != g_out.end();)
        {
            OutBot& o = it->second;
            Player* p = ObjectAccessor::FindConnectedPlayer(o.guid);
            uint32 age = NowMs() - o.sinceMs;
            if (!p || age > 900000 || g_bots.count(o.guid))
            {
                it = g_out.erase(it);
                continue;
            }
            if (!p->IsInWorld() || p->IsBeingTeleported())
            {
                ++it;
                continue;
            }
            if (!InCityDef(p, *o.def))  // already gone
            {
                it = g_out.erase(it);
                continue;
            }
            if (!budget || !FreeToSend(p) ||
                (age < 90000 && !Hidden(p->GetMapId(), p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(),
                                        reals.all, cfg.hiddenYards)))
            {
                ++it;
                continue;
            }
            SendOut(p);
            --budget;
            it = g_out.erase(it);
        }
    }

    // Random bot nobody else uses (see the file comment).
    bool Claimable(Player* p, PlayerbotAI* ai, Reals const& reals)
    {
        // (a bench stand-in carries a bt pvp override: refused below)
        if (!p->IsInWorld() || IsSelfBot(p) || !sRandomPlayerbotMgr.IsRandomBot(p))
            return false;
        if (!sPlayerbotAIConfig.IsInRandomAccountList(p->GetSession()->GetAccountId()))
            return false;
        if (ai->GetMaster() || p->GetGroup() || p->GetGroupInvite() || BotTactics::GetPvpOverride(p->GetGUID()) >= 0 ||
            BotTactics::DuelBenchFighter(p))
            return false;
        if (!p->IsAlive() || p->IsInCombat() || p->duel || p->GetTradeData() || p->HasUnitState(UNIT_STATE_ROOT) ||
            p->GetTransport() || p->GetVehicle() || p->IsGameMaster())
            return false;
        if (p->IsBeingTeleported() || p->IsInFlight() || p->InBattleground() || p->InArena() ||
            p->InBattlegroundQueue() || p->IsUsingLfg())
            return false;
        Map* map = p->GetMap();
        if (!map || map->Instanceable() || map->IsBattlegroundOrArena())
            return false;
        if (p->GetGuildId() && reals.guilds.count(p->GetGuildId()))
            return false;
        for (uint8 slot = 0; slot < 3; ++slot)
            if (p->GetArenaTeamId(slot))
                return false;
        if (ai->HasStrategy("stay", BOT_STATE_NON_COMBAT))  // gate duels crowd
            return false;
        if (p->GetMapId() == cfg.gateMap && p->GetExactDist2d(cfg.gateX, cfg.gateY) < cfg.gateYards)
            return false;
        auto cit = g_cool.find(p->GetGUID());
        if (cit != g_cool.end() && cit->second > time(nullptr))
            return false;
        return true;
    }

    bool Claim(Player* p, uint32 cityIdx, bool inPlace, Reals const& reals)
    {
        City& c = g_cities[cityIdx];
        Bot b;
        b.guid = p->GetGUID();
        b.city = cityIdx;
        b.level = uint8(p->GetLevel());
        b.cls = p->getClass();
        b.team = p->GetTeamId();
        b.inPlace = inPlace;
        b.brought = !inPlace;
        if (!inPlace)
        {
            Origin o;
            o.map = p->GetMapId();
            o.x = p->GetPositionX();
            o.y = p->GetPositionY();
            o.z = p->GetPositionZ();
            o.o = p->GetOrientation();
            o.at = time(nullptr);
            g_origin[b.guid] = o;
        }
        b.claimedAt = time(nullptr);
        b.stayUntil = b.claimedAt + time_t(urand(cfg.stayMin, cfg.stayMax)) * MINUTE;

        float x = 0, y = 0, z = 0;
        int32 arrival = -1;
        if (!inPlace)
        {
            // a spot no real player sees
            std::vector<int32> spots;
            for (size_t i = 0; i < c.pois.size(); ++i)
                if (PoiOk(c.pois[i], b.team) &&
                    Hidden(c.def->mapId, c.pois[i].x, c.pois[i].y, c.pois[i].z, reals.all, cfg.hiddenYards))
                    spots.push_back(int32(i));
            if (spots.empty())
                return false;
            arrival = spots[urand(0, uint32(spots.size()) - 1)];
            Poi const& poi = c.pois[arrival];
            Map* map = sMapMgr->FindMap(c.def->mapId, 0);
            if (!map)
                return false;
            float ang = frand(0.0f, TWO_PI);
            x = poi.x + 3.0f * std::cos(ang);
            y = poi.y + 3.0f * std::sin(ang);
            float ground = map->GetHeight(PHASEMASK_NORMAL, x, y, poi.z + 2.0f, true, 6.0f);
            if (ground <= INVALID_HEIGHT || std::fabs(ground - poi.z) > 3.0f)
            {
                x = poi.x;
                y = poi.y;
                z = poi.z + 0.1f;
            }
            else
                z = ground + 0.05f;
        }

        PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
        BotTactics::SetPvpOverride(b.guid, 0);
        SetAdd(b.guid);
        // the random bot manager: no teleport for level during the stay (its randomize schedule is private; it is due
        // every 2 h - 14 days, re-rolls gear in place and never moves the bot)
        sRandomPlayerbotMgr.ScheduleTeleport(b.guid.GetCounter(), (cfg.stayMax + 30) * MINUTE);
        p->GetMotionMaster()->Clear();
        p->StopMoving();
        if (ai)
            ai->Reset(true);

        if (!inPlace)
        {
            Dismount(p);
            p->RemoveAurasWithInterruptFlags(AURA_INTERRUPT_FLAG_TELEPORTED | AURA_INTERRUPT_FLAG_CHANGE_MAP);
            if (!p->TeleportTo(c.def->mapId, x, y, z, frand(0.0f, TWO_PI)))
            {
                SetRemove(b.guid);
                BotTactics::SetPvpOverride(b.guid, -1);
                g_origin.erase(b.guid);
                g_cool[b.guid] = time(nullptr) + 10 * MINUTE;
                return false;
            }
            b.st = St::Arriving;
            b.untilMs = NowMs() + 30000;  // arrival timeout
        }
        else
        {
            if (p->IsFlying() || p->IsMounted())
                Dismount(p);
            b.st = St::Idle;
            b.untilMs = NowMs() + urand(1000, 8000);
        }
        ++c.arrivals;
        if (cfg.debug)
            LOG_INFO("module", "[CityLife] {}: claimed {} ({} lvl {} {}){}", c.def->name, p->GetName(),
                     b.team == TEAM_ALLIANCE ? "A" : "H", b.level, uint32(b.cls),
                     inPlace ? " in place" : " teleported in");
        g_bots[b.guid] = b;
        return true;
    }

    // ------------------------------------------------------------------------------------------------ recruit
    void Recruit(uint32 elapsedMs, Reals const& reals)
    {
        bool need = false;
        std::vector<uint32> present(g_cities.size(), 0);
        for (auto const& [g, b] : g_bots)
            ++present[b.city];
        for (size_t i = 0; i < g_cities.size(); ++i)
        {
            City& c = g_cities[i];
            float rate = cfg.arrivalsPerMinute * (present[i] * 2 < c.target ? 3.0f : 1.0f);  // fill faster when low
            c.tokens = std::min(c.tokens + rate * float(elapsedMs) / 60000.0f, std::max(3.0f, rate / 4.0f));
            if (present[i] < c.target && c.tokens >= 1.0f && !c.pois.empty())
                need = true;
        }
        if (!need)
            return;

        // candidates: (city index -> in the city) and the general pool (elsewhere, not near real players)
        std::vector<std::vector<Player*>> inCity(g_cities.size());
        std::vector<Player*> pool;
        for (auto const& [guid, p] : ObjectAccessor::GetPlayers())
        {
            if (!p)
                continue;
            PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
            if (!ai || g_bots.count(p->GetGUID()) || g_out.count(p->GetGUID()) || !Claimable(p, ai, reals))
                continue;
            bool placed = false;
            for (size_t i = 0; i < g_cities.size(); ++i)
                if (InCity(p, g_cities[i]))
                {
                    // in the city: fine unless a real player is right there (it would freeze in front of him)
                    if (Hidden(p->GetMapId(), p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(), reals.all, 40.0f))
                        inCity[i].push_back(p);
                    placed = true;
                }
            if (placed)
                continue;
            if (reals.zones.count({p->GetMapId(), p->GetZoneId()}))
                continue;  // a real player's zone belongs to zone fill
            if (!Hidden(p->GetMapId(), p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(), reals.all,
                        cfg.realNearYards))
                continue;
            pool.push_back(p);
        }
        Acore::Containers::RandomShuffle(pool);

        for (size_t i = 0; i < g_cities.size(); ++i)
        {
            City& c = g_cities[i];
            if (present[i] >= c.target || c.tokens < 1.0f || c.pois.empty())
                continue;
            // level / class needs
            uint32 high = 0, low = 0;
            std::map<uint8, uint32> classes;
            for (auto const& [g, b] : g_bots)
                if (b.city == i)
                {
                    (b.level >= cfg.highLevel ? high : low)++;
                    ++classes[b.cls];
                }
            bool split = c.minLevel < cfg.highLevel && c.maxLevel >= cfg.highLevel && cfg.highPct > 0;
            uint32 wantHigh = split ? (c.target * cfg.highPct + 99) / 100 : 0;
            uint32 classCap = std::max<uint32>(2, (c.target * cfg.maxClassPct + 99) / 100);

            auto fits = [&](Player* p, bool strictLevel) -> bool
            {
                uint8 lvl = uint8(p->GetLevel());
                if (lvl < c.minLevel || lvl > c.maxLevel)
                    return false;
                Side side = c.def->side;
                if ((side == Side::Alliance && p->GetTeamId() != TEAM_ALLIANCE) ||
                    (side == Side::Horde && p->GetTeamId() != TEAM_HORDE))
                    return false;
                if (classes[p->getClass()] >= classCap)
                    return false;
                if (split && strictLevel)
                {
                    bool isHigh = lvl >= cfg.highLevel;
                    if (high < wantHigh && !isHigh)
                        return false;
                    if (high >= wantHigh && isHigh && low < c.target - wantHigh)
                        return false;
                }
                return true;
            };

            for (int pass = 0; pass < 4 && present[i] < c.target && c.tokens >= 1.0f; ++pass)
            {
                bool strict = pass % 2 == 0;
                std::vector<Player*>& list = pass < 2 ? inCity[i] : pool;
                for (auto it = list.begin(); it != list.end() && present[i] < c.target && c.tokens >= 1.0f;)
                {
                    Player* p = *it;
                    if (g_bots.count(p->GetGUID()) || !fits(p, strict))
                    {
                        ++it;
                        continue;
                    }
                    bool ok = Claim(p, uint32(i), pass < 2, reals);
                    it = list.erase(it);
                    if (!ok)
                        continue;
                    c.tokens -= 1.0f;
                    ++present[i];
                    (p->GetLevel() >= cfg.highLevel ? high : low)++;
                    ++classes[p->getClass()];
                }
            }
        }
    }

    // ------------------------------------------------------------------------------------------------ per bot
    // Returns false when the bot was released (erase it).
    bool StepBot(Bot& b, Reals const& reals)
    {
        City& c = g_cities[b.city];
        Player* p = ObjectAccessor::FindConnectedPlayer(b.guid);  // also while out of world in a far teleport
        if (!p)
        {
            SetRemove(b.guid);
            if (BotTactics::GetPvpOverride(b.guid) == 0)
                BotTactics::SetPvpOverride(b.guid, -1);
            ++c.releases;
            if (cfg.debug)
                LOG_INFO("module", "[CityLife] {}: {} gone (logout)", c.def->name, b.guid.ToString());
            return false;
        }
        if (p->IsBeingTeleported() || !p->IsInWorld())
        {
            if (b.st == St::Arriving && NowMs() < b.untilMs)
                return true;
            Release(b, "teleported away", false, true);
            return false;
        }
        // someone else's business now
        int ov = BotTactics::GetPvpOverride(b.guid);
        if (ov < 0)
            BotTactics::SetPvpOverride(b.guid, 0);  // a global clear (bench start): ours again
        std::string why;
        PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
        if (!ai)
            why = "no AI";
        else if (ov > 0)
            why = "taken by another feature";
        else if (!p->IsAlive())
            why = "died";
        else if (p->IsInCombat())
            why = "combat";
        else if (p->duel)
            why = "duel";
        else if (p->GetGroup() || p->GetGroupInvite())
            why = "group invite";
        else if (ai->GetMaster())
            why = "has a master";
        else if (p->GetTradeData())
            why = "trade";
        else if (p->InBattlegroundQueue() || p->InBattleground() || p->IsUsingLfg())
            why = "battleground / LFG";
        if (!why.empty())
        {
            Release(b, why, false);
            return false;
        }

        // Outside the city zone (a fall, a path through the floor, a stale zone id right after a teleport): wait a few
        // ticks, then put it back at the last spot it stood in the city zone; release (and send it out) only after
        // that failed twice. Every case is logged with the position so the cause shows in the log.
        if (b.st == St::Arriving || InCity(p, c))
        {
            b.outTicks = 0;
            if (b.st != St::Arriving)
            {
                b.hasGood = true;
                b.gMap = p->GetMapId();
                b.gX = p->GetPositionX();
                b.gY = p->GetPositionY();
                b.gZ = p->GetPositionZ();
            }
        }
        else
        {
            if (b.outTicks < 255)
                ++b.outTicks;
            if (b.outTicks == 1 && g_diagN < 400)
            {
                ++g_diagN;
                Poi const* tp = b.poi >= 0 && size_t(b.poi) < c.pois.size() ? &c.pois[b.poi] : nullptr;
                LOG_INFO("module",
                         "[CityLife] {}: {} outside the city: map {} zone {} area {} at {:.0f} {:.0f} {:.1f} | state {} "
                         "target {} ({:.0f} {:.0f} {:.1f}) dist {:.0f} | mounted {} flying {} moving {} falling {} "
                         "legs {} stuck {} stay {}s",
                         c.def->name, p->GetName(), p->GetMapId(), p->GetZoneId(), p->GetAreaId(), p->GetPositionX(),
                         p->GetPositionY(), p->GetPositionZ(), StName(b.st), tp ? POI_NAMES[tp->kind] : "-", b.tx,
                         b.ty, b.tz, p->GetExactDist(b.tx, b.ty, b.tz), p->IsMounted(), p->IsFlying(),
                         !p->movespline->Finalized(), p->IsFalling(), uint32(b.legs), uint32(b.stuck),
                         uint32(time(nullptr) - b.claimedAt));
            }
            if (b.outTicks < 3)
                return true;
            if (b.hasGood && b.rescues < 2 && b.gMap == p->GetMapId())
            {
                ++b.rescues;
                b.outTicks = 0;
                Dismount(p);
                p->GetMotionMaster()->Clear();
                p->StopMoving();
                if (p->TeleportTo(b.gMap, b.gX, b.gY, b.gZ + 0.5f, p->GetOrientation()))
                {
                    b.st = St::Arriving;
                    b.untilMs = NowMs() + 15000;
                    b.poi = -1;
                    return true;
                }
            }
            Release(b, "left the city", false, true);
            return false;
        }

        bool quiet = c.realsIn == 0;
        uint32 now = NowMs();
        switch (b.st)
        {
            case St::Arriving:
                if (!InCity(p, c))
                {
                    if (now >= b.untilMs)
                    {
                        Release(b, "arrival failed", false, true);
                        return false;
                    }
                    return true;
                }
                p->GetMotionMaster()->Clear();
                b.st = St::Idle;
                b.untilMs = now + urand(2000, 10000);
                return true;

            case St::Idle:
                if (now < b.untilMs)
                    return true;
                if (time(nullptr) >= b.stayUntil)
                {
                    int32 exit = PickPoi(c, b.city, p, b, true);
                    if (exit < 0 || !GoTo(p, b, c, exit, quiet))
                    {
                        b.st = St::Exiting;
                        b.untilMs = now + 180000;
                        return true;
                    }
                    b.st = St::Leaving;
                    return true;
                }
                if (GoTo(p, b, c, PickPoi(c, b.city, p, b, false), quiet))
                    b.st = St::Moving;
                else
                    b.untilMs = now + 10000;
                return true;

            case St::Moving:
            case St::Leaving:
            {
                bool moving = !p->movespline->Finalized();
                if (moving && now - b.legStartMs < 240000)
                    return true;
                float left = p->GetExactDist2d(b.tx, b.ty);
                if (left > 6.0f)
                {
                    // partial path (long route) or blocked: continue, give up after a few tries
                    float moved = std::hypot(p->GetPositionX() - b.sx, p->GetPositionY() - b.sy);
                    if (moved < 3.0f)
                        ++b.stuck;
                    if (b.stuck >= 3 || ++b.legs > 8)
                    {
                        Dismount(p);
                        if (b.st == St::Leaving)
                        {
                            b.st = St::Exiting;
                            b.untilMs = now + 180000;
                            return true;
                        }
                        b.st = St::Idle;
                        b.poi = -1;
                        b.untilMs = now + urand(2000, 6000);
                        return true;
                    }
                    StartLeg(p, b, quiet);
                    return true;
                }
                Dismount(p);
                Poi const& poi = c.pois[b.poi];
                p->SetFacingTo(p->GetAngle(poi.x, poi.y));
                if (b.st == St::Leaving)
                {
                    b.st = St::Exiting;
                    b.untilMs = now + 180000;
                    return true;
                }
                b.st = St::AtPoi;
                uint32 dwell = urand(POI_DWELL_MIN[poi.kind], POI_DWELL_MAX[poi.kind]) * 1000;
                b.untilMs = now + dwell * (quiet ? cfg.quietFactor : 1);
                if (poi.kind == POI_INN && urand(0, 99) < 70)
                {
                    p->SetStandState(UNIT_STAND_STATE_SIT);
                    b.sitting = true;
                }
                else if (!quiet && cfg.emotes && urand(0, 99) < 25)
                    p->HandleEmoteCommand(EMOTES[urand(0, uint32(sizeof(EMOTES) / sizeof(EMOTES[0])) - 1)]);
                if (!quiet)
                    MaybeChat(p, b, c, reals.all);
                return true;
            }

            case St::AtPoi:
                if (now < b.untilMs)
                    return true;
                StandUp(p, b);
                b.st = St::Idle;
                b.untilMs = now + urand(500, 4000) * (quiet ? cfg.quietFactor : 1);
                return true;

            case St::Exiting:
                if (Hidden(p->GetMapId(), p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(), reals.all,
                           cfg.hiddenYards))
                {
                    Release(b, "stay over", true);
                    return false;
                }
                if (now >= b.untilMs)
                {
                    Release(b, "stay over, seen at the exit", false, true);
                    return false;
                }
                return true;
        }
        return true;
    }

    void ReleaseAll(std::string const& why)
    {
        for (auto& [g, b] : g_bots)
            Release(b, why, false, why != "server shutdown");
        g_bots.clear();
        g_says.clear();
    }

    std::string CityLine(uint32 i)
    {
        City const& c = g_cities[i];
        uint32 n = 0, states[6] = {}, lv[9] = {}, a = 0, h = 0;
        std::map<uint8, uint32> classes;
        for (auto const& [g, b] : g_bots)
        {
            if (b.city != i)
                continue;
            ++n;
            ++states[uint8(b.st)];
            ++lv[std::min<uint32>(8, b.level / 10)];
            ++classes[b.cls];
            (b.team == TEAM_ALLIANCE ? a : h)++;
        }
        uint32 bodies = 0;  // every random bot physically in the city (claimed or not)
        for (auto const& [pg, pl] : ObjectAccessor::GetPlayers())
            if (pl && pl->IsInWorld() && GET_PLAYERBOT_AI(pl) && InCityDef(pl, *c.def))
                ++bodies;
        std::string levels;
        for (uint32 k = 0; k < 9; ++k)
            if (lv[k])
                levels += Acore::StringFormat(" {}x{}", k * 10, lv[k]);
        std::string cls;
        for (auto const& [k, v] : classes)
            cls += Acore::StringFormat(" {}:{}", uint32(k), v);
        return Acore::StringFormat(
            "{}: {}/{} bots (A {} H {}) | arriving {} idle {} walking {} at spots {} leaving {} | levels{} | "
            "classes{} | bots physically in the city {} | real players in city {}{} | arrived {} left {} released {} | out queue {} sent {} | {} spots",
            c.def->name, n, c.target, a, h, states[0], states[1], states[2], states[3], states[4] + states[5], levels,
            cls, bodies, c.realsIn, c.realsIn ? "" : " (quiet)", c.arrivals, c.departures, c.releases, g_out.size(), g_sentOut,
            uint32(c.pois.size()));
    }

    void Tick(uint32 diff)
    {
        g_clockMs += diff;
        if (!g_loaded)
        {
            LoadConfig();
            ParseCities();
        }
        ProcessOut(diff);
        if (!g_enabled)
        {
            if (!g_bots.empty())
                ReleaseAll("city life switched off");
            return;
        }
        g_tickAcc += diff;
        if (g_tickAcc < cfg.tickMs)
            return;
        uint32 elapsed = g_tickAcc;
        g_tickAcc = 0;
        auto t0 = std::chrono::steady_clock::now();

        InstallHooks();
        for (City& c : g_cities)
            if (!c.built)
                BuildPois(c);

        Reals reals = GetReals();
        for (City& c : g_cities)
        {
            c.realsIn = 0;
            for (Player* r : reals.all)
                if (InCity(r, c))
                    ++c.realsIn;
        }

        for (auto it = g_bots.begin(); it != g_bots.end();)
            it = StepBot(it->second, reals) ? std::next(it) : g_bots.erase(it);
        FlushSays();

        g_recruitAcc += elapsed;
        if (g_recruitAcc >= 5000)
        {
            Recruit(g_recruitAcc, reals);
            g_recruitAcc = 0;
            time_t now = time(nullptr);
            for (auto it = g_cool.begin(); it != g_cool.end();)
                it = it->second <= now ? g_cool.erase(it) : std::next(it);
            for (auto it = g_origin.begin(); it != g_origin.end();)
                it = it->second.at + 6 * HOUR < now ? g_origin.erase(it) : std::next(it);
        }

        uint32 us = uint32(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        g_tickUsSum += us;
        ++g_tickN;
        g_tickUsMax = std::max(g_tickUsMax, us);

        g_logAcc += elapsed;
        if (cfg.logMinutes && g_logAcc >= cfg.logMinutes * MINUTE * IN_MILLISECONDS)
        {
            g_logAcc = 0;
            g_lastTickUsAvg = g_tickN ? g_tickUsSum / g_tickN : 0;
            g_lastTickUsMax = g_tickUsMax;
            g_tickUsSum = 0;
            g_tickN = 0;
            g_tickUsMax = 0;
            for (uint32 i = 0; i < g_cities.size(); ++i)
                LOG_INFO("module", "[CityLife] {}", CityLine(i));
            LOG_INFO("module", "[CityLife] tick cost avg {} us, max {} us (every {} ms)", g_lastTickUsAvg,
                     g_lastTickUsMax, cfg.tickMs);
        }
    }
}

class BotTacticsCityLifeWorld : public WorldScript
{
public:
    BotTacticsCityLifeWorld()
        : WorldScript("BotTacticsCityLifeWorld",
                      {WORLDHOOK_ON_UPDATE, WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_SHUTDOWN_INITIATE})
    {
    }

    void OnAfterConfigLoad(bool /*reload*/) override
    {
        if (!g_bots.empty())  // city indices may change
            ReleaseAll("config reload");
        LoadConfig();
        ParseCities();
    }

    void OnShutdownInitiate(ShutdownExitCode /*code*/, ShutdownMask /*mask*/) override
    {
        if (!g_bots.empty())
            ReleaseAll("server shutdown");
    }

    void OnUpdate(uint32 diff) override { Tick(diff); }
};

class BotTacticsCityLifeCommand : public CommandScript
{
public:
    BotTacticsCityLifeCommand() : CommandScript("BotTacticsCityLifeCommand") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable table = {
            {"status", HandleStatus, SEC_GAMEMASTER, Console::Yes},
            {"on", HandleOn, SEC_ADMINISTRATOR, Console::Yes},
            {"off", HandleOff, SEC_ADMINISTRATOR, Console::Yes},
            {"spots", HandleSpots, SEC_GAMEMASTER, Console::Yes},
            {"cleanup", HandleCleanup, SEC_ADMINISTRATOR, Console::Yes},
        };
        static ChatCommandTable root = {
            {"citylife", table},
            {"bt citylife", table},
        };
        return root;
    }

    static bool HandleStatus(ChatHandler* handler)
    {
        handler->SendSysMessage(Acore::StringFormat(
            "|cff66ccffCity life:|r {} | stay {}-{} min, {} arrivals/min/city, quiet x{} | tick avg {} us max {} us "
            "(last {} min window; current {} ticks)",
            g_enabled ? "ON" : "OFF", cfg.stayMin, cfg.stayMax, cfg.arrivalsPerMinute, cfg.quietFactor,
            g_lastTickUsAvg, g_lastTickUsMax, cfg.logMinutes, g_tickN));
        for (uint32 i = 0; i < g_cities.size(); ++i)
        {
            std::string s = CityLine(i);
            handler->SendSysMessage(s);
            LOG_INFO("module", "[CityLife] status {}", s);
        }
        handler->SendSysMessage(Acore::StringFormat("Out queue: {} waiting, {} sent out so far.", g_out.size(), g_sentOut));
        return true;
    }

    static bool HandleOn(ChatHandler* handler)
    {
        if (!g_loaded)
        {
            LoadConfig();
            ParseCities();
        }
        g_enabled = true;
        LOG_INFO("module", "[CityLife] switched on by command");
        handler->SendSysMessage("City life ON.");
        return true;
    }

    static bool HandleOff(ChatHandler* handler)
    {
        g_enabled = false;
        ReleaseAll("switched off by command");
        LOG_INFO("module", "[CityLife] switched off by command");
        handler->SendSysMessage("City life OFF (all city bots released).");
        return true;
    }

    // .bt citylife cleanup <city> [keep]: one-shot. Sends the random bots standing in the city above `keep` (default:
    // the configured target; claimed bots count) back to where city life took them from (bots it did not bring:
    // playerbots' teleport for level), two per second, never a bot that is busy (group, master, combat, BG, ...).
    static bool HandleCleanup(ChatHandler* handler, std::string city, Optional<uint32> keep)
    {
        std::string key = Lower(Trim(city));
        CityDef const* def = nullptr;
        for (CityDef const& d : CITY_DEFS)
            if (key == d.key)
                def = &d;
        if (!def)
        {
            handler->SendSysMessage("Unknown city. Keys: stormwind ironforge darnassus exodar orgrimmar undercity "
                                    "thunderbluff silvermoon shattrath dalaran.");
            return true;
        }
        uint32 target = 0;
        for (City const& c : g_cities)
            if (c.def == def)
                target = c.target;
        if (keep)
            target = *keep;

        uint32 claimed = 0, leaving = 0, busy = 0;
        std::vector<Player*> cand;
        for (auto const& [guid, p] : ObjectAccessor::GetPlayers())
        {
            if (!p || !p->IsInWorld() || !InCityDef(p, *def))
                continue;
            if (!GET_PLAYERBOT_AI(p) || !sRandomPlayerbotMgr.IsRandomBot(p))
                continue;  // real players and companions
            if (g_bots.count(p->GetGUID()))
                ++claimed;
            else if (g_out.count(p->GetGUID()))
                ++leaving;
            else if (FreeToSend(p) && !IsSelfBot(p))
                cand.push_back(p);
            else
                ++busy;
        }
        uint32 total = claimed + busy + uint32(cand.size());
        uint32 excess = total > target ? total - target : 0;
        // the ones we brought first (they have a known way home), then the rest at random
        Acore::Containers::RandomShuffle(cand);
        std::stable_sort(cand.begin(), cand.end(), [](Player* a, Player* b)
                         { return g_origin.count(a->GetGUID()) > g_origin.count(b->GetGUID()); });
        uint32 queued = 0;
        for (Player* p : cand)
        {
            if (queued >= excess)
                break;
            QueueOut(p->GetGUID(), def);
            ++queued;
        }
        std::string msg = Acore::StringFormat(
            "{}: {} random bots in the city ({} claimed by city life, {} movable, {} busy, {} already leaving), "
            "keep {} -> sending {} out (two per second, gone in about {} s).",
            def->name, total + leaving, claimed, cand.size(), busy, leaving, target, queued, queued / 2 + 1);
        handler->SendSysMessage(msg);
        LOG_INFO("module", "[CityLife] cleanup {}", msg);
        return true;
    }

    // Rebuilds the spot lists (written to the log).
    static bool HandleSpots(ChatHandler* handler)
    {
        for (City& c : g_cities)
            BuildPois(c);
        handler->SendSysMessage("City spots rebuilt; see [CityLife] lines in the server log.");
        return true;
    }
};

void AddSC_bot_tactics_citylife()
{
    new BotTacticsCityLifeWorld();
    new BotTacticsCityLifeCommand();
}
