/*
 * mod-bot-tactics - war-bands: small groups of random bots that level together and hunt the enemy in world PvP.
 *
 * Coordinator (WorldScript::OnUpdate, world thread only; nothing is kept as a raw pointer across ticks, every
 * guid is re-resolved with ObjectAccessor::FindPlayer):
 *   - Formation (every SweepMs): per outdoor zone with a real player online, every FormIntervalSec (+-50%) and
 *     with FormChancePct per faction, idle random bots of that zone (ungrouped, no master, not in BG/LFG/queue,
 *     level-matched to a real player there) are put into a group: one leader (keeps grind + new rpg, i.e. it
 *     levels as before), members follow it. One healer and one plate/tank are preferred.
 *   - No-disband workaround (no mod-playerbots change): RandomPlayerbotMgr::ProcessBot(Player*) dissolves
 *     groups led by a random bot. It runs only from the "random bot update" action, which is gated by the
 *     manual value "random bot update" (isUseful + trigger). That value is set to true only by the scheduled
 *     ProcessBot(uint32), and only for ungrouped bots. We reset it to false on every band member every sweep.
 *   - Hunting: a roaming band looks every HuntEvalSec for an enemy real player (or, with BandVsBandPct, an
 *     enemy band) within HuntRadius, commits with HuntChancePct, steers its leader there (rpgInfo GoGrind,
 *     re-issued every 3 s) and, within EngageYards, makes every member attack directly (selection +
 *     "current target" + Attack, like the arena focus code), bypassing the level-hash veto of the pvp strategy.
 *     Optionally the target is PvP-flagged (UpdatePvP(true): the normal 5-minute combat flag) and warned.
 *   - Life: dissolved after LifetimeMin..LifetimeMax minutes, when the leader is gone/changed map, after a
 *     3-minute wipe, below 3 members, or 5 minutes without a real player in its zone.
 */

#include "BotTactics.h"

#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "DBCStores.h"
#include "Group.h"
#include "GroupMgr.h"
#include "Log.h"
#include "Map.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "Random.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "StringFormat.h"

#include "AiObjectContext.h"
#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "Playerbots.h"
#include "RandomPlayerbotMgr.h"
#include "TravelMgr.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace Acore::ChatCommands;

namespace
{
    // ------------------------------------------------------------------------------------------------ config
    struct Config
    {
        bool enable = false;
        uint32 sweepMs = 5000;
        uint32 bandSize = 5;
        uint32 minLevel = 10;
        uint32 levelRange = 3;
        float gatherRadius = 200.0f;
        float gatherTeleportYards = 0.0f;
        uint32 formIntervalSec = 120;
        uint32 formChancePct = 50;
        uint32 maxBots = 200;
        uint32 maxBandsPerZone = 2;
        uint32 lifetimeMin = 20;
        uint32 lifetimeMax = 60;
        float huntRadius = 300.0f;
        uint32 huntEvalSec = 20;
        uint32 huntChancePct = 35;
        uint32 bandVsBandPct = 30;
        uint32 maxLevelGap = 3;
        uint32 maxLevelGapBelow = 5;
        uint32 targetCooldownMin = 20;
        uint32 bandRestMin = 5;
        uint32 huntTimeoutSec = 180;
        float engageYards = 40.0f;
        bool flagTarget = true;
        bool warnTarget = true;
        bool useBtPvp = true;
        std::unordered_set<uint32> zoneBlacklist;
        bool debug = false;
    };

    Config cfg;
    bool g_enabled = false;  // live switch (.warband on|off), initialised from cfg.enable
    bool g_loaded = false;

    constexpr uint32 FAST_TICK_MS = 1000;
    constexpr uint32 STEER_MS = 3000;
    constexpr float REGROUP_YARDS = 120.0f;    // stop and gather before closing in (live: band arrived strung out)
    constexpr float TOGETHER_YARDS = 15.0f;
    constexpr uint64 REGROUP_MAX_MS = 20000;
    constexpr uint64 WIPE_DISSOLVE_MS = 3 * MINUTE * IN_MILLISECONDS;
    constexpr uint64 LEADER_DEAD_DISSOLVE_MS = 5 * MINUTE * IN_MILLISECONDS;
    constexpr uint64 NO_PLAYER_DISSOLVE_MS = 5 * MINUTE * IN_MILLISECONDS;
    constexpr uint64 RECENT_DEATH_MS = 10 * MINUTE * IN_MILLISECONDS;
    constexpr uint64 GATHER_MAX_MS = 90 * IN_MILLISECONDS;
    constexpr float RESTEER_YARDS = 150.0f;
    constexpr float DROP_YARDS = 400.0f;
    constexpr uint32 MIN_BAND = 3;

    std::unordered_set<uint32> ParseIdList(std::string const& csv)
    {
        std::unordered_set<uint32> out;
        std::string cur;
        auto flush = [&]()
        {
            if (!cur.empty())
            {
                uint32 v = uint32(std::strtoul(cur.c_str(), nullptr, 10));
                if (v)
                    out.insert(v);
            }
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

    void LoadConfig()
    {
        Config c;
        c.enable = sConfigMgr->GetOption<bool>("BotTactics.Warband.Enable", false);
        c.sweepMs = std::max<uint32>(1000, sConfigMgr->GetOption<uint32>("BotTactics.Warband.SweepMs", 5000));
        c.bandSize = std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Warband.BandSize", 5), MIN_BAND, 5);
        c.minLevel = sConfigMgr->GetOption<uint32>("BotTactics.Warband.MinLevel", 10);
        c.levelRange = sConfigMgr->GetOption<uint32>("BotTactics.Warband.LevelRange", 3);
        c.gatherRadius = sConfigMgr->GetOption<float>("BotTactics.Warband.GatherRadius", 200.0f);
        c.gatherTeleportYards = sConfigMgr->GetOption<float>("BotTactics.Warband.GatherTeleportYards", 0.0f);
        c.formIntervalSec = std::max<uint32>(10, sConfigMgr->GetOption<uint32>("BotTactics.Warband.FormIntervalSec", 120));
        c.formChancePct = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("BotTactics.Warband.FormChancePct", 50));
        c.maxBots = sConfigMgr->GetOption<uint32>("BotTactics.Warband.MaxBots", 200);
        c.maxBandsPerZone = sConfigMgr->GetOption<uint32>("BotTactics.Warband.MaxBandsPerZone", 2);
        c.lifetimeMin = std::max<uint32>(1, sConfigMgr->GetOption<uint32>("BotTactics.Warband.LifetimeMin", 20));
        c.lifetimeMax = std::max(c.lifetimeMin, sConfigMgr->GetOption<uint32>("BotTactics.Warband.LifetimeMax", 60));
        c.huntRadius = sConfigMgr->GetOption<float>("BotTactics.Warband.HuntRadius", 300.0f);
        c.huntEvalSec = std::max<uint32>(1, sConfigMgr->GetOption<uint32>("BotTactics.Warband.HuntEvalSec", 20));
        c.huntChancePct = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("BotTactics.Warband.HuntChancePct", 35));
        c.bandVsBandPct = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("BotTactics.Warband.BandVsBandPct", 30));
        c.maxLevelGap = sConfigMgr->GetOption<uint32>("BotTactics.Warband.MaxLevelGap", 3);
        c.maxLevelGapBelow = sConfigMgr->GetOption<uint32>("BotTactics.Warband.MaxLevelGapBelow", 5);
        c.targetCooldownMin = sConfigMgr->GetOption<uint32>("BotTactics.Warband.TargetCooldownMin", 20);
        c.bandRestMin = sConfigMgr->GetOption<uint32>("BotTactics.Warband.BandRestMin", 5);
        c.huntTimeoutSec = std::max<uint32>(10, sConfigMgr->GetOption<uint32>("BotTactics.Warband.HuntTimeoutSec", 180));
        c.engageYards = sConfigMgr->GetOption<float>("BotTactics.Warband.EngageYards", 40.0f);
        c.flagTarget = sConfigMgr->GetOption<bool>("BotTactics.Warband.FlagTarget", true);
        c.warnTarget = sConfigMgr->GetOption<bool>("BotTactics.Warband.WarnTarget", true);
        c.useBtPvp = sConfigMgr->GetOption<bool>("BotTactics.Warband.UseBtPvp", true);
        c.zoneBlacklist = ParseIdList(sConfigMgr->GetOption<std::string>("BotTactics.Warband.ZoneBlacklist", ""));
        c.debug = sConfigMgr->GetOption<bool>("BotTactics.Debug", false);
        cfg = std::move(c);
        if (!g_loaded)
            g_enabled = cfg.enable;
        g_loaded = true;
        LOG_INFO("module",
                 "[Warband] config: enable={} size={} levelRange={} formEvery={}s chance={}% maxBots={} maxBandsPerZone={} "
                 "life={}-{}min huntRadius={} huntChance={}% bandVsBand={}% flagTarget={}",
                 cfg.enable, cfg.bandSize, cfg.levelRange, cfg.formIntervalSec, cfg.formChancePct, cfg.maxBots,
                 cfg.maxBandsPerZone, cfg.lifetimeMin, cfg.lifetimeMax, cfg.huntRadius, cfg.huntChancePct,
                 cfg.bandVsBandPct, cfg.flagTarget);
    }

    // ------------------------------------------------------------------------------------------------ state
    enum class BandState : uint8
    {
        Gathering,
        Roaming,
        Hunting,
        Resting
    };

    char const* StateName(BandState s)
    {
        switch (s)
        {
            case BandState::Gathering: return "gathering";
            case BandState::Roaming: return "roaming";
            case BandState::Hunting: return "hunting";
            case BandState::Resting: return "resting";
        }
        return "?";
    }

    struct Band
    {
        uint32 id = 0;
        TeamId team = TEAM_NEUTRAL;
        uint32 mapId = 0;
        uint32 zoneId = 0;
        ObjectGuid leader;
        std::vector<ObjectGuid> members;  // includes the leader
        std::set<ObjectGuid> overridden;  // bt pvp overrides we set (undone on release)
        BandState state = BandState::Gathering;
        uint64 bornMs = 0;
        uint64 dieAtMs = 0;
        uint64 nextEvalMs = 0;
        uint64 restUntilMs = 0;
        // hunt
        ObjectGuid targetPlayer;
        uint32 targetBand = 0;
        bool forced = false;
        bool engaged = false;
        uint64 huntStartMs = 0;
        uint64 regroupStartMs = 0;
        bool regrouped = false;
        uint64 lastSteerMs = 0;
        uint64 lastFlagMs = 0;
        // health
        uint64 wipedSinceMs = 0;
        uint64 leaderDeadSinceMs = 0;
        uint64 noPlayerSinceMs = 0;
    };

    struct RealPlayerInfo
    {
        ObjectGuid guid;
        uint32 mapId;
        uint32 zoneId;
        TeamId team;
        uint8 level;
    };

    std::map<uint32, Band> g_bands;  // id -> band
    uint32 g_nextBandId = 1;
    uint64 g_now = 0;
    std::unordered_map<uint64, uint64> g_zoneNextForm;      // (map << 32 | zone) -> due time
    std::unordered_map<uint64, uint64> g_playerCooldown;    // player raw guid -> no hunt before
    std::unordered_map<uint64, uint64> g_playerDiedToBand;  // player raw guid -> time of death
    std::unordered_set<uint64> g_memberSet;                 // raw guids of all band members
    std::vector<RealPlayerInfo> g_realPlayers;              // snapshot of the last sweep
    uint32 g_formedTotal = 0, g_huntsTotal = 0, g_killsTotal = 0;

    uint64 ZoneKey(uint32 mapId, uint32 zoneId) { return (uint64(mapId) << 32) | zoneId; }

    char const* TeamName(TeamId t) { return t == TEAM_ALLIANCE ? "Alliance" : t == TEAM_HORDE ? "Horde" : "?"; }

    std::string ZoneName(uint32 zoneId)
    {
        if (AreaTableEntry const* a = sAreaTableStore.LookupEntry(zoneId))
            if (a->area_name[0] && *a->area_name[0])
                return a->area_name[0];
        return std::to_string(zoneId);
    }

    void Dbg(std::string const& msg)
    {
        if (cfg.debug)
            LOG_INFO("module", "[Warband] {}", msg);
    }

    void RebuildMemberSet()
    {
        g_memberSet.clear();
        for (auto const& [id, b] : g_bands)
            for (ObjectGuid const& g : b.members)
                g_memberSet.insert(g.GetRawValue());
    }

    uint32 TotalMembers()
    {
        uint32 n = 0;
        for (auto const& [id, b] : g_bands)
            n += uint32(b.members.size());
        return n;
    }

    Band* FindBand(uint32 id)
    {
        auto it = g_bands.find(id);
        return it == g_bands.end() ? nullptr : &it->second;
    }

    // ------------------------------------------------------------------------------------------------ checks
    bool AreaFlagsForbid(uint32 id)
    {
        AreaTableEntry const* a = sAreaTableStore.LookupEntry(id);
        return a && (a->IsSanctuary() || (a->flags & AREA_FLAG_CAPITAL));
    }

    // Outdoor, open-world, not a city/sanctuary, not prohibited by playerbots or our blacklist.
    bool LocationAllowed(Player* p)
    {
        Map* map = p->GetMap();
        if (!map || map->Instanceable() || map->IsBattlegroundOrArena())
            return false;
        uint32 zone = p->GetZoneId(), area = p->GetAreaId();
        if (cfg.zoneBlacklist.count(zone) || cfg.zoneBlacklist.count(area))
            return false;
        if (AreaFlagsForbid(zone) || AreaFlagsForbid(area))
            return false;
        if (p->pvpInfo.IsInNoPvPArea)
            return false;
        return !sPlayerbotAIConfig.IsPvpProhibited(zone, area);
    }

    bool Busy(Player* p)
    {
        return !p->IsInWorld() || p->IsBeingTeleported() || p->IsInFlight() || p->InBattleground() || p->InArena() ||
               p->InBattlegroundQueue() || p->IsUsingLfg();
    }

    // An idle random bot that may be pulled into a band.
    bool IsIdleCandidate(Player* p)
    {
        PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
        if (!ai || IsSelfBot(p) || !sRandomPlayerbotMgr.IsRandomBot(p))
            return false;
        if (ai->GetMaster() || p->GetGroup() || g_memberSet.count(p->GetGUID().GetRawValue()))
            return false;
        if (!p->IsAlive() || p->IsInCombat() || Busy(p) || p->duel || p->HasUnitState(UNIT_STATE_ROOT))
            return false;
        if (p->GetLevel() < cfg.minLevel)
            return false;
        if (BotTactics::GetPvpOverride(p->GetGUID()) >= 0)  // bench / gate duels own it
            return false;
        if (ai->HasStrategy("stay", BOT_STATE_NON_COMBAT))  // gate duels crowd
            return false;
        return LocationAllowed(p);
    }

    bool IsHealer(Player* p) { return PlayerbotAI::IsHeal(p, true); }

    bool IsTankish(Player* p)
    {
        uint8 c = p->getClass();
        return PlayerbotAI::IsTank(p, true) || c == CLASS_WARRIOR || c == CLASS_PALADIN || c == CLASS_DEATH_KNIGHT;
    }

    float BandAvgLevel(Band const& b)
    {
        uint32 sum = 0, n = 0;
        for (ObjectGuid const& g : b.members)
            if (Player* p = ObjectAccessor::FindPlayer(g))
            {
                sum += p->GetLevel();
                ++n;
            }
        return n ? float(sum) / float(n) : 0.0f;
    }

    void LevelSpan(Band const& b, uint32& lo, uint32& hi)
    {
        lo = 255;
        hi = 0;
        for (ObjectGuid const& g : b.members)
            if (Player* p = ObjectAccessor::FindPlayer(g))
            {
                lo = std::min<uint32>(lo, p->GetLevel());
                hi = std::max<uint32>(hi, p->GetLevel());
            }
        if (lo > hi)
            lo = hi = 0;
    }

    // ------------------------------------------------------------------------------------------------ AI setup
    void SuppressRandomBotUpdate(PlayerbotAI* ai)
    {
        if (AiObjectContext* ctx = ai->GetAiObjectContext())
            if (Value<bool>* v = ctx->GetValue<bool>("random bot update"))
                v->Set(false);
    }

    // Re-applied every sweep: ResetStrategies (talent change, duel accept, ...) may wipe our changes.
    void ApplyMemberAI(Band& b, Player* p, Player* leader, bool initial)
    {
        PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
        if (!ai)
            return;
        SuppressRandomBotUpdate(ai);
        bool isLeader = p == leader;
        if (!isLeader && ai->GetMaster() != leader)
            ai->SetMaster(leader);
        if (initial)
        {
            ai->ResetStrategies();  // leader: grind + new rpg (own leader); member: follow the master
            if (!isLeader)
                ai->ChangeStrategy("+follow,-lfg,-bg", BOT_STATE_NON_COMBAT);
            else
                ai->ChangeStrategy("-lfg,-bg", BOT_STATE_NON_COMBAT);
            ai->Reset();
        }
        else
        {
            if (!isLeader && !ai->HasStrategy("follow", BOT_STATE_NON_COMBAT))
                ai->ChangeStrategy("+follow", BOT_STATE_NON_COMBAT);
            if (ai->HasStrategy("lfg", BOT_STATE_NON_COMBAT))
                ai->ChangeStrategy("-lfg", BOT_STATE_NON_COMBAT);
            if (ai->HasStrategy("bg", BOT_STATE_NON_COMBAT))
                ai->ChangeStrategy("-bg", BOT_STATE_NON_COMBAT);
        }
        if (isLeader && b.state == BandState::Hunting && ai->HasStrategy("grind", BOT_STATE_NON_COMBAT))
            ai->ChangeStrategy("-grind", BOT_STATE_NON_COMBAT);  // don't stop for mobs on the way
        // No lone aggression inside a band: stock "pvp" makes each bot charge any enemy player it sees (live: a
        // stealthed rogue ran ahead and died alone). The coordinator engages for the whole band; members still
        // defend themselves through normal combat. ResetStrategies() on release restores it.
        if (ai->HasStrategy("pvp", BOT_STATE_NON_COMBAT))
            ai->ChangeStrategy("-pvp", BOT_STATE_NON_COMBAT);
        if (cfg.useBtPvp && !b.overridden.count(p->GetGUID()) && BotTactics::GetPvpOverride(p->GetGUID()) < 0)
        {
            BotTactics::SetPvpOverride(p->GetGUID(), 1);
            b.overridden.insert(p->GetGUID());
        }
    }

    // Undo everything for one bot (still online or not).
    void ReleaseMember(Band& b, ObjectGuid guid, Player* p)
    {
        if (b.overridden.erase(guid))
            BotTactics::SetPvpOverride(guid, -1);
        if (!p)
            return;
        PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
        if (!ai)
            return;
        if (ai->GetMaster() && GET_PLAYERBOT_AI(ai->GetMaster()))  // bot master = our leader
            ai->SetMaster(nullptr);
        ai->rpgInfo.ChangeToIdle();
        ai->ResetStrategies();
    }

    void FlagPlayer(Player* p)
    {
        if (!p || !p->IsAlive() || p->IsGameMaster())
            return;
        // Same as being hit by / hitting an enemy: flagged now, the flag drops 5 min after leaving combat (friendly
        // area). Hostile territory keeps it anyway.
        p->UpdatePvP(true);
    }

    // ------------------------------------------------------------------------------------------------ dissolve
    void Dissolve(uint32 id, std::string const& reason)
    {
        Band* bp = FindBand(id);
        if (!bp)
            return;
        Band& b = *bp;

        // End a mutual band fight cleanly.
        for (auto& [oid, o] : g_bands)
            if (o.targetBand == id)
            {
                o.targetBand = 0;
                o.state = BandState::Resting;
                o.restUntilMs = g_now + uint64(cfg.bandRestMin) * MINUTE * IN_MILLISECONDS;
                if (Player* ol = ObjectAccessor::FindPlayer(o.leader))
                    if (PlayerbotAI* ai = GET_PLAYERBOT_AI(ol))
                    {
                        ai->rpgInfo.ChangeToIdle();
                        if (!ai->HasStrategy("grind", BOT_STATE_NON_COMBAT))
                            ai->ChangeStrategy("+grind", BOT_STATE_NON_COMBAT);
                    }
            }

        // Disband the group if it is still ours (leader is the group leader).
        Group* grp = nullptr;
        for (ObjectGuid const& g : b.members)
            if (Player* p = ObjectAccessor::FindPlayer(g))
                if (Group* pg = p->GetGroup())
                    if (pg->GetLeaderGUID() == b.leader && !pg->isBGGroup() && !pg->isBFGroup() && !pg->isLFGGroup())
                    {
                        grp = pg;
                        break;
                    }
        if (grp)
            grp->Disband();  // deletes the group

        for (ObjectGuid const& g : b.members)
            ReleaseMember(b, g, ObjectAccessor::FindPlayer(g));
        for (ObjectGuid const& g : b.overridden)
            BotTactics::SetPvpOverride(g, -1);

        LOG_INFO("module", "[Warband] #{} {} dissolved in {} ({} members, {} min old): {}", b.id, TeamName(b.team),
                 ZoneName(b.zoneId), uint32(b.members.size()), uint32((g_now - b.bornMs) / MINUTE / IN_MILLISECONDS),
                 reason);
        g_bands.erase(id);
        RebuildMemberSet();
    }

    void DissolveAll(std::string const& reason)
    {
        std::vector<uint32> ids;
        for (auto const& [id, b] : g_bands)
            ids.push_back(id);
        for (uint32 id : ids)
            Dissolve(id, reason);
    }

    // ------------------------------------------------------------------------------------------------ formation
    // Build a band from candidates (all same team, same map). seedOrder: seeds tried in this order.
    bool FormBand(std::vector<Player*> const& candidates, std::vector<Player*> const& seedOrder, std::string const& why)
    {
        if (candidates.size() < MIN_BAND)
            return false;
        uint32 room = cfg.maxBots > TotalMembers() ? cfg.maxBots - TotalMembers() : 0;
        uint32 want = std::min(cfg.bandSize, room);
        if (want < MIN_BAND)
            return false;

        Player* bestSeed = nullptr;
        std::vector<Player*> bestNeigh;
        uint32 tries = 0;
        for (Player* seed : seedOrder)
        {
            if (++tries > 40)
                break;
            std::vector<Player*> neigh;
            for (Player* c : candidates)
            {
                if (c == seed || c->GetMapId() != seed->GetMapId())
                    continue;
                if (std::abs(int32(c->GetLevel()) - int32(seed->GetLevel())) > int32(cfg.levelRange))
                    continue;
                if (seed->GetExactDist2d(c) > cfg.gatherRadius)
                    continue;
                neigh.push_back(c);
            }
            if (neigh.size() > bestNeigh.size())
            {
                bestSeed = seed;
                bestNeigh = std::move(neigh);
            }
            if (bestNeigh.size() + 1 >= want)
                break;
        }
        if (!bestSeed || bestNeigh.size() + 1 < MIN_BAND)
            return false;

        Player* leader = bestSeed;
        std::sort(bestNeigh.begin(), bestNeigh.end(),
                  [leader](Player* a, Player* b) { return leader->GetExactDist2d(a) < leader->GetExactDist2d(b); });

        std::vector<Player*> picked;
        bool haveHealer = IsHealer(leader), haveTank = IsTankish(leader);
        auto take = [&](auto pred)
        {
            for (Player* c : bestNeigh)
                if (picked.size() + 1 < want && pred(c) && std::find(picked.begin(), picked.end(), c) == picked.end())
                {
                    picked.push_back(c);
                    return true;
                }
            return false;
        };
        if (!haveHealer)
            haveHealer = take([](Player* c) { return IsHealer(c); });
        if (!haveTank)
            haveTank = take([](Player* c) { return IsTankish(c) && !IsHealer(c); });
        // Fill, but avoid a second healer while non-healers are available.
        while (picked.size() + 1 < want && take([&](Player* c) { return !haveHealer || !IsHealer(c); }))
        {
        }
        // Last resort: anyone, but never more than 2 healers (live: a band formed with 3 healers).
        auto healers = [&]() { return uint32(IsHealer(leader)) + uint32(std::count_if(picked.begin(), picked.end(), [](Player* c) { return IsHealer(c); })); };
        while (picked.size() + 1 < want && take([&](Player* c) { return !IsHealer(c) || healers() < 2; }))
        {
        }
        if (picked.size() + 1 < MIN_BAND)
            return false;

        Group* grp = new Group();
        if (!grp->Create(leader))
        {
            delete grp;
            return false;
        }
        sGroupMgr->AddGroup(grp);

        Band b;
        b.id = g_nextBandId++;
        b.team = leader->GetTeamId();
        b.mapId = leader->GetMapId();
        b.zoneId = leader->GetZoneId();
        b.leader = leader->GetGUID();
        b.members.push_back(leader->GetGUID());
        for (Player* m : picked)
            if (grp->AddMember(m))
                b.members.push_back(m->GetGUID());
        if (b.members.size() < MIN_BAND)
        {
            grp->Disband();
            return false;
        }
        b.state = BandState::Gathering;
        b.bornMs = g_now;
        b.dieAtMs = g_now + uint64(urand(cfg.lifetimeMin, cfg.lifetimeMax)) * MINUTE * IN_MILLISECONDS;
        b.nextEvalMs = g_now + uint64(cfg.huntEvalSec) * IN_MILLISECONDS;

        std::string names;
        uint32 lo = 255, hi = 0;
        for (ObjectGuid const& g : b.members)
        {
            Player* p = ObjectAccessor::FindPlayer(g);
            if (!p)
                continue;
            ApplyMemberAI(b, p, leader, true);
            if (p != leader && cfg.gatherTeleportYards > 0.0f && p->GetExactDist(leader) > cfg.gatherTeleportYards)
                p->NearTeleportTo(leader->GetPositionX() + frand(-3.0f, 3.0f), leader->GetPositionY() + frand(-3.0f, 3.0f),
                                  leader->GetPositionZ() + 0.5f, leader->GetOrientation());
            lo = std::min<uint32>(lo, p->GetLevel());
            hi = std::max<uint32>(hi, p->GetLevel());
            if (!names.empty())
                names += ", ";
            names += p->GetName();
            if (IsHealer(p))
                names += "(H)";
            else if (IsTankish(p))
                names += "(T)";
        }
        LOG_INFO("module", "[Warband] #{} {} formed in {} ({}), lvl {}-{}, life {} min, leader {}: {}", b.id,
                 TeamName(b.team), ZoneName(b.zoneId), why, lo, hi, uint32((b.dieAtMs - g_now) / MINUTE / IN_MILLISECONDS),
                 leader->GetName(), names);
        ++g_formedTotal;
        g_bands[b.id] = std::move(b);
        RebuildMemberSet();
        return true;
    }

    uint32 BandsInZone(uint32 mapId, uint32 zoneId, TeamId team)
    {
        uint32 n = 0;
        for (auto const& [id, b] : g_bands)
            if (b.mapId == mapId && b.zoneId == zoneId && b.team == team)
                ++n;
        return n;
    }

    // Candidates of `team` in (map, zone) with level within [minLvl, maxLvl].
    std::vector<Player*> CollectCandidates(uint32 mapId, uint32 zoneId, TeamId team, uint32 minLvl, uint32 maxLvl)
    {
        std::vector<Player*> out;
        for (auto const& [guid, p] : ObjectAccessor::GetPlayers())
        {
            if (!p || p->GetMapId() != mapId || p->GetZoneId() != zoneId || p->GetTeamId() != team)
                continue;
            if (p->GetLevel() < minLvl || p->GetLevel() > maxLvl)
                continue;
            if (IsIdleCandidate(p))
                out.push_back(p);
        }
        return out;
    }

    void TryFormInZone(uint32 mapId, uint32 zoneId, TeamId team, uint8 refLevel)
    {
        if (BandsInZone(mapId, zoneId, team) >= cfg.maxBandsPerZone)
            return;
        uint32 minLvl = refLevel > cfg.levelRange ? refLevel - cfg.levelRange : 1;
        uint32 maxLvl = refLevel + cfg.levelRange;
        std::vector<Player*> cand = CollectCandidates(mapId, zoneId, team, minLvl, maxLvl);
        if (cand.size() < MIN_BAND)
        {
            Dbg(Acore::StringFormat("{} {}: only {} idle candidates lvl {}-{}", TeamName(team), ZoneName(zoneId),
                                    uint32(cand.size()), minLvl, maxLvl));
            return;
        }
        std::vector<Player*> seeds = cand;
        for (size_t i = seeds.size(); i > 1; --i)
            std::swap(seeds[i - 1], seeds[urand(0, uint32(i - 1))]);
        if (!FormBand(cand, seeds, Acore::StringFormat("ref lvl {}", refLevel)))
            Dbg(Acore::StringFormat("{} {}: {} candidates but no cluster of {} within {} yd", TeamName(team),
                                    ZoneName(zoneId), uint32(cand.size()), MIN_BAND, cfg.gatherRadius));
    }

    void FormationPass()
    {
        // zone -> real players there (the ones that make bots active)
        std::unordered_map<uint64, std::vector<RealPlayerInfo const*>> zones;
        for (RealPlayerInfo const& rp : g_realPlayers)
            zones[ZoneKey(rp.mapId, rp.zoneId)].push_back(&rp);

        for (auto it = g_zoneNextForm.begin(); it != g_zoneNextForm.end();)
            it = zones.count(it->first) ? std::next(it) : g_zoneNextForm.erase(it);

        for (auto const& [key, players] : zones)
        {
            uint64 intervalMs = uint64(cfg.formIntervalSec) * IN_MILLISECONDS;
            auto nf = g_zoneNextForm.find(key);
            if (nf == g_zoneNextForm.end())
            {
                g_zoneNextForm[key] = g_now + uint64(intervalMs * frand(0.5f, 1.5f));
                continue;
            }
            if (g_now < nf->second)
                continue;
            nf->second = g_now + uint64(intervalMs * frand(0.5f, 1.5f));

            Player* any = ObjectAccessor::FindPlayer(players.front()->guid);
            if (!any || !LocationAllowed(any))
                continue;  // the player stands in a city / sanctuary / blacklisted zone

            for (TeamId team : {TEAM_ALLIANCE, TEAM_HORDE})
            {
                if (urand(1, 100) > cfg.formChancePct)
                    continue;
                if (TotalMembers() + MIN_BAND > cfg.maxBots)
                    return;
                // Level reference: a real player of the other faction if there is one (the band's prey).
                std::vector<RealPlayerInfo const*> refs;
                for (RealPlayerInfo const* rp : players)
                    if (rp->team != team)
                        refs.push_back(rp);
                if (refs.empty())
                    refs = players;
                RealPlayerInfo const* ref = refs[urand(0, uint32(refs.size() - 1))];
                TryFormInZone(ref->mapId, ref->zoneId, team, ref->level);
            }
        }
    }

    // ------------------------------------------------------------------------------------------------ hunting
    bool PlayerHuntable(Player* t)
    {
        return t && t->IsInWorld() && t->IsAlive() && !t->HasPlayerFlag(PLAYER_FLAGS_GHOST) && !t->IsInFlight() &&
               !t->IsBeingTeleported() && !t->IsGameMaster() && t->isGMVisible() && LocationAllowed(t);
    }

    bool PlayerTargetedByBand(ObjectGuid g, uint32 exceptBand)
    {
        for (auto const& [id, b] : g_bands)
            if (id != exceptBand && b.state == BandState::Hunting && b.targetPlayer == g)
                return true;
        return false;
    }

    void WarnPlayer(Player* t, TeamId bandTeam)
    {
        if (!cfg.warnTarget || !t || !IsRealPlayer(t))
            return;
        ChatHandler(t->GetSession())
            .SendSysMessage(Acore::StringFormat("|cffff2020A {} war-band has spotted you!|r", TeamName(bandTeam)));
    }

    // Target's group (real players and their bots) nearby: flag them and warn the real ones.
    void FlagAndWarnTargetGroup(Player* t, TeamId bandTeam, bool warn)
    {
        std::vector<Player*> list{t};
        if (Group* g = t->GetGroup())
            for (GroupReference* ref = g->GetFirstMember(); ref; ref = ref->next())
                if (Player* m = ref->GetSource())
                    if (m != t && m->IsInWorld() && m->GetMapId() == t->GetMapId() && m->GetExactDist(t) < 100.0f)
                        list.push_back(m);
        for (Player* m : list)
        {
            if (cfg.flagTarget)
                FlagPlayer(m);
            if (warn)
                WarnPlayer(m, bandTeam);
        }
    }

    void CommitPlayer(Band& b, Player* leader, Player* t, bool forced)
    {
        b.state = BandState::Hunting;
        b.targetPlayer = t->GetGUID();
        b.targetBand = 0;
        b.forced = forced;
        b.engaged = false;
        b.regroupStartMs = 0;
        b.regrouped = false;
        b.huntStartMs = g_now;
        b.lastSteerMs = 0;
        b.lastFlagMs = g_now;
        g_playerCooldown[t->GetGUID().GetRawValue()] =
            g_now + uint64(cfg.targetCooldownMin) * MINUTE * IN_MILLISECONDS;
        FlagAndWarnTargetGroup(t, b.team, true);
        for (ObjectGuid const& g : b.members)
            if (Player* p = ObjectAccessor::FindPlayer(g))
                FlagPlayer(p);  // fair: the prey may strike first
        ++g_huntsTotal;
        LOG_INFO("module", "[Warband] #{} {} hunts player {} (lvl {}) in {}, {:.0f} yd{}", b.id, TeamName(b.team),
                 t->GetName(), t->GetLevel(), ZoneName(t->GetZoneId()), leader->GetExactDist(t),
                 forced ? " (forced)" : "");
    }

    void CommitBand(Band& b, Player* leader, Band& o)
    {
        auto start = [](Band& x, uint32 otherId)
        {
            x.state = BandState::Hunting;
            x.targetPlayer = ObjectGuid::Empty;
            x.targetBand = otherId;
            x.forced = false;
            x.engaged = false;
            x.regroupStartMs = 0;
            x.regrouped = false;
            x.huntStartMs = g_now;
            x.lastSteerMs = 0;
            x.lastFlagMs = g_now;
            for (ObjectGuid const& g : x.members)
                if (Player* p = ObjectAccessor::FindPlayer(g))
                    FlagPlayer(p);
        };
        start(b, o.id);
        if (o.state != BandState::Hunting)
            start(o, b.id);  // they notice and come at us
        ++g_huntsTotal;
        Player* ol = ObjectAccessor::FindPlayer(o.leader);
        LOG_INFO("module", "[Warband] #{} {} hunts band #{} {} in {}, {:.0f} yd", b.id, TeamName(b.team), o.id,
                 TeamName(o.team), ZoneName(b.zoneId), ol ? leader->GetExactDist(ol) : -1.0f);
    }

    void EndHunt(Band& b, std::string const& reason, bool success)
    {
        if (b.state != BandState::Hunting)
            return;
        if (!b.targetPlayer.IsEmpty())
        {
            g_playerCooldown[b.targetPlayer.GetRawValue()] =
                g_now + uint64(cfg.targetCooldownMin) * MINUTE * IN_MILLISECONDS;
            if (success)
                g_playerDiedToBand[b.targetPlayer.GetRawValue()] = g_now;
        }
        if (success)
            ++g_killsTotal;
        uint32 otherBand = b.targetBand;
        b.state = b.engaged || success ? BandState::Resting : BandState::Roaming;
        b.restUntilMs = g_now + uint64(cfg.bandRestMin) * MINUTE * IN_MILLISECONDS;
        b.nextEvalMs = g_now + uint64(cfg.huntEvalSec) * IN_MILLISECONDS;
        b.targetPlayer = ObjectGuid::Empty;
        b.targetBand = 0;
        b.forced = false;
        b.engaged = false;
        b.regroupStartMs = 0;
        b.regrouped = false;
        if (Player* leader = ObjectAccessor::FindPlayer(b.leader))
            if (PlayerbotAI* ai = GET_PLAYERBOT_AI(leader))
            {
                ai->rpgInfo.ChangeToIdle();
                if (!ai->HasStrategy("grind", BOT_STATE_NON_COMBAT))
                    ai->ChangeStrategy("+grind", BOT_STATE_NON_COMBAT);
            }
        LOG_INFO("module", "[Warband] #{} {} hunt over: {}", b.id, TeamName(b.team), reason);
        if (Band* o = FindBand(otherBand))
            if (o->targetBand == b.id)
                EndHunt(*o, success ? "lost the band fight" : reason, false);
    }

    void EvaluateHunt(Band& b, Player* leader)
    {
        if (g_now < b.nextEvalMs)
            return;
        b.nextEvalMs = g_now + uint64(cfg.huntEvalSec * IN_MILLISECONDS * frand(0.5f, 1.5f));
        // Grinding leaders are in combat with mobs most of the time; only a fight with a player blocks the decision
        // (live 2026-11-07: with IsInCombat() here bands formed but never hunted the player).
        Unit* lv = leader->GetVictim();
        if (!leader->IsAlive() || (lv && lv->IsPlayer()) || !LocationAllowed(leader))
            return;
        float avg = BandAvgLevel(b);

        // (a) enemy real player
        Player* best = nullptr;
        float bestDist = cfg.huntRadius;
        for (RealPlayerInfo const& rp : g_realPlayers)
        {
            if (rp.team == b.team || rp.mapId != leader->GetMapId())
                continue;
            if (float(rp.level) > avg + float(cfg.maxLevelGap) || float(rp.level) + float(cfg.maxLevelGapBelow) < avg)
                continue;
            uint64 raw = rp.guid.GetRawValue();
            auto cd = g_playerCooldown.find(raw);
            if (cd != g_playerCooldown.end() && cd->second > g_now)
                continue;
            auto died = g_playerDiedToBand.find(raw);
            if (died != g_playerDiedToBand.end() && g_now - died->second < RECENT_DEATH_MS)
                continue;
            if (PlayerTargetedByBand(rp.guid, b.id))
                continue;
            Player* t = ObjectAccessor::FindPlayer(rp.guid);
            if (!PlayerHuntable(t))
                continue;
            float d = leader->GetExactDist(t);
            if (d <= bestDist)
            {
                best = t;
                bestDist = d;
            }
        }
        if (best)
        {
            if (urand(1, 100) <= cfg.huntChancePct)
                CommitPlayer(b, leader, best, false);
            else
                Dbg(Acore::StringFormat("#{} sees {} at {:.0f} yd, lets him pass this time", b.id, best->GetName(), bestDist));
            return;
        }

        // (b) enemy band
        if (urand(1, 100) > cfg.bandVsBandPct)
            return;
        Band* bestBand = nullptr;
        bestDist = cfg.huntRadius;
        for (auto& [id, o] : g_bands)
        {
            if (o.team == b.team || o.mapId != b.mapId || o.state == BandState::Hunting ||
                o.state == BandState::Gathering)
                continue;
            if (std::fabs(BandAvgLevel(o) - avg) > float(cfg.maxLevelGap))
                continue;
            Player* ol = ObjectAccessor::FindPlayer(o.leader);
            if (!ol || !ol->IsInWorld() || ol->GetMapId() != leader->GetMapId() || !LocationAllowed(ol))
                continue;
            float d = leader->GetExactDist(ol);
            if (d <= bestDist)
            {
                bestBand = &o;
                bestDist = d;
            }
        }
        if (bestBand && urand(1, 100) <= cfg.huntChancePct)
            CommitBand(b, leader, *bestBand);
    }

    void AttackWith(Player* p, Unit* victim)
    {
        PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
        if (!ai || !p->IsAlive() || p->GetVictim() == victim)
            return;
        if (!p->IsValidAttackTarget(victim))
            return;
        p->SetSelection(victim->GetGUID());
        ai->GetAiObjectContext()->GetValue<Unit*>("current target")->Set(victim);
        ai->ChangeEngine(BOT_STATE_COMBAT);
        p->Attack(victim, p->IsWithinMeleeRange(victim) || !PlayerbotAI::IsRanged(p));
    }

    // Hunting bands: steering and engagement (every FAST_TICK_MS).
    void HuntTick(Band& b)
    {
        Player* leader = ObjectAccessor::FindPlayer(b.leader);
        if (!leader || !leader->IsInWorld())
            return;  // the sweep dissolves it

        // Resolve the target position and the list of enemies.
        Player* tp = nullptr;
        std::vector<Player*> enemies;
        if (!b.targetPlayer.IsEmpty())
        {
            tp = ObjectAccessor::FindPlayer(b.targetPlayer);
            if (!tp || !tp->IsInWorld() || tp->GetMapId() != leader->GetMapId())
                return EndHunt(b, "target gone", false);
            if (!tp->IsAlive())
                return EndHunt(b, b.engaged ? "target killed" : "target died", b.engaged);
            if (!b.forced && (tp->IsInFlight() || !LocationAllowed(tp)))
                return EndHunt(b, "target escaped (flight / safe area)", false);
            enemies.push_back(tp);
        }
        else if (Band* o = FindBand(b.targetBand))
        {
            for (ObjectGuid const& g : o->members)
                if (Player* e = ObjectAccessor::FindPlayer(g))
                    if (e->IsInWorld() && e->IsAlive() && e->GetMapId() == leader->GetMapId())
                        enemies.push_back(e);
            if (enemies.empty())
                return EndHunt(b, "enemy band wiped", b.engaged);
            tp = ObjectAccessor::FindPlayer(o->leader);
            if (!tp || !tp->IsAlive() || tp->GetMapId() != leader->GetMapId())
                tp = enemies.front();
        }
        else
            return EndHunt(b, "enemy band gone", false);

        // Own side alive?
        std::vector<Player*> own;
        for (ObjectGuid const& g : b.members)
            if (Player* p = ObjectAccessor::FindPlayer(g))
                if (p->IsInWorld() && p->IsAlive() && p->GetMapId() == leader->GetMapId())
                    own.push_back(p);
        if (own.empty())
            return EndHunt(b, "band wiped", false);

        float dist = leader->GetExactDist(tp);
        uint64 timeoutMs = uint64(cfg.huntTimeoutSec) * IN_MILLISECONDS;
        if (b.engaged && leader->IsInCombat())
            timeoutMs *= 2;  // let a running fight finish
        if (g_now - b.huntStartMs > timeoutMs)
            return EndHunt(b, "timeout", false);
        if (!b.forced && dist > 2.0f * cfg.huntRadius)
            return EndHunt(b, Acore::StringFormat("target out of range ({:.0f} yd)", dist), false);

        // Keep the prey flagged during the hunt (refresh the 5-min timer).
        if (cfg.flagTarget && g_now - b.lastFlagMs > 30 * IN_MILLISECONDS)
        {
            b.lastFlagMs = g_now;
            for (Player* e : enemies)
                FlagPlayer(e);
        }

        // Someone already fighting the prey (they struck first, or a member got in range): everyone goes in now.
        if (!b.engaged)
            for (Player* p : own)
            {
                Unit* v = p->GetVictim();
                if (p->IsInCombat() && v && std::find(enemies.begin(), enemies.end(), v) != enemies.end())
                {
                    b.engaged = true;
                    Dbg(Acore::StringFormat("#{} engages: {} is already fighting {}", b.id, p->GetName(), v->GetName()));
                    break;
                }
                for (Player* e : enemies)
                    if (e->GetVictim() == p)
                    {
                        b.engaged = true;
                        Dbg(Acore::StringFormat("#{} engages: {} attacked {}", b.id, e->GetName(), p->GetName()));
                        break;
                    }
                if (b.engaged)
                    break;
            }

        // Regroup: stop short of the prey until the band is together (or REGROUP_MAX_MS passed), then go in as one.
        if (!b.engaged && !b.regrouped && dist <= REGROUP_YARDS && leader->IsAlive() && !leader->IsInCombat())
        {
            if (!b.regroupStartMs)
            {
                b.regroupStartMs = g_now;
                if (PlayerbotAI* ai = GET_PLAYERBOT_AI(leader))
                    ai->rpgInfo.ChangeToIdle();
                leader->StopMoving();
                leader->GetMotionMaster()->Clear();
                Dbg(Acore::StringFormat("#{} regrouping {:.0f} yd from {}", b.id, dist, tp->GetName()));
            }
            bool together = true;
            for (Player* p : own)
                if (p != leader && p->GetExactDist(leader) > TOGETHER_YARDS)
                {
                    together = false;
                    break;
                }
            if (!together && g_now - b.regroupStartMs < REGROUP_MAX_MS)
                return;  // hold position, followers catch up
            b.regrouped = true;
            b.lastSteerMs = 0;  // steer again right away
            Dbg(Acore::StringFormat("#{} regrouped ({}), moving in", b.id, together ? "together" : "timeout"));
        }

        if (!b.engaged && dist <= cfg.engageYards)
        {
            b.engaged = true;
            Dbg(Acore::StringFormat("#{} engages {} ({:.0f} yd)", b.id, tp->GetName(), dist));
        }

        if (!b.engaged)
        {
            // Steer the leader (members follow it).
            if (g_now - b.lastSteerMs >= STEER_MS && leader->IsAlive() && !leader->IsInCombat())
            {
                b.lastSteerMs = g_now;
                float x = tp->GetPositionX(), y = tp->GetPositionY(), z = tp->GetPositionZ();
                if (tp->isMoving())
                {
                    float o = tp->GetOrientation();
                    x += 6.0f * std::cos(o);
                    y += 6.0f * std::sin(o);
                    tp->UpdateGroundPositionZ(x, y, z);
                }
                if (PlayerbotAI* ai = GET_PLAYERBOT_AI(leader))
                {
                    ai->rpgInfo.ChangeToGoGrind(WorldPosition(tp->GetMapId(), x, y, z));
                    if (ai->HasStrategy("grind", BOT_STATE_NON_COMBAT))
                        ai->ChangeStrategy("-grind", BOT_STATE_NON_COMBAT);
                }
            }
            return;
        }

        // Engaged: every alive member attacks directly (healers keep healing).
        for (Player* p : own)
        {
            if (IsHealer(p))
                continue;
            Player* victim = nullptr;
            if (!b.targetPlayer.IsEmpty())
                victim = tp;
            else
            {
                float bd = 1e9f;
                for (Player* e : enemies)
                {
                    float d = p->GetExactDist(e);
                    if (d < bd)
                    {
                        bd = d;
                        victim = e;
                    }
                }
            }
            if (!victim || p->GetExactDist(victim) > 2.0f * cfg.engageYards)
                continue;
            if (!p->IsValidAttackTarget(victim) && cfg.flagTarget)
                FlagPlayer(victim);
            AttackWith(p, victim);
        }
    }

    // ------------------------------------------------------------------------------------------------ upkeep
    bool RealPlayerInZone(uint32 mapId, uint32 zoneId)
    {
        for (RealPlayerInfo const& rp : g_realPlayers)
            if (rp.mapId == mapId && rp.zoneId == zoneId)
                return true;
        return false;
    }

    // Returns false when the band was dissolved.
    bool MaintainBand(uint32 id)
    {
        Band& b = g_bands[id];
        Player* leader = ObjectAccessor::FindPlayer(b.leader);
        if (!leader || !leader->IsInWorld())
            return Dissolve(id, "leader offline"), false;
        if (leader->GetMapId() != b.mapId || leader->GetMap()->Instanceable() || leader->InBattleground())
            return Dissolve(id, "leader left the map"), false;
        Group* grp = leader->GetGroup();
        if (!grp || grp->GetLeaderGUID() != b.leader)
            return Dissolve(id, "group lost"), false;
        b.zoneId = leader->GetZoneId();

        if (g_now >= b.dieAtMs && !(b.state == BandState::Hunting && b.engaged))
            return Dissolve(id, "lifetime over"), false;

        // Members: drop the ones that left / strayed; re-apply AI tweaks.
        uint32 alive = 0, gathered = 0;
        std::vector<ObjectGuid> keep;
        for (ObjectGuid const& g : b.members)
        {
            Player* p = ObjectAccessor::FindPlayer(g);
            if (!p || !p->IsInWorld() || p->GetGroup() != grp)
            {
                ReleaseMember(b, g, p);
                Dbg(Acore::StringFormat("#{} lost member {}", b.id, p ? p->GetName() : g.ToString()));
                continue;
            }
            if (p != leader && (p->GetMapId() != leader->GetMapId() ||
                                (p->IsAlive() && leader->IsAlive() && p->GetExactDist(leader) > DROP_YARDS)))
            {
                if (grp->GetMembersCount() <= MIN_BAND)  // removing would auto-disband the group
                    return Dissolve(id, Acore::StringFormat("member {} strayed, too few left", p->GetName())), false;
                grp->RemoveMember(g);
                ReleaseMember(b, g, p);
                Dbg(Acore::StringFormat("#{} dropped {} (too far from the leader)", b.id, p->GetName()));
                continue;
            }
            keep.push_back(g);
            ApplyMemberAI(b, p, leader, false);
            if (p->IsAlive())
            {
                ++alive;
                if (p == leader || p->GetExactDist(leader) < 30.0f)
                    ++gathered;
                if (p != leader && p->GetExactDist(leader) > RESTEER_YARDS && !p->IsInCombat())
                    if (PlayerbotAI* ai = GET_PLAYERBOT_AI(p))
                        ai->rpgInfo.ChangeToIdle();  // follow is what brings it back
            }
        }
        b.members.swap(keep);
        RebuildMemberSet();
        if (b.members.size() < MIN_BAND)
            return Dissolve(id, "fewer than 3 members"), false;

        if (alive == 0)
        {
            if (!b.wipedSinceMs)
                b.wipedSinceMs = g_now;
            else if (g_now - b.wipedSinceMs > WIPE_DISSOLVE_MS)
                return Dissolve(id, "wiped"), false;
        }
        else
            b.wipedSinceMs = 0;

        if (!leader->IsAlive())
        {
            if (!b.leaderDeadSinceMs)
                b.leaderDeadSinceMs = g_now;
            else if (g_now - b.leaderDeadSinceMs > LEADER_DEAD_DISSOLVE_MS)
                return Dissolve(id, "leader dead too long"), false;
        }
        else
            b.leaderDeadSinceMs = 0;

        if (!RealPlayerInZone(b.mapId, b.zoneId))
        {
            if (!b.noPlayerSinceMs)
                b.noPlayerSinceMs = g_now;
            else if (g_now - b.noPlayerSinceMs > NO_PLAYER_DISSOLVE_MS)
                return Dissolve(id, "no real player in the zone"), false;
        }
        else
            b.noPlayerSinceMs = 0;

        switch (b.state)
        {
            case BandState::Gathering:
                if (gathered >= alive || g_now - b.bornMs > GATHER_MAX_MS)
                {
                    b.state = BandState::Roaming;
                    Dbg(Acore::StringFormat("#{} gathered ({}/{})", b.id, gathered, alive));
                }
                break;
            case BandState::Resting:
                if (g_now >= b.restUntilMs)
                    b.state = BandState::Roaming;
                break;
            case BandState::Roaming:
                EvaluateHunt(b, leader);
                break;
            case BandState::Hunting:
                break;
        }
        return true;
    }

    void Sweep()
    {
        // Snapshot of the real players (no PlayerbotAI attached).
        g_realPlayers.clear();
        for (auto const& [guid, p] : ObjectAccessor::GetPlayers())
        {
            if (!p || !p->IsInWorld() || !IsRealPlayer(p))
                continue;
            g_realPlayers.push_back({p->GetGUID(), p->GetMapId(), p->GetZoneId(), p->GetTeamId(), uint8(p->GetLevel())});
        }

        std::vector<uint32> ids;
        for (auto const& [id, b] : g_bands)
            ids.push_back(id);
        for (uint32 id : ids)
            if (g_bands.count(id))
                MaintainBand(id);

        FormationPass();

        // Expire old bookkeeping.
        for (auto it = g_playerCooldown.begin(); it != g_playerCooldown.end();)
            it = it->second <= g_now ? g_playerCooldown.erase(it) : std::next(it);
        for (auto it = g_playerDiedToBand.begin(); it != g_playerDiedToBand.end();)
            it = g_now - it->second > RECENT_DEATH_MS ? g_playerDiedToBand.erase(it) : std::next(it);
    }

    void FastTick()
    {
        std::vector<uint32> ids;
        for (auto const& [id, b] : g_bands)
            if (b.state == BandState::Hunting)
                ids.push_back(id);
        for (uint32 id : ids)
            if (Band* b = FindBand(id))
                if (b->state == BandState::Hunting)
                    HuntTick(*b);
    }

    // ------------------------------------------------------------------------------------------------ helpers for commands
    Band* NearestBand(Player* ref, bool enemyOnly)
    {
        Band* best = nullptr;
        float bd = 1e9f;
        for (auto& [id, b] : g_bands)
        {
            if (enemyOnly && b.team == ref->GetTeamId())
                continue;
            Player* l = ObjectAccessor::FindPlayer(b.leader);
            if (!l || !l->IsInWorld() || l->GetMapId() != ref->GetMapId())
                continue;
            float d = ref->GetExactDist(l);
            if (d < bd)
            {
                bd = d;
                best = &b;
            }
        }
        return best;
    }
}

class BotTacticsWarbandWorld : public WorldScript
{
public:
    BotTacticsWarbandWorld()
        : WorldScript("BotTacticsWarbandWorld", {WORLDHOOK_ON_UPDATE, WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_SHUTDOWN})
    {
    }

    void OnAfterConfigLoad(bool /*reload*/) override { LoadConfig(); }

    void OnShutdown() override
    {
        if (!g_bands.empty())
            DissolveAll("server shutdown");
    }

    void OnUpdate(uint32 diff) override
    {
        g_now += diff;
        if (!g_loaded)
            LoadConfig();
        if (!g_enabled)
        {
            if (!g_bands.empty())
                DissolveAll("feature off");
            return;
        }
        _fastMs += diff;
        _sweepMs += diff;
        if (_fastMs >= FAST_TICK_MS)
        {
            _fastMs = 0;
            FastTick();
        }
        if (_sweepMs >= cfg.sweepMs)
        {
            _sweepMs = 0;
            Sweep();
        }
    }

private:
    uint32 _fastMs = 0;
    uint32 _sweepMs = 0;
};

class BotTacticsWarbandCommand : public CommandScript
{
public:
    BotTacticsWarbandCommand() : CommandScript("BotTacticsWarbandCommand") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable wbTable = {
            {"status", HandleStatus, SEC_GAMEMASTER, Console::Yes},
            {"on", HandleOn, SEC_GAMEMASTER, Console::Yes},
            {"off", HandleOff, SEC_GAMEMASTER, Console::Yes},
            {"form", HandleForm, SEC_GAMEMASTER, Console::No},
            {"hunt", HandleHunt, SEC_GAMEMASTER, Console::No},
            {"disband", HandleDisband, SEC_GAMEMASTER, Console::Yes},
        };
        static ChatCommandTable root = {
            {"warband", wbTable},
        };
        return root;
    }

    static bool HandleStatus(ChatHandler* handler)
    {
        handler->SendSysMessage(Acore::StringFormat(
            "|cff66ccffWar-bands:|r {} | {} bands, {}/{} bots | formed {} hunts {} kills {}",
            g_enabled ? "ON" : "OFF", uint32(g_bands.size()), TotalMembers(), cfg.maxBots, g_formedTotal, g_huntsTotal,
            g_killsTotal));
        Player* me = handler->IsConsole() ? nullptr : handler->GetPlayer();
        for (auto const& [id, b] : g_bands)
        {
            uint32 lo, hi;
            LevelSpan(b, lo, hi);
            uint32 alive = 0;
            for (ObjectGuid const& g : b.members)
                if (Player* p = ObjectAccessor::FindPlayer(g))
                    alive += p->IsAlive() ? 1 : 0;
            Player* l = ObjectAccessor::FindPlayer(b.leader);
            std::string target = "-";
            if (!b.targetPlayer.IsEmpty())
            {
                Player* t = ObjectAccessor::FindPlayer(b.targetPlayer);
                target = t ? Acore::StringFormat("{} ({:.0f} yd{})", t->GetName(), l ? l->GetExactDist(t) : -1.0f,
                                                 b.engaged ? ", engaged" : "")
                           : "?";
            }
            else if (b.targetBand)
                target = Acore::StringFormat("band #{}{}", b.targetBand, b.engaged ? " (engaged)" : "");
            std::string where = l && me && l->GetMapId() == me->GetMapId()
                                    ? Acore::StringFormat(", {:.0f} yd from you", me->GetExactDist(l))
                                    : "";
            uint64 left = b.dieAtMs > g_now ? (b.dieAtMs - g_now) / MINUTE / IN_MILLISECONDS : 0;
            handler->SendSysMessage(Acore::StringFormat(
                "#{} {} | {} | {} alive/{} | lvl {}-{} | {} | target {} | leader {}{} | {} min left", id, TeamName(b.team),
                ZoneName(b.zoneId), alive, uint32(b.members.size()), lo, hi, StateName(b.state), target,
                l ? l->GetName() : "?", where, uint32(left)));
        }
        return true;
    }

    static bool HandleOn(ChatHandler* handler)
    {
        g_enabled = true;
        LOG_INFO("module", "[Warband] switched on by command");
        handler->SendSysMessage("War-bands ON.");
        return true;
    }

    static bool HandleOff(ChatHandler* handler)
    {
        g_enabled = false;
        DissolveAll("switched off by command");
        LOG_INFO("module", "[Warband] switched off by command");
        handler->SendSysMessage("War-bands OFF (all bands dissolved).");
        return true;
    }

    static bool HandleForm(ChatHandler* handler)
    {
        Player* gm = handler->GetPlayer();
        if (!gm)
            return false;
        if (!LocationAllowed(gm))
        {
            handler->SendSysMessage("Not here: city / sanctuary / instance / battleground / prohibited or blacklisted zone.");
            return true;
        }
        TeamId team = gm->GetTeamId() == TEAM_ALLIANCE ? TEAM_HORDE : TEAM_ALLIANCE;
        uint32 lvl = gm->GetLevel();
        uint32 minLvl = std::max<uint32>(cfg.minLevel, lvl > cfg.levelRange ? lvl - cfg.levelRange : 1);
        uint32 maxLvl = lvl + cfg.levelRange;
        std::vector<Player*> cand = CollectCandidates(gm->GetMapId(), gm->GetZoneId(), team, minLvl, maxLvl);
        std::vector<Player*> seeds = cand;
        std::sort(seeds.begin(), seeds.end(),
                  [gm](Player* a, Player* b) { return gm->GetExactDist2d(a) < gm->GetExactDist2d(b); });
        if (!FormBand(cand, seeds, Acore::StringFormat("forced by {}", gm->GetName())))
        {
            handler->SendSysMessage(Acore::StringFormat(
                "No band formed: {} idle {} random bots of level {}-{} in this zone (need {} within {:.0f} yd of each "
                "other, MaxBots {}/{}).",
                uint32(cand.size()), TeamName(team), minLvl, maxLvl, MIN_BAND, cfg.gatherRadius, TotalMembers(),
                cfg.maxBots));
            return true;
        }
        Band& b = g_bands.rbegin()->second;
        b.state = BandState::Roaming;  // allow .warband hunt right away
        Player* l = ObjectAccessor::FindPlayer(b.leader);
        handler->SendSysMessage(Acore::StringFormat("Formed band #{} ({} {} bots), leader {} at {:.0f} yd.", b.id,
                                                    uint32(b.members.size()), TeamName(team), l ? l->GetName() : "?",
                                                    l ? gm->GetExactDist(l) : -1.0f));
        if (!g_enabled)
            handler->SendSysMessage("Note: war-bands are OFF (.warband on); the band will be dissolved on the next tick.");
        return true;
    }

    static bool HandleHunt(ChatHandler* handler)
    {
        Player* gm = handler->GetPlayer();
        if (!gm)
            return false;
        Band* b = NearestBand(gm, true);
        if (!b)
        {
            handler->SendSysMessage("No enemy band on this map (.warband form first).");
            return true;
        }
        Player* l = ObjectAccessor::FindPlayer(b->leader);
        if (!l)
            return true;
        if (b->state == BandState::Hunting)
            EndHunt(*b, "re-targeted by command", false);
        CommitPlayer(*b, l, gm, true);
        handler->SendSysMessage(Acore::StringFormat("Band #{} ({}) now hunts you, leader {} at {:.0f} yd.", b->id,
                                                    TeamName(b->team), l->GetName(), gm->GetExactDist(l)));
        if (gm->IsGameMaster())
            handler->SendSysMessage("Note: GM mode is on - bots cannot attack you (.gm off).");
        return true;
    }

    static bool HandleDisband(ChatHandler* handler, Optional<std::string> arg)
    {
        if ((arg && *arg == "all") || handler->IsConsole())
        {
            uint32 n = uint32(g_bands.size());
            DissolveAll("disbanded by command");
            handler->SendSysMessage(Acore::StringFormat("Dissolved {} band(s).", n));
            return true;
        }
        Player* gm = handler->GetPlayer();
        Band* b = gm ? NearestBand(gm, false) : nullptr;
        if (!b)
        {
            handler->SendSysMessage("No band on this map (use .warband disband all).");
            return true;
        }
        uint32 id = b->id;
        Dissolve(id, "disbanded by command");
        handler->SendSysMessage(Acore::StringFormat("Dissolved band #{}.", id));
        return true;
    }
};

void AddSC_bot_tactics_warbands()
{
    new BotTacticsWarbandWorld();
    new BotTacticsWarbandCommand();
}
