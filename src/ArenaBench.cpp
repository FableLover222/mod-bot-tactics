/*
 * mod-bot-tactics - self-test bench: bot team vs bot team arena skirmishes with metrics.
 *
 *   .bench arena <2v2|3v3> <teamA> [vs] <teamB> [matches=10] [season=1] [pvpMask 0-3] [na|bem|rol|any]
 *       team = comma list of class[:tab], one entry per player, e.g. rogue:0,priest:0
 *   .bench status / .bench stop   (shared with the duel bench, Bench.cpp)
 *
 * Design: ARENA_BENCH_DESIGN.md. Team A comes from the Alliance addclass pool, team B from the
 * Horde pool (playerbots' generic "enemy player" targeting compares races, so same-faction teams
 * would not fight properly). Bots log in masterless, are levelled to 80, get their talent tab and
 * a fixed PvP season set, exactly like the duel bench.
 *
 * One match, all on the world thread: bring the bots to the bench spot (clean: no queue, no group,
 * not in combat), create the arena instance ourselves (no matchmaker, so random bots can never be
 * paired with us), queue every bot as a one-player group, invite it to our instance on its side,
 * register the instance, then accept the invite for each bot through the stock CMSG_BATTLEFIELD_PORT
 * handler. From there everything is stock core code: teleport, Arena::AddPlayer, prep, doors, win
 * check, scoreboard. The bench only watches, reads the scores when the match ends (or ends it as a
 * draw on its own timeout), takes the bots out and starts the next match.
 *
 * Results: <LogsDir>/bench_arena_<stamp>_<A>_vs_<B>.csv plus one summary line in Server.log that
 * starts with "[Bench] done |" (or "aborted"/"stopped"), the same prefix the duel bench uses.
 *
 * Threading: the state machine runs on the world thread (WorldScript::OnUpdate, never concurrent
 * with map updates). Metric hooks fire on map threads and only touch atomics. The Battleground is
 * looked up by (instance id, type) on every tick and never kept across ticks.
 */

#include "ArenaBench.h"

#include "Battleground.h"
#include "BattlegroundMgr.h"
#include "BattlegroundQueue.h"
#include "BattlegroundScore.h"
#include "Chat.h"
#include "Config.h"
#include "DatabaseEnv.h"
#include "DBCStores.h"
#include "GameTime.h"
#include "Group.h"
#include "Log.h"
#include "Map.h"
#include "ObjectAccessor.h"
#include "Opcodes.h"
#include "Pet.h"
#include "Player.h"
#include "Random.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "Spell.h"
#include "SpellInfo.h"
#include "World.h"
#include "WorldPacket.h"
#include "WorldSession.h"

#include "ArenaRosterGear.h"
#include "BotTactics.h"
#include "PlayerbotAI.h"
#include "PlayerbotFactory.h"
#include "Playerbots.h"
#include "RandomPlayerbotMgr.h"
#include "Ai/Base/Value/ArenaCoordValues.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <ctime>
#include <fstream>
#include <sstream>
#include <unordered_set>
#include <vector>

namespace
{
    constexpr uint32 MAX_TEAM = 3;

    struct ClassDef
    {
        char const* name;
        uint8 cls;
        uint8 defaultTab;
    };

    // Same table as the duel bench (Bench.cpp): a common PvP spec per class.
    ClassDef const CLASS_DEFS[] = {
        {"warrior", CLASS_WARRIOR, 0},      {"paladin", CLASS_PALADIN, 2}, {"hunter", CLASS_HUNTER, 1},
        {"rogue", CLASS_ROGUE, 0},          {"priest", CLASS_PRIEST, 0},   {"dk", CLASS_DEATH_KNIGHT, 2},
        {"deathknight", CLASS_DEATH_KNIGHT, 2}, {"shaman", CLASS_SHAMAN, 1}, {"mage", CLASS_MAGE, 2},
        {"warlock", CLASS_WARLOCK, 0},      {"druid", CLASS_DRUID, 0},
    };

    struct SideSpec
    {
        uint8 cls = 0;
        uint8 tab = 0;
        std::string name;
    };

    // Same counting as the duel bench.
    constexpr uint64 CC_MECHANIC_MASK =
        (1ULL << MECHANIC_CHARM) | (1ULL << MECHANIC_DISORIENTED) | (1ULL << MECHANIC_FEAR) |
        (1ULL << MECHANIC_ROOT) | (1ULL << MECHANIC_SILENCE) | (1ULL << MECHANIC_SLEEP) |
        (1ULL << MECHANIC_STUN) | (1ULL << MECHANIC_FREEZE) | (1ULL << MECHANIC_KNOCKOUT) |
        (1ULL << MECHANIC_POLYMORPH) | (1ULL << MECHANIC_BANISH) | (1ULL << MECHANIC_HORROR) |
        (1ULL << MECHANIC_SAPPED);
    constexpr uint32 SPELL_MEDALLION = 42292;
    constexpr uint32 SPELL_EMFH = 59752;
    constexpr uint32 SPELL_WOTF = 7744;
    constexpr uint32 SPELL_SPIRIT_OF_REDEMPTION = 27827;

    struct SideStats
    {
        std::atomic<uint64> dmg{0};
        std::atomic<uint64> heal{0};
        std::atomic<uint32> casts{0};
        std::atomic<uint32> interrupts{0};
        std::atomic<uint32> cc{0};
        std::atomic<uint32> trinket{0};
        std::atomic<uint32> medallion{0};
        std::atomic<uint32> deaths{0};

        void Reset()
        {
            dmg = 0; heal = 0; casts = 0; interrupts = 0; cc = 0; trinket = 0; medallion = 0; deaths = 0;
        }
    };

    enum class AS
    {
        Idle,
        LoggingIn,
        Prep,
        Stage,
        Settle,
        Create,
        Accept,
        Arrive,
        Gates,
        Fight,
        Exit,
        Release,
    };

    char const* StName(AS s)
    {
        switch (s)
        {
            case AS::Idle: return "idle";
            case AS::LoggingIn: return "logging in";
            case AS::Prep: return "preparing";
            case AS::Stage: return "staging";
            case AS::Settle: return "settling at the bench spot";
            case AS::Create: return "creating the arena";
            case AS::Accept: return "accepting invites";
            case AS::Arrive: return "porting into the arena";
            case AS::Gates: return "arena preparation";
            case AS::Fight: return "fighting";
            case AS::Exit: return "leaving the arena";
            case AS::Release: return "releasing bots";
        }
        return "?";
    }

    // --- shared with hooks (map threads) ---
    std::atomic<bool> g_active{false};          // g_raw is valid
    std::atomic<uint64> g_raw[2][MAX_TEAM];     // raw guids per side / slot
    std::atomic<bool> g_live{false};            // count metrics
    std::atomic<uint32> g_instance{0};          // our arena instance id, 0 = none
    std::atomic<bool> g_started{false};
    std::atomic<bool> g_ended{false};
    std::atomic<bool> g_destroyed{false};
    std::atomic<int> g_winner{int(TEAM_NEUTRAL)};
    std::atomic<uint64> g_startMs{0};
    std::atomic<uint64> g_endMs{0};
    std::atomic<uint64> g_firstDeathRaw{0};
    std::atomic<uint64> g_firstDeathMs{0};
    SideStats g_stats[2];

    uint64 NowMs()
    {
        return uint64(GameTime::GetGameTimeMS().count());
    }

    void ResetMatchShared()
    {
        g_live = false;
        g_started = false;
        g_ended = false;
        g_destroyed = false;
        g_winner = int(TEAM_NEUTRAL);
        g_startMs = 0;
        g_endMs = 0;
        g_firstDeathRaw = 0;
        g_firstDeathMs = 0;
        g_stats[0].Reset();
        g_stats[1].Reset();
    }

    // --- world thread only ---
    struct ArenaState
    {
        bool running = false;
        AS st = AS::Idle;
        uint32 stMs = 0;
        uint32 nextActionMs = 0; // retry clock inside a state
        uint32 rearmMs = 0;
        uint8 arenaType = 2;
        SideSpec spec[2][MAX_TEAM];
        ObjectGuid guid[2][MAX_TEAM];
        bool arrived[2][MAX_TEAM] = {};
        uint32 acceptTries[2][MAX_TEAM] = {};
        uint32 matches = 10;
        uint32 match = 0;       // matches consumed (scored + aborted)
        uint32 scored = 0;
        uint32 season = 1;
        int pvpMask = -1;
        std::string mapKey = "na";
        std::string matchMap;   // map short name of the current match
        BattlegroundTypeId mapType = BATTLEGROUND_NA;
        uint32 instanceId = 0;
        BattlegroundTypeId bgTypeId = BATTLEGROUND_TYPE_NONE;
        BattlegroundQueueTypeId qtid = BATTLEGROUND_QUEUE_NONE;
        TeamId color[2] = {TEAM_ALLIANCE, TEAM_HORDE};
        bool timedOut = false;
        uint32 prepIdx = 0;
        uint32 consecutiveAborts = 0;
        uint32 wins[2] = {0, 0};
        uint32 draws = 0;
        uint32 timeouts = 0;
        uint32 aborts = 0;
        uint64 sumDurMs = 0;
        uint64 sumDmg[2] = {0, 0};
        uint64 sumHeal[2] = {0, 0};
        uint32 sumInt[2] = {0, 0};
        uint32 sumCc[2] = {0, 0};
        uint32 sumTrinket[2] = {0, 0};
        uint32 sumDeaths[2] = {0, 0};
        uint32 firstDeath[2] = {0, 0};
        std::string csvPath;
        std::ofstream csv;
        std::vector<std::string> botNotes; // CSV comment lines written after prep
        uint32 mapId = 0;
        float x = 0.0f, y = 0.0f, z = 0.0f, teamGap = 40.0f, spread = 4.0f;
        uint32 timeoutMs = 300000;
        uint32 prepMs = 60000;
        std::string finishWhy;
    } g;

    void Say(std::string const& msg)
    {
        LOG_INFO("module", "[Bench] {}", msg);
    }

    // Side (0 = A, 1 = B) * MAX_TEAM + slot of a bench bot by raw guid, -1 otherwise. Map threads.
    int RawSlot(uint64 raw)
    {
        if (!raw || !g_active.load())
            return -1;
        for (int s = 0; s < 2; ++s)
            for (uint32 i = 0; i < MAX_TEAM; ++i)
                if (raw == g_raw[s][i].load())
                    return int(s * MAX_TEAM + i);
        return -1;
    }

    // Same for a unit: a bench bot or its pet (owner lookup, as in the duel bench).
    int SlotOf(Unit* u)
    {
        if (!u || !g_active.load())
            return -1;
        Player* p = u->GetCharmerOrOwnerPlayerOrPlayerItself();
        return p ? RawSlot(p->GetGUID().GetRawValue()) : -1;
    }

    int SideOf(Unit* u)
    {
        int slot = SlotOf(u);
        return slot < 0 ? -1 : slot / int(MAX_TEAM);
    }

    bool ParseClass(std::string s, SideSpec& out)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
        std::string clsName = s;
        int tab = -1;
        if (size_t colon = s.find(':'); colon != std::string::npos)
        {
            clsName = s.substr(0, colon);
            std::string t = s.substr(colon + 1);
            if (t.size() != 1 || t[0] < '0' || t[0] > '2')
                return false;
            tab = t[0] - '0';
        }
        for (ClassDef const& d : CLASS_DEFS)
        {
            if (clsName == d.name)
            {
                out.cls = d.cls;
                out.tab = tab >= 0 ? uint8(tab) : d.defaultTab;
                out.name = d.name;
                return true;
            }
        }
        return false;
    }

    std::vector<std::string> Split(std::string const& s, char sep)
    {
        std::vector<std::string> out;
        std::string cur;
        for (char c : s)
        {
            if (c == sep)
            {
                if (!cur.empty())
                    out.push_back(cur);
                cur.clear();
            }
            else
                cur += c;
        }
        if (!cur.empty())
            out.push_back(cur);
        return out;
    }

    std::vector<std::string> Words(std::string const& s)
    {
        std::vector<std::string> out;
        std::istringstream in(s);
        std::string w;
        while (in >> w)
            out.push_back(w);
        return out;
    }

    std::string Comp(int side)
    {
        std::string out;
        for (uint32 i = 0; i < g.arenaType; ++i)
        {
            if (i)
                out += "+";
            out += g.spec[side][i].name + ":" + std::to_string(g.spec[side][i].tab);
        }
        return out;
    }

    std::string CsvSafe(std::string s)
    {
        for (char& c : s)
            if (c == ',' || c == '\n' || c == '\r')
                c = ';';
        return s;
    }

    struct MapDef
    {
        char const* key;
        BattlegroundTypeId type;
    };

    // NA, BE and RL only: DS water and RV elevators/pillars are dynamic and bots do worse there.
    MapDef const MAP_DEFS[] = {
        {"na", BATTLEGROUND_NA},
        {"bem", BATTLEGROUND_BE},
        {"rol", BATTLEGROUND_RL},
    };

    bool NormalizeMapKey(std::string s, std::string& out)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
        if (s == "na" || s == "nagrand")
            out = "na";
        else if (s == "bem" || s == "be" || s == "bladesedge")
            out = "bem";
        else if (s == "rol" || s == "rl" || s == "ruins" || s == "lordaeron")
            out = "rol";
        else if (s == "any" || s == "random")
            out = "any";
        else
            return false;
        return true;
    }

    // Checks what BattlegroundMgr::CreateNewBattleground / GetRandomBG rely on for a fixed arena
    // type: the Battleground template object, a battlemaster entry listing the map, and a level-80
    // bracket on it. With checkDb (command start only) also the battleground_template row: a
    // non-zero Weight (the weighted pick) and MinLvl within the bracket. BattlegroundMgr keeps its
    // parsed templates private, so this reads the world DB row instead.
    bool MapUsable(BattlegroundTypeId type, bool checkDb, std::string& why)
    {
        Battleground* tmpl = sBattlegroundMgr->GetBattlegroundTemplate(type);
        BattlemasterListEntry const* bm = sBattlemasterListStore.LookupEntry(uint32(type));
        if (!tmpl || !bm)
        {
            why = "no battleground template";
            return false;
        }
        bool listed = false;
        for (int32 mapId : bm->mapid)
        {
            if (mapId == -1)
                break;
            if (uint32(mapId) == tmpl->GetMapId())
                listed = true;
        }
        if (!listed)
        {
            why = "map not in its battlemaster entry";
            return false;
        }
        PvPDifficultyEntry const* bracket = GetBattlegroundBracketByLevel(tmpl->GetMapId(), 80);
        if (!bracket)
        {
            why = "no level 80 bracket";
            return false;
        }
        if (!checkDb)
            return true;
        QueryResult r = WorldDatabase.Query("SELECT Weight, MinLvl FROM battleground_template WHERE ID = {}", uint32(type));
        if (!r)
        {
            why = "no battleground_template row";
            return false;
        }
        Field* f = r->Fetch();
        if (!f[0].Get<uint8>())
        {
            why = "battleground_template Weight is 0";
            return false;
        }
        if (f[1].Get<uint8>() > bracket->minLevel)
        {
            why = "battleground_template MinLvl above the level 80 bracket";
            return false;
        }
        return true;
    }

    std::vector<MapDef> UsableMaps(std::string const& key, bool checkDb, std::string& err)
    {
        std::vector<MapDef> out;
        for (MapDef const& m : MAP_DEFS)
        {
            if (key != "any" && key != m.key)
                continue;
            std::string why;
            if (MapUsable(m.type, checkDb, why))
                out.push_back(m);
            else
                err += std::string(err.empty() ? "" : ", ") + m.key + ": " + why;
        }
        return out;
    }

    // Bots pinned by mod-arena-roster (partner roster, ladder pool) or mod-raid-roster. Each table
    // is probed in information_schema first, so a module that is not installed costs no SQL error.
    std::unordered_set<uint32> LoadPinned()
    {
        std::unordered_set<uint32> pinned;
        for (char const* table : {"mod_arena_roster", "mod_arena_pool", "mod_raid_roster"})
        {
            QueryResult exists = CharacterDatabase.Query(
                "SELECT 1 FROM information_schema.TABLES WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = '{}'", table);
            if (!exists)
                continue;
            if (QueryResult r = CharacterDatabase.Query("SELECT bot_guid FROM {}", table))
                do
                {
                    pinned.insert(r->Fetch()[0].Get<uint32>());
                } while (r->NextRow());
        }
        return pinned;
    }

    // Lowest-guid addclass character of `cls` for the faction that is free: not chosen yet, not
    // pinned, and either offline or an online masterless bot outside any battleground (a bench bot
    // from the previous run whose logout is still pending keeps the same pick, so races stay stable).
    ObjectGuid PickBot(bool alliance, uint8 cls, std::unordered_set<uint32> const& pinned,
                       std::vector<ObjectGuid>& used)
    {
        auto it = sRandomPlayerbotMgr.addclassCache.find(RandomPlayerbotMgr::GetTeamClassIdx(alliance, cls));
        if (it == sRandomPlayerbotMgr.addclassCache.end())
            return ObjectGuid::Empty;
        std::vector<ObjectGuid> cands(it->second.begin(), it->second.end());
        std::sort(cands.begin(), cands.end(),
                  [](ObjectGuid const& a, ObjectGuid const& b) { return a.GetCounter() < b.GetCounter(); });
        for (ObjectGuid const& gd : cands)
        {
            if (std::find(used.begin(), used.end(), gd) != used.end())
                continue;
            if (pinned.count(uint32(gd.GetCounter())))
                continue;
            if (Player* p = ObjectAccessor::FindConnectedPlayer(gd))
            {
                PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
                if (!ai || ai->GetMaster() || p->InBattleground() || p->InArena())
                    continue;
            }
            used.push_back(gd);
            return gd;
        }
        return ObjectGuid::Empty;
    }

    uint32 PoolSize(bool alliance, uint8 cls)
    {
        auto it = sRandomPlayerbotMgr.addclassCache.find(RandomPlayerbotMgr::GetTeamClassIdx(alliance, cls));
        return it == sRandomPlayerbotMgr.addclassCache.end() ? 0 : uint32(it->second.size());
    }

    Player* Bot(int s, uint32 i)
    {
        return g.guid[s][i].IsEmpty() ? nullptr : ObjectAccessor::FindConnectedPlayer(g.guid[s][i]);
    }

    template <typename F>
    void ForEachSlot(F&& f)
    {
        for (int s = 0; s < 2; ++s)
            for (uint32 i = 0; i < g.arenaType; ++i)
                f(s, i);
    }

    Battleground* CurrentBg()
    {
        if (!g.instanceId)
            return nullptr;
        return sBattlegroundMgr->GetBattleground(g.instanceId, g.bgTypeId);
    }

    void SetState(AS st)
    {
        g.st = st;
        g.stMs = 0;
        g.nextActionMs = 0;
    }

    // True once per `period` ms inside the current state (first call fires at once).
    bool Every(uint32 period)
    {
        if (g.stMs < g.nextActionMs)
            return false;
        g.nextActionMs = g.stMs + period;
        return true;
    }

    void NudgeArrival(Player* p)
    {
        if (p->IsBeingTeleportedFar())
            p->GetSession()->HandleMoveWorldportAck();
        else if (p->IsBeingTeleportedNear())
            if (PlayerbotAI* ai = GET_PLAYERBOT_AI(p))
                ai->HandleTeleportAck();
    }

    void LogWhere(Player* p)
    {
        LOG_INFO("module", "[Bench] arena: {}: inWorld={} map={} pos=({:.1f},{:.1f},{:.1f}) tpFar={} tpNear={} alive={} "
                 "combat={} bgId={} queued={}",
                 p->GetName(), p->IsInWorld(), p->GetMapId(), p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(),
                 p->IsBeingTeleportedFar(), p->IsBeingTeleportedNear(), p->IsAlive(), p->IsInCombat(),
                 p->GetBattlegroundId(), p->InBattlegroundQueue());
    }

    // Takes the bot out of every BG/arena queue it is in (masterless bots may queue on their own
    // through BGJoinAction). A leftover entry would trip the BattlegroundQueue::AddGroup ASSERT.
    void PurgeQueues(Player* p)
    {
        for (uint32 i = 0; i < PLAYER_MAX_BATTLEGROUND_QUEUES; ++i)
        {
            BattlegroundQueueTypeId qt = p->GetBattlegroundQueueTypeId(i);
            if (qt == BATTLEGROUND_QUEUE_NONE)
                continue;
            BattlegroundQueue& q = sBattlegroundMgr->GetBattlegroundQueue(qt);
            GroupQueueInfo gi;
            if (q.GetPlayerGroupInfoData(p->GetGUID(), &gi))
                q.RemovePlayer(p->GetGUID(), true);
            p->RemoveBattlegroundQueueId(qt);
            LOG_INFO("module", "[Bench] arena: {} removed from BG queue type {}", p->GetName(), uint32(qt));
        }
    }

    void BenchSpot(int s, uint32 i, float& x, float& y)
    {
        x = g.x + (float(i) - float(g.arenaType - 1) / 2.0f) * g.spread;
        y = g.y + float(s) * g.teamGap;
    }

    void ResetBot(Player* p, int s, uint32 i)
    {
        if (p->duel)
            p->DuelComplete(DUEL_INTERRUPTED);
        if (!p->IsAlive())
            p->ResurrectPlayer(1.0f);
        p->CombatStop(true);
        p->RemoveArenaAuras();
        p->RemoveAllSpellCooldown();
        p->SetFullHealth();
        p->SetPower(POWER_MANA, p->GetMaxPower(POWER_MANA));
        p->SetPower(POWER_ENERGY, p->GetMaxPower(POWER_ENERGY));
        p->SetPower(POWER_RAGE, 0);
        p->SetPower(POWER_RUNIC_POWER, 0);
        if (Pet* pet = p->GetPet())
            if (pet->IsAlive())
                pet->SetFullHealth();
        float x, y;
        BenchSpot(s, i, x, y);
        bool ok = p->TeleportTo(g.mapId, x, y, g.z, s == 0 ? 1.5708f : 4.7124f);
        if (!ok)
            LOG_INFO("module", "[Bench] arena: teleport {} map {} -> {} ({:.1f},{:.1f},{:.1f}) REFUSED", p->GetName(),
                     p->GetMapId(), g.mapId, x, y, g.z);
    }

    void TopUp(Player* p)
    {
        p->SetFullHealth();
        p->SetPower(POWER_MANA, p->GetMaxPower(POWER_MANA));
        p->SetPower(POWER_ENERGY, p->GetMaxPower(POWER_ENERGY));
        p->RemoveAllSpellCooldown();
    }

    void SendAccept(Player* p)
    {
        // Same packet a client (or the bot AI's BGStatusAction) sends. bgTypeId must be the concrete
        // map type: the handler looks the instance up under it.
        WorldPacket pkt(CMSG_BATTLEFIELD_PORT, 1 + 1 + 4 + 2 + 1);
        pkt << uint8(g.arenaType) << uint8(0) << uint32(g.bgTypeId) << uint16(0x1F90) << uint8(1);
        p->GetSession()->HandleBattleFieldPortOpcode(pkt);
    }

    bool Accepted(Player* p)
    {
        return p->GetBattlegroundId() == g.instanceId || p->IsBeingTeleportedFar();
    }

    bool Arrived(Player* p, Battleground* bg)
    {
        return p->IsInWorld() && !p->IsBeingTeleported() && p->GetBattlegroundId() == g.instanceId &&
               p->GetMapId() == bg->GetMapId() && bg->IsPlayerInBattleground(p->GetGUID());
    }

    // Ends our instance if it still runs and drops queue entries of bots that never accepted.
    void CleanupMatch()
    {
        g_live = false;
        if (Battleground* bg = CurrentBg())
            if (bg->GetStatus() != STATUS_WAIT_LEAVE && bg->GetPlayersSize() > 0)
                bg->EndBattleground(TEAM_NEUTRAL); // virtual TeamId overload: stock end path, draw
        if (g.qtid == BATTLEGROUND_QUEUE_NONE)
            return;
        BattlegroundQueue& q = sBattlegroundMgr->GetBattlegroundQueue(g.qtid);
        ForEachSlot([&](int s, uint32 i) {
            Player* p = Bot(s, i);
            if (!p)
                return;
            GroupQueueInfo gi;
            if (q.GetPlayerGroupInfoData(p->GetGUID(), &gi))
            {
                // Still queued or invited (never accepted): decreases the instance's invited count,
                // so an empty instance can delete itself.
                q.RemovePlayer(p->GetGUID(), true);
                p->RemoveBattlegroundQueueId(g.qtid);
            }
        });
    }

    // Moves every online bot out of any battleground. Returns true while some bot is still in one
    // (or still teleporting). Leave requests are re-issued every 3 s.
    bool LeaveStep()
    {
        bool pending = false;
        bool issue = Every(3000);
        ForEachSlot([&](int s, uint32 i) {
            Player* p = Bot(s, i);
            if (!p)
                return;
            if (p->IsBeingTeleported())
            {
                pending = true;
                if (g.stMs >= 3000)
                    NudgeArrival(p);
                return;
            }
            if (!p->InBattleground())
                return;
            pending = true;
            if (!issue || !p->IsInWorld())
                return;
            if (Battleground* bg = p->GetBattleground())
                p->LeaveBattleground(bg); // back to the entry point (the bench spot)
            else if (!p->GetMap() || !p->GetMap()->IsBattlegroundOrArena())
            {
                // Stale bg id with no instance and not on a BG map: clear it so the bot is usable.
                LOG_INFO("module", "[Bench] arena: {} has a stale battleground id {}, cleared", p->GetName(),
                         p->GetBattlegroundId());
                p->SetBattlegroundId(0, BATTLEGROUND_TYPE_NONE, PLAYER_MAX_BATTLEGROUND_QUEUES, false, false,
                                     TEAM_NEUTRAL);
            }
        });
        return pending;
    }

    double Avg(uint64 sum, uint32 n)
    {
        return n ? double(sum) / double(n) : 0.0;
    }

    void FinalizeFinish()
    {
        std::ostringstream out;
        uint32 n = g.scored;
        out.setf(std::ios::fixed);
        out.precision(1);
        out << g.finishWhy << " | arena " << uint32(g.arenaType) << "v" << uint32(g.arenaType) << " | pvp mask "
            << g.pvpMask << " | A " << Comp(0) << " vs B " << Comp(1) << " | map " << g.mapKey << " | season "
            << g.season << " | matches " << g.match << "/" << g.matches << " scored " << n << " | wins A "
            << g.wins[0] << " B " << g.wins[1] << " draws " << g.draws << " timeouts " << g.timeouts << " aborts "
            << g.aborts << " | avg dur " << Avg(g.sumDurMs, n) / 1000.0 << "s"
            << " | avg dmg A " << uint64(Avg(g.sumDmg[0], n)) << " B " << uint64(Avg(g.sumDmg[1], n))
            << " | avg heal A " << uint64(Avg(g.sumHeal[0], n)) << " B " << uint64(Avg(g.sumHeal[1], n))
            << " | interrupts A " << g.sumInt[0] << " B " << g.sumInt[1] << " | cc A " << g.sumCc[0] << " B "
            << g.sumCc[1] << " | trinket A " << g.sumTrinket[0] << " B " << g.sumTrinket[1] << " | deaths A "
            << g.sumDeaths[0] << " B " << g.sumDeaths[1] << " | first death A " << g.firstDeath[0] << " B "
            << g.firstDeath[1] << " | csv " << g.csvPath;
        Say(out.str());
        if (g.csv.is_open())
        {
            g.csv << "# " << out.str() << "\n";
            g.csv.close();
        }
        g_live = false;
        g_instance = 0;
        g_active = false;
        for (int s = 0; s < 2; ++s)
            for (uint32 i = 0; i < MAX_TEAM; ++i)
                g_raw[s][i] = 0;
        ForEachSlot([](int s, uint32 i) {
            ObjectGuid gd = g.guid[s][i];
            if (gd.IsEmpty())
                return;
            BotTactics::SetPvpOverride(gd, -1);
            if (Player* p = ObjectAccessor::FindConnectedPlayer(gd))
                if (p->InBattleground())
                    LOG_INFO("module", "[Bench] arena: {} still in a battleground at logout", p->GetName());
            sRandomPlayerbotMgr.LogoutPlayerBot(gd);
        });
        g.instanceId = 0;
        g.running = false;
        g.st = AS::Idle;
    }

    // Starts the end of the run: ends our match, takes the bots out of the arena (up to 15 s),
    // then FinalizeFinish writes the summary and logs them out.
    void BeginFinish(std::string const& why)
    {
        if (g.st == AS::Release || g.st == AS::Idle)
            return;
        g.finishWhy = why;
        CleanupMatch();
        SetState(AS::Release);
    }

    void WriteRow(char const* result, std::string const& endReason, uint64 durMs, Battleground* bg)
    {
        uint64 fdRaw = g_firstDeathRaw.load();
        std::string fdSide, fdClass;
        uint64 fdMs = 0;
        if (fdRaw)
            ForEachSlot([&](int s, uint32 i) {
                if (g.guid[s][i].GetRawValue() == fdRaw)
                {
                    fdSide = s == 0 ? "A" : "B";
                    fdClass = g.spec[s][i].name + ":" + std::to_string(g.spec[s][i].tab);
                    fdMs = g_firstDeathMs.load();
                }
            });

        g.csv << (g.match + 1) << "," << uint32(g.arenaType) << "v" << uint32(g.arenaType) << "," << g.matchMap << ","
              << (g.color[0] == TEAM_ALLIANCE ? "gold" : "green") << "," << Comp(0) << "," << Comp(1) << "," << result
              << "," << CsvSafe(endReason) << "," << durMs << "," << fdSide << "," << fdClass << "," << fdMs;

        Battleground::BattlegroundScoreMap const* scores = bg ? bg->GetPlayerScores() : nullptr;
        for (int s = 0; s < 2; ++s)
        {
            uint32 alive = 0;
            float hp = 0.0f;
            uint64 sbDmg = 0, sbHeal = 0;
            uint32 sbKb = 0;
            for (uint32 i = 0; i < g.arenaType; ++i)
            {
                if (Player* p = Bot(s, i))
                {
                    if (p->IsAlive() && !p->HasAura(SPELL_SPIRIT_OF_REDEMPTION))
                    {
                        ++alive;
                        hp += p->GetHealthPct();
                    }
                }
                if (scores)
                {
                    auto it = scores->find(g.guid[s][i].GetCounter());
                    if (it != scores->end() && it->second)
                    {
                        sbDmg += it->second->GetDamageDone();
                        sbHeal += it->second->GetHealingDone();
                        sbKb += it->second->GetKillingBlows();
                    }
                }
            }
            SideStats const& st = g_stats[s];
            g.csv << "," << st.dmg.load() << "," << st.heal.load() << "," << st.casts.load() << ","
                  << st.interrupts.load() << "," << st.cc.load() << "," << st.trinket.load() << ","
                  << st.medallion.load() << "," << st.deaths.load() << "," << alive << ","
                  << uint32(alive ? hp / float(alive) : 0.0f) << "," << sbDmg << "," << sbHeal << "," << sbKb;
        }
        g.csv << "\n";
        g.csv.flush();
    }

    // Records the end of a match (scores still readable: nobody has left yet), then Exit.
    void Score(Battleground* bg)
    {
        g_live = false;
        uint64 now = NowMs();
        TeamId winner = TEAM_NEUTRAL;
        if (g_ended.load())
            winner = TeamId(g_winner.load());
        else if (bg->GetWinner() == PVP_TEAM_ALLIANCE)
            winner = TEAM_ALLIANCE;
        else if (bg->GetWinner() == PVP_TEAM_HORDE)
            winner = TEAM_HORDE;
        uint64 start = g_startMs.load();
        uint64 end = g_endMs.load() ? g_endMs.load() : now;
        uint64 dur = start && end > start ? end - start : 0;

        char const* result = "draw";
        std::string endReason = "kill";
        if (g.timedOut)
        {
            result = "timeout";
            endReason = "timeout";
            ++g.timeouts;
        }
        else if (winner == g.color[0])
        {
            result = "A";
            ++g.wins[0];
        }
        else if (winner == g.color[1])
        {
            result = "B";
            ++g.wins[1];
        }
        else
        {
            endReason = "neutral";
            ++g.draws;
        }

        WriteRow(result, endReason, dur, bg);

        for (int s = 0; s < 2; ++s)
        {
            g.sumDmg[s] += g_stats[s].dmg.load();
            g.sumHeal[s] += g_stats[s].heal.load();
            g.sumInt[s] += g_stats[s].interrupts.load();
            g.sumCc[s] += g_stats[s].cc.load();
            g.sumTrinket[s] += g_stats[s].trinket.load();
            g.sumDeaths[s] += g_stats[s].deaths.load();
        }
        std::string fd = "none";
        if (uint64 fdRaw = g_firstDeathRaw.load())
            ForEachSlot([&](int s, uint32 i) {
                if (g.guid[s][i].GetRawValue() == fdRaw)
                {
                    ++g.firstDeath[s];
                    fd = std::string(s == 0 ? "A " : "B ") + g.spec[s][i].name + " at " +
                         std::to_string(g_firstDeathMs.load() / 1000) + "s";
                }
            });
        g.sumDurMs += dur;
        ++g.scored;
        ++g.match;
        g.consecutiveAborts = 0;
        Say("arena match " + std::to_string(g.match) + "/" + std::to_string(g.matches) + " (" + g.matchMap + "): " +
            result + " in " + std::to_string(dur / 1000) + "s, first death " + fd + ", dmg A " +
            std::to_string(g_stats[0].dmg.load()) + " B " + std::to_string(g_stats[1].dmg.load()));
        SetState(AS::Exit);
    }

    // A match could not be run or finished: row "abort", cleanup, next match (two in a row end the run).
    void MatchAbort(std::string const& why)
    {
        CleanupMatch();
        WriteRow("abort", "abort:" + why, 0, nullptr);
        ++g.aborts;
        ++g.match;
        ++g.consecutiveAborts;
        Say("arena match " + std::to_string(g.match) + "/" + std::to_string(g.matches) + " abort: " + why);
        if (g.consecutiveAborts >= 2)
        {
            BeginFinish("aborted: " + why);
            return;
        }
        SetState(AS::Exit);
    }

    void DoPrep(Player* p, int s, uint32 i)
    {
        SideSpec const& sp = g.spec[s][i];
        PlayerbotFactory factory(p, 80, ITEM_QUALITY_EPIC, 0);
        factory.Randomize(false);
        PlayerbotFactory::InitTalentsBySpecNo(p, sp.tab, true);
        if (PlayerbotAI* ai = GET_PLAYERBOT_AI(p))
            ai->ResetStrategies(false);
        bool geared = ArenaRosterGear::EquipSeason(p, sp.tab, ArenaSeason(g.season));
        uint32 sharp = ArenaKillTargetValue::SharpnessFor(p, g.arenaType);
        std::string note = std::string(s == 0 ? "A" : "B") + std::to_string(i + 1) + " " + p->GetName() + " guid " +
                           std::to_string(p->GetGUID().GetCounter()) + " race " + std::to_string(p->getRace()) + " " +
                           sp.name + ":" + std::to_string(sp.tab) + " level " + std::to_string(p->GetLevel()) +
                           " ilvl " + std::to_string(uint32(p->GetAverageItemLevel())) + " sharpness " +
                           std::to_string(sharp) + (geared ? "" : " (season set incomplete)");
        g.botNotes.push_back(note);
        Say("arena: " + note);
    }

    void Tick(uint32 diff)
    {
        if (!g.running)
            return;
        g.stMs += diff;

        if (g.st == AS::Release)
        {
            if (!LeaveStep() || g.stMs > 15000)
                FinalizeFinish();
            return;
        }

        bool allOnline = true;
        ForEachSlot([&](int s, uint32 i) {
            if (!Bot(s, i))
                allOnline = false;
        });
        if (g.st != AS::LoggingIn && !allOnline)
        {
            BeginFinish("aborted: a bot went offline");
            return;
        }

        switch (g.st)
        {
            case AS::LoggingIn:
            {
                bool ready = allOnline;
                ForEachSlot([&](int s, uint32 i) {
                    Player* p = Bot(s, i);
                    if (!p || !p->IsInWorld() || !GET_PLAYERBOT_AI(p))
                        ready = false;
                });
                if (ready)
                {
                    g.prepIdx = 0;
                    SetState(AS::Prep);
                    break;
                }
                g.rearmMs += diff;
                if (g.rearmMs >= 5000)
                {
                    g.rearmMs = 0;
                    ForEachSlot([](int s, uint32 i) {
                        if (!Bot(s, i))
                            sRandomPlayerbotMgr.AddPlayerBot(g.guid[s][i], 0);
                    });
                }
                if (g.stMs > 120000)
                    BeginFinish("aborted: bots did not log in");
                break;
            }
            case AS::Prep:
            {
                // Two bots per tick: a full Randomize + gear pass is a tick spike.
                uint32 total = uint32(g.arenaType) * 2;
                for (uint32 n = 0; n < 2 && g.prepIdx < total; ++n, ++g.prepIdx)
                {
                    int s = int(g.prepIdx / g.arenaType);
                    uint32 i = g.prepIdx % g.arenaType;
                    DoPrep(Bot(s, i), s, i);
                }
                if (g.prepIdx < total)
                    break;
                for (std::string const& note : g.botNotes)
                    g.csv << "# " << note << "\n";
                g.csv << "match,bracket,map,A_color,A_comp,B_comp,result,end_reason,duration_ms,first_death_side,"
                         "first_death_class,first_death_ms,"
                         "A_dmg,A_heal,A_casts,A_interrupts,A_cc,A_trinket,A_medallion,A_deaths,A_alive,A_hp_end,"
                         "A_sb_dmg,A_sb_heal,A_kb,"
                         "B_dmg,B_heal,B_casts,B_interrupts,B_cc,B_trinket,B_medallion,B_deaths,B_alive,B_hp_end,"
                         "B_sb_dmg,B_sb_heal,B_kb\n";
                g.csv.flush();
                SetState(AS::Stage);
                break;
            }
            case AS::Stage:
            {
                g.instanceId = 0;
                g_instance = 0;
                bool inBg = false;
                ForEachSlot([&](int s, uint32 i) {
                    Player* p = Bot(s, i);
                    if (p->InBattleground() || p->IsBeingTeleportedFar())
                        inBg = true;
                });
                if (inBg)
                {
                    SetState(AS::Exit); // comes back here once everyone is out
                    break;
                }
                ForEachSlot([](int s, uint32 i) {
                    Player* p = Bot(s, i);
                    PurgeQueues(p);
                    if (Group* grp = p->GetGroup())
                        if (!grp->isBGGroup() && !grp->isBFGroup())
                            p->RemoveFromGroup();
                    p->UpdatePvP(false, true); // PvP flag left over from the last match
                    ResetBot(p, s, i);
                });
                SetState(AS::Settle);
                break;
            }
            case AS::Settle:
            {
                if (g.stMs < 3000)
                    break;
                bool ready = true;
                bool logNow = g.stMs / 5000 != (g.stMs - diff) / 5000;
                bool retry = Every(3000);
                ForEachSlot([&](int s, uint32 i) {
                    Player* p = Bot(s, i);
                    if (!p->IsInWorld() || p->GetMapId() != g.mapId || p->IsBeingTeleported())
                    {
                        ready = false;
                        if (g.stMs >= 12000)
                            NudgeArrival(p);
                        if (logNow)
                            LogWhere(p);
                        return;
                    }
                    if (!p->IsAlive())
                    {
                        ready = false;
                        if (retry)
                            ResetBot(p, s, i);
                        return;
                    }
                    if (p->IsInCombat())
                    {
                        p->CombatStop(true);
                        if (p->IsInCombat())
                        {
                            ready = false;
                            if (logNow)
                                LogWhere(p);
                        }
                    }
                });
                if (ready)
                {
                    ForEachSlot([](int s, uint32 i) { TopUp(Bot(s, i)); });
                    SetState(AS::Create);
                }
                else if (g.stMs > 40000)
                    MatchAbort("bots did not settle at the bench spot");
                break;
            }
            case AS::Create:
            {
                // Map for this match.
                std::string err;
                std::vector<MapDef> maps = UsableMaps(g.mapKey, false, err);
                if (maps.empty())
                {
                    BeginFinish("aborted: arena map " + g.mapKey + " unusable (" + err + ")");
                    break;
                }
                MapDef const& m = maps[maps.size() == 1 ? 0 : urand(0, uint32(maps.size()) - 1)];
                g.mapType = m.type;
                g.matchMap = m.key;
                Battleground* tmpl = sBattlegroundMgr->GetBattlegroundTemplate(g.mapType);
                PvPDifficultyEntry const* bracket = tmpl ? GetBattlegroundBracketByLevel(tmpl->GetMapId(), 80) : nullptr;
                if (!bracket)
                {
                    BeginFinish("aborted: no level 80 bracket for arena " + g.matchMap);
                    break;
                }
                // Queue type exactly as the accept handler and the worldport ack compute it.
                g.qtid = BattlegroundMgr::BGQueueTypeId(g.mapType, g.arenaType);
                if (g.qtid == BATTLEGROUND_QUEUE_NONE)
                {
                    BeginFinish("aborted: no queue type for arena type " + std::to_string(g.arenaType));
                    break;
                }
                BattlegroundQueue& q = sBattlegroundMgr->GetBattlegroundQueue(g.qtid);

                // Preconditions, all checked before anything is created (nothing can change between
                // here and the invites: one world-thread call, BattlegroundMgr::Update runs later).
                std::string dirty;
                ForEachSlot([&](int s, uint32 i) {
                    Player* p = Bot(s, i);
                    PurgeQueues(p);
                    GroupQueueInfo gi;
                    char const* why = nullptr;
                    if (q.GetPlayerGroupInfoData(p->GetGUID(), &gi))
                        why = "still in the arena queue";
                    else if (p->InBattlegroundQueue())
                        why = "still in a BG queue";
                    else if (!p->HasFreeBattlegroundQueueId())
                        why = "no free queue slot";
                    else if (p->InBattleground())
                        why = "in a battleground";
                    else if (!p->IsInWorld() || p->IsBeingTeleported())
                        why = "not in world";
                    else if (p->IsInCombat())
                        why = "in combat";
                    else if (p->GetLevel() < 80)
                        why = "below level 80";
                    if (why && dirty.empty())
                        dirty = std::string(p->GetName()) + " " + why;
                });
                if (!dirty.empty())
                {
                    MatchAbort("cannot queue: " + dirty);
                    break;
                }

                Battleground* bg = sBattlegroundMgr->CreateNewBattleground(g.mapType, bracket, g.arenaType, false);
                if (!bg)
                {
                    MatchAbort("CreateNewBattleground failed");
                    break;
                }
                if (bg->GetBgTypeID() != g.mapType)
                    LOG_INFO("module", "[Bench] arena: requested map type {} got {}", uint32(g.mapType),
                             uint32(bg->GetBgTypeID()));

                // Swap colours every match so start positions alternate. Gold = TEAM_ALLIANCE.
                bool swap = (g.match % 2) == 1;
                g.color[0] = swap ? TEAM_HORDE : TEAM_ALLIANCE;
                g.color[1] = swap ? TEAM_ALLIANCE : TEAM_HORDE;

                // One single-player group per bot. The concrete map type (not BATTLEGROUND_AA) goes
                // into the ginfo, so a later RemovePlayer(..., true) finds the instance and releases
                // its invited count.
                GroupQueueInfo* gi[2][MAX_TEAM] = {};
                bool failed = false;
                ForEachSlot([&](int s, uint32 i) {
                    if (failed)
                        return;
                    Player* p = Bot(s, i);
                    gi[s][i] = q.AddGroup(p, nullptr, g.mapType, bracket, g.arenaType, false, false, 0, 0);
                    // Before the invite: InviteGroupToBG ASSERTs the player holds the queue slot.
                    uint32 slot = p->AddBattlegroundQueueId(g.qtid);
                    if (!gi[s][i] || slot >= PLAYER_MAX_BATTLEGROUND_QUEUES ||
                        p->GetBattlegroundQueueIndex(g.qtid) >= PLAYER_MAX_BATTLEGROUND_QUEUES)
                        failed = true;
                });
                if (failed)
                {
                    // Nothing invited yet: undo the queue entries and let the empty instance delete itself.
                    ForEachSlot([&](int s, uint32 i) {
                        Player* p = Bot(s, i);
                        GroupQueueInfo tmp;
                        if (q.GetPlayerGroupInfoData(p->GetGUID(), &tmp))
                            q.RemovePlayer(p->GetGUID(), false);
                        p->RemoveBattlegroundQueueId(g.qtid);
                    });
                    bg->StartBattleground();
                    MatchAbort("queue slot setup failed");
                    break;
                }
                ForEachSlot([&](int s, uint32 i) { q.InviteGroupToBG(gi[s][i], bg, g.color[s]); });
                bg->StartBattleground(); // registers the instance; must be this tick

                g.instanceId = bg->GetInstanceID();
                g.bgTypeId = bg->GetBgTypeID();
                g.timedOut = false;
                ResetMatchShared();
                g_instance = g.instanceId;
                ForEachSlot([](int s, uint32 i) {
                    g.arrived[s][i] = false;
                    g.acceptTries[s][i] = 0;
                });
                LOG_INFO("module", "[Bench] arena: match {} instance {} map {} (type {}), A {} / B {}", g.match + 1,
                         g.instanceId, g.matchMap, uint32(g.bgTypeId), g.color[0] == TEAM_ALLIANCE ? "gold" : "green",
                         g.color[1] == TEAM_ALLIANCE ? "gold" : "green");
                SetState(AS::Accept);
                break;
            }
            case AS::Accept:
            {
                if (!CurrentBg())
                {
                    MatchAbort("arena instance vanished before accept");
                    break;
                }
                bool all = true;
                bool gaveUp = false;
                bool retry = Every(2000);
                ForEachSlot([&](int s, uint32 i) {
                    Player* p = Bot(s, i);
                    if (Accepted(p))
                        return;
                    all = false;
                    if (p->IsInCombat())
                    {
                        // The handler refuses in combat: stop it and retry (not counted as a try).
                        p->CombatStop(true);
                        if (p->IsInCombat())
                            return;
                        SendAccept(p);
                        return;
                    }
                    if (!retry)
                        return;
                    if (g.acceptTries[s][i] >= 3)
                    {
                        gaveUp = true;
                        return;
                    }
                    ++g.acceptTries[s][i];
                    SendAccept(p);
                    if (!Accepted(p))
                    {
                        LOG_INFO("module", "[Bench] arena: accept try {} for {} did not take", g.acceptTries[s][i],
                                 p->GetName());
                        LogWhere(p);
                    }
                });
                if (all)
                    SetState(AS::Arrive);
                else if (gaveUp || g.stMs > 30000)
                    MatchAbort("invite not accepted");
                break;
            }
            case AS::Arrive:
            {
                Battleground* bg = CurrentBg();
                if (!bg)
                {
                    MatchAbort("arena instance vanished before arrival");
                    break;
                }
                bool all = true;
                bool logNow = g.stMs / 5000 != (g.stMs - diff) / 5000;
                ForEachSlot([&](int s, uint32 i) {
                    Player* p = Bot(s, i);
                    if (Arrived(p, bg))
                    {
                        if (!g.arrived[s][i])
                        {
                            g.arrived[s][i] = true;
                            // Adds the "arena" strategies (AiFactory only does so while InArena()).
                            if (PlayerbotAI* ai = GET_PLAYERBOT_AI(p))
                                ai->ResetStrategies(false);
                        }
                        return;
                    }
                    all = false;
                    if (g.stMs >= 5000)
                        NudgeArrival(p);
                    if (logNow)
                        LogWhere(p);
                });
                if (all)
                    SetState(AS::Gates);
                else if (g.stMs > 45000)
                    MatchAbort("bots did not arrive in the arena");
                break;
            }
            case AS::Gates:
            {
                Battleground* bg = CurrentBg();
                if (!bg)
                {
                    MatchAbort("arena instance vanished during preparation");
                    break;
                }
                if (bg->GetStatus() == STATUS_WAIT_LEAVE || g_ended.load())
                {
                    Score(bg); // ended before or right at the gates
                    break;
                }
                if (g_started.load() || bg->GetStatus() == STATUS_IN_PROGRESS)
                {
                    if (!g_started.load())
                    {
                        // OnArenaStart was missed: start the clock here.
                        g_stats[0].Reset();
                        g_stats[1].Reset();
                        g_startMs = NowMs();
                        g_started = true;
                        g_live = true;
                    }
                    ForEachSlot([](int s, uint32 i) {
                        Player* p = Bot(s, i);
                        uint8 cls = p->getClass();
                        if (cls == CLASS_HUNTER || cls == CLASS_WARLOCK || cls == CLASS_DEATH_KNIGHT)
                            LOG_INFO("module", "[Bench] arena: gates open, {} ({}) pet {}", p->GetName(),
                                     g.spec[s][i].name, p->GetPet() ? "out" : "MISSING");
                    });
                    SetState(AS::Fight);
                    break;
                }
                if (g.stMs > g.prepMs + 45000)
                    MatchAbort("gates did not open");
                break;
            }
            case AS::Fight:
            {
                Battleground* bg = CurrentBg();
                if (!bg)
                {
                    MatchAbort("arena instance vanished during the fight");
                    break;
                }
                bool ended = g_ended.load() || bg->GetStatus() == STATUS_WAIT_LEAVE;
                if (!ended && g_startMs.load() && NowMs() - g_startMs.load() > g.timeoutMs)
                {
                    g.timedOut = true;
                    bg->EndBattleground(TEAM_NEUTRAL); // stock end path; fires OnBattlegroundEnd here
                    ended = true;
                }
                if (ended)
                    Score(bg); // same tick: nobody has left, the scoreboard is complete
                break;
            }
            case AS::Exit:
            {
                if (!LeaveStep())
                {
                    g.instanceId = 0;
                    g_instance = 0;
                    if (g.match >= g.matches)
                        BeginFinish("done");
                    else
                        SetState(AS::Stage);
                    break;
                }
                if (g.stMs > 30000)
                    BeginFinish("aborted: bots did not leave the arena");
                break;
            }
            case AS::Release:
            case AS::Idle:
                break;
        }
    }

    std::string Usage()
    {
        return "Usage: .bench arena <2v2|3v3> <teamA> [vs] <teamB> [matches] [season 0-4] [btpvp mask 0-3: 1=A 2=B] "
               "[map na|bem|rol|any]. Team = comma list of class[:tab], one per player, e.g. rogue:0,priest:0. "
               "Classes: warrior paladin hunter rogue priest dk shaman mage warlock druid; tab 0-2. "
               "Team A = Alliance pool, team B = Horde pool.";
    }
}

bool ArenaBench::Running()
{
    return g.running;
}

bool ArenaBench::HandleCommand(ChatHandler* handler, std::string const& args)
{
    if (g.running)
    {
        handler->SendSysMessage("Arena bench already running (.bench status / .bench stop).");
        return false;
    }
    if (BotTactics::DuelBenchRunning())
    {
        handler->SendSysMessage("A duel bench is running; stop it first (.bench stop).");
        return false;
    }

    std::vector<std::string> w = Words(args);
    if (!w.empty() && w.size() > 3)
    {
        std::string v = w[2];
        std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return std::tolower(c); });
        if (v == "vs")
            w.erase(w.begin() + 2);
    }
    if (w.size() < 3)
    {
        handler->SendSysMessage(Usage());
        return false;
    }
    std::string bracket = w[0];
    std::transform(bracket.begin(), bracket.end(), bracket.begin(), [](unsigned char c) { return std::tolower(c); });
    uint8 arenaType = bracket == "2v2" ? 2 : bracket == "3v3" ? 3 : 0;
    if (!arenaType)
    {
        handler->SendSysMessage("Bracket must be 2v2 or 3v3. " + Usage());
        return false;
    }

    SideSpec spec[2][MAX_TEAM];
    for (int s = 0; s < 2; ++s)
    {
        std::vector<std::string> picks = Split(w[1 + s], ',');
        if (picks.size() != arenaType)
        {
            handler->SendSysMessage("Team " + std::string(s == 0 ? "A" : "B") + " needs exactly " +
                                    std::to_string(arenaType) + " entries for " + bracket + ". " + Usage());
            return false;
        }
        for (uint32 i = 0; i < arenaType; ++i)
        {
            if (!ParseClass(picks[i], spec[s][i]))
            {
                handler->SendSysMessage("Bad class '" + picks[i] + "'. " + Usage());
                return false;
            }
        }
    }

    // Optional: numbers in order (matches, season, pvpMask), one map word anywhere.
    uint32 nums[3] = {10, 1, 0};
    uint32 numCount = 0;
    std::string mapKey;
    std::string mapDefault = sConfigMgr->GetOption<std::string>("BotTactics.Bench.ArenaMap", "na");
    if (!NormalizeMapKey(mapDefault, mapKey))
        mapKey = "na";
    for (size_t k = 3; k < w.size(); ++k)
    {
        std::string const& t = w[k];
        bool numeric = !t.empty() && std::all_of(t.begin(), t.end(), [](unsigned char c) { return std::isdigit(c); });
        if (numeric && numCount < 3 && t.size() <= 9)
            nums[numCount++] = uint32(std::stoul(t));
        else if (!numeric && NormalizeMapKey(t, mapKey))
            continue;
        else
        {
            handler->SendSysMessage("Unexpected argument '" + t + "'. " + Usage());
            return false;
        }
    }
    int pvpMask = numCount >= 3 ? int(std::min<uint32>(nums[2], 3)) : -1;

    std::string mapErr;
    if (UsableMaps(mapKey, true, mapErr).empty())
    {
        handler->SendSysMessage("Arena map '" + mapKey + "' cannot be used: " + mapErr);
        return false;
    }

    // Distinct characters: A from the Alliance addclass pool, B from the Horde pool.
    std::unordered_set<uint32> pinned = LoadPinned();
    std::vector<ObjectGuid> used;
    ObjectGuid picked[2][MAX_TEAM];
    for (int s = 0; s < 2; ++s)
    {
        bool alliance = s == 0;
        for (uint32 i = 0; i < arenaType; ++i)
        {
            picked[s][i] = PickBot(alliance, spec[s][i].cls, pinned, used);
            if (picked[s][i].IsEmpty())
            {
                uint32 need = 0;
                for (uint32 j = 0; j < arenaType; ++j)
                    if (spec[s][j].cls == spec[s][i].cls)
                        ++need;
                std::string msg = "Not enough free " + std::string(alliance ? "Alliance" : "Horde") + " addclass " +
                                  spec[s][i].name + " characters: need " + std::to_string(need) + ", pool has " +
                                  std::to_string(PoolSize(alliance, spec[s][i].cls)) + " (" +
                                  std::to_string(pinned.size()) +
                                  " pinned by arena/raid roster are skipped, so are online bots with a master or in a BG;"
                                  " Playerbots.AddClassAccountPoolSize).";
                handler->SendSysMessage(msg);
                Say("arena: " + msg);
                return false;
            }
        }
    }

    g = ArenaState();
    g.arenaType = arenaType;
    for (int s = 0; s < 2; ++s)
        for (uint32 i = 0; i < arenaType; ++i)
        {
            g.spec[s][i] = spec[s][i];
            g.guid[s][i] = picked[s][i];
        }
    g.matches = std::clamp<uint32>(nums[0], 1, 500);
    g.season = std::min<uint32>(nums[1], 4);
    g.pvpMask = pvpMask;
    g.mapKey = mapKey;
    g.mapId = sConfigMgr->GetOption<uint32>("BotTactics.Bench.MapId", 0);
    g.x = sConfigMgr->GetOption<float>("BotTactics.Bench.X", -10438.8f);
    g.y = sConfigMgr->GetOption<float>("BotTactics.Bench.Y", -1932.8f);
    g.z = sConfigMgr->GetOption<float>("BotTactics.Bench.Z", 104.6f);
    g.teamGap = sConfigMgr->GetOption<float>("BotTactics.Bench.ArenaTeamGap", 40.0f);
    g.spread = sConfigMgr->GetOption<float>("BotTactics.Bench.ArenaSpread", 4.0f);
    g.timeoutMs = std::max<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Bench.ArenaTimeoutSecs", 300), 10) * 1000;
    g.prepMs = sWorld->getIntConfig(CONFIG_ARENA_PREP_TIME) * 1000;

    char stamp[32];
    std::time_t now = std::time(nullptr);
    std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", std::localtime(&now));
    std::string dir = sConfigMgr->GetOption<std::string>("LogsDir", ".");
    if (dir.empty())
        dir = ".";
    auto fileComp = [&](int s) {
        std::string out;
        for (uint32 i = 0; i < arenaType; ++i)
            out += (i ? "-" : "") + spec[s][i].name + std::to_string(spec[s][i].tab);
        return out;
    };
    g.csvPath = dir + "/bench_arena_" + stamp + "_" + std::to_string(arenaType) + "v" + std::to_string(arenaType) +
                "_" + fileComp(0) + "_vs_" + fileComp(1) + ".csv";
    g.csv.open(g.csvPath, std::ios::out | std::ios::trunc);
    if (!g.csv.is_open())
    {
        handler->SendSysMessage("Cannot open " + g.csvPath);
        g = ArenaState();
        return false;
    }
    g.csv << "# arena bench " << uint32(arenaType) << "v" << uint32(arenaType) << " | A " << Comp(0) << " vs B "
          << Comp(1) << " | season " << g.season << " | pvp mask " << g.pvpMask << " | map " << g.mapKey
          << " | Arena.PrepTime " << g.prepMs / 1000 << "s | timeout " << g.timeoutMs / 1000 << "s\n";

    ResetMatchShared();
    g_instance = 0;
    std::string guids;
    for (int s = 0; s < 2; ++s)
        for (uint32 i = 0; i < MAX_TEAM; ++i)
            g_raw[s][i] = i < arenaType ? g.guid[s][i].GetRawValue() : 0;
    g_active = true;
    ForEachSlot([&](int s, uint32 i) {
        ObjectGuid gd = g.guid[s][i];
        // "bt pvp" per side: mask bit 0 = A, bit 1 = B; -1 = follow the global switch.
        int bit = s == 0 ? 1 : 2;
        BotTactics::SetPvpOverride(gd, pvpMask < 0 ? -1 : ((pvpMask & bit) ? 1 : 0));
        if (!ObjectAccessor::FindConnectedPlayer(gd))
            sRandomPlayerbotMgr.AddPlayerBot(gd, 0);
        guids += std::string(guids.empty() ? "" : " ") + (s == 0 ? "A" : "B") + std::to_string(i + 1) + "=" +
                 std::to_string(gd.GetCounter());
    });
    g.running = true;
    SetState(AS::LoggingIn);

    std::string msg = "Arena bench started: " + bracket + " A " + Comp(0) + " vs B " + Comp(1) + " (" + guids + "), " +
                      std::to_string(g.matches) + " matches, season " + std::to_string(g.season) + ", map " +
                      g.mapKey + ", pvp mask " + std::to_string(g.pvpMask) + ". CSV: " + g.csvPath;
    handler->SendSysMessage(msg);
    Say(msg);
    return true;
}

void ArenaBench::Status(ChatHandler* handler)
{
    std::ostringstream out;
    out << "Arena bench: " << (g.running ? StName(g.st) : "idle");
    if (g.running)
        out << " | " << uint32(g.arenaType) << "v" << uint32(g.arenaType) << " A " << Comp(0) << " vs B " << Comp(1)
            << " | match " << g.match << "/" << g.matches << " | wins A " << g.wins[0] << " B " << g.wins[1]
            << " draws " << g.draws << " timeouts " << g.timeouts << " aborts " << g.aborts << " | map "
            << (g.matchMap.empty() ? g.mapKey : g.matchMap) << " instance " << g.instanceId << " | " << g.csvPath;
    handler->SendSysMessage(out.str());
    if (!g.running)
        return;
    ForEachSlot([&](int s, uint32 i) {
        std::ostringstream ln;
        Player* p = Bot(s, i);
        ln << "  " << (s == 0 ? "A" : "B") << (i + 1) << " " << g.spec[s][i].name << ":" << uint32(g.spec[s][i].tab)
           << " guid " << g.guid[s][i].GetCounter();
        if (p)
            ln << " " << p->GetName() << " map " << p->GetMapId() << " bg " << p->GetBattlegroundId()
               << (p->IsAlive() ? "" : " dead") << (p->IsInCombat() ? " combat" : "");
        else
            ln << " offline";
        handler->SendSysMessage(ln.str());
    });
}

void ArenaBench::Stop(ChatHandler* handler)
{
    if (!g.running)
    {
        handler->SendSysMessage("Arena bench is idle.");
        return;
    }
    if (g.st == AS::Release)
    {
        handler->SendSysMessage("Arena bench is already stopping.");
        return;
    }
    if (g.st == AS::LoggingIn || g.st == AS::Prep)
    {
        g.finishWhy = "stopped by command";
        FinalizeFinish(); // nothing to leave yet
        handler->SendSysMessage("Arena bench stopped.");
        return;
    }
    BeginFinish("stopped by command");
    handler->SendSysMessage("Arena bench stopping: match ended as a draw, bots leave the arena, then log out.");
}

class BotTacticsArenaBenchWorld : public WorldScript
{
public:
    BotTacticsArenaBenchWorld() : WorldScript("BotTacticsArenaBenchWorld", {WORLDHOOK_ON_UPDATE}) {}

    void OnUpdate(uint32 diff) override { Tick(diff); }
};

class BotTacticsArenaBenchArena : public ArenaScript
{
public:
    BotTacticsArenaBenchArena() : ArenaScript("BotTacticsArenaBenchArena", {ARENAHOOK_ON_ARENA_START}) {}

    // World thread (BattlegroundMgr::Update): doors open. Prep buffs are not counted.
    void OnArenaStart(Battleground* bg) override
    {
        uint32 inst = g_instance.load();
        if (!bg || !inst || bg->GetInstanceID() != inst)
            return;
        g_stats[0].Reset();
        g_stats[1].Reset();
        g_firstDeathRaw = 0;
        g_firstDeathMs = 0;
        g_startMs = NowMs();
        g_live = true;
        g_started = true;
    }
};

class BotTacticsArenaBenchBg : public AllBattlegroundScript
{
public:
    BotTacticsArenaBenchBg()
        : AllBattlegroundScript("BotTacticsArenaBenchBg",
                                {ALLBATTLEGROUNDHOOK_ON_BATTLEGROUND_END, ALLBATTLEGROUNDHOOK_ON_BATTLEGROUND_DESTROY})
    {
    }

    // Map thread (kill) or world thread (timeout / stop): atomics only.
    void OnBattlegroundEnd(Battleground* bg, TeamId winnerTeamId) override
    {
        uint32 inst = g_instance.load();
        if (!bg || !inst || bg->GetInstanceID() != inst)
            return;
        g_live = false;
        g_winner = int(winnerTeamId);
        g_endMs = NowMs();
        g_ended = true;
    }

    void OnBattlegroundDestroy(Battleground* bg) override
    {
        uint32 inst = g_instance.load();
        if (!bg || !inst || bg->GetInstanceID() != inst)
            return;
        g_destroyed = true;
    }
};

class BotTacticsArenaBenchPlayer : public PlayerScript
{
public:
    BotTacticsArenaBenchPlayer() : PlayerScript("BotTacticsArenaBenchPlayer", {PLAYERHOOK_ON_PLAYER_JUST_DIED}) {}

    void OnPlayerJustDied(Player* player) override
    {
        if (!g_live.load() || !player)
            return;
        // By the dying player's own guid (SlotOf would map a mind-controlled bot to its charmer).
        int slot = RawSlot(player->GetGUID().GetRawValue());
        if (slot < 0)
            return;
        ++g_stats[slot / MAX_TEAM].deaths;
        uint64 expected = 0;
        if (g_firstDeathRaw.compare_exchange_strong(expected, player->GetGUID().GetRawValue()))
        {
            uint64 start = g_startMs.load();
            uint64 now = NowMs();
            g_firstDeathMs = start && now > start ? now - start : 0;
        }
    }
};

class BotTacticsArenaBenchSpell : public AllSpellScript
{
public:
    BotTacticsArenaBenchSpell() : AllSpellScript("BotTacticsArenaBenchSpell", {ALLSPELLHOOK_ON_CAST}) {}

    // Every cast, pets included (Spell Lock, pet stuns). Counts casts, not landed effects.
    void OnSpellCast(Spell* spell, Unit* caster, SpellInfo const* info, bool /*skipCheck*/) override
    {
        if (!spell || !info || !g_live.load() || spell->IsTriggered())
            return;
        int side = SideOf(caster);
        if (side < 0)
            return;
        SideStats& st = g_stats[side];
        ++st.casts;
        if (info->HasEffect(SPELL_EFFECT_INTERRUPT_CAST))
            ++st.interrupts;
        if (info->GetAllEffectsMechanicMask() & CC_MECHANIC_MASK)
            ++st.cc;
        if (info->Id == SPELL_MEDALLION || info->Id == SPELL_EMFH || info->Id == SPELL_WOTF)
            ++st.trinket;
        if (info->Id == SPELL_MEDALLION)
            ++st.medallion;
    }
};

class BotTacticsArenaBenchUnit : public UnitScript
{
public:
    BotTacticsArenaBenchUnit() : UnitScript("BotTacticsArenaBenchUnit", true, {UNITHOOK_ON_DAMAGE, UNITHOOK_ON_HEAL}) {}

    void OnDamage(Unit* attacker, Unit* victim, uint32& damage) override
    {
        if (!g_live.load())
            return;
        int sa = SideOf(attacker);
        if (sa < 0)
            return;
        if (SideOf(victim) == (sa ^ 1))
            g_stats[sa].dmg += damage;
    }

    void OnHeal(Unit* healer, Unit* receiver, uint32& gain) override
    {
        if (!g_live.load())
            return;
        int sh = SideOf(healer);
        if (sh < 0)
            return;
        if (SideOf(receiver) == sh)
            g_stats[sh].heal += gain;
    }
};

void AddSC_bot_tactics_arena_bench()
{
    new BotTacticsArenaBenchWorld();
    new BotTacticsArenaBenchArena();
    new BotTacticsArenaBenchBg();
    new BotTacticsArenaBenchPlayer();
    new BotTacticsArenaBenchSpell();
    new BotTacticsArenaBenchUnit();
}
