/*
 * mod-bot-tactics - gate duels: a lively crowd of random bots dueling outside the Stormwind gate.
 *
 * C++ port of lua_scripts/GateDuels.lua (v1.0) with fixes for its real-world problems:
 *   - duel requests are verified on the next tick and the challenged bot's accept is forced (same packet the bench
 *     and AcceptDuelAction send), so a challenge either becomes a duel or the pair is retried / replaced;
 *   - every bot-vs-bot duel has a timeout and a stall check (DuelComplete(DUEL_INTERRUPTED)), so duels always end;
 *   - duelists are never rooted (only spectators / resting bots are held, by root and/or the playerbots "stay"
 *     strategy); every change (root, stay, bt pvp override, pending duel request) is undone on release, on stop
 *     and when the feature is disabled.
 * Plus a ladder (wins/losses/streak/Elo, persisted in characters.mod_bot_tactics_gate_ladder), announcements in
 * /say for streaks, upsets and real-player results, and the ".gate" command.
 *
 * Behaviour (see BotTactics.Gate.* in mod_bot_tactics.conf.dist): a spot on the road outside the gate bridge
 * (Elwynn Forest, map 0, area 12 = duels allowed). Up to Crowd random bots (random-bot accounts of the factions in
 * BotTactics.Gate.Factions - Alliance by default - idle, ungrouped, alive, out of combat, preferably already in
 * BotTactics.Gate.PreferZones, Elwynn / Stormwind by default) are gathered in a ring of validated
 * points around the spot. Up to Pairs level-matched pairs (+-LevelBand, then closest rating) walk to a duel slot,
 * the challenger casts Duel (7266), the pair fights, rests RestMin-RestMax s and duels again or swaps partners.
 * Spectators cheer. A real player may challenge any crowd bot (it leaves the pairing logic for that duel); in
 * challenger mode an idle bot walks up to a real player standing in the crowd and challenges him. The feature only
 * runs while a real player is near (zones ActiveZones or ActiveRange yd); otherwise everything is released and the
 * tick only does a cheap check. The real player's own bots (non random-bot accounts) and grouped bots are never
 * touched.
 *
 * Level band (Band.*, 2026-11-16): the crowd is built around ONE real player, the reference (the one who activated
 * the feature while he stays near, else the real player nearest the spot): only bots of level
 * [ref - Band.Below, ref + Band.Above] (at the level cap: the cap only) are recruited, bots already in the band
 * first (Elwynn / Stormwind first, then the gate's map, then other continents with Band.OtherMaps). Before, the band
 * was only applied between bots (SeekLevels) and the crowd was then topped up with bots of any level teleported in
 * from anywhere, so a lvl 74 player saw 13-78. When too few bots
 * are in the band, random bots just below it (at most Relevel.MaxGap levels under, closest first) are raised to a
 * level in the band with the war-band empowerment path (BotTactics::RaiseRandomBot: quiet level-up, spells,
 * talents, gear re-roll) before they are teleported in; bots above the band are never lowered. Crowd members that
 * fall out of the band (the player levelled, another player became the reference) are released when idle.
 *
 * Threading: all state lives on the world thread (WorldScript::OnUpdate, never concurrent with map updates; chat
 * commands are processed there too). The PlayerScript duel hooks fire on map threads: they only read a mutex
 * protected set of crowd guids, top up a challenged crowd bot (same map as the challenger) and queue an event.
 */

#include "BotTactics.h"
#include "DuelPrep.h"
#include "PvpLoadout.h"

#include "CharacterCache.h"
#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "DBCStores.h"
#include "DatabaseEnv.h"
#include "GridTerrainData.h"
#include "Log.h"
#include "Map.h"
#include "MotionMaster.h"
#include "ObjectAccessor.h"
#include "Opcodes.h"
#include "Player.h"
#include "Random.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "SpellAuraDefines.h"
#include "StringFormat.h"
#include "World.h"
#include "WorldPacket.h"
#include "WorldSession.h"

#include "AiFactory.h"
#include "ArenaRosterGear.h"
#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "PlayerbotFactory.h"
#include "Playerbots.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <iterator>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace Acore::ChatCommands;

namespace
{
    constexpr uint32 SPELL_DUEL = 7266;
    // cheer, applaud, laugh, shout, point, exclamation, roar
    constexpr uint32 CHEER_EMOTES[] = {4, 21, 11, 22, 25, 5, 15};
    constexpr float PI_F = 3.14159265f;
    char const* const STAY_STRATEGY = "stay";
    char const* const LADDER_TABLE = "mod_bot_tactics_gate_ladder";

    // ------------------------------------------------------------------------------------------------------------
    // Config (read once at startup / .reload config)

    struct GateCfg
    {
        bool enable = true;
        bool runWithoutPlayer = false;
        uint32 mapId = 0;
        float x = -9090.0f, y = 395.0f, z = 93.0f;
        std::unordered_set<uint32> ringAreas{12};
        float ringMin = 12.0f, ringMax = 40.0f, maxDz = 4.0f;
        uint32 ringPoints = 96;
        float slotSpacing = 14.0f; // min yards between the centres of two duels running at the same time
        bool givePvpTrinket = true;
        uint32 crowd = 40, pairs = 12, levelBand = 3, minLevel = 10;
        bool bandEnable = true, bandCapExact = true, bandOtherMaps = true;
        uint32 bandBelow = 2, bandAbove = 1;
        bool relevel = true;
        uint32 relevelMaxGap = 20, relevelPerHour = 40;
        float duelGap = 7.0f;
        uint32 restMinMs = 10000, restMaxMs = 30000, swapChance = 50;
        bool heal = true;
        uint32 acceptDelayMs = 1000, requestTimeoutMs = 15000, duelTimeoutMs = 120000, stallMs = 30000, maxFails = 2;
        float leash = 60.0f, leashDuel = 90.0f;
        bool rootSpectators = true, spectatorStay = true;
        bool emotes = true;
        uint32 emoteChance = 5;
        uint32 playerRestMinMs = 10000, playerRestMaxMs = 20000;
        uint32 playerAcceptWaitMs = 30000, playerDuelTimeoutMs = 300000;
        bool playerAutoAccept = true;
        bool challengePlayer = true;
        float challengeRange = 50.0f;
        uint32 challengeIdleMs = 20000, challengeChance = 10, challengeCooldownMs = 150000, challengeWaitMs = 60000;
        float activeRange = 400.0f;
        float activeMaxDz = 0.0f;      // BotTactics.Gate.ActiveMaxDz (0 = off)
        std::unordered_set<uint32> activeZones{12, 1519};
        uint32 factions = 1; // GATE_FACT_* bit mask of the recruited factions (BotTactics.Gate.Factions)
        // zones whose bots are recruited first (BotTactics.Gate.PreferZones); empty = no preference
        std::unordered_set<uint32> preferZones{12, 1519};
        uint32 tickMs = 1500, recruitPerTick = 3, cooldownMs = 300000, candidateRefreshMs = 10000;
        bool useBtPvp = true;
        bool autoCenter = false;       // BotTactics.Gate.AutoCenter: move the spot to the RingAreas ground near it
        float autoCenterRadius = 60.0f;
        bool pvpGear = false;         // BotTactics.Gate.PvpGear
        int32 pvpGearSeason = -1;      // BotTactics.Gate.PvpGearSeason: -1 = highest open season
        uint32 pvpGearPerTick = 1;     // bots geared per recruit tick (EquipSeason is a few ms of factory work)
        bool ladderPersist = true;
        int32 startRating = 1500;
        float k = 24.0f;
        bool announce = true, announcePlayer = true;
        uint32 streakMin = 3;
        int32 upsetGap = 150;
        uint32 announceCooldownMs = 20000;
        bool log = true;
        uint32 logPerMin = 40;
    } cfg;

    std::unordered_set<uint32> ParseIdList(std::string const& csv)
    {
        std::unordered_set<uint32> out;
        std::string cur;
        auto flush = [&]()
        {
            if (!cur.empty())
                out.insert(uint32(std::strtoul(cur.c_str(), nullptr, 10)));
            cur.clear();
        };
        for (char c : csv)
        {
            if (c >= '0' && c <= '9')
                cur.push_back(c);
            else
                flush();
        }
        flush();
        return out;
    }

    // ------------------------------------------------------------------------------------------------------------
    // Hooks (map threads) -> world thread

    enum class EvType : uint8
    {
        Request,
        End,
    };

    struct Ev
    {
        EvType type;
        ObjectGuid a; // Request: target, End: winner
        ObjectGuid b; // Request: challenger, End: loser
        int endType = -1;
    };

    std::mutex g_mx;
    std::vector<Ev> g_events;                // under g_mx
    std::unordered_set<uint64> g_crowdRaw;   // under g_mx: raw guids of crowd members
    std::atomic<bool> g_hooks{false};        // crowd not empty: hooks have something to look at

    // ------------------------------------------------------------------------------------------------------------
    // World-thread state

    enum class PSt
    {
        Setup, // walking to the duel slot
        Req,   // challenge cast, waiting for the duel to start
        On,    // countdown / duel running
        Rest,  // after the duel
        Prep,  // on the slot, rooted, self-buffing (DuelPrep) before the challenge is cast
    };

    char const* PStName(PSt s)
    {
        switch (s)
        {
            case PSt::Prep: return "preparing";
            case PSt::Setup: return "setup";
            case PSt::Req: return "challenged";
            case PSt::On: return "dueling";
            case PSt::Rest: return "resting";
        }
        return "?";
    }

    struct Pair
    {
        uint32 id = 0;
        ObjectGuid a; // challenger
        ObjectGuid b; // challenged
        PSt st = PSt::Setup;
        uint64 t = 0;      // state entered
        uint64 readyT = 0; // Setup: earliest start, Rest: end of rest
        uint64 walkT = 0;
        uint64 nudgeT = 0;
        int32 slot = -1;
        bool flipped = false;
        uint32 slotTries = 0;
        uint32 tpTries = 0;
        uint32 reqTries = 0;
        uint32 missing = 0;
        bool accepted = false;
    };

    struct Member
    {
        ObjectGuid guid;
        std::string name;
        uint8 level = 0;
        uint64 joinT = 0, lastDuel = 0, restUntil = 0, moveUntil = 0, graceUntil = 0, teleT = 0, tpSince = 0;
        uint32 pairId = 0;
        bool rooted = false;  // root applied by us
        bool stay = false;    // "stay" strategy added by us
        bool pvp = false;     // bt pvp override set by us
        uint32 fails = 0, combatTicks = 0, walkBacks = 0;
        // duel with a real player: the bot is out of the pairing logic
        bool reserved = false;
        bool pdByBot = false;
        bool pdStarted = false;
        bool pdAccepted = false;
        ObjectGuid pdReal;
        uint64 pdT = 0, pdCast = 0, pdGone = 0;
    };

    struct ChalState
    {
        uint64 since = 0;
        uint64 nextT = 0;
    };

    struct LadderEntry
    {
        uint32 wins = 0;
        uint32 losses = 0;
        int32 rating = 1500;
        uint32 streak = 0;
        uint32 bestStreak = 0;
        bool isPlayer = false;
        std::string name;
    };

    struct GateStats
    {
        uint32 joined = 0, challenges = 0, requests = 0, noRequest = 0, forcedAccepts = 0, started = 0, ended = 0;
        uint32 fled = 0, declined = 0, reqTimeouts = 0, duelTimeouts = 0, stalls = 0, swaps = 0, retries = 0;
        uint32 pReq = 0, pStart = 0, pNoAccept = 0, pWin = 0, pLoss = 0;
        uint32 cTry = 0, cReq = 0, cStart = 0, cFail = 0, cExpired = 0;
        uint32 announces = 0;
        uint32 relevels = 0, relevelFails = 0;
        std::map<std::string, uint32> drops;
    };

    struct GateState
    {
        bool cfgLoaded = false;
        bool ladderLoaded = false;
        bool enabled = true;       // runtime switch (.gate on|off), reset from config on reload
        bool challenge = true;     // runtime switch (.gate challenge on|off)
        bool noPlayer = false;     // runtime switch (.gate debug): run without a real player near
        bool active = false;
        std::string activeBy;
        uint64 inactiveSince = 0;
        uint64 now = 0;
        uint64 lastTick = 0;
        uint64 lastRealScan = 0;
        bool realScanned = false;
        uint64 lastCandScan = 0;
        uint64 lastStatsLog = 0;
        uint64 lastAnnounce = 0;
        uint64 logMinute = 0;
        uint32 logBudget = 0;
        std::vector<ObjectGuid> real;
        std::unordered_map<uint64, Member> crowd;
        std::map<uint32, Pair> pairs;
        uint32 nextPairId = 1;
        std::unordered_map<uint64, uint64> cool;
        std::vector<ObjectGuid> cands;      // band on: in-band bots only
        std::vector<ObjectGuid> raiseCands; // band on: bots just below the band (closest first), raised on recruit
        std::deque<uint64> relevelTimes;    // relevels in the last hour (Relevel.PerHour)
        // level band around the reference real player
        bool bandOn = false;
        uint8 bandLo = 0, bandHi = 0, bandRefLevel = 0;
        ObjectGuid refGuid;
        std::string refName;
        uint8 debugLevel = 0;               // .gate level <n>: band reference level without a player (0 = off)
        std::vector<Position> ring;
        std::vector<std::pair<uint32, uint32>> slots;
        bool gearLoaded = false;
        uint32 gearLeft = 0;                // PvpGear budget of this recruit tick
        bool gearStop = false;
        uint32 gearedNow = 0;               // bots geared since start
        std::unordered_map<uint32, uint8> gearDone; // guid low -> season worn (mirror of bt_gategear)
        bool ringProvisional = false;
        float spotZ = 93.0f;
        std::unordered_map<uint64, ChalState> chal;
        GateStats stats;
    } g;

    std::unordered_map<uint32, LadderEntry> g_ladder; // world thread; key = character guid counter

    // ------------------------------------------------------------------------------------------------------------
    // Helpers

    template <typename... Args>
    void GLog(Args&&... args)
    {
        LOG_INFO("module", "[GateDuels] {}", Acore::StringFormat(std::forward<Args>(args)...));
    }

    // Rate-limited log for the per-duel chatter.
    template <typename... Args>
    void BLog(Args&&... args)
    {
        if (!cfg.log)
            return;
        uint64 minute = g.now / 60000;
        if (minute != g.logMinute)
        {
            g.logMinute = minute;
            g.logBudget = cfg.logPerMin;
        }
        if (!g.logBudget)
            return;
        --g.logBudget;
        GLog(std::forward<Args>(args)...);
    }

    float DistSpot(WorldObject const* o)
    {
        return o->GetExactDist2d(cfg.x, cfg.y);
    }

    bool AreaAllowsDuels(uint32 areaId)
    {
        AreaTableEntry const* e = sAreaTableStore.LookupEntry(areaId);
        return !e || (e->flags & AREA_FLAG_ALLOW_DUELS); // same rule as Spell::EffectDuel
    }

    bool RingAreaOk(uint32 areaId)
    {
        if (cfg.ringAreas.empty())
            return AreaAllowsDuels(areaId);
        return cfg.ringAreas.count(areaId) && AreaAllowsDuels(areaId);
    }

    Player* FindP(ObjectGuid const& guid)
    {
        if (guid.IsEmpty())
            return nullptr;
        return ObjectAccessor::FindConnectedPlayer(guid);
    }

    bool InWorldOnMap(Player* p)
    {
        return p && p->IsInWorld() && !p->IsBeingTeleported() && p->GetMapId() == cfg.mapId;
    }

    // BotTactics.Gate.Factions: bit 1 = Alliance, bit 2 = Horde
    constexpr uint32 GATE_FACT_ALLIANCE = 1;
    constexpr uint32 GATE_FACT_HORDE = 2;

    bool FactionAllowed(Player* p)
    {
        return (cfg.factions & (p->GetTeamId() == TEAM_ALLIANCE ? GATE_FACT_ALLIANCE : GATE_FACT_HORDE)) != 0;
    }

    bool IsHuman(Player* p)
    {
        return p && p->GetSession() && (IsRealPlayer(p) || IsSelfBot(p));
    }

    void TopUp(Player* p, bool cooldowns)
    {
        p->SetFullHealth();
        p->SetPower(POWER_MANA, p->GetMaxPower(POWER_MANA));
        p->SetPower(POWER_ENERGY, p->GetMaxPower(POWER_ENERGY));
        if (cooldowns)
            p->RemoveAllSpellCooldown();
    }

    void DismountIfNeeded(Player* p)
    {
        if (p->IsMounted())
        {
            p->Dismount();
            p->RemoveAurasByType(SPELL_AURA_MOUNTED);
        }
    }

    bool DuelWith(Player* p, Player* other)
    {
        return p && other && p->duel && p->duel->Opponent == other;
    }

    std::string NameOf(uint32 low)
    {
        auto it = g_ladder.find(low);
        if (it != g_ladder.end() && !it->second.name.empty())
            return it->second.name;
        std::string name;
        if (sCharacterCache->GetCharacterNameByGuid(ObjectGuid::Create<HighGuid::Player>(low), name))
            return name;
        return "#" + std::to_string(low);
    }

    void CrowdSetAdd(ObjectGuid const& guid)
    {
        std::lock_guard<std::mutex> lock(g_mx);
        g_crowdRaw.insert(guid.GetRawValue());
        g_hooks = true;
    }

    void CrowdSetRemove(ObjectGuid const& guid)
    {
        std::lock_guard<std::mutex> lock(g_mx);
        g_crowdRaw.erase(guid.GetRawValue());
        g_hooks = !g_crowdRaw.empty();
    }

    void CrowdSetClear()
    {
        std::lock_guard<std::mutex> lock(g_mx);
        g_crowdRaw.clear();
        g_hooks = false;
    }

    // ------------------------------------------------------------------------------------------------------------
    // Ladder

    void PersistEntry(uint32 low, LadderEntry const& e)
    {
        if (!cfg.ladderPersist)
            return;
        CharacterDatabase.Execute(
            "REPLACE INTO `mod_bot_tactics_gate_ladder` (`guid`, `is_player`, `wins`, `losses`, `rating`, `streak`, "
            "`best_streak`, `updated_at`) VALUES ({}, {}, {}, {}, {}, {}, {}, NOW())",
            low, e.isPlayer ? 1 : 0, e.wins, e.losses, e.rating, e.streak, e.bestStreak);
    }

    LadderEntry& Entry(uint32 low, bool isPlayer, std::string const& name)
    {
        auto it = g_ladder.find(low);
        if (it == g_ladder.end())
        {
            LadderEntry e;
            e.rating = cfg.startRating;
            it = g_ladder.emplace(low, e).first;
        }
        it->second.isPlayer = isPlayer;
        if (!name.empty())
            it->second.name = name;
        return it->second;
    }

    void LoadLadder()
    {
        g.ladderLoaded = true;
        g_ladder.clear();
        if (!cfg.ladderPersist)
            return;
        // Safety net in case the module SQL was not applied (same definition as data/sql/db-characters/base).
        CharacterDatabase.DirectExecute(
            "CREATE TABLE IF NOT EXISTS `mod_bot_tactics_gate_ladder` ("
            "`guid` INT UNSIGNED NOT NULL, `is_player` TINYINT UNSIGNED NOT NULL DEFAULT 0, "
            "`wins` INT UNSIGNED NOT NULL DEFAULT 0, `losses` INT UNSIGNED NOT NULL DEFAULT 0, "
            "`rating` INT NOT NULL DEFAULT 1500, `streak` INT UNSIGNED NOT NULL DEFAULT 0, "
            "`best_streak` INT UNSIGNED NOT NULL DEFAULT 0, "
            "`updated_at` TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP, "
            "PRIMARY KEY (`guid`), KEY `idx_rating` (`rating`)) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4");
        QueryResult result = CharacterDatabase.Query(
            "SELECT `guid`, `is_player`, `wins`, `losses`, `rating`, `streak`, `best_streak` FROM `{}`", LADDER_TABLE);
        if (!result)
        {
            GLog("ladder: 0 entries loaded");
            return;
        }
        do
        {
            Field* f = result->Fetch();
            LadderEntry e;
            uint32 low = f[0].Get<uint32>();
            e.isPlayer = f[1].Get<uint8>() != 0;
            e.wins = f[2].Get<uint32>();
            e.losses = f[3].Get<uint32>();
            e.rating = f[4].Get<int32>();
            e.streak = f[5].Get<uint32>();
            e.bestStreak = f[6].Get<uint32>();
            g_ladder[low] = e;
        } while (result->NextRow());
        GLog("ladder: {} entries loaded", uint32(g_ladder.size()));
    }

    struct ResultInfo
    {
        int32 wOld = 0, lOld = 0, wNew = 0, lNew = 0;
        uint32 streak = 0;
    };

    // Elo: expected score of the winner E = 1 / (1 + 10^((Rl - Rw) / 400)), both move by K * (1 - E) (at least 1).
    ResultInfo ApplyResult(Player* winner, Player* loser)
    {
        uint32 wl = winner->GetGUID().GetCounter();
        uint32 ll = loser->GetGUID().GetCounter();
        LadderEntry& w = Entry(wl, IsHuman(winner), winner->GetName());
        LadderEntry& l = Entry(ll, IsHuman(loser), loser->GetName());
        ResultInfo r;
        r.wOld = w.rating;
        r.lOld = l.rating;
        double expected = 1.0 / (1.0 + std::pow(10.0, double(l.rating - w.rating) / 400.0));
        int32 delta = std::max<int32>(1, int32(std::lround(cfg.k * (1.0 - expected))));
        w.rating += delta;
        l.rating -= delta;
        ++w.wins;
        ++l.losses;
        ++w.streak;
        w.bestStreak = std::max(w.bestStreak, w.streak);
        l.streak = 0;
        r.wNew = w.rating;
        r.lNew = l.rating;
        r.streak = w.streak;
        PersistEntry(wl, w);
        PersistEntry(ll, l);
        return r;
    }

    // ------------------------------------------------------------------------------------------------------------
    // Ring of validated points around the spot

    void BuildSlots()
    {
        g.slots.clear();
        float lo = std::max(3.0f, cfg.duelGap - 2.0f);
        float hi = std::min(9.0f, cfg.duelGap + 1.5f); // duel spell range is 10 yd
        for (uint32 i = 0; i < g.ring.size(); ++i)
            for (uint32 j = i + 1; j < g.ring.size(); ++j)
            {
                float d = g.ring[i].GetExactDist2d(g.ring[j]);
                if (d >= lo && d <= hi)
                    g.slots.emplace_back(i, j);
            }
    }

    void ProvisionalRing()
    {
        g.ring.clear();
        float r = (cfg.ringMin + cfg.ringMax) / 2.0f;
        for (uint32 i = 0; i < 16; ++i)
        {
            float a = float(i) * PI_F / 8.0f;
            g.ring.emplace_back(cfg.x + r * std::cos(a), cfg.y + r * std::sin(a), cfg.z + 0.5f, 0.0f);
        }
        g.spotZ = cfg.z;
        g.ringProvisional = true;
        BuildSlots();
        GLog("ring: grid at the spot not loaded yet, using 16 unchecked points until it is");
    }

    // Area survey around the configured spot (AutoCenter / a failed ring): samples a 3 yd grid of radius
    // AutoCenterRadius whose ground is within 12 yd of the spot's z, logs the area ids found and where the RingAreas
    // ones lie (count, bounding box, centroid, z range). With apply (BotTactics.Gate.AutoCenter) the spot moves to that
    // centroid. Used to locate a small duel area (Dalaran, Circle of Wills) without verified coordinates.
    void SurveyAreas(Map* map, bool apply)
    {
        std::map<uint32, uint32> seen;
        uint32 n = 0, hit = 0;
        double sx = 0, sy = 0, sz = 0;
        float minX = 1e9f, maxX = -1e9f, minY = 1e9f, maxY = -1e9f, minZ = 1e9f, maxZ = -1e9f;
        float const r = cfg.autoCenterRadius;
        for (float dx = -r; dx <= r; dx += 3.0f)
            for (float dy = -r; dy <= r; dy += 3.0f)
            {
                float px = cfg.x + dx, py = cfg.y + dy;
                float pz = map->GetHeight(px, py, cfg.z + 5.0f, true, 30.0f);
                if (pz <= INVALID_HEIGHT || std::fabs(pz - cfg.z) > 12.0f)
                    continue;
                uint32 area = map->GetAreaId(PHASEMASK_NORMAL, px, py, pz);
                ++n;
                ++seen[area];
                if (!RingAreaOk(area))
                    continue;
                ++hit;
                sx += px;
                sy += py;
                sz += pz;
                minX = std::min(minX, px);
                maxX = std::max(maxX, px);
                minY = std::min(minY, py);
                maxY = std::max(maxY, py);
                minZ = std::min(minZ, pz);
                maxZ = std::max(maxZ, pz);
            }
        std::string areas;
        for (auto const& [id, c] : seen)
            areas += Acore::StringFormat("{}{}x{}", areas.empty() ? "" : ", ", id, c);
        GLog("survey: {} ground samples within {:.0f} yd of {:.1f},{:.1f},{:.1f}; areas seen: {}", n, r, cfg.x, cfg.y,
             cfg.z, areas.empty() ? "none" : areas);
        if (!hit)
        {
            GLog("survey: no sample is in a RingAreas area that allows duels - the spot is wrong or RingAreas is");
            return;
        }
        float cx = float(sx / hit), cy = float(sy / hit), cz = float(sz / hit);
        GLog("survey: {} samples in RingAreas, x {:.1f}..{:.1f} y {:.1f}..{:.1f} z {:.1f}..{:.1f}, centroid "
             "{:.1f},{:.1f},{:.1f}{}", hit, minX, maxX, minY, maxY, minZ, maxZ, cx, cy, cz,
             apply ? (hit >= 20 ? " -> spot moved there (AutoCenter)" : " (too few samples, spot kept)") : "");
        if (apply && hit >= 20)
        {
            cfg.x = cx;
            cfg.y = cy;
            cfg.z = cz;
        }
    }

    void BuildRing(Map* map)
    {
        g.ring.clear();
        g.ringProvisional = false;
        if (cfg.autoCenter && !cfg.ringAreas.empty())
            SurveyAreas(map, true);
        float sz = cfg.z;
        float h = map->GetHeight(cfg.x, cfg.y, cfg.z + 5.0f, true, 30.0f);
        if (h > INVALID_HEIGHT && std::fabs(h - cfg.z) < 10.0f)
            sz = h;
        g.spotZ = sz;
        uint32 rejH = 0, rejA = 0;
        for (uint32 n = 0; n < cfg.ringPoints * 10 && g.ring.size() < cfg.ringPoints; ++n)
        {
            float a = frand(0.0f, 2.0f * PI_F);
            // uniform over the annulus area (sqrt), so the outer part of a wide ring is not thinned out
            float r = std::sqrt(frand(cfg.ringMin * cfg.ringMin, cfg.ringMax * cfg.ringMax));
            float px = cfg.x + r * std::cos(a);
            float py = cfg.y + r * std::sin(a);
            float pz = map->GetHeight(px, py, sz + 5.0f, true, 30.0f);
            if (pz <= INVALID_HEIGHT || std::fabs(pz - sz) > cfg.maxDz)
            {
                ++rejH;
                continue;
            }
            if (!RingAreaOk(map->GetAreaId(PHASEMASK_NORMAL, px, py, pz)))
            {
                ++rejA;
                continue;
            }
            g.ring.emplace_back(px, py, pz + 0.3f, 0.0f);
        }
        uint32 valid = uint32(g.ring.size());
        if (valid < 8)
        {
            if (!cfg.autoCenter)
                SurveyAreas(map, false); // tell where the RingAreas ground really is
            // could not validate: fall back to unchecked points at the spot height (as the Lua did)
            float r = (cfg.ringMin + cfg.ringMax) / 2.0f;
            for (uint32 i = 0; i < 16; ++i)
            {
                float a = float(i) * PI_F / 8.0f;
                g.ring.emplace_back(cfg.x + r * std::cos(a), cfg.y + r * std::sin(a), sz + 0.5f, 0.0f);
            }
        }
        BuildSlots();
        GLog("ring: {} validated points of {} wanted, radius {:.0f}-{:.0f} yd (rejected height {}, area {}){}, spot "
            "z={:.2f} area={}, {} duel slots, slot spacing {:.0f} yd", valid, cfg.ringPoints, cfg.ringMin, cfg.ringMax,
            rejH, rejA, valid < 8 ? " -> using 16 unchecked fallback points" : "", sz,
            map->GetAreaId(PHASEMASK_NORMAL, cfg.x, cfg.y, sz), uint32(g.slots.size()), cfg.slotSpacing);
    }

    Position RingPoint()
    {
        return g.ring[urand(0, uint32(g.ring.size()) - 1)];
    }

    void EnsureRing(Player* anchor)
    {
        if (!g.ring.empty() && !g.ringProvisional)
            return;
        Map* map = (anchor && anchor->IsInWorld() && anchor->GetMapId() == cfg.mapId) ? anchor->GetMap() : nullptr;
        if (!map)
            for (auto const& [raw, m] : g.crowd)
            {
                Player* p = FindP(m.guid);
                if (InWorldOnMap(p))
                {
                    map = p->GetMap();
                    break;
                }
            }
        if (map && map->IsGridLoaded(cfg.x, cfg.y))
            BuildRing(map);
        else if (g.ring.empty())
            ProvisionalRing();
    }

    // ------------------------------------------------------------------------------------------------------------
    // Holding spectators in place (never duelists)

    void Hold(Member& m, Player* p, bool on)
    {
        PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
        if (on)
        {
            if (cfg.rootSpectators && !m.rooted && !p->HasUnitState(UNIT_STATE_ROOT))
            {
                p->StopMoving();
                p->SetControlled(true, UNIT_STATE_ROOT);
                m.rooted = true;
            }
            if (cfg.spectatorStay && ai)
            {
                // re-added when something (ResetStrategies, AcceptDuelAction ...) dropped it
                if (!ai->HasStrategy(STAY_STRATEGY, BOT_STATE_NON_COMBAT))
                {
                    ai->ChangeStrategy(std::string("+") + STAY_STRATEGY, BOT_STATE_NON_COMBAT);
                    m.stay = true;
                }
            }
            return;
        }
        if (m.rooted)
        {
            // keeps a real root aura (frost nova ...) in place; safe out of world (SendMoveRoot checks IsInWorld)
            p->SetControlled(false, UNIT_STATE_ROOT);
            m.rooted = false;
        }
        if (m.stay)
        {
            if (ai && ai->HasStrategy(STAY_STRATEGY, BOT_STATE_NON_COMBAT))
                ai->ChangeStrategy(std::string("-") + STAY_STRATEGY, BOT_STATE_NON_COMBAT);
            m.stay = false;
        }
    }

    void SetPvp(Member& m, bool on)
    {
        if (on && cfg.useBtPvp && !m.pvp)
        {
            BotTactics::SetPvpOverride(m.guid, sConfigMgr->GetOption<bool>("BotTactics.Brain.Melee", true) && sConfigMgr->GetOption<bool>("BotTactics.Gate.BrainMelee", true) ? 2 : 1); // 2 = melee specs too (override 1 = stage 1 only, even with Brain.Melee = 1)
            m.pvp = true;
        }
        else if (!on && m.pvp)
        {
            BotTactics::SetPvpOverride(m.guid, -1);
            m.pvp = false;
        }
    }

    // Undo everything we changed on the bot (it stays where it is; the playerbots AI takes over again).
    void Release(Member& m)
    {
        DuelPrep::End(m.guid, "released from the gate crowd");
        Player* p = FindP(m.guid);
        if (p)
        {
            Hold(m, p, false);
            // our pending challenge of a real player: withdraw it
            if (m.reserved && m.pdByBot && !m.pdStarted && p->duel && p->duel->State == DUEL_STATE_CHALLENGED)
                p->DuelComplete(DUEL_INTERRUPTED);
        }
        m.rooted = false;
        m.stay = false;
        SetPvp(m, false);
    }

    // ------------------------------------------------------------------------------------------------------------
    // Crowd membership

    Member* FindMember(ObjectGuid const& guid)
    {
        auto it = g.crowd.find(guid.GetRawValue());
        return it == g.crowd.end() ? nullptr : &it->second;
    }

    void Dissolve(uint32 pairId)
    {
        auto it = g.pairs.find(pairId);
        if (it == g.pairs.end())
            return;
        Pair pr = it->second;
        g.pairs.erase(it);
        Player* a = FindP(pr.a);
        Player* b = FindP(pr.b);
        DuelPrep::End(pr.a, "pair split");
        DuelPrep::End(pr.b, "pair split");
        // a request or duel of this pair still pending: end it, nobody tracks it any more
        if (DuelWith(a, b))
            a->DuelComplete(DUEL_INTERRUPTED);
        for (ObjectGuid const& gd : {pr.a, pr.b})
        {
            Member* m = FindMember(gd);
            if (!m || m->pairId != pairId)
                continue;
            m->pairId = 0;
            m->restUntil = std::max(m->restUntil, g.now + 4000);
            SetPvp(*m, false);
        }
    }

    void Drop(ObjectGuid guid, std::string const& reason, std::string const& detail = "", bool cooldown = true)
    {
        auto it = g.crowd.find(guid.GetRawValue());
        if (it == g.crowd.end())
            return;
        if (it->second.pairId)
            Dissolve(it->second.pairId);
        it = g.crowd.find(guid.GetRawValue());
        if (it == g.crowd.end())
            return;
        Member& m = it->second;
        Release(m);
        std::string name = m.name;
        g.crowd.erase(it);
        CrowdSetRemove(guid);
        if (PvpLoadout::Cfg().triggerGate)
            if (Player* lp = ObjectAccessor::FindPlayer(guid))
                if (PvpLoadout::Eligible(lp))
                    PvpLoadout::Track(lp, "gate release");  // PvE talents back once nothing else needs PvP
        if (cooldown)
            g.cool[guid.GetRawValue()] = g.now + cfg.cooldownMs;
        ++g.stats.drops[reason];
        BLog("drop {} ({}{}{})", name, reason, detail.empty() ? "" : ": ", detail);
    }

    void ReleaseAll(std::string const& reason)
    {
        std::vector<uint32> pairIds;
        for (auto const& [id, pr] : g.pairs)
            pairIds.push_back(id);
        for (uint32 id : pairIds)
            Dissolve(id);
        uint32 n = 0;
        for (auto& [raw, m] : g.crowd)
        {
            Release(m);
            ++n;
        }
        g.crowd.clear();
        g.pairs.clear();
        g.chal.clear();
        CrowdSetClear();
        {
            std::lock_guard<std::mutex> lock(g_mx);
            g_events.clear();
        }
        if (n)
            GLog("released {} bots ({})", n, reason);
    }

    void Reserve(Member& m, Player* bot, Player* rp, bool byBot)
    {
        if (m.pairId)
            Dissolve(m.pairId);
        Hold(m, bot, false);
        m.reserved = true;
        m.pdByBot = byBot;
        m.pdStarted = false;
        m.pdAccepted = false;
        m.pdReal = rp->GetGUID();
        m.pdT = g.now;
        m.pdCast = 0;
        m.pdGone = 0;
        m.moveUntil = 0;
    }

    void Unreserve(Member& m, std::string const& why)
    {
        ChalState& st = g.chal[m.pdReal.GetRawValue()];
        st.nextT = std::max(st.nextT, g.now + cfg.challengeCooldownMs);
        st.since = 0;
        DuelPrep::End(m.guid, "player duel over");
        m.reserved = false;
        m.pdStarted = false;
        m.restUntil = g.now + urand(cfg.playerRestMinMs, std::max(cfg.playerRestMinMs, cfg.playerRestMaxMs));
        m.graceUntil = g.now + 30000;
        m.lastDuel = g.now;
        SetPvp(m, false);
        BLog("player duel over for {} ({}), back to the crowd after a rest", m.name, why);
    }

    // otherMaps: also a bot on another open-world continent (band recruiting: a lvl 74 player's peers are mostly in
    // Northrend; Join's TeleportTo then is a far teleport, which the bot's own AI acknowledges).
    bool Eligible(Player* p, bool otherMaps = false)
    {
        if (!p || !p->GetSession())
            return false;
        if (otherMaps)
        {
            if (!p->IsInWorld() || p->IsBeingTeleported() || !p->GetMap() || p->GetMap()->Instanceable() ||
                p->InBattleground() || p->InBattlegroundQueue() || p->IsUsingLfg())
                return false;
        }
        else if (!InWorldOnMap(p))
            return false;
        uint64 raw = p->GetGUID().GetRawValue();
        if (g.crowd.count(raw))
            return false;
        auto cit = g.cool.find(raw);
        if (cit != g.cool.end() && cit->second > g.now)
            return false;
        PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
        if (!ai || IsSelfBot(p))
            return false;
        // random-bot accounts only: never the real player's own (alt) bots
        if (!sPlayerbotAIConfig.IsInRandomAccountList(p->GetSession()->GetAccountId()))
            return false;
        if (!FactionAllowed(p) || p->GetLevel() < cfg.minLevel)
            return false;
        if (!p->IsAlive() || p->GetGroup() || p->IsInCombat() || p->IsInFlight() || p->duel || p->GetVehicle() ||
            p->IsGameMaster())
            return false;
        // a bot with a master (a real player's), or owned by the bench / war-bands (pvp override set)
        if (ai->GetMaster() || BotTactics::GetPvpOverride(p->GetGUID()) >= 0 || BotTactics::DuelBenchFighter(p))
            return false;
        return true;
    }

    bool BandOtherMaps()
    {
        return g.bandOn && cfg.bandOtherMaps;
    }

    bool InBand(uint32 level)
    {
        return !g.bandOn || (level >= g.bandLo && level <= g.bandHi);
    }

    // Band on: a bot below the band that may be raised into it (Relevel.*).
    bool Raisable(uint32 level)
    {
        if (!g.bandOn || !cfg.relevel || level >= g.bandLo)
            return false;
        return !cfg.relevelMaxGap || g.bandLo - level <= cfg.relevelMaxGap;
    }

    void ScanCandidates()
    {
        g.lastCandScan = g.now;
        std::vector<std::pair<uint32, ObjectGuid>> found;
        std::vector<std::pair<uint32, ObjectGuid>> below;
        bool otherMaps = BandOtherMaps();
        for (auto const& [guid, p] : ObjectAccessor::GetPlayers())
        {
            if (!p || (!otherMaps && p->GetMapId() != cfg.mapId) || !Eligible(p, otherMaps))
                continue;
            uint32 zone = p->GetZoneId();
            // PreferZones (Elwynn / Stormwind by default) first, then the rest of the gate's map, then other continents
            uint32 pref = p->GetMapId() != cfg.mapId ? 2 : cfg.preferZones.count(zone) ? 0 : 1;
            uint32 lvl = p->GetLevel();
            if (InBand(lvl))
                found.emplace_back(pref * 1000000 + urand(0, 999999), p->GetGUID());
            else if (Raisable(lvl))
                below.emplace_back((g.bandLo - lvl) * 3000000 + pref * 1000000 + urand(0, 999999), p->GetGUID());
            // above the band: never (levels are not lowered)
        }
        auto byKey = [](auto const& l, auto const& r) { return l.first < r.first; };
        std::sort(found.begin(), found.end(), byKey);
        std::sort(below.begin(), below.end(), byKey);
        g.cands.clear();
        g.raiseCands.clear();
        for (auto const& [k, gd] : found)
        {
            if (g.cands.size() >= 80)
                break;
            g.cands.push_back(gd);
        }
        for (auto const& [k, gd] : below)
        {
            if (g.raiseCands.size() >= 40)
                break;
            g.raiseCands.push_back(gd);
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // PvpGear: a recruited bot is geared ONCE per season to the best PvP set of its class and spec (same
    // ArenaRosterGear::EquipSeason the arena ladder / benches use). Memory: bt_gategear (guid, season).

    // ArenaSeason value -> approximate item level of its set (SEASON_SAVAGE..SEASON_WRATHFUL)
    constexpr uint32 GATE_SEASON_ILVL[5] = {200, 213, 232, 245, 264};

    // BotTactics.Gate.PvpGearSeason, or the highest season ArenaRoster.GearSeason lists, never above the server's
    // gear ceiling (Playerbots.GearMaxItemLevel; 0 = none).
    uint8 PvpGearSeason()
    {
        uint32 season = 0;
        if (cfg.pvpGearSeason >= 0)
            season = std::min<uint32>(uint32(cfg.pvpGearSeason), 4);
        else
        {
            std::string const list = sConfigMgr->GetOption<std::string>("ArenaRoster.GearSeason", "0,1,3,4");
            std::string cur;
            for (size_t i = 0; i <= list.size(); ++i)
            {
                if (i < list.size() && list[i] >= '0' && list[i] <= '9')
                    cur.push_back(list[i]);
                else if (!cur.empty())
                {
                    uint32 const v = uint32(std::strtoul(cur.c_str(), nullptr, 10));
                    season = std::max<uint32>(season, std::min<uint32>(v, 4));
                    cur.clear();
                }
            }
        }
        uint32 const cap = PlayerbotFactory::GearMaxItemLevel();
        while (cap && season > 0 && GATE_SEASON_ILVL[season] > cap)
            --season;
        return uint8(season);
    }

    void LoadGearMemory()
    {
        g.gearLoaded = true;
        g.gearDone.clear();
        CharacterDatabase.DirectExecute(
            "CREATE TABLE IF NOT EXISTS `bt_gategear` (`guid` INT UNSIGNED NOT NULL, `season` TINYINT UNSIGNED NOT "
            "NULL, `at` DATETIME NOT NULL, PRIMARY KEY (`guid`)) ENGINE=InnoDB");
        if (QueryResult r = CharacterDatabase.Query("SELECT `guid`, `season` FROM `bt_gategear`"))
            do
            {
                Field* f = r->Fetch();
                g.gearDone[f[0].Get<uint32>()] = f[1].Get<uint8>();
            } while (r->NextRow());
        GLog("pvp gear: {} ({} bots remembered)", cfg.pvpGear ? "on" : "off", uint32(g.gearDone.size()));
    }

    // False = the bot needs gear but this tick's budget is spent (the caller leaves it for a later tick).
    bool EnsurePvpGear(Player* p)
    {
        if (!cfg.pvpGear || p->GetLevel() < 80)
            return true;
        uint8 const season = PvpGearSeason();
        auto it = g.gearDone.find(p->GetGUID().GetCounter());
        if (it != g.gearDone.end() && it->second >= season)
            return true;
        if (!g.gearLeft)
            return false;
        --g.gearLeft;
        uint32 const before = uint32(p->GetAverageItemLevel());
        uint8 const tab = uint8(AiFactory::GetPlayerSpecTab(p));
        bool const ok = ArenaRosterGear::EquipSeason(p, tab, ArenaSeason(season));
        GLog("pvp gear: {} (class {}, tab {}) season {} ilvl {} -> {}{}", p->GetName(), uint32(p->getClass()),
             uint32(tab), uint32(season), before, uint32(p->GetAverageItemLevel()), ok ? "" : " (set incomplete)");
        if (!ok)
            return true; // not remembered: tried again on the next recruit; joins anyway
        ++g.gearedNow;
        g.gearDone[p->GetGUID().GetCounter()] = season;
        CharacterDatabase.Execute("REPLACE INTO `bt_gategear` (`guid`, `season`, `at`) VALUES ({}, {}, NOW())",
                                  p->GetGUID().GetCounter(), uint32(season));
        return true;
    }

    bool Join(Player* p)
    {
        if (!EnsurePvpGear(p))
        {
            g.gearStop = true; // the recruit loops stop for this tick; the bot stays a candidate
            g.cands.push_back(p->GetGUID());
            return false;
        }
        DismountIfNeeded(p);
        if (cfg.givePvpTrinket)
            DuelPrep::EnsurePvpTrinket(p); // "bt break cc" uses it (Pvp/BtPvp.cpp FindPvpTrinket)
        float d = DistSpot(p);
        bool tele = false;
        if (p->GetMapId() != cfg.mapId || d > cfg.ringMax + 2.0f || !AreaAllowsDuels(p->GetAreaId()))
        {
            Position pt = RingPoint();
            float o = std::atan2(cfg.y - pt.GetPositionY(), cfg.x - pt.GetPositionX());
            if (!p->TeleportTo(cfg.mapId, pt.GetPositionX(), pt.GetPositionY(), pt.GetPositionZ(), o))
                return false;
            tele = true;
        }
        Member m;
        m.guid = p->GetGUID();
        m.name = p->GetName();
        m.level = p->GetLevel();
        m.joinT = g.now;
        m.restUntil = g.now + 4000;
        m.teleT = tele ? g.now : 0;
        g.crowd[m.guid.GetRawValue()] = m;
        CrowdSetAdd(m.guid);
        if (PvpLoadout::Cfg().triggerGate && PvpLoadout::Eligible(p))
            PvpLoadout::Track(p, "gate duel");  // PvP talents + glyphs while in the crowd (BotTactics.PvpLoadout.Trigger.Gate)
        ++g.stats.joined;
        BLog("join {} (lvl {}, {}, was {:.0f} yd away)", m.name, uint32(m.level),
             tele ? "teleported" : "already here", d);
        return true;
    }

    // Levels of idle crowd members without a level-matching partner, plus the real players' levels while the crowd
    // has fewer than 3 bots of that level (they may want to duel them).
    std::vector<uint8> SeekLevels()
    {
        std::vector<Member const*> idle;
        for (auto const& [raw, m] : g.crowd)
            if (!m.pairId && !m.reserved)
                idle.push_back(&m);
        std::vector<uint8> seek;
        for (Member const* a : idle)
        {
            bool found = false;
            for (Member const* b : idle)
                if (a != b && uint32(std::abs(int32(a->level) - int32(b->level))) <= cfg.levelBand)
                {
                    found = true;
                    break;
                }
            if (!found)
                seek.push_back(a->level);
        }
        for (ObjectGuid const& rg : g.real)
        {
            Player* rp = FindP(rg);
            if (!InWorldOnMap(rp))
                continue;
            uint32 n = 0;
            for (auto const& [raw, m] : g.crowd)
                if (uint32(std::abs(int32(m.level) - int32(rp->GetLevel()))) <= cfg.levelBand)
                    ++n;
            if (n < 3)
                seek.push_back(rp->GetLevel());
        }
        return seek;
    }

    // Band on and no in-band candidate left: raise one bot from just below the band into it and let it join
    // (one per tick: the empowerment is a few ms of PlayerbotFactory work; at most Relevel.PerHour).
    void RecruitRaised()
    {
        while (!g.relevelTimes.empty() && g.now - g.relevelTimes.front() >= 3600000)
            g.relevelTimes.pop_front();
        if (cfg.relevelPerHour && g.relevelTimes.size() >= cfg.relevelPerHour)
            return;
        while (!g.raiseCands.empty())
        {
            ObjectGuid gd = g.raiseCands.front();
            g.raiseCands.erase(g.raiseCands.begin());
            Player* p = FindP(gd);
            if (!p || !Eligible(p, BandOtherMaps()) || InBand(p->GetLevel()) || !Raisable(p->GetLevel()))
                continue;
            uint32 oldLevel = p->GetLevel();
            uint8 target = uint8(urand(g.bandLo, g.bandHi));
            std::string what = BotTactics::RaiseRandomBot(p, target);
            g.relevelTimes.push_back(g.now);
            if (!InBand(p->GetLevel()))
            {
                ++g.stats.relevelFails;
                GLog("relevel failed: {} (lvl {} -> {}, band {}-{})", p->GetName(), oldLevel, uint32(p->GetLevel()),
                     uint32(g.bandLo), uint32(g.bandHi));
                g.cool[gd.GetRawValue()] = g.now + cfg.cooldownMs;
                return;
            }
            ++g.stats.relevels;
            GLog("relevel for band {}-{} ({} lvl {}): {}", uint32(g.bandLo), uint32(g.bandHi), g.refName,
                 uint32(g.bandRefLevel), what);
            Join(p);
            return;
        }
    }

    void Recruit()
    {
        g.gearLeft = cfg.pvpGearPerTick;
        g.gearStop = false;
        if (g.crowd.size() >= cfg.crowd || g.ring.empty())
            return;
        if ((g.cands.empty() && g.now - g.lastCandScan >= 3000) || g.now - g.lastCandScan >= cfg.candidateRefreshMs)
            ScanCandidates();
        uint32 added = 0;
        if (g.bandOn)
        {
            // only bots in the band of the reference player; never a fill-up with other levels
            for (size_t i = 0; i < g.cands.size() && added < cfg.recruitPerTick && g.crowd.size() < cfg.crowd &&
                            !g.gearStop;)
            {
                Player* p = FindP(g.cands[i]);
                g.cands.erase(g.cands.begin() + i);
                if (!p || !Eligible(p, BandOtherMaps()) || !InBand(p->GetLevel()))
                    continue;
                if (Join(p))
                    ++added;
            }
            if (!added && g.cands.empty() && g.crowd.size() < cfg.crowd)
                RecruitRaised();
            return;
        }
        std::vector<uint8> seek = SeekLevels();
        auto take = [&](bool filtered)
        {
            for (size_t i = 0; i < g.cands.size() && added < cfg.recruitPerTick && g.crowd.size() < cfg.crowd &&
                            !g.gearStop;)
            {
                Player* p = FindP(g.cands[i]);
                if (!p || !Eligible(p))
                {
                    g.cands.erase(g.cands.begin() + i);
                    continue;
                }
                if (filtered)
                {
                    bool match = false;
                    for (uint8 l : seek)
                        if (uint32(std::abs(int32(p->GetLevel()) - int32(l))) <= cfg.levelBand)
                            match = true;
                    if (!match)
                    {
                        ++i;
                        continue;
                    }
                }
                g.cands.erase(g.cands.begin() + i);
                if (Join(p))
                    ++added;
            }
        };
        if (!seek.empty())
            take(true);
        take(false);
    }

    // ------------------------------------------------------------------------------------------------------------
    // Announcements

    // A spectator near `nearP` (not dueling, not in a player duel), or nullptr.
    Player* Spectator(Player* nearP)
    {
        std::vector<Player*> list;
        for (auto& [raw, m] : g.crowd)
        {
            if (m.reserved)
                continue;
            if (m.pairId)
            {
                auto pit = g.pairs.find(m.pairId);
                if (pit != g.pairs.end() && pit->second.st != PSt::Rest)
                    continue;
            }
            Player* p = FindP(m.guid);
            if (InWorldOnMap(p) && p->IsAlive() && p != nearP && !p->duel && p->GetExactDist2d(nearP) < 30.0f)
                list.push_back(p);
        }
        if (list.empty())
            return nullptr;
        return list[urand(0, uint32(list.size()) - 1)];
    }

    void Say(Player* speaker, std::string const& text)
    {
        if (!speaker || !speaker->IsInWorld())
            return;
        speaker->Say(text, LANG_UNIVERSAL);
        ++g.stats.announces;
    }

    // Bot vs bot result. Rate-limited.
    void AnnounceBotResult(Player* w, Player* l, ResultInfo const& r)
    {
        if (!cfg.announce || g.now - g.lastAnnounce < cfg.announceCooldownMs)
            return;
        bool upset = r.lOld - r.wOld >= cfg.upsetGap;
        bool streak = r.streak >= cfg.streakMin;
        if (!upset && !streak)
            return;
        Player* spec = Spectator(w);
        bool fromWinner = !spec || urand(0, 1) == 0;
        std::string text;
        if (upset)
        {
            if (fromWinner)
            {
                static char const* const lines[] = {"Didn't see that coming, did you, {}?",
                                                    "Rating is just a number, {}!",
                                                    "Who's the favourite now, {}?"};
                text = Acore::StringFormat(lines[urand(0, 2)], l->GetName());
            }
            else
                text = Acore::StringFormat("What an upset! {} ({}) just beat {} ({})!", w->GetName(), r.wOld,
                                           l->GetName(), r.lOld);
        }
        else
        {
            if (fromWinner)
            {
                static char const* const lines[] = {"{} in a row! Who's next?", "That's {} straight. Anyone else?",
                                                    "{} wins in a row and I'm just warming up!"};
                text = Acore::StringFormat(lines[urand(0, 2)], r.streak);
            }
            else
                text = Acore::StringFormat("{} has won {} duels in a row!", w->GetName(), r.streak);
        }
        Say(fromWinner ? w : spec, text);
        g.lastAnnounce = g.now;
    }

    // Real player vs crowd bot result (not subject to the global cooldown: rare and the player wants to see it).
    void AnnouncePlayerResult(Player* w, Player* l, bool playerWon, ResultInfo const& r)
    {
        if (!cfg.announce || !cfg.announcePlayer)
            return;
        Player* bot = playerWon ? l : w;
        Player* human = playerWon ? w : l;
        Player* spec = Spectator(bot);
        bool fromBot = !spec || urand(0, 1) == 0;
        std::string text;
        if (playerWon)
            text = fromBot ? Acore::StringFormat("Good fight, {}. You got me.", human->GetName())
                           : (r.lOld - r.wOld >= cfg.upsetGap
                                  ? Acore::StringFormat("{} took down {} ({} rated)! Well fought!", human->GetName(),
                                                        bot->GetName(), r.lOld)
                                  : Acore::StringFormat("{} beat {}! Well fought!", human->GetName(), bot->GetName()));
        else
            text = fromBot ? Acore::StringFormat("Better luck next time, {}!", human->GetName())
                           : Acore::StringFormat("{} beat {}! Who's next?", bot->GetName(), human->GetName());
        Say(fromBot ? bot : spec, text);
        if (!playerWon && r.streak >= cfg.streakMin)
            Say(bot, Acore::StringFormat("{} in a row now!", r.streak));
    }

    // ------------------------------------------------------------------------------------------------------------
    // Events from the hooks

    void OnDuelResult(Pair& pr, ObjectGuid winner, ObjectGuid loser, int type)
    {
        Player* w = FindP(winner);
        Player* l = FindP(loser);
        ++g.stats.ended;
        if (type == int(DUEL_FLED))
            ++g.stats.fled;
        for (ObjectGuid const& gd : {pr.a, pr.b})
            if (Member* m = FindMember(gd))
            {
                m->lastDuel = g.now;
                m->graceUntil = g.now + 30000; // duels drift (kiting, run-aways): time to walk back
                m->fails = 0;
            }
        pr.st = PSt::Rest;
        pr.t = g.now;
        pr.readyT = g.now + urand(cfg.restMinMs, std::max(cfg.restMinMs, cfg.restMaxMs));
        if (cfg.heal)
            for (Player* p : {w, l})
                if (p && p->IsAlive())
                    TopUp(p, false);
        if (!w || !l || (type != int(DUEL_WON) && type != int(DUEL_FLED)))
            return;
        ResultInfo r = ApplyResult(w, l);
        BLog("duel end: {} ({} -> {}) {} {} ({} -> {}), streak {}", w->GetName(), r.wOld, r.wNew,
             type == int(DUEL_FLED) ? "won (opponent fled) vs" : "beat", l->GetName(), r.lOld, r.lNew, r.streak);
        AnnounceBotResult(w, l, r);
    }

    void OnPlayerDuelResult(Member& m, ObjectGuid winner, ObjectGuid loser, int type)
    {
        Player* w = FindP(winner);
        Player* l = FindP(loser);
        bool finished = type == int(DUEL_WON) || type == int(DUEL_FLED);
        if (!m.pdStarted && !finished)
        {
            if (m.pdByBot)
                ++g.stats.cFail;
            else
                ++g.stats.pNoAccept;
            Unreserve(m, "request declined / cancelled");
            return;
        }
        if (finished && w && l)
        {
            bool playerWon = w->GetGUID() == m.pdReal;
            if (playerWon)
                ++g.stats.pWin;
            else
                ++g.stats.pLoss;
            ResultInfo r = ApplyResult(w, l);
            GLog("PLAYER DUEL END: {} ({} -> {}) {} {} ({} -> {})", w->GetName(), r.wOld, r.wNew,
                type == int(DUEL_FLED) ? "won (opponent fled) vs" : "beat", l->GetName(), r.lOld, r.lNew);
            AnnouncePlayerResult(w, l, playerWon, r);
        }
        if (cfg.heal)
            if (Player* bot = FindP(m.guid))
                if (bot->IsAlive())
                    TopUp(bot, false);
        Unreserve(m, finished ? "finished" : "interrupted");
    }

    void DrainEvents()
    {
        std::vector<Ev> evs;
        {
            std::lock_guard<std::mutex> lock(g_mx);
            evs.swap(g_events);
        }
        for (Ev const& ev : evs)
        {
            if (ev.type == EvType::Request)
            {
                // a real player challenged a crowd bot: hand it over to the normal AI for this duel
                Member* m = FindMember(ev.a);
                if (!m || m->reserved || FindMember(ev.b))
                    continue;
                Player* bot = FindP(ev.a);
                Player* rp = FindP(ev.b);
                if (!bot || !IsHuman(rp) || !DuelWith(bot, rp))
                    continue;
                Reserve(*m, bot, rp, false);
                ++g.stats.pReq;
                GLog("real player {} ({}) challenged crowd bot {} ({})", rp->GetName(), uint32(rp->GetLevel()), m->name,
                    uint32(bot->GetLevel()));
                continue;
            }
            // End
            Member* mw = FindMember(ev.a);
            Member* ml = FindMember(ev.b);
            if (mw && ml && mw->pairId && mw->pairId == ml->pairId)
            {
                auto pit = g.pairs.find(mw->pairId);
                if (pit == g.pairs.end())
                    continue;
                Pair& pr = pit->second;
                bool finished = ev.endType == int(DUEL_WON) || ev.endType == int(DUEL_FLED);
                if (pr.st == PSt::On || (pr.st == PSt::Req && finished))
                {
                    if (pr.st == PSt::Req)
                        ++g.stats.started;
                    OnDuelResult(pr, ev.a, ev.b, ev.endType);
                }
                // Req + interrupted (declined / cancelled) is handled by the poll in StepPair
                continue;
            }
            for (Member* m : {mw, ml})
            {
                if (!m || !m->reserved)
                    continue;
                ObjectGuid other = (m == mw) ? ev.b : ev.a;
                if (other == m->pdReal)
                {
                    OnPlayerDuelResult(*m, ev.a, ev.b, ev.endType);
                    break;
                }
            }
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Validation (every tick)

    bool PairBusy(Member const& m)
    {
        if (!m.pairId)
            return false;
        auto it = g.pairs.find(m.pairId);
        return it != g.pairs.end() && it->second.st != PSt::Rest;
    }

    bool PostDuel(Member const& m)
    {
        if (!m.pairId)
            return false;
        auto it = g.pairs.find(m.pairId);
        return it != g.pairs.end() && it->second.st == PSt::Rest && g.now - it->second.t <= 12000;
    }

    void Validate()
    {
        std::vector<ObjectGuid> guids;
        guids.reserve(g.crowd.size());
        for (auto const& [raw, m] : g.crowd)
            guids.push_back(m.guid);
        for (ObjectGuid const& gd : guids)
        {
            Member* m = FindMember(gd);
            if (!m)
                continue;
            Player* p = FindP(gd);
            std::string reason;
            std::string detail;
            if (!p)
                reason = "gone";
            else if (p->IsBeingTeleported() || !p->IsInWorld())
            {
                if (!m->tpSince)
                    m->tpSince = g.now;
                if (g.now - m->tpSince >= 3000 && p->IsBeingTeleportedNear())
                    if (PlayerbotAI* ai = GET_PLAYERBOT_AI(p))
                        ai->HandleTeleportAck(); // safety net, as in the bench
                if (g.now - m->tpSince > 30000)
                    reason = "stuck teleporting";
                else
                    continue;
            }
            else
                m->tpSince = 0;

            if (reason.empty())
            {
                if (p->GetMapId() != cfg.mapId)
                    reason = "left map";
                else if (p->GetGroup())
                    reason = "grouped";
                else if (m->reserved)
                {
                    // dueling / challenged by a real player: no leash, no combat check, no hold
                }
                else if (!p->IsAlive())
                    reason = "died";
                else
                {
                    bool duelish = PairBusy(*m) || p->duel || g.now < m->graceUntil;
                    float leash = duelish ? cfg.leashDuel : cfg.leash;
                    float ds = DistSpot(p);
                    if (g.now - m->joinT >= 8000 && ds > leash)
                    {
                        reason = "wandered off";
                        detail = Acore::StringFormat("{:.0f} yd, {}", ds, m->pairId ? "duelist" : "spectator");
                    }
                    else if (p->IsInCombat() && !p->duel && !PairBusy(*m) && !PostDuel(*m))
                    {
                        if (++m->combatTicks >= 3)
                            reason = "combat";
                    }
                    else
                        m->combatTicks = 0;
                }
            }
            if (reason.empty() && !InBand(p->GetLevel()) && !m->reserved && !PairBusy(*m) && !p->duel)
            {
                // the reference player levelled or changed: idle members outside the new band leave (no cooldown:
                // a bot below the band may come back raised)
                Drop(gd, "off level band",
                     Acore::StringFormat("lvl {}, band {}-{}", uint32(p->GetLevel()), uint32(g.bandLo),
                                         uint32(g.bandHi)),
                     false);
                continue;
            }
            if (!reason.empty())
            {
                Drop(gd, reason, detail);
                continue;
            }
            m->level = p->GetLevel();
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Pairs

    int32 RatingOf(Member const& m)
    {
        auto it = g_ladder.find(m.guid.GetCounter());
        return it == g_ladder.end() ? cfg.startRating : it->second.rating;
    }

    Position SlotCentre(int32 slot)
    {
        auto const& s = g.slots[slot];
        Position const& p1 = g.ring[s.first];
        Position const& p2 = g.ring[s.second];
        return Position((p1.GetPositionX() + p2.GetPositionX()) / 2.0f, (p1.GetPositionY() + p2.GetPositionY()) / 2.0f,
                        p1.GetPositionZ(), 0.0f);
    }

    // A random duel slot whose centre is at least SlotSpacing yd from every other pair's slot (so duels do not
    // run into each other); if none qualifies, the slot farthest from the others.
    int32 PickSlot(uint32 pairId)
    {
        std::vector<Position> used;
        for (auto const& [id, other] : g.pairs)
            if (id != pairId && other.slot >= 0 && uint32(other.slot) < g.slots.size() && other.st != PSt::Rest)
                used.push_back(SlotCentre(other.slot));
        uint32 n = uint32(g.slots.size());
        int32 best = int32(urand(0, n - 1));
        float bestD = -1.0f;
        for (uint32 tries = 0; tries < std::min<uint32>(n, 40); ++tries)
        {
            int32 cand = int32(urand(0, n - 1));
            Position c = SlotCentre(cand);
            float d = 1e9f;
            for (Position const& u : used)
                d = std::min(d, c.GetExactDist2d(u));
            if (d >= cfg.slotSpacing)
                return cand;
            if (d > bestD)
            {
                bestD = d;
                best = cand;
            }
        }
        return best;
    }

    void PairFailed(Pair& pr, std::string const& why)
    {
        ++pr.reqTries;
        uint32 id = pr.id;
        DuelPrep::End(pr.a, "challenge failed");
        DuelPrep::End(pr.b, "challenge failed");
        if (pr.reqTries < 2)
        {
            // retry once from a fresh slot
            ++g.stats.retries;
            pr.st = PSt::Setup;
            pr.t = g.now;
            pr.readyT = g.now + 1500;
            pr.slot = -1;
            pr.walkT = 0;
            pr.tpTries = 0;
            pr.accepted = false;
            BLog("challenge {} -> {} failed ({}), retrying", NameOf(pr.a.GetCounter()), NameOf(pr.b.GetCounter()), why);
            return;
        }
        BLog("challenge {} -> {} failed again ({}), re-pairing", NameOf(pr.a.GetCounter()), NameOf(pr.b.GetCounter()),
             why);
        ObjectGuid ga = pr.a, gb = pr.b;
        Dissolve(id);
        for (ObjectGuid const& gd : {ga, gb})
            if (Member* m = FindMember(gd))
                if (++m->fails >= cfg.maxFails)
                    Drop(gd, "cannot duel");
    }

    void StartChallenge(Pair& pr, Member& ma, Member& mb, Player* a, Player* b)
    {
        // a stale request of one of them (cast elsewhere, or by a bot we do not track) blocks Spell::EffectDuel
        for (Player* p : {a, b})
            if (p->duel && p->duel->State == DUEL_STATE_CHALLENGED)
                p->DuelComplete(DUEL_INTERRUPTED);
        if (a->duel || b->duel)
        {
            PairFailed(pr, "already in a duel");
            return;
        }
        DismountIfNeeded(a);
        DismountIfNeeded(b);
        if (cfg.heal)
        {
            TopUp(a, true);
            TopUp(b, true);
        }
        Hold(ma, a, false); // duelists are never held
        Hold(mb, b, false);
        a->SetFacingToObject(b);
        b->SetFacingToObject(a);
        SetPvp(ma, true);
        SetPvp(mb, true);
        ++g.stats.challenges;
        SpellCastResult res = a->CastSpell(b, SPELL_DUEL, true);
        pr.st = PSt::Req;
        pr.t = g.now;
        pr.accepted = false;
        if (!DuelWith(a, b))
        {
            ++g.stats.noRequest;
            PairFailed(pr, Acore::StringFormat("no request, cast result {}, dist {:.1f}, areas {}/{}", uint32(res),
                                               a->GetExactDist2d(b), a->GetAreaId(), b->GetAreaId()));
            return;
        }
        ++g.stats.requests;
        BLog("challenge {} (lvl {}, rating {}) -> {} (lvl {}, rating {})", ma.name, uint32(a->GetLevel()), RatingOf(ma),
             mb.name, uint32(b->GetLevel()), RatingOf(mb));
    }

    void StepSetup(Pair& pr, Member& ma, Member& mb, Player* a, Player* b)
    {
        if (g.now < pr.readyT)
            return;
        if (g.now - pr.t > 60000)
        {
            Dissolve(pr.id);
            return;
        }
        if (a->IsInCombat() || b->IsInCombat() || a->IsBeingTeleported() || b->IsBeingTeleported())
            return;
        if (pr.slot < 0)
        {
            if (!g.slots.empty())
            {
                pr.slot = PickSlot(pr.id);
                pr.flipped = urand(0, 1) == 1;
            }
            pr.walkT = 0;
            pr.tpTries = 0;
        }
        Position sa, sb;
        if (pr.slot >= 0 && uint32(pr.slot) < g.slots.size())
        {
            auto const& s = g.slots[pr.slot];
            sa = g.ring[pr.flipped ? s.second : s.first];
            sb = g.ring[pr.flipped ? s.first : s.second];
        }
        else
        {
            // no slots: a ring point and a point DuelGap yd towards the spot
            sa = g.ring[uint32(pr.id) % g.ring.size()];
            float ang = std::atan2(cfg.y - sa.GetPositionY(), cfg.x - sa.GetPositionX());
            sb.Relocate(sa.GetPositionX() + cfg.duelGap * std::cos(ang),
                        sa.GetPositionY() + cfg.duelGap * std::sin(ang), sa.GetPositionZ());
        }
        bool atA = a->GetExactDist2d(sa.GetPositionX(), sa.GetPositionY()) <= 2.5f;
        bool atB = b->GetExactDist2d(sb.GetPositionX(), sb.GetPositionY()) <= 2.5f;
        if (!atA || !atB)
        {
            if (!pr.walkT)
            {
                pr.walkT = g.now;
                if (!atA)
                {
                    Hold(ma, a, false);
                    ma.moveUntil = g.now + 6000;
                    a->GetMotionMaster()->MovePoint(0, sa.GetPositionX(), sa.GetPositionY(), sa.GetPositionZ());
                }
                if (!atB)
                {
                    Hold(mb, b, false);
                    mb.moveUntil = g.now + 6000;
                    b->GetMotionMaster()->MovePoint(0, sb.GetPositionX(), sb.GetPositionY(), sb.GetPositionZ());
                }
            }
            else if (g.now - pr.walkT >= 4000)
            {
                // not there (the AI steers them elsewhere): teleport to the slot
                if (++pr.tpTries > 3)
                {
                    Dissolve(pr.id);
                    return;
                }
                if (!atA)
                {
                    a->TeleportTo(cfg.mapId, sa.GetPositionX(), sa.GetPositionY(), sa.GetPositionZ(), sa.GetAngle(&sb));
                    ma.teleT = g.now;
                    ma.moveUntil = 0;
                }
                if (!atB)
                {
                    b->TeleportTo(cfg.mapId, sb.GetPositionX(), sb.GetPositionY(), sb.GetPositionZ(), sb.GetAngle(&sa));
                    mb.teleT = g.now;
                    mb.moveUntil = 0;
                }
                pr.walkT = g.now;
            }
            return;
        }
        if (!AreaAllowsDuels(a->GetAreaId()) || !AreaAllowsDuels(b->GetAreaId()))
        {
            BLog("slot rejected for {}/{}: areas {}/{}", ma.name, mb.name, a->GetAreaId(), b->GetAreaId());
            pr.slot = -1;
            if (++pr.slotTries >= 3)
                Dissolve(pr.id);
            return;
        }
        if (!DuelPrep::Enabled())
        {
            StartChallenge(pr, ma, mb, a, b);
            return;
        }
        // both on their slot: dismount, face each other, prep (DuelPrep roots them and freezes their AI, so
        // nobody mounts up / wanders off / starts eating), the challenge only follows when both are ready
        DismountIfNeeded(a);
        DismountIfNeeded(b);
        Hold(ma, a, false);
        Hold(mb, b, false);
        if (cfg.heal)
        {
            TopUp(a, false);
            TopUp(b, false);
        }
        a->SetFacingToObject(b);
        b->SetFacingToObject(a);
        DuelPrep::Begin(a, b, DuelPrep::Kind::Gate);
        DuelPrep::Begin(b, a, DuelPrep::Kind::Gate);
        pr.st = PSt::Prep;
        pr.t = g.now;
    }

    void StepPrep(Pair& pr, Member& ma, Member& mb, Player* a, Player* b)
    {
        if (a->IsInCombat() || b->IsInCombat() || a->duel || b->duel)
        {
            BLog("prep {} / {} aborted ({})", ma.name, mb.name,
                 a->duel || b->duel ? "one of them got another duel" : "combat");
            Dissolve(pr.id);
            return;
        }
        bool ready = DuelPrep::EarlyDone(a->GetGUID()) && DuelPrep::EarlyDone(b->GetGUID());
        if (!ready && g.now - pr.t < DuelPrep::MaxPrepMs())
            return;
        float gap = a->GetExactDist2d(b);
        if (gap > 9.5f || gap < 2.0f)
        {
            // not where they should be (knocked / pulled away): walk to a fresh slot
            BLog("prep {} / {}: gap {:.1f} yd, back to the slots", ma.name, mb.name, gap);
            DuelPrep::End(pr.a, "bad gap");
            DuelPrep::End(pr.b, "bad gap");
            pr.st = PSt::Setup;
            pr.t = g.now;
            pr.readyT = g.now;
            pr.slot = -1;
            pr.walkT = 0;
            if (++pr.slotTries >= 3)
                Dissolve(pr.id);
            return;
        }
        // the prep sessions stay: they keep both rooted / dismounted through the countdown and cast the
        // "late:" entries (PW:Shield, Stealth ...) then; the root is lifted when the duel starts
        StartChallenge(pr, ma, mb, a, b);
    }

    void StepReq(Pair& pr, Player* a, Player* b)
    {
        if (!DuelWith(a, b) || !b->duel)
        {
            ++g.stats.declined;
            PairFailed(pr, "request vanished (declined / cancelled)");
            return;
        }
        DuelState st = b->duel->State;
        if (st == DUEL_STATE_COUNTDOWN || st == DUEL_STATE_IN_PROGRESS)
        {
            ++g.stats.started;
            pr.st = PSt::On;
            pr.t = g.now;
            pr.nudgeT = g.now + 6000;
            pr.missing = 0;
            BLog("DUEL START {} vs {}{}", NameOf(pr.a.GetCounter()), NameOf(pr.b.GetCounter()),
                 pr.accepted ? " (accept forced)" : "");
            return;
        }
        if (st != DUEL_STATE_CHALLENGED)
            return;
        if (g.now - pr.t > cfg.requestTimeoutMs)
        {
            ++g.stats.reqTimeouts;
            a->DuelComplete(DUEL_INTERRUPTED);
            PairFailed(pr, "not accepted in time");
            return;
        }
        if (g.now - pr.t >= cfg.acceptDelayMs)
        {
            // accept on the challenged bot's behalf (same packet AcceptDuelAction sends)
            ObjectGuid flag = b->GetGuidValue(PLAYER_DUEL_ARBITER);
            if (!flag.IsEmpty() && b->GetSession())
            {
                WorldPacket packet(CMSG_DUEL_ACCEPTED, 8);
                packet << flag;
                b->GetSession()->HandleDuelAcceptedOpcode(packet);
                if (!pr.accepted)
                    ++g.stats.forcedAccepts;
                pr.accepted = true;
            }
        }
    }

    void StepOn(Pair& pr, Player* a, Player* b)
    {
        if (!DuelWith(a, b))
        {
            // the end event normally moves the pair to Rest first; this is the safety net
            if (++pr.missing >= 3)
            {
                pr.st = PSt::Rest;
                pr.t = g.now;
                pr.readyT = g.now + urand(cfg.restMinMs, std::max(cfg.restMinMs, cfg.restMaxMs));
            }
            return;
        }
        uint64 dur = g.now - pr.t;
        bool running = a->duel->State == DUEL_STATE_IN_PROGRESS;
        char const* stop = nullptr;
        if (dur > cfg.duelTimeoutMs)
        {
            ++g.stats.duelTimeouts;
            stop = "timeout";
        }
        else if (running && cfg.stallMs && dur > cfg.stallMs && !a->IsInCombat() && !b->IsInCombat())
        {
            ++g.stats.stalls;
            stop = "stalled (nobody fighting)";
        }
        if (stop)
        {
            BLog("duel {} vs {} ended by us: {} after {}s", NameOf(pr.a.GetCounter()), NameOf(pr.b.GetCounter()), stop,
                 uint32(dur / 1000));
            pr.st = PSt::Rest; // before DuelComplete: the INTERRUPTED end event is then ignored
            pr.t = g.now;
            pr.readyT = g.now + urand(cfg.restMinMs, std::max(cfg.restMinMs, cfg.restMaxMs));
            a->DuelComplete(DUEL_INTERRUPTED);
            for (ObjectGuid const& gd : {pr.a, pr.b})
                if (Member* m = FindMember(gd))
                {
                    m->lastDuel = g.now;
                    m->graceUntil = g.now + 30000;
                }
            if (cfg.heal)
            {
                TopUp(a, false);
                TopUp(b, false);
            }
            return;
        }
        // nudge a fighter that does not engage (the AI's own "attack duel opponent" action)
        if (running && g.now >= pr.nudgeT)
        {
            pr.nudgeT = g.now + 4000;
            for (Player* p : {a, b})
                if (!p->IsInCombat())
                    if (PlayerbotAI* ai = GET_PLAYERBOT_AI(p))
                        ai->DoSpecificAction("attack duel opponent", Event(), true);
        }
    }

    void StepRest(Pair& pr)
    {
        if (g.now < pr.readyT)
            return;
        uint32 spectators = 0;
        for (auto const& [raw, m] : g.crowd)
            if (!m.pairId && !m.reserved && m.restUntil <= g.now)
                ++spectators;
        if (spectators > 0 && urand(1, 100) <= cfg.swapChance)
        {
            ++g.stats.swaps;
            Dissolve(pr.id);
            return;
        }
        pr.st = PSt::Setup;
        pr.t = g.now;
        pr.readyT = g.now;
        pr.slot = -1;
        pr.walkT = 0;
        pr.slotTries = 0;
        pr.tpTries = 0;
        pr.reqTries = 0;
        pr.accepted = false;
        std::swap(pr.a, pr.b); // alternate the challenger
    }

    void StepPairs()
    {
        std::vector<uint32> ids;
        for (auto const& [id, pr] : g.pairs)
            ids.push_back(id);
        for (uint32 id : ids)
        {
            auto it = g.pairs.find(id);
            if (it == g.pairs.end())
                continue;
            Pair& pr = it->second;
            Member* ma = FindMember(pr.a);
            Member* mb = FindMember(pr.b);
            Player* a = FindP(pr.a);
            Player* b = FindP(pr.b);
            if (!ma || !mb || !InWorldOnMap(a) || !InWorldOnMap(b))
            {
                // teleporting: wait (Validate drops stuck ones); otherwise the pair is broken
                if (ma && mb && a && b && (a->IsBeingTeleported() || b->IsBeingTeleported()))
                    continue;
                Dissolve(id);
                continue;
            }
            switch (pr.st)
            {
                case PSt::Setup: StepSetup(pr, *ma, *mb, a, b); break;
                case PSt::Prep: StepPrep(pr, *ma, *mb, a, b); break;
                case PSt::Req: StepReq(pr, a, b); break;
                case PSt::On: StepOn(pr, a, b); break;
                case PSt::Rest: StepRest(pr); break;
            }
        }
    }

    void FormPairs()
    {
        if (g.pairs.size() >= cfg.pairs)
            return;
        std::vector<Member*> idle;
        for (auto& [raw, m] : g.crowd)
        {
            if (m.pairId || m.reserved || m.restUntil > g.now || g.now - m.joinT < 4000)
                continue;
            Player* p = FindP(m.guid);
            if (!InWorldOnMap(p) || p->IsInCombat() || p->duel || !p->IsAlive())
                continue;
            idle.push_back(&m);
        }
        std::sort(idle.begin(), idle.end(), [](Member const* l, Member const* r)
        {
            if (l->lastDuel != r->lastDuel)
                return l->lastDuel < r->lastDuel;
            return l->guid.GetCounter() < r->guid.GetCounter();
        });
        std::unordered_set<uint64> used;
        for (size_t i = 0; i < idle.size() && g.pairs.size() < cfg.pairs; ++i)
        {
            Member* x = idle[i];
            if (used.count(x->guid.GetRawValue()))
                continue;
            Member* best = nullptr;
            int32 bestScore = 0;
            int32 rx = RatingOf(*x);
            for (size_t j = i + 1; j < idle.size(); ++j)
            {
                Member* y = idle[j];
                if (used.count(y->guid.GetRawValue()) ||
                    uint32(std::abs(int32(x->level) - int32(y->level))) > cfg.levelBand)
                    continue;
                // level band first (filter above), then the closest rating (with a little noise for variety)
                int32 score = std::abs(rx - RatingOf(*y)) + int32(urand(0, 40));
                if (!best || score < bestScore)
                {
                    best = y;
                    bestScore = score;
                }
            }
            if (!best)
                continue;
            used.insert(x->guid.GetRawValue());
            used.insert(best->guid.GetRawValue());
            Pair pr;
            pr.id = g.nextPairId++;
            bool swap = urand(0, 1) == 1;
            pr.a = swap ? best->guid : x->guid;
            pr.b = swap ? x->guid : best->guid;
            pr.st = PSt::Setup;
            pr.t = g.now;
            pr.readyT = g.now + 2000;
            x->pairId = best->pairId = pr.id;
            if (Player* px = FindP(x->guid))
                Hold(*x, px, false); // duelists are never held
            if (Player* pb = FindP(best->guid))
                Hold(*best, pb, false);
            g.pairs[pr.id] = pr;
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Real players: their duels with crowd bots and challenger mode

    bool PlayerFree(Player* rp)
    {
        return InWorldOnMap(rp) && rp->IsAlive() && !rp->IsInCombat() && !rp->duel && !rp->isAFK() &&
               !rp->IsMounted() && !rp->IsGameMaster() && !rp->IsInFlight();
    }

    void StepReserved()
    {
        for (auto& [raw, m] : g.crowd)
        {
            if (!m.reserved)
                continue;
            Player* b = FindP(m.guid);
            if (!InWorldOnMap(b))
                continue;
            Player* rp = FindP(m.pdReal);
            if (m.pdByBot && !m.pdCast)
            {
                // walking up to the player
                if (!rp || !PlayerFree(rp) || DistSpot(rp) > cfg.challengeRange + 10.0f)
                {
                    ++g.stats.cFail;
                    Unreserve(m, "player busy, challenge cancelled");
                    continue;
                }
                float d = b->GetExactDist2d(rp);
                if (d > 9.0f)
                {
                    if (g.now - m.pdT > 16000)
                    {
                        ++g.stats.cFail;
                        Unreserve(m, "could not reach the player");
                        continue;
                    }
                    float ang = rp->GetAngle(b);
                    b->GetMotionMaster()->MovePoint(0, rp->GetPositionX() + 5.0f * std::cos(ang),
                                                    rp->GetPositionY() + 5.0f * std::sin(ang), rp->GetPositionZ());
                    continue;
                }
                DismountIfNeeded(b);
                if (cfg.heal)
                    TopUp(b, true);
                b->StopMoving();
                b->SetFacingToObject(rp);
                b->HandleEmoteCommand(urand(0, 1) ? 25 : 15); // point / roar
                if (b->duel && b->duel->State == DUEL_STATE_CHALLENGED)
                    b->DuelComplete(DUEL_INTERRUPTED);
                m.pdCast = g.now;
                // prep while the player decides (buffs now, "late:" ones in the countdown)
                DuelPrep::Begin(b, rp, DuelPrep::Kind::BotChallenger);
                b->CastSpell(rp, SPELL_DUEL, true);
                if (DuelWith(b, rp))
                {
                    ++g.stats.cReq;
                    BLog("crowd bot {} ({}) challenged real player {} ({})", m.name, uint32(b->GetLevel()),
                         rp->GetName(), uint32(rp->GetLevel()));
                }
                else
                {
                    ++g.stats.cFail;
                    DuelPrep::End(m.guid, "no request");
                    Unreserve(m, "challenge of the player created no request");
                }
                continue;
            }
            bool inDuel = rp && DuelWith(b, rp);
            if (!m.pdStarted)
            {
                if (inDuel && (b->duel->State == DUEL_STATE_COUNTDOWN || b->duel->State == DUEL_STATE_IN_PROGRESS))
                {
                    m.pdStarted = true;
                    m.pdT = g.now;
                    if (m.pdByBot)
                        ++g.stats.cStart;
                    else
                        ++g.stats.pStart;
                    SetPvp(m, true);
                    Hold(m, b, false);
                    GLog("PLAYER DUEL START {} vs crowd bot {} ({})", rp->GetName(), m.name,
                        m.pdByBot ? "bot challenged" : "player challenged");
                    continue;
                }
                if (inDuel && b->duel->State == DUEL_STATE_CHALLENGED)
                {
                    // DuelPrep holds the accept back while the bot buffs (then accepts itself)
                    if (!m.pdByBot && cfg.playerAutoAccept && !m.pdAccepted && g.now - m.pdT >= cfg.acceptDelayMs &&
                        !DuelPrep::HoldsAccept(m.guid))
                    {
                        ObjectGuid flag = b->GetGuidValue(PLAYER_DUEL_ARBITER);
                        if (!flag.IsEmpty() && b->GetSession())
                        {
                            if (cfg.heal)
                                TopUp(b, true);
                            WorldPacket packet(CMSG_DUEL_ACCEPTED, 8);
                            packet << flag;
                            b->GetSession()->HandleDuelAcceptedOpcode(packet);
                            m.pdAccepted = true;
                        }
                    }
                    if (!m.pdByBot && g.now - m.pdT > cfg.playerAcceptWaitMs)
                    {
                        ++g.stats.pNoAccept;
                        Drop(m.guid, "did not accept the player's challenge");
                        return; // crowd changed
                    }
                    if (m.pdByBot && g.now - m.pdCast > cfg.challengeWaitMs)
                    {
                        ++g.stats.cExpired;
                        b->DuelComplete(DUEL_INTERRUPTED); // withdraw; the end event is ignored (not reserved any more)
                        if (m.reserved)
                            Unreserve(m, "player ignored the challenge");
                    }
                    continue;
                }
            }
            if (inDuel)
            {
                m.pdGone = 0;
                if (m.pdStarted && cfg.playerDuelTimeoutMs && g.now - m.pdT > cfg.playerDuelTimeoutMs)
                {
                    BLog("player duel {} vs {} timed out", rp->GetName(), m.name);
                    b->DuelComplete(DUEL_INTERRUPTED); // end event -> Unreserve
                }
                continue;
            }
            // no duel any more and no end event seen (should not happen): give the bot back after a few ticks
            if (!m.pdGone)
                m.pdGone = g.now;
            else if (g.now - m.pdGone > 5000)
                Unreserve(m, "duel gone");
        }
    }

    void MaybeChallengePlayers()
    {
        if (!g.challenge || !cfg.challengePlayer)
            return;
        for (ObjectGuid const& rg : g.real)
        {
            Player* rp = FindP(rg);
            ChalState& st = g.chal[rg.GetRawValue()];
            if (!st.nextT)
                st.nextT = g.now + 30000;
            if (!rp || !PlayerFree(rp) || DistSpot(rp) > cfg.challengeRange)
            {
                st.since = 0;
                continue;
            }
            if (!st.since)
                st.since = g.now;
            bool busy = false;
            for (auto const& [raw, m] : g.crowd)
                if (m.reserved && m.pdReal == rg)
                    busy = true;
            if (busy || g.now - st.since < cfg.challengeIdleMs || g.now < st.nextT ||
                urand(1, 100) > cfg.challengeChance)
                continue;
            st.nextT = g.now + cfg.challengeCooldownMs;
            Member* best = nullptr;
            float bestD = 0.0f;
            for (auto& [raw, m] : g.crowd)
            {
                if (m.pairId || m.reserved || m.restUntil > g.now ||
                    uint32(std::abs(int32(m.level) - int32(rp->GetLevel()))) > cfg.levelBand)
                    continue;
                Player* p = FindP(m.guid);
                if (!InWorldOnMap(p) || p->IsInCombat() || p->duel || !p->IsAlive())
                    continue;
                float d = p->GetExactDist2d(rp);
                if (d <= 30.0f && (!best || d < bestD))
                {
                    best = &m;
                    bestD = d;
                }
            }
            if (!best)
                continue;
            ++g.stats.cTry;
            Reserve(*best, FindP(best->guid), rp, true);
            BLog("crowd bot {} ({}) walks up to challenge {} ({}), {:.0f} yd", best->name, uint32(best->level),
                 rp->GetName(), uint32(rp->GetLevel()), bestD);
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Keeping the crowd in place, spectators

    void KeepInPlace()
    {
        for (auto& [raw, m] : g.crowd)
        {
            Player* p = FindP(m.guid);
            if (!InWorldOnMap(p))
                continue;
            bool idle = !m.reserved && !PairBusy(m) && !p->duel;
            if (!idle)
            {
                Hold(m, p, false);
                continue;
            }
            float ds = DistSpot(p);
            if (g.now >= m.moveUntil && ds > cfg.ringMax + 5.0f)
            {
                // drifted out of the ring (after a duel, or the AI walked it): walk back, teleport if that fails
                Hold(m, p, false);
                Position pt = RingPoint();
                if (m.walkBacks >= 2)
                {
                    p->TeleportTo(cfg.mapId, pt.GetPositionX(), pt.GetPositionY(), pt.GetPositionZ(),
                                  std::atan2(cfg.y - pt.GetPositionY(), cfg.x - pt.GetPositionX()));
                    m.teleT = g.now;
                    m.moveUntil = g.now + 3000;
                    m.walkBacks = 0;
                }
                else
                {
                    p->GetMotionMaster()->MovePoint(0, pt.GetPositionX(), pt.GetPositionY(), pt.GetPositionZ());
                    m.moveUntil = g.now + 8000;
                    ++m.walkBacks;
                }
                continue;
            }
            if (ds <= cfg.ringMax + 5.0f)
                m.walkBacks = 0;
            bool want = g.now - m.joinT >= 3000 && g.now >= m.moveUntil;
            Hold(m, p, want);
            // keep idle bots topped up: the AI declines duels below 90% health
            if (cfg.heal && !p->IsInCombat() && p->IsAlive() && p->GetHealth() < p->GetMaxHealth())
                TopUp(p, false);
        }
    }

    void Spectate()
    {
        if (!cfg.emotes || !cfg.emoteChance)
            return;
        std::vector<Player*> fighters;
        for (auto const& [id, pr] : g.pairs)
            if (pr.st == PSt::On)
                for (ObjectGuid const& gd : {pr.a, pr.b})
                    if (Player* p = FindP(gd))
                        if (InWorldOnMap(p))
                            fighters.push_back(p);
        for (auto const& [raw, m] : g.crowd)
            if (m.reserved && m.pdStarted)
            {
                // a duel with the real player: the crowd cheers that one twice as much
                Player* b = FindP(m.guid);
                Player* rp = FindP(m.pdReal);
                if (InWorldOnMap(b))
                {
                    fighters.push_back(b);
                    fighters.push_back(b);
                }
                if (InWorldOnMap(rp))
                    fighters.push_back(rp);
            }
        if (fighters.empty())
            return;
        for (auto& [raw, m] : g.crowd)
        {
            if (m.reserved || PairBusy(m) || !roll_chance_i(int(cfg.emoteChance)))
                continue;
            Player* p = FindP(m.guid);
            if (!InWorldOnMap(p) || p->duel || p->IsInCombat())
                continue;
            Player* f = fighters[urand(0, uint32(fighters.size()) - 1)];
            if (f == p || p->GetExactDist2d(f) >= 35.0f)
                continue;
            p->SetFacingToObject(f);
            p->HandleEmoteCommand(CHEER_EMOTES[urand(0, uint32(std::size(CHEER_EMOTES)) - 1)]);
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Activation

    void ScanRealPlayers()
    {
        g.lastRealScan = g.now;
        g.realScanned = true;
        g.real.clear();
        // also players not in world: one on a loading screen keeps his entry (ActivePlayer checks per tick)
        for (auto const& [guid, p] : ObjectAccessor::GetPlayers())
            if (p && IsHuman(p))
                g.real.push_back(p->GetGUID());
    }

    // Cheap: only the (few) real players are looked at; the full player list is scanned every 10 s.
    // ActiveZones, or within ActiveRange yd (2D) and, when ActiveMaxDz > 0, within that many yd of the spot's height
    // (Dalaran: the Underbelly lies under the city streets, a zone id cannot tell them apart).
    bool NearSpot(Player* p)
    {
        if (cfg.activeZones.count(p->GetZoneId()))
            return true;
        return DistSpot(p) <= cfg.activeRange &&
               (cfg.activeMaxDz <= 0.0f || std::fabs(p->GetPositionZ() - cfg.z) <= cfg.activeMaxDz);
    }

    Player* ActivePlayer()
    {
        if (!g.realScanned || g.now - g.lastRealScan >= 10000)
            ScanRealPlayers();
        for (ObjectGuid const& rg : g.real)
        {
            Player* p = FindP(rg);
            if (!p || !p->IsInWorld() || p->GetMapId() != cfg.mapId)
                continue;
            if (NearSpot(p))
                return p;
        }
        return nullptr;
    }

    uint32 MaxBotLevel() { return std::min<uint32>(80, sWorld->getIntConfig(CONFIG_MAX_PLAYER_LEVEL)); }

    bool NearGate(Player* p)
    {
        return p && p->IsInWorld() && p->GetMapId() == cfg.mapId &&
               NearSpot(p);
    }

    // The reference real player (kept while he stays near, else the one nearest the spot) and the band around his
    // level. No reference (debug mode) -> .gate level <n> if set, else no band (old behaviour: any level, bots
    // paired by LevelBand).
    void UpdateBand()
    {
        bool wasOn = g.bandOn;
        uint8 oldLo = g.bandLo, oldHi = g.bandHi;
        uint32 refLevel = 0;
        Player* ref = nullptr;
        if (cfg.bandEnable)
        {
            Player* cur = FindP(g.refGuid);
            if (cur && IsHuman(cur) && NearGate(cur))
                ref = cur;
            else
            {
                float bestD = 0.0f;
                for (ObjectGuid const& rg : g.real)
                {
                    Player* p = FindP(rg);
                    if (!NearGate(p))
                        continue;
                    float d = DistSpot(p);
                    if (!ref || d < bestD)
                    {
                        ref = p;
                        bestD = d;
                    }
                }
            }
            if (ref)
                refLevel = ref->GetLevel();
            else if (g.debugLevel)
                refLevel = g.debugLevel;
        }
        if (!refLevel)
        {
            g.bandOn = false;
            g.refGuid.Clear();
            if (wasOn)
                GLog("level band off (no reference player)");
            return;
        }
        uint32 maxL = MaxBotLevel();
        uint32 lvl = std::min(refLevel, maxL);
        uint32 lo = lvl > cfg.bandBelow ? lvl - cfg.bandBelow : 1;
        uint32 hi = std::min(lvl + cfg.bandAbove, maxL);
        if (cfg.bandCapExact && lvl >= maxL)
            lo = hi = maxL;
        g.bandOn = true;
        g.bandLo = uint8(lo);
        g.bandHi = uint8(hi);
        g.bandRefLevel = uint8(refLevel);
        g.refGuid = ref ? ref->GetGUID() : ObjectGuid::Empty;
        std::string name = ref ? ref->GetName() : std::string("debug");
        if (!wasOn || oldLo != g.bandLo || oldHi != g.bandHi || name != g.refName)
        {
            g.refName = name;
            GLog("level band {}-{} (reference {} lvl {})", lo, hi, g.refName, refLevel);
            // the candidate lists were built for the old band
            g.cands.clear();
            g.raiseCands.clear();
            g.lastCandScan = 0;
        }
    }

    std::string StatLine();

    void Tick()
    {
        if (!g.enabled || !cfg.enable)
        {
            if (!g.crowd.empty())
                ReleaseAll("disabled");
            g.active = false;
            return;
        }
        Player* anchor = ActivePlayer();
        bool act = anchor || g.noPlayer || cfg.runWithoutPlayer;
        if (!act)
        {
            // 12 s of hysteresis (loading screens, short trips out of the zone)
            if (!g.inactiveSince)
                g.inactiveSince = g.now;
            if (g.active && g.now - g.inactiveSince < 12000)
                return;
            if (g.active)
                GLog("deactivated (no real player near the gate)");
            if (!g.crowd.empty())
                ReleaseAll("no real player near");
            g.active = false;
            return;
        }
        g.inactiveSince = 0;
        if (!g.active)
        {
            g.active = true;
            g.activeBy = anchor ? anchor->GetName() : std::string("debug");
            GLog("activated by {}", g.activeBy);
        }
        EnsureRing(anchor);
        UpdateBand();
        DrainEvents();
        Validate();
        Recruit();
        StepPairs();
        StepReserved();
        MaybeChallengePlayers();
        FormPairs();
        KeepInPlace();
        Spectate();
        if (g.now - g.lastStatsLog >= 300000)
        {
            g.lastStatsLog = g.now;
            GLog("stats: {}", StatLine());
            for (auto it = g.cool.begin(); it != g.cool.end();)
                it = it->second < g.now ? g.cool.erase(it) : std::next(it);
        }
    }

    void LoadConfig(bool reload)
    {
        GateCfg old = cfg;
        cfg.enable = sConfigMgr->GetOption<bool>("BotTactics.Gate.Enable", false);
        cfg.runWithoutPlayer = sConfigMgr->GetOption<bool>("BotTactics.Gate.RunWithoutPlayer", false);
        cfg.mapId = sConfigMgr->GetOption<uint32>("BotTactics.Gate.MapId", 0);
        cfg.x = sConfigMgr->GetOption<float>("BotTactics.Gate.X", -9090.0f);
        cfg.y = sConfigMgr->GetOption<float>("BotTactics.Gate.Y", 395.0f);
        cfg.z = sConfigMgr->GetOption<float>("BotTactics.Gate.Z", 93.0f);
        cfg.ringAreas = ParseIdList(sConfigMgr->GetOption<std::string>("BotTactics.Gate.RingAreas", "12"));
        cfg.ringMin = std::max(0.0f, sConfigMgr->GetOption<float>("BotTactics.Gate.RingMin", 12.0f));
        cfg.ringMax = std::clamp(sConfigMgr->GetOption<float>("BotTactics.Gate.RingMax", 40.0f), cfg.ringMin + 2.0f, 120.0f);
        cfg.maxDz = sConfigMgr->GetOption<float>("BotTactics.Gate.RingMaxDz", 4.0f);
        cfg.ringPoints = std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Gate.RingPoints", 96), 16, 200);
        cfg.slotSpacing = std::clamp(sConfigMgr->GetOption<float>("BotTactics.Gate.SlotSpacing", 14.0f), 0.0f, 60.0f);
        cfg.givePvpTrinket = sConfigMgr->GetOption<bool>("BotTactics.Gate.GivePvpTrinket", true);
        cfg.crowd = std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Gate.Crowd", 40), 2, 100);
        cfg.pairs = std::min<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Gate.Pairs", 12), cfg.crowd / 2);
        cfg.levelBand = sConfigMgr->GetOption<uint32>("BotTactics.Gate.LevelBand", 3);
        cfg.minLevel = sConfigMgr->GetOption<uint32>("BotTactics.Gate.MinLevel", 10);
        cfg.bandEnable = sConfigMgr->GetOption<bool>("BotTactics.Gate.Band.Enable", true);
        cfg.bandBelow = std::min<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Gate.Band.Below", 2), 79);
        cfg.bandAbove = std::min<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Gate.Band.Above", 1), 79);
        cfg.bandCapExact = sConfigMgr->GetOption<bool>("BotTactics.Gate.Band.CapExact", true);
        cfg.bandOtherMaps = sConfigMgr->GetOption<bool>("BotTactics.Gate.Band.OtherMaps", true);
        cfg.relevel = sConfigMgr->GetOption<bool>("BotTactics.Gate.Relevel.Enable", true);
        cfg.relevelMaxGap = sConfigMgr->GetOption<uint32>("BotTactics.Gate.Relevel.MaxGap", 20);
        cfg.relevelPerHour = sConfigMgr->GetOption<uint32>("BotTactics.Gate.Relevel.PerHour", 40);
        cfg.duelGap = std::clamp(sConfigMgr->GetOption<float>("BotTactics.Gate.DuelGap", 7.0f), 4.0f, 9.0f);
        cfg.restMinMs = sConfigMgr->GetOption<uint32>("BotTactics.Gate.RestMinSecs", 10) * 1000;
        cfg.restMaxMs = sConfigMgr->GetOption<uint32>("BotTactics.Gate.RestMaxSecs", 30) * 1000;
        cfg.swapChance = std::min<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Gate.SwapChance", 50), 100);
        cfg.heal = sConfigMgr->GetOption<bool>("BotTactics.Gate.HealBeforeDuel", true);
        cfg.acceptDelayMs = sConfigMgr->GetOption<uint32>("BotTactics.Gate.AcceptDelayMs", 1000);
        cfg.requestTimeoutMs = sConfigMgr->GetOption<uint32>("BotTactics.Gate.RequestTimeoutSecs", 15) * 1000;
        cfg.duelTimeoutMs =
            std::max<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Gate.DuelTimeoutSecs", 120), 20) * 1000;
        cfg.stallMs = sConfigMgr->GetOption<uint32>("BotTactics.Gate.StallSecs", 30) * 1000;
        cfg.maxFails = std::max<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Gate.MaxFails", 2), 1);
        // the leashes must stay outside the ring (or the ring's own points would count as "wandered off")
        cfg.leash = std::max(sConfigMgr->GetOption<float>("BotTactics.Gate.Leash", 60.0f), cfg.ringMax + 15.0f);
        cfg.leashDuel = std::max(sConfigMgr->GetOption<float>("BotTactics.Gate.LeashDuel", 90.0f), cfg.leash + 20.0f);
        cfg.rootSpectators = sConfigMgr->GetOption<bool>("BotTactics.Gate.RootSpectators", true);
        cfg.spectatorStay = sConfigMgr->GetOption<bool>("BotTactics.Gate.SpectatorStay", true);
        cfg.emotes = sConfigMgr->GetOption<bool>("BotTactics.Gate.Emotes", true);
        cfg.emoteChance = std::min<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Gate.EmoteChance", 5), 100);
        cfg.playerRestMinMs = sConfigMgr->GetOption<uint32>("BotTactics.Gate.PlayerRestMinSecs", 10) * 1000;
        cfg.playerRestMaxMs = sConfigMgr->GetOption<uint32>("BotTactics.Gate.PlayerRestMaxSecs", 20) * 1000;
        cfg.playerAcceptWaitMs = sConfigMgr->GetOption<uint32>("BotTactics.Gate.PlayerAcceptWaitSecs", 30) * 1000;
        cfg.playerAutoAccept = sConfigMgr->GetOption<bool>("BotTactics.Gate.PlayerAutoAccept", true);
        cfg.playerDuelTimeoutMs = sConfigMgr->GetOption<uint32>("BotTactics.Gate.PlayerDuelTimeoutSecs", 300) * 1000;
        cfg.challengePlayer = sConfigMgr->GetOption<bool>("BotTactics.Gate.Challenge.Enable", true);
        cfg.challengeRange = sConfigMgr->GetOption<float>("BotTactics.Gate.Challenge.Range", 50.0f);
        cfg.challengeIdleMs = sConfigMgr->GetOption<uint32>("BotTactics.Gate.Challenge.IdleSecs", 20) * 1000;
        cfg.challengeChance =
            std::min<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Gate.Challenge.Chance", 10), 100);
        cfg.challengeCooldownMs = sConfigMgr->GetOption<uint32>("BotTactics.Gate.Challenge.CooldownSecs", 150) * 1000;
        cfg.challengeWaitMs = sConfigMgr->GetOption<uint32>("BotTactics.Gate.Challenge.WaitSecs", 60) * 1000;
        cfg.activeRange = sConfigMgr->GetOption<float>("BotTactics.Gate.ActiveRange", 400.0f);
        cfg.activeMaxDz = std::max(0.0f, sConfigMgr->GetOption<float>("BotTactics.Gate.ActiveMaxDz", 0.0f));
        cfg.activeZones = ParseIdList(sConfigMgr->GetOption<std::string>("BotTactics.Gate.ActiveZones", "12,1519"));
        cfg.preferZones = ParseIdList(sConfigMgr->GetOption<std::string>("BotTactics.Gate.PreferZones", "12,1519"));
        {
            std::string f = sConfigMgr->GetOption<std::string>("BotTactics.Gate.Factions", "alliance");
            std::transform(f.begin(), f.end(), f.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            cfg.factions = f == "both" ? (GATE_FACT_ALLIANCE | GATE_FACT_HORDE)
                         : f == "horde" ? GATE_FACT_HORDE : GATE_FACT_ALLIANCE;
        }
        cfg.tickMs = std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Gate.TickMs", 1500), 500, 5000);
        cfg.recruitPerTick = std::max<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Gate.RecruitPerTick", 3), 1);
        cfg.cooldownMs = sConfigMgr->GetOption<uint32>("BotTactics.Gate.ReleaseCooldownSecs", 300) * 1000;
        cfg.candidateRefreshMs = sConfigMgr->GetOption<uint32>("BotTactics.Gate.CandidateRefreshSecs", 10) * 1000;
        cfg.useBtPvp = sConfigMgr->GetOption<bool>("BotTactics.Gate.UseBtPvp", true);
        cfg.autoCenter = sConfigMgr->GetOption<bool>("BotTactics.Gate.AutoCenter", false);
        cfg.autoCenterRadius =
            std::clamp(sConfigMgr->GetOption<float>("BotTactics.Gate.AutoCenterRadius", 60.0f), 10.0f, 150.0f);
        cfg.pvpGear = sConfigMgr->GetOption<bool>("BotTactics.Gate.PvpGear", false);
        cfg.pvpGearSeason = std::clamp<int32>(sConfigMgr->GetOption<int32>("BotTactics.Gate.PvpGearSeason", -1), -1, 4);
        cfg.pvpGearPerTick =
            std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Gate.PvpGearPerTick", 1), 1, 5);
        cfg.ladderPersist = sConfigMgr->GetOption<bool>("BotTactics.Gate.Ladder.Persist", true);
        cfg.startRating = sConfigMgr->GetOption<int32>("BotTactics.Gate.Ladder.StartRating", 1500);
        cfg.k = sConfigMgr->GetOption<float>("BotTactics.Gate.Ladder.K", 24.0f);
        cfg.announce = sConfigMgr->GetOption<bool>("BotTactics.Gate.Announce.Enable", true);
        cfg.announcePlayer = sConfigMgr->GetOption<bool>("BotTactics.Gate.Announce.PlayerResults", true);
        cfg.streakMin = std::max<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Gate.Announce.StreakMin", 3), 2);
        cfg.upsetGap = sConfigMgr->GetOption<int32>("BotTactics.Gate.Announce.UpsetGap", 150);
        cfg.announceCooldownMs = sConfigMgr->GetOption<uint32>("BotTactics.Gate.Announce.CooldownSecs", 20) * 1000;
        cfg.log = sConfigMgr->GetOption<bool>("BotTactics.Gate.Log", true);
        cfg.logPerMin = sConfigMgr->GetOption<uint32>("BotTactics.Gate.LogPerMinute", 40);

        g.enabled = cfg.enable;
        g.challenge = cfg.challengePlayer;
        g.cfgLoaded = true;
        if (reload && (old.mapId != cfg.mapId || old.x != cfg.x || old.y != cfg.y || old.z != cfg.z ||
                       old.ringMin != cfg.ringMin || old.ringMax != cfg.ringMax || old.ringAreas != cfg.ringAreas ||
                       old.duelGap != cfg.duelGap || old.maxDz != cfg.maxDz || old.ringPoints != cfg.ringPoints))
        {
            ReleaseAll("spot changed by config reload");
            g.ring.clear();
            g.slots.clear();
        }
        GLog("config: enable={} spot={:.1f},{:.1f},{:.1f} (map {}) ring={:.0f}-{:.0f}yd x{} slotSpacing={:.0f} "
            "leash={:.0f}/{:.0f} crowd={} pairs={} band={} playerBand={} (-{}/+{}{}) relevel={} (gap {}, {}/h) "
            "duelTimeout={}s challenger={} btPvp={} pvpTrinket={} ladder={} tick={}ms factions={}",
            cfg.enable, cfg.x, cfg.y, cfg.z, cfg.mapId, cfg.ringMin, cfg.ringMax, cfg.ringPoints, cfg.slotSpacing,
            cfg.leash, cfg.leashDuel, cfg.crowd, cfg.pairs, cfg.levelBand, cfg.bandEnable, cfg.bandBelow,
            cfg.bandAbove, std::string(cfg.bandCapExact ? ", cap exact" : "") + (cfg.bandOtherMaps ? ", all maps" : ""),
            cfg.relevel, cfg.relevelMaxGap, cfg.relevelPerHour,
            cfg.duelTimeoutMs / 1000,
            cfg.challengePlayer, cfg.useBtPvp, cfg.givePvpTrinket, cfg.ladderPersist, cfg.tickMs,
            cfg.factions == 3 ? "both" : cfg.factions == GATE_FACT_HORDE ? "horde" : "alliance");
    }

    std::string StatLine()
    {
        uint32 n[5] = {0, 0, 0, 0, 0};
        for (auto const& [id, pr] : g.pairs)
            ++n[uint32(pr.st)];
        uint32 reserved = 0;
        for (auto const& [raw, m] : g.crowd)
            if (m.reserved)
                ++reserved;
        GateStats const& s = g.stats;
        std::string drops;
        for (auto const& [k, v] : s.drops)
            drops += (drops.empty() ? "" : ",") + k + "=" + std::to_string(v);
        uint32 rate = s.challenges ? (s.started * 100 + s.challenges / 2) / s.challenges : 0;
        return Acore::StringFormat(
            "crowd={}/{} pairs={} ({} {}, {} {}, {} {}, {} {}, {} {}) withPlayer={} | challenges={} requests={} noRequest={} "
            "forcedAccepts={} started={} ({}%) ended={} fled={} declined={} reqTimeouts={} duelTimeouts={} stalls={} "
            "retries={} swaps={} joined={} announces={} | band={} relevels={} (failed {}) | drops[{}]",
            uint32(g.crowd.size()), cfg.crowd, uint32(g.pairs.size()), n[2], PStName(PSt::On), n[1], PStName(PSt::Req),
            n[0], PStName(PSt::Setup), n[4], PStName(PSt::Prep), n[3], PStName(PSt::Rest), reserved, s.challenges, s.requests, s.noRequest,
            s.forcedAccepts, s.started, rate, s.ended, s.fled, s.declined, s.reqTimeouts, s.duelTimeouts, s.stalls,
            s.retries, s.swaps, s.joined, s.announces,
            g.bandOn ? Acore::StringFormat("{}-{} ({} lvl {})", uint32(g.bandLo), uint32(g.bandHi), g.refName,
                                           uint32(g.bandRefLevel))
                     : std::string("off"),
            s.relevels, s.relevelFails, drops);
    }

    std::string PlayerStatLine()
    {
        GateStats const& s = g.stats;
        return Acore::StringFormat(
            "player->bot: challenges={} started={} notAccepted={} (player won {}, lost {}) | bot->player (challenger "
            "mode {}): walkUps={} requests={} started={} failed={} ignored={}",
            s.pReq, s.pStart, s.pNoAccept, s.pWin, s.pLoss, g.challenge && cfg.challengePlayer ? "ON" : "OFF", s.cTry,
            s.cReq, s.cStart, s.cFail, s.cExpired);
    }
}

// ----------------------------------------------------------------------------------------------------------------
// Scripts

class BotTacticsGateWorld : public WorldScript
{
public:
    BotTacticsGateWorld()
        : WorldScript("BotTacticsGateWorld", {WORLDHOOK_ON_UPDATE, WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_STARTUP,
                                              WORLDHOOK_ON_SHUTDOWN_INITIATE})
    {
    }

    void OnAfterConfigLoad(bool reload) override { LoadConfig(reload); }

    void OnStartup() override
    {
        if (!g.cfgLoaded)
            LoadConfig(false);
        LoadLadder();
        LoadGearMemory();
    }

    void OnShutdownInitiate(ShutdownExitCode /*code*/, ShutdownMask /*mask*/) override
    {
        ReleaseAll("shutdown");
    }

    void OnUpdate(uint32 diff) override
    {
        g.now += diff;
        if (!g.cfgLoaded)
            LoadConfig(false); // OnAfterConfigLoad at startup can fire before this script exists
        if (!g.ladderLoaded)
            LoadLadder();
        if (!g.gearLoaded)
            LoadGearMemory();
        if (g.now - g.lastTick < cfg.tickMs)
            return;
        g.lastTick = g.now;
        Tick();
    }
};

class BotTacticsGatePlayer : public PlayerScript
{
public:
    BotTacticsGatePlayer()
        : PlayerScript("BotTacticsGatePlayer", {PLAYERHOOK_ON_DUEL_REQUEST, PLAYERHOOK_ON_DUEL_END})
    {
    }

    // Map thread. target = challenged, challenger = caster.
    void OnPlayerDuelRequest(Player* target, Player* challenger) override
    {
        if (!g_hooks.load() || !target || !challenger)
            return;
        bool t, c;
        {
            std::lock_guard<std::mutex> lock(g_mx);
            t = g_crowdRaw.count(target->GetGUID().GetRawValue()) != 0;
            c = g_crowdRaw.count(challenger->GetGUID().GetRawValue()) != 0;
            if (t && !c && g_events.size() < 4096)
                g_events.push_back({EvType::Request, target->GetGUID(), challenger->GetGUID(), -1});
        }
        // somebody outside the crowd (a real player) challenges a crowd bot: full health, so the AI does not
        // decline (AcceptDuelAction cancels below 90%). Same map as the challenger -> same thread.
        if (t && !c && cfg.heal)
            TopUp(target, false);
    }

    // Map thread (or world thread when we call DuelComplete ourselves).
    void OnPlayerDuelEnd(Player* winner, Player* loser, DuelCompleteType type) override
    {
        if (!g_hooks.load() || !winner || !loser)
            return;
        std::lock_guard<std::mutex> lock(g_mx);
        if (!g_crowdRaw.count(winner->GetGUID().GetRawValue()) && !g_crowdRaw.count(loser->GetGUID().GetRawValue()))
            return;
        if (g_events.size() < 4096)
            g_events.push_back({EvType::End, winner->GetGUID(), loser->GetGUID(), int(type)});
    }
};

class BotTacticsGateCommand : public CommandScript
{
public:
    BotTacticsGateCommand() : CommandScript("BotTacticsGateCommand") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable gateTable = {
            {"status", HandleStatus, SEC_PLAYER, Console::Yes},
            {"on", HandleOn, SEC_GAMEMASTER, Console::Yes},
            {"off", HandleOff, SEC_GAMEMASTER, Console::Yes},
            {"top", HandleTop, SEC_PLAYER, Console::Yes},
            {"challenge", HandleChallenge, SEC_GAMEMASTER, Console::Yes},
            {"me", HandleMe, SEC_PLAYER, Console::No},
            {"debug", HandleDebug, SEC_GAMEMASTER, Console::Yes},
            {"level", HandleLevel, SEC_GAMEMASTER, Console::Yes},
        };
        static ChatCommandTable root = {
            {"gate", gateTable},
        };
        return root;
    }

    static bool HandleStatus(ChatHandler* handler)
    {
        handler->SendSysMessage(Acore::StringFormat(
            "|cff66ccffGate duels:|r {}{}, {}, spot {:.1f} {:.1f} {:.1f} (map {}), ring {} points{}, {} slots, "
            "ladder {} entries, bt pvp for duelists {}",
            g.enabled && cfg.enable ? "ON" : "OFF",
            (g.noPlayer || cfg.runWithoutPlayer) ? " (runs without player)" : "",
            g.active ? "active (" + g.activeBy + ")" : std::string("idle (no real player near)"), cfg.x, cfg.y, g.spotZ,
            cfg.mapId, uint32(g.ring.size()), g.ringProvisional ? " (provisional)" : "", uint32(g.slots.size()),
            uint32(g_ladder.size()), cfg.useBtPvp ? "on" : "off"));
        handler->SendSysMessage("|cff66ccffGate duels:|r " + StatLine());
        handler->SendSysMessage(Acore::StringFormat(
            "|cff66ccffGate duels:|r factions {}, pvp gear {} (season {}, {} geared since start, {} remembered)",
            cfg.factions == 3 ? "both" : cfg.factions == GATE_FACT_HORDE ? "horde" : "alliance",
            cfg.pvpGear ? "on" : "off", uint32(PvpGearSeason()), g.gearedNow, uint32(g.gearDone.size())));
        handler->SendSysMessage("|cff66ccffGate duels:|r " + PlayerStatLine());
        return true;
    }

    static bool HandleOn(ChatHandler* handler)
    {
        g.enabled = true;
        if (!cfg.enable)
            handler->SendSysMessage("Note: BotTactics.Gate.Enable = 0 in the config; set it to 1 and .reload config.");
        GLog("switched on by command");
        return HandleStatus(handler);
    }

    static bool HandleOff(ChatHandler* handler)
    {
        g.enabled = false;
        ReleaseAll("command off");
        g.active = false;
        GLog("switched off by command");
        return HandleStatus(handler);
    }

    static bool HandleDebug(ChatHandler* handler)
    {
        g.noPlayer = !g.noPlayer;
        handler->SendSysMessage(Acore::StringFormat("Gate duels run without a real player near: {}",
                                                    g.noPlayer ? "ON (self-test)" : "OFF"));
        return true;
    }

    // Band reference level used while no real player is near (debug self-test); 0 = off. A real player near the
    // gate always takes precedence.
    static bool HandleLevel(ChatHandler* handler, Optional<uint32> level)
    {
        if (level)
            g.debugLevel = uint8(std::min<uint32>(*level, 80));
        handler->SendSysMessage(Acore::StringFormat(
            "Gate duels band reference level without a player: {} | current band: {}",
            g.debugLevel ? std::to_string(g.debugLevel) : std::string("off"),
            g.bandOn ? Acore::StringFormat("{}-{} ({} lvl {})", uint32(g.bandLo), uint32(g.bandHi), g.refName,
                                           uint32(g.bandRefLevel))
                     : std::string("off")));
        return true;
    }

    static bool HandleChallenge(ChatHandler* handler, Optional<std::string> arg)
    {
        if (arg && (*arg == "on" || *arg == "1"))
            g.challenge = true;
        else if (arg && (*arg == "off" || *arg == "0"))
            g.challenge = false;
        else if (!arg)
            g.challenge = !g.challenge;
        else
        {
            handler->SendSysMessage("Usage: .gate challenge on|off");
            return false;
        }
        handler->SendSysMessage(Acore::StringFormat("Gate duels challenger mode (bots challenge real players): {}",
                                                    g.challenge ? "ON" : "OFF"));
        return true;
    }

    static bool HandleTop(ChatHandler* handler, Optional<uint32> count)
    {
        uint32 n = std::clamp<uint32>(count.value_or(10), 1, 30);
        std::vector<std::pair<uint32, LadderEntry const*>> list;
        for (auto const& [low, e] : g_ladder)
            if (e.wins + e.losses > 0)
                list.emplace_back(low, &e);
        std::sort(list.begin(), list.end(), [](auto const& l, auto const& r)
        {
            if (l.second->rating != r.second->rating)
                return l.second->rating > r.second->rating;
            return l.second->wins > r.second->wins;
        });
        handler->SendSysMessage(Acore::StringFormat("|cff66ccffGate ladder|r (top {} of {}, * = real player):",
                                                    std::min<uint32>(n, uint32(list.size())), uint32(list.size())));
        for (uint32 i = 0; i < n && i < list.size(); ++i)
        {
            LadderEntry const& e = *list[i].second;
            handler->SendSysMessage(Acore::StringFormat("{:2}. {}{}  {}  {}-{}  streak {} (best {})", i + 1,
                                                        NameOf(list[i].first), e.isPlayer ? "*" : "", e.rating, e.wins,
                                                        e.losses, e.streak, e.bestStreak));
        }
        return true;
    }

    static bool HandleMe(ChatHandler* handler)
    {
        Player* p = handler->GetPlayer();
        if (!p)
            return false;
        auto it = g_ladder.find(p->GetGUID().GetCounter());
        if (it == g_ladder.end() || it->second.wins + it->second.losses == 0)
        {
            handler->SendSysMessage("|cff66ccffGate duels:|r no duels against the gate bots yet. Challenge one!");
            return true;
        }
        LadderEntry const& e = it->second;
        uint32 rank = 1, ranked = 0;
        for (auto const& [low, o] : g_ladder)
            if (o.wins + o.losses > 0)
            {
                ++ranked;
                if (o.rating > e.rating)
                    ++rank;
            }
        handler->SendSysMessage(Acore::StringFormat(
            "|cff66ccffGate duels:|r {}: {} wins, {} losses, rating {} (rank {} of {}), streak {} (best {})",
            p->GetName(), e.wins, e.losses, e.rating, rank, ranked, e.streak, e.bestStreak));
        return true;
    }
};

void AddSC_bot_tactics_gate_duels()
{
    // PvpLoadout: crowd members want their PvP talent group (tick, world thread; the set is mutex-guarded)
    PvpLoadout::GateMember() = [](ObjectGuid guid) {
        std::lock_guard<std::mutex> lock(g_mx);
        return g_crowdRaw.count(guid.GetRawValue()) > 0;
    };
    new BotTacticsGateWorld();
    new BotTacticsGatePlayer();
    new BotTacticsGateCommand();
}
