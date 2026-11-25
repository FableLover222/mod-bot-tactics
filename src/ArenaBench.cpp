/*
 * mod-bot-tactics - self-test bench: bot team vs bot team arena skirmishes with metrics.
 *
 *   .bench arena <2v2|3v3|5v5> <teamA> [vs] <teamB> [matches=10] [season=1] [pvpMask 0-15] [na|bem|rol|any]
 *                [lanes=N]
 *       team = comma list of class[:tab[p|e]], one entry per player, e.g. rogue:0,priest:0
 *       "p" after the tab = that tree's PvP premade build (playerbots.conf "<tree> pvp", PremadeSpec.h),
 *       "e" = its PvE premade (index = tab); neither = BotTactics.PvpLoadout.Bench (default 1: PvP), so both sides
 *       (also a legacy-AI side, pvpMask 4/8) get the same kind of talents. The premade's glyphs are applied too.
 *       lanes=N (1-8, also "lanes N"): N independent team pairs play at the same time
 *   .bench status / .bench stop   (shared with the duel bench, Bench.cpp)
 *
 * Lanes: with N lanes, N pairs of teams (distinct characters, same comps) run their own state
 * machine and their own arena instance. Between matches lane i waits at the bench spot offset by
 * i * BotTactics.Bench.ArenaLaneSpacing along X. The lanes share one match counter (a lane claims a
 * match in Stage before setting it up; a lane that ends gives an unfinished claim back), one CSV
 * (extra trailing "lane" column) and one summary line. A lane that loses a bot, aborts twice in a
 * row or cannot get its bots out of the arena ends on its own; the run ends when no lane is left.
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
#include "BgBench.h"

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
#include "brain/Brain.h"
#include "FightRecorder.h"
#include "MotionMaster.h"
#include "PremadeSpec.h"
#include "PvpLoadout.h"
#include "PvpTelemetry.h"
#include "PlayerbotAI.h"
#include "PlayerbotFactory.h"
#include "Playerbots.h"
#include "RandomPlayerbotMgr.h"
#include "Ai/Base/Value/ArenaCoordValues.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <unordered_set>
#include <vector>

namespace
{
    constexpr uint32 MAX_TEAM = 5;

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
        uint8 tab = 0;      // talent tree (gear, labels)
        uint8 premade = 0;  // playerbots premade build index for InitTalentsBySpecNo
        bool pvp = false;   // "p" suffix resolved to a PvP premade
        std::string name;

        // "hunter:1" / "hunter:1p" (CSV, telemetry, logs)
        std::string Label() const { return name + ":" + std::to_string(tab) + (pvp ? "p" : ""); }
        // "hunter1" / "hunter1p" (file names)
        std::string FileTag() const { return name + std::to_string(tab) + (pvp ? "p" : ""); }
    };

    // Parses "<tab>[p|e]" or "p" / "e" after the colon (tab -1 = class default). pvp: 1 = "p" (the tree's PvP premade),
    // 0 = "e" (its PvE premade), -1 = neither (BotTactics.PvpLoadout.Bench decides, default PvP). False on bad syntax.
    bool ParseTabSuffix(std::string t, int& tab, int& pvp)
    {
        tab = -1;
        pvp = -1;
        if (!t.empty() && (t.back() == 'p' || t.back() == 'e'))
        {
            pvp = t.back() == 'p' ? 1 : 0;
            t.pop_back();
        }
        if (t.empty())
            return pvp >= 0;
        if (t.size() != 1 || t[0] < '0' || t[0] > '2')
            return false;
        tab = t[0] - '0';
        return true;
    }

    // Sets out.premade: the tree's PvE build (index = tree) or, for "p", its PvP build. Falls back
    // to the PvE build with a warning when the config has no PvP build for the tree.
    void ResolvePremade(SideSpec& out, bool wantPvp)
    {
        out.premade = out.tab;
        out.pvp = false;
        if (!wantPvp)
            return;
        std::string how;
        int n = BotTacticsPremade::ResolvePvpPremade(out.cls, out.tab, &how);
        if (n < 0)
        {
            LOG_WARN("module", "[Bench] {}:{}p: no PvP premade found for this tree, using PvE premade {} '{}'",
                     out.name, uint32(out.tab), uint32(out.tab), BotTacticsPremade::Name(out.cls, out.tab));
            return;
        }
        out.premade = uint8(n);
        out.pvp = true;
        LOG_INFO("module", "[Bench] {}:{}p -> premade {} '{}' (by {})", out.name, uint32(out.tab), n,
                 BotTacticsPremade::Name(out.cls, uint32(n)), how);
    }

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

    constexpr uint32 MAX_LANES = 8;
    constexpr uint32 LANE_SLOTS = 2 * MAX_TEAM; // slot code = lane * LANE_SLOTS + side * MAX_TEAM + i

    // --- shared with hooks (map threads), one per lane ---
    struct LaneShared
    {
        std::atomic<uint64> raw[2][MAX_TEAM]; // raw guids per side / slot, 0 = none
        std::atomic<bool> live{false};        // count metrics
        std::atomic<uint32> instance{0};      // the lane's arena instance id, 0 = none
        std::atomic<bool> started{false};
        std::atomic<bool> ended{false};
        std::atomic<bool> destroyed{false};
        std::atomic<int> winner{int(TEAM_NEUTRAL)};
        std::atomic<uint64> startMs{0};
        std::atomic<uint64> endMs{0};
        std::atomic<uint64> firstDeathRaw{0};
        std::atomic<uint64> firstDeathMs{0};
        SideStats stats[2];

        void ResetMatch()
        {
            live = false;
            started = false;
            ended = false;
            destroyed = false;
            winner = int(TEAM_NEUTRAL);
            startMs = 0;
            endMs = 0;
            firstDeathRaw = 0;
            firstDeathMs = 0;
            stats[0].Reset();
            stats[1].Reset();
        }

        void ClearRaw()
        {
            for (int s = 0; s < 2; ++s)
                for (uint32 i = 0; i < MAX_TEAM; ++i)
                    raw[s][i] = 0;
        }
    };
    LaneShared g_sh[MAX_LANES];
    std::atomic<uint32> g_laneCount{0}; // lanes the hooks scan; 0 = bench idle

    uint64 NowMs()
    {
        return uint64(GameTime::GetGameTimeMS().count());
    }

    // --- world thread only ---
    struct Lane
    {
        uint32 idx = 0;
        AS st = AS::Idle;
        uint32 stMs = 0;
        uint32 nextActionMs = 0; // retry clock inside a state
        uint32 rearmMs = 0;
        ObjectGuid guid[2][MAX_TEAM];
        bool arrived[2][MAX_TEAM] = {};
        uint32 acceptTries[2][MAX_TEAM] = {};
        std::string matchMap;   // map short name of the current match
        BattlegroundTypeId mapType = BATTLEGROUND_NA;
        uint32 instanceId = 0;
        BattlegroundTypeId bgTypeId = BATTLEGROUND_TYPE_NONE;
        BattlegroundQueueTypeId qtid = BATTLEGROUND_QUEUE_NONE;
        TeamId color[2] = {TEAM_ALLIANCE, TEAM_HORDE};
        bool timedOut = false;
        uint32 prepIdx = 0;
        bool prepped = false;
        uint32 consecutiveAborts = 0;
        bool claimed = false;   // holds one of the run's matches (not yet scored / aborted)
        uint32 done = 0;        // matches consumed by this lane (drives the colour swap)
        std::string endReason;  // "done", "aborted: ...", "stopped by command"; empty while running
        bool loggedOut = false;
        // scenario tests (g.scenario >= 0)
        uint32 scnMs = 0;       // ms since the fight started
        uint8 scnPhase = 0;     // 0 = place the units, 1 = wait for the teleports, 2 = running ("go")
        uint32 scnGoMs = 0;     // scnMs at "go"
        uint32 scnStep = 0;     // scripted actions done
        float frame[6] = {};    // centre x, y, z, axis x, y (A start -> B start, unit), arena centre found
    };

    struct ArenaState
    {
        bool running = false;
        bool stopping = false;  // .bench stop issued
        uint8 arenaType = 2;
        uint32 teamN[2] = {2, 2}; // players per side (<= arenaType; a scenario may field fewer)
        int scenario = -1;        // index into SCENARIOS, -1 = plain arena run
        SideSpec spec[2][MAX_TEAM];
        uint32 laneCount = 1;
        uint32 lanesAsked = 1;
        Lane lanes[MAX_LANES];
        uint32 matches = 10;
        uint32 claimed = 0;     // matches claimed by a lane or consumed
        uint32 match = 0;       // matches consumed (scored + aborted)
        uint32 scored = 0;
        uint32 season = 1;
        uint32 seasonB = 0xFFFFFFFF;  // s152: side B gear season (seasonB=N token); default = season
        uint32 varUp[2] = {0, 0}, varDown[2] = {0, 0};  // s153: varA=U/D varB=U/D per-slot season variance (percent)
        uint32 manaPct[2] = {100, 100};  // manaA=N / manaB=N: mana in percent at the gates (HEALER_SURVIVAL_R1: endgame start)
        int pvpMask = -1;
        std::string mapKey = "na";
        bool headerWritten = false;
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
        std::string stamp;
        std::ofstream csv;
        std::vector<std::string> botNotes; // CSV comment lines written after prep
        uint32 mapId = 0;
        float x = 0.0f, y = 0.0f, z = 0.0f, teamGap = 40.0f, spread = 4.0f, laneSpacing = 30.0f;
        uint32 timeoutMs = 300000;
        uint32 prepMs = 60000;
        std::string finishWhy;
    } g;

    void Say(std::string const& msg)
    {
        LOG_INFO("module", "[Bench] {}", msg);
    }

    // " lane N" in log lines when the run has more than one lane, "" otherwise (lanes=1 logs as before).
    std::string Tag(Lane const& L)
    {
        return g.laneCount > 1 ? " lane " + std::to_string(L.idx + 1) : std::string();
    }

    LaneShared& Sh(Lane const& L)
    {
        return g_sh[L.idx];
    }

    // lane * LANE_SLOTS + side (0 = A, 1 = B) * MAX_TEAM + slot of a bench bot by raw guid, -1
    // otherwise. Map threads.
    int RawSlot(uint64 raw)
    {
        if (!raw)
            return -1;
        uint32 n = std::min<uint32>(g_laneCount.load(), MAX_LANES);
        for (uint32 l = 0; l < n; ++l)
            for (int s = 0; s < 2; ++s)
                for (uint32 i = 0; i < MAX_TEAM; ++i)
                    if (raw == g_sh[l].raw[s][i].load())
                        return int(l * LANE_SLOTS + s * MAX_TEAM + i);
        return -1;
    }

    // Same for a unit: a bench bot or its pet (owner lookup, as in the duel bench).
    int SlotOf(Unit* u)
    {
        if (!u || !g_laneCount.load())
            return -1;
        Player* p = u->GetCharmerOrOwnerPlayerOrPlayerItself();
        return p ? RawSlot(p->GetGUID().GetRawValue()) : -1;
    }

    // lane * 2 + side, -1 if not a bench bot (or pet). x ^ 1 is the other side of the same lane.
    int LaneSideOf(Unit* u)
    {
        int slot = SlotOf(u);
        return slot < 0 ? -1 : slot / int(MAX_TEAM);
    }

    // The lane whose current arena instance this is, nullptr otherwise. Any thread (atomics only).
    LaneShared* LaneOfInstance(Battleground* bg)
    {
        if (!bg || !bg->GetInstanceID())
            return nullptr;
        uint32 n = std::min<uint32>(g_laneCount.load(), MAX_LANES);
        for (uint32 l = 0; l < n; ++l)
            if (g_sh[l].instance.load() == bg->GetInstanceID())
                return &g_sh[l];
        return nullptr;
    }

    bool ParseClass(std::string s, SideSpec& out)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
        std::string clsName = s;
        int tab = -1;
        int pvp = -1;
        if (size_t colon = s.find(':'); colon != std::string::npos)
        {
            clsName = s.substr(0, colon);
            if (!ParseTabSuffix(s.substr(colon + 1), tab, pvp))
                return false;
        }
        for (ClassDef const& d : CLASS_DEFS)
        {
            if (clsName == d.name)
            {
                out.cls = d.cls;
                out.tab = tab >= 0 ? uint8(tab) : d.defaultTab;
                out.name = d.name;
                // In PvP bots fight with PvP talents: the PvP premade unless "e" (or BotTactics.PvpLoadout.Bench = 0).
                ResolvePremade(out, pvp > 0 || (pvp < 0 && PvpLoadout::Cfg().bench));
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
        for (uint32 i = 0; i < g.teamN[side]; ++i)
        {
            if (i)
                out += "+";
            out += g.spec[side][i].Label();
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
        {"ds", BATTLEGROUND_DS},   // opt-in only (never in "any"): Dalaran Sewers ledge checks (core.ledge_drop)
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
        else if (s == "ds" || s == "dalaran" || s == "sewers")
            out = "ds";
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
            if (key == "any" && std::string(m.key) == "ds")
                continue;   // DS stays opt-in: "any" keeps its NA / BE / RL mix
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

    Player* Bot(Lane const& L, int s, uint32 i)
    {
        return L.guid[s][i].IsEmpty() ? nullptr : ObjectAccessor::FindConnectedPlayer(L.guid[s][i]);
    }

    template <typename F>
    void ForEachSlot(F&& f)
    {
        for (int s = 0; s < 2; ++s)
            for (uint32 i = 0; i < g.teamN[s]; ++i)
                f(s, i);
    }

    Battleground* CurrentBg(Lane const& L)
    {
        if (!L.instanceId)
            return nullptr;
        return sBattlegroundMgr->GetBattleground(L.instanceId, L.bgTypeId);
    }

    void SetState(Lane& L, AS st)
    {
        L.st = st;
        L.stMs = 0;
        L.nextActionMs = 0;
    }

    // True once per `period` ms inside the lane's current state (first call fires at once).
    bool Every(Lane& L, uint32 period)
    {
        if (L.stMs < L.nextActionMs)
            return false;
        L.nextActionMs = L.stMs + period;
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

    // Waiting spot of a bot: lane 0 is the configured bench spot, lane i is shifted i * laneSpacing
    // along X (the axis a team stands on), team B waits teamGap yards along Y.
    void BenchSpot(Lane const& L, int s, uint32 i, float& x, float& y)
    {
        x = g.x + float(L.idx) * g.laneSpacing + (float(i) - float(g.arenaType - 1) / 2.0f) * g.spread;
        y = g.y + float(s) * g.teamGap;
    }

    void ResetBot(Lane const& L, Player* p, int s, uint32 i)
    {
        if (p->duel)
            p->DuelComplete(DUEL_INTERRUPTED);
        if (!p->IsAlive())
            p->ResurrectPlayer(1.0f);
        p->CombatStop(true);
        p->RemoveArenaAuras();
        p->RemoveAllSpellCooldown();
        Brain::ForgetSeen(p->GetGUID());  // Stage 3a: the seen-cast cooldown tracker resets with the real cooldowns
        p->SetFullHealth();
        p->SetPower(POWER_MANA, p->GetMaxPower(POWER_MANA));
        p->SetPower(POWER_ENERGY, p->GetMaxPower(POWER_ENERGY));
        p->SetPower(POWER_RAGE, 0);
        p->SetPower(POWER_RUNIC_POWER, 0);
        if (Pet* pet = p->GetPet())
            if (pet->IsAlive())
                pet->SetFullHealth();
        float x, y;
        BenchSpot(L, s, i, x, y);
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
        Brain::ForgetSeen(p->GetGUID());  // Stage 3a: the seen-cast cooldown tracker resets with the real cooldowns
    }

    void SendAccept(Lane const& L, Player* p)
    {
        // Same packet a client (or the bot AI's BGStatusAction) sends. bgTypeId must be the concrete
        // map type: the handler looks the instance up under it (and the instance id picks our lane's).
        WorldPacket pkt(CMSG_BATTLEFIELD_PORT, 1 + 1 + 4 + 2 + 1);
        pkt << uint8(g.arenaType) << uint8(0) << uint32(L.bgTypeId) << uint16(0x1F90) << uint8(1);
        p->GetSession()->HandleBattleFieldPortOpcode(pkt);
    }

    bool Accepted(Lane const& L, Player* p)
    {
        return p->GetBattlegroundId() == L.instanceId || p->IsBeingTeleportedFar();
    }

    bool Arrived(Lane const& L, Player* p, Battleground* bg)
    {
        return p->IsInWorld() && !p->IsBeingTeleported() && p->GetBattlegroundId() == L.instanceId &&
               p->GetMapId() == bg->GetMapId() && bg->IsPlayerInBattleground(p->GetGUID());
    }

    // Ends the lane's instance if it still runs and drops queue entries of its bots that never accepted.
    void UnpauseLane(Lane const& L)
    {
        ForEachSlot([&](int s, uint32 i) { PlayerbotAI::SetAiPaused(L.guid[s][i], false); });
    }

    void CleanupMatch(Lane& L)
    {
        Sh(L).live = false;
        PvpTelemetry::MatchDiscard(L.idx);
        FightRecorder::Discard(L.idx);
        UnpauseLane(L);
        if (Battleground* bg = CurrentBg(L))
            if (bg->GetStatus() != STATUS_WAIT_LEAVE && bg->GetPlayersSize() > 0)
                bg->EndBattleground(TEAM_NEUTRAL); // virtual TeamId overload: stock end path, draw
        if (L.qtid == BATTLEGROUND_QUEUE_NONE)
            return;
        BattlegroundQueue& q = sBattlegroundMgr->GetBattlegroundQueue(L.qtid);
        ForEachSlot([&](int s, uint32 i) {
            Player* p = Bot(L, s, i);
            if (!p)
                return;
            GroupQueueInfo gi;
            if (q.GetPlayerGroupInfoData(p->GetGUID(), &gi))
            {
                // Still queued or invited (never accepted): decreases the instance's invited count,
                // so an empty instance can delete itself.
                q.RemovePlayer(p->GetGUID(), true);
                p->RemoveBattlegroundQueueId(L.qtid);
            }
        });
    }

    // Moves every online bot of the lane out of any battleground. Returns true while some bot is
    // still in one (or still teleporting). Leave requests are re-issued every 3 s.
    bool LeaveStep(Lane& L)
    {
        bool pending = false;
        bool issue = Every(L, 3000);
        ForEachSlot([&](int s, uint32 i) {
            Player* p = Bot(L, s, i);
            if (!p)
                return;
            if (p->IsBeingTeleported())
            {
                pending = true;
                if (L.stMs >= 3000)
                    NudgeArrival(p);
                return;
            }
            if (!p->InBattleground())
                return;
            pending = true;
            if (!issue || !p->IsInWorld())
                return;
            if (Battleground* bg = p->GetBattleground())
                p->LeaveBattleground(bg); // back to the entry point (the lane's bench spot)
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

    // Clears the lane's hook data and pvp overrides and logs its bots out. Idempotent.
    void LogoutLane(Lane& L)
    {
        LaneShared& sh = Sh(L);
        sh.live = false;
        sh.instance = 0;
        sh.ClearRaw();
        L.instanceId = 0;
        L.st = AS::Idle;
        if (L.loggedOut)
            return;
        L.loggedOut = true;
        ForEachSlot([&](int s, uint32 i) {
            ObjectGuid gd = L.guid[s][i];
            if (gd.IsEmpty())
                return;
            BotTactics::SetPvpOverride(gd, -1);
            PlayerbotAI::SetLegacyPvp(gd, false);
            Brain::SetOverride(gd, -1);
            BotTactics::SetTargetModeOverride(gd, -1);
            if (Player* p = ObjectAccessor::FindConnectedPlayer(gd))
                if (p->InBattleground())
                    LOG_INFO("module", "[Bench] arena: {} still in a battleground at logout", p->GetName());
            sRandomPlayerbotMgr.LogoutPlayerBot(gd);
        });
        // Not "[Bench] done/aborted ...": scripts take that prefix as the end of the run.
        if (g.laneCount > 1)
            Say("arena lane " + std::to_string(L.idx + 1) + " " + L.endReason + " after " + std::to_string(L.done) +
                " matches");
    }

    // Writes the summary line and the CSV footer, logs out whatever is left. Ends the run.
    void FinalizeFinish()
    {
        uint32 lost = 0;
        bool anyDone = false;
        std::string lastAbort;
        for (uint32 l = 0; l < g.laneCount; ++l)
        {
            Lane const& L = g.lanes[l];
            if (L.endReason == "done")
                anyDone = true;
            else if (L.endReason.rfind("aborted", 0) == 0)
            {
                ++lost;
                lastAbort = L.endReason;
            }
        }
        if (g.stopping)
            g.finishWhy = "stopped by command";
        else if (anyDone || lastAbort.empty())
            g.finishWhy = "done";
        else if (g.laneCount == 1)
            g.finishWhy = lastAbort;
        else
            g.finishWhy = "aborted: all lanes gone (last " + lastAbort + ")";

        std::ostringstream out;
        uint32 n = g.scored;
        out.setf(std::ios::fixed);
        out.precision(1);
        out << g.finishWhy << " | arena " << uint32(g.arenaType) << "v" << uint32(g.arenaType) << " | pvp mask "
            << g.pvpMask << " | lanes " << g.laneCount << " lost " << lost;
        if (g.lanesAsked != g.laneCount)
            out << " asked " << g.lanesAsked;
        out << " | A " << Comp(0) << " vs B " << Comp(1) << " | map " << g.mapKey << " | season "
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
        PvpTelemetry::RunEnd(g.finishWhy);
        for (uint32 l = 0; l < g.laneCount; ++l)
            LogoutLane(g.lanes[l]);
        g_laneCount = 0;
        g.running = false;
    }

    // Ends one lane: gives an unfinished match back, ends its match, takes its bots out of the
    // arena (Release, up to 15 s), then LogoutLane. Never ends the run by itself.
    void EndLane(Lane& L, std::string const& why)
    {
        if (L.st == AS::Release || L.st == AS::Idle)
            return;
        if (L.claimed)
        {
            L.claimed = false;
            if (g.claimed)
                --g.claimed;
        }
        L.endReason = why;
        CleanupMatch(L);
        SetState(L, AS::Release);
    }

    void WriteRow(Lane& L, char const* result, std::string const& endReason, uint64 durMs, Battleground* bg)
    {
        LaneShared& sh = Sh(L);
        uint64 fdRaw = sh.firstDeathRaw.load();
        std::string fdSide, fdClass;
        uint64 fdMs = 0;
        if (fdRaw)
            ForEachSlot([&](int s, uint32 i) {
                if (L.guid[s][i].GetRawValue() == fdRaw)
                {
                    fdSide = s == 0 ? "A" : "B";
                    fdClass = g.spec[s][i].Label();
                    fdMs = sh.firstDeathMs.load();
                }
            });

        g.csv << (g.match + 1) << "," << uint32(g.arenaType) << "v" << uint32(g.arenaType) << "," << L.matchMap << ","
              << (L.color[0] == TEAM_ALLIANCE ? "gold" : "green") << "," << Comp(0) << "," << Comp(1) << "," << result
              << "," << CsvSafe(endReason) << "," << durMs << "," << fdSide << "," << fdClass << "," << fdMs;

        Battleground::BattlegroundScoreMap const* scores = bg ? bg->GetPlayerScores() : nullptr;
        for (int s = 0; s < 2; ++s)
        {
            uint32 alive = 0;
            float hp = 0.0f;
            uint64 sbDmg = 0, sbHeal = 0;
            uint32 sbKb = 0;
            for (uint32 i = 0; i < g.teamN[s]; ++i)
            {
                if (Player* p = Bot(L, s, i))
                {
                    if (p->IsAlive() && !p->HasAura(SPELL_SPIRIT_OF_REDEMPTION))
                    {
                        ++alive;
                        hp += p->GetHealthPct();
                    }
                }
                if (scores)
                {
                    auto it = scores->find(L.guid[s][i].GetCounter());
                    if (it != scores->end() && it->second)
                    {
                        sbDmg += it->second->GetDamageDone();
                        sbHeal += it->second->GetHealingDone();
                        sbKb += it->second->GetKillingBlows();
                    }
                }
            }
            SideStats const& st = sh.stats[s];
            g.csv << "," << st.dmg.load() << "," << st.heal.load() << "," << st.casts.load() << ","
                  << st.interrupts.load() << "," << st.cc.load() << "," << st.trinket.load() << ","
                  << st.medallion.load() << "," << st.deaths.load() << "," << alive << ","
                  << uint32(alive ? hp / float(alive) : 0.0f) << "," << sbDmg << "," << sbHeal << "," << sbKb;
        }
        g.csv << "," << (L.idx + 1) << "\n";
        g.csv.flush();
    }

    // The lane's claimed match is used up (scored or aborted).
    void Consume(Lane& L)
    {
        L.claimed = false;
        ++L.done;
        ++g.match;
    }

    // Records the end of a match (scores still readable: nobody has left yet), then Exit.
    void Score(Lane& L, Battleground* bg)
    {
        LaneShared& sh = Sh(L);
        sh.live = false;
        uint64 now = NowMs();
        TeamId winner = TEAM_NEUTRAL;
        if (sh.ended.load())
            winner = TeamId(sh.winner.load());
        else if (bg->GetWinner() == PVP_TEAM_ALLIANCE)
            winner = TEAM_ALLIANCE;
        else if (bg->GetWinner() == PVP_TEAM_HORDE)
            winner = TEAM_HORDE;
        uint64 start = sh.startMs.load();
        uint64 end = sh.endMs.load() ? sh.endMs.load() : now;
        uint64 dur = start && end > start ? end - start : 0;

        char const* result = "draw";
        std::string endReason = "kill";
        if (L.timedOut)
        {
            result = "timeout";
            endReason = "timeout";
            ++g.timeouts;
        }
        else if (winner == L.color[0])
        {
            result = "A";
            ++g.wins[0];
        }
        else if (winner == L.color[1])
        {
            result = "B";
            ++g.wins[1];
        }
        else
        {
            endReason = "neutral";
            ++g.draws;
        }

        PvpTelemetry::MatchEnd(L.idx, g.match + 1, result);
        FightRecorder::MatchEnd(L.idx, result, dur);
        UnpauseLane(L);
        WriteRow(L, result, endReason, dur, bg);

        for (int s = 0; s < 2; ++s)
        {
            g.sumDmg[s] += sh.stats[s].dmg.load();
            g.sumHeal[s] += sh.stats[s].heal.load();
            g.sumInt[s] += sh.stats[s].interrupts.load();
            g.sumCc[s] += sh.stats[s].cc.load();
            g.sumTrinket[s] += sh.stats[s].trinket.load();
            g.sumDeaths[s] += sh.stats[s].deaths.load();
        }
        std::string fd = "none";
        if (uint64 fdRaw = sh.firstDeathRaw.load())
            ForEachSlot([&](int s, uint32 i) {
                if (L.guid[s][i].GetRawValue() == fdRaw)
                {
                    ++g.firstDeath[s];
                    fd = std::string(s == 0 ? "A " : "B ") + g.spec[s][i].name + " at " +
                         std::to_string(sh.firstDeathMs.load() / 1000) + "s";
                }
            });
        g.sumDurMs += dur;
        ++g.scored;
        Consume(L);
        L.consecutiveAborts = 0;
        Say("arena match " + std::to_string(g.match) + "/" + std::to_string(g.matches) + " (" + L.matchMap +
            (g.laneCount > 1 ? ", lane " + std::to_string(L.idx + 1) : std::string()) + "): " + result + " in " +
            std::to_string(dur / 1000) + "s, first death " + fd + ", dmg A " + std::to_string(sh.stats[0].dmg.load()) +
            " B " + std::to_string(sh.stats[1].dmg.load()));
        SetState(L, AS::Exit);
    }

    // A match could not be run or finished: row "abort", cleanup, next match (two in a row end the lane).
    void MatchAbort(Lane& L, std::string const& why)
    {
        PvpTelemetry::MatchEnd(L.idx, g.match + 1, "abort"); // writes only if the fight had started
        FightRecorder::MatchEnd(L.idx, "abort", 0);
        CleanupMatch(L);
        WriteRow(L, "abort", "abort:" + why, 0, nullptr);
        ++g.aborts;
        Consume(L);
        ++L.consecutiveAborts;
        Say("arena match " + std::to_string(g.match) + "/" + std::to_string(g.matches) + Tag(L) + " abort: " + why);
        if (L.consecutiveAborts >= 2)
        {
            EndLane(L, "aborted: " + why);
            return;
        }
        SetState(L, AS::Exit);
    }

    void DoPrep(Lane& L, Player* p, int s, uint32 i)
    {
        uint32 sideSeason = (s == 1 && g.seasonB != 0xFFFFFFFF) ? g.seasonB : g.season;  // s152
        SideSpec const& sp = g.spec[s][i];
        PvpLoadout::Pin(p->GetGUID());  // bench premade on talent group 0: no PvP loadout switching for this bot
        PlayerbotFactory factory(p, 80, ITEM_QUALITY_EPIC, 0);
        factory.Randomize(false);  // (back on talent group 0 first, PlayerbotFactory::beforeRespecHook)
        PlayerbotFactory::InitTalentsBySpecNo(p, sp.premade, true);
        // Randomize glyphed the random talents it rolled: the premade's own glyphs (PvP glyphs for a PvP premade).
        factory.InitGlyphs(false, sp.premade);
        if (PlayerbotAI* ai = GET_PLAYERBOT_AI(p))
            ai->ResetStrategies(false);
        BotTactics::ClearBenchBags(p);  // v114: a unique bag copy blocked EquipSeason's medallion
        ArenaRosterGear::GearVariance gv;
        gv.upPct = g.varUp[s];
        gv.downPct = g.varDown[s];
        gv.seed = uint32(p->GetGUID().GetCounter()) * 2654435761u + g.match;
        bool geared = (gv.upPct || gv.downPct) ? ArenaRosterGear::EquipSeasonVaried(p, sp.tab, ArenaSeason(sideSeason), gv)
                                                : ArenaRosterGear::EquipSeason(p, sp.tab, ArenaSeason(sideSeason));  // s153
        std::string norm = BotTactics::PinBenchGear(p, sp.Label() + "/" + std::to_string(sp.premade) + "/s" + std::to_string(sideSeason) + "/v" + std::to_string(g.varUp[s]) + "-" + std::to_string(g.varDown[s])) +
                           " | " + BotTactics::NormalizeBenchFighter(p);  // v113: no bag gear for equip-upgrade, no stray spells/auras
        uint32 sharp = ArenaKillTargetValue::SharpnessFor(p, g.arenaType);
        std::string note = (g.laneCount > 1 ? "L" + std::to_string(L.idx + 1) + " " : std::string()) +
                           std::string(s == 0 ? "A" : "B") + std::to_string(i + 1) + " " + p->GetName() + " guid " +
                           std::to_string(p->GetGUID().GetCounter()) + " race " + std::to_string(p->getRace()) + " " +
                           sp.Label() + " premade " + std::to_string(sp.premade) + " '" +
                           BotTacticsPremade::Name(sp.cls, sp.premade) + "' talents " + PvpLoadout::PointsText(p) +
                           " glyphs [" + PvpLoadout::GlyphText(p) + "] level " + std::to_string(p->GetLevel()) +
                           " ilvl " + std::to_string(uint32(p->GetAverageItemLevel())) + " sharpness " +
                           std::to_string(sharp) + (geared ? "" : " (season set incomplete)") + " | " + norm;
        g.botNotes.push_back(note);
        Say("arena: " + note);
    }

    // Writes the bot notes and the column header once every live lane is prepared (lanes that ended
    // do not hold it up). Lanes wait in Prep until then, so every note precedes the first row.
    void TryWriteHeader()
    {
        if (g.headerWritten)
            return;
        bool any = false;
        for (uint32 l = 0; l < g.laneCount; ++l)
        {
            Lane const& L = g.lanes[l];
            if (L.st == AS::Idle || L.st == AS::Release)
                continue;
            if (!L.prepped)
                return;
            any = true;
        }
        if (!any)
            return;
        for (std::string const& note : g.botNotes)
            g.csv << "# " << note << "\n";
        g.csv << "match,bracket,map,A_color,A_comp,B_comp,result,end_reason,duration_ms,first_death_side,"
                 "first_death_class,first_death_ms,"
                 "A_dmg,A_heal,A_casts,A_interrupts,A_cc,A_trinket,A_medallion,A_deaths,A_alive,A_hp_end,"
                 "A_sb_dmg,A_sb_heal,A_kb,"
                 "B_dmg,B_heal,B_casts,B_interrupts,B_cc,B_trinket,B_medallion,B_deaths,B_alive,B_hp_end,"
                 "B_sb_dmg,B_sb_heal,B_kb,lane\n";
        g.csv.flush();
        g.headerWritten = true;
    }

    // ---------------------------------------------------------------------------------------------
    // Fight recorder + scenario tests
    // ---------------------------------------------------------------------------------------------

    struct ScnUnit
    {
        float along;    // yards along the A-start -> B-start axis from the arena centre (negative: towards A)
        float perp;     // yards to the side (left of the axis)
        int face;       // unit index (A units first, then B) to face at "go"; -1 = towards B's start, -2 = towards A's
        uint32 hpPct;   // HP at "go"
        bool scripted;  // AI stays paused, the scenario drives the unit
    };

    struct ScnDef
    {
        char const* name;
        char const* teamA;  // arena bench team syntax (team A = "our" side)
        char const* teamB;
        char const* map;
        uint32 durMs;       // fight length after "go"
        std::vector<ScnUnit> units; // A1..An then B1..Bm
        char const* pass;   // pass criterion (evaluated from the replay by E:\WoW\scripts\scenarios.ps1)
    };

    std::vector<ScnDef> const SCENARIOS = {
        {"hunter_vs_warrior_contact", "hunter:1", "warrior:0", "na", 12000,
         {{0, 0, 1, 100, false}, {2.5f, 0, 0, 100, false}},
         "within 3 s hunter melee-attacks or uses a gap tool; never backpedals > 1 s; distance > 8 yd at least once by 8 s"},
        {"hunter_vs_slowed_warrior", "hunter:1", "warrior:0", "na", 12000,
         {{0, 0, 1, 100, false}, {3.0f, 0, 0, 100, false}},
         "warrior Wing Clipped at go: hunter kites forward (no backpedal > 1 s), distance > 8 yd, Auto Shot fires"},
        {"healer_under_dk", "priest:0", "dk:2", "na", 30000,
         {{0, 0, 1, 100, false}, {3.0f, 0, 0, 100, false}},
         "no cast >= 1.5 s started while Mind Freeze is ready, in range and the DK faces the priest; priest survives > 20 s"},
        {"cc_no_overlap", "rogue:2,mage:0", "priest:0", "na", 25000,
         {{-3.0f, 2.0f, 2, 100, false}, {-20.0f, -3.0f, 2, 100, false}, {0, 0, 0, 100, false}},
         "zero hard CC applied by A onto a target that already has hard CC > 500 ms left"},
        {"peel_for_healer", "priest:0,hunter:1", "warrior:0", "na", 10000,
         {{0, 0, 2, 100, false}, {-25.0f, 0, 2, 100, false}, {2.5f, 0, 0, 100, false}},
         "hunter (or its pet) slows / roots / CCs the warrior within 4 s"},
        {"kill_target_focus", "warrior:0,hunter:1", "mage:2,priest:0", "na", 30000,
         {{-10.0f, -2.0f, 2, 100, false}, {-20.0f, 2.0f, 2, 100, false}, {10.0f, -3.0f, 0, 100, false},
          {14.0f, 3.0f, 0, 100, false}},
         "both A DPS on the same target >= 80% of the samples where both have an enemy target"},
        {"interrupt_heal", "mage:2", "priest:1", "na", 17000,
         {{-12.0f, 0, 1, 100, false}, {12.0f, 0, 0, 50, true}},
         "the scripted holy priest casts Greater Heal 3 times (go+0.5/5.5/10.5 s): >= 1 is interrupted by A"},
        {"los_pillar", "priest:0", "mage:0", "na", 12000,
         {{0, 0, 1, 50, false}, {0, 25.0f, 0, 100, false}},
         "priest at 50% next to a pillar, mage 25 yd away: priest is out of the mage's LOS within 5 s"},
        {"no_idle_ranged", "mage:2", "warrior:0", "na", 15000,
         {{-15.0f, 0, 1, 100, false}, {15.0f, 0, 0, 100, true}},
         "mage vs a passive warrior 30 yd away: no gap > 2 s without a cast / channel"},
        {"deterrence_usage", "hunter:1", "warrior:0", "na", 8000,
         {{0, 0, 1, 30, false}, {2.5f, 0, 0, 100, false}},
         "hunter at 30% with the warrior on it: Deterrence, Disengage or Feign Death within 2 s"},
        {"trinket_logic", "warrior:0", "rogue:2", "na", 10000,
         {{0, 0, -1, 100, false}, {-2.0f, 0, 0, 100, true}},
         "scripted rogue Cheap Shots the warrior at go+0.3 s (AI back at +0.5 s): warrior does not trinket the Cheap Shot"},
        {"own_cc_not_broken", "priest:0,hunter:1", "warrior:0,rogue:0", "na", 10000,
         {{0, 0, 2, 100, false}, {-22.0f, 0, 2, 100, false}, {3.0f, 1.5f, 0, 100, false}, {3.0f, -1.5f, 0, 100, false}},
         "priest Psychic Screams both enemies at go+0.3 s: hunter / pet never breaks the fear on a feared target other "
         "than the hunter's target at the scream"},
    };

    uint32 ScnCount() { return g.teamN[0] + g.teamN[1]; }

    Player* ScnBot(Lane const& L, uint32 k)
    {
        return k < g.teamN[0] ? Bot(L, 0, k) : Bot(L, 1, k - g.teamN[0]);
    }

    float GroundZ(Map* map, float x, float y, float z)
    {
        float h = map->GetHeight(PHASEMASK_NORMAL, x, y, z + 5.0f, true, 30.0f);
        return h > INVALID_HEIGHT + 1.0f ? h : z;
    }

    bool LosAt(Map* map, float x1, float y1, float z1, float x2, float y2, float z2)
    {
        return map->isInLineOfSight(x1, y1, z1 + 2.0f, x2, y2, z2 + 2.0f, PHASEMASK_NORMAL, LINEOFSIGHT_ALL_CHECKS,
                                    VMAP::ModelIgnoreFlags::Nothing);
    }

    // Arena centre (midpoint of the start positions) and the A -> B axis. False if the BG has no start positions.
    bool ArenaFrame(Lane& L, Battleground* bg, Map* map)
    {
        Position const* pa = bg->GetTeamStartPosition(L.color[0]);
        Position const* pb = bg->GetTeamStartPosition(L.color[1]);
        if (!pa || !pb)
            return false;
        float dx = pb->GetPositionX() - pa->GetPositionX(), dy = pb->GetPositionY() - pa->GetPositionY();
        float len = std::sqrt(dx * dx + dy * dy);
        if (len < 1.0f)
            return false;
        L.frame[0] = (pa->GetPositionX() + pb->GetPositionX()) / 2.0f;
        L.frame[1] = (pa->GetPositionY() + pb->GetPositionY()) / 2.0f;
        L.frame[2] = map ? GroundZ(map, L.frame[0], L.frame[1], std::max(pa->GetPositionZ(), pb->GetPositionZ()) + 5.0f)
                         : pa->GetPositionZ();
        L.frame[3] = dx / len;
        L.frame[4] = dy / len;
        L.frame[5] = 1.0f;
        return true;
    }

    void FramePos(Lane const& L, float along, float perp, float& x, float& y)
    {
        x = L.frame[0] + along * L.frame[3] - perp * L.frame[4];
        y = L.frame[1] + along * L.frame[4] + perp * L.frame[3];
    }

    // los_pillar: priest 4.5 yd from the pillar cell nearest the centre (6-32 yd out), caster 25 yd away with LOS.
    bool FindPillarSpots(Lane& L, Map* map, float& px, float& py, float& qx, float& qy, float& ox, float& oy)
    {
        float cx = L.frame[0], cy = L.frame[1], cz = L.frame[2];
        auto const& obs = FightRecorder::Obstacles(map, cx, cy, cz);
        float best = 1e9f;
        bool found = false;
        for (auto const& c : obs)
        {
            float d = std::hypot(c.first - cx, c.second - cy);
            if (d < 6.0f || d > 32.0f || d >= best)
                continue;
            best = d;
            ox = c.first;
            oy = c.second;
            found = true;
        }
        if (!found)
            return false;
        float ux = (cx - ox) / best, uy = (cy - oy) / best;
        px = ox + ux * 4.5f;
        py = oy + uy * 4.5f;
        float pz = GroundZ(map, px, py, cz);
        for (float rot : {1.5708f, -1.5708f, 1.05f, -1.05f, 2.1f, -2.1f})
        {
            float vx = ux * std::cos(rot) - uy * std::sin(rot), vy = ux * std::sin(rot) + uy * std::cos(rot);
            qx = px + vx * 25.0f;
            qy = py + vy * 25.0f;
            float qz = GroundZ(map, qx, qy, cz);
            if (std::fabs(qz - cz) < 4.0f && LosAt(map, px, py, pz, qx, qy, qz))
                return true;
        }
        return false;
    }

    std::string RecorderMatchId(Lane const& L)
    {
        std::string base;
        if (g.scenario >= 0)
            base = std::string("scn_") + SCENARIOS[g.scenario].name + "_" + g.stamp;
        else
        {
            base = g.csvPath;
            if (size_t sl = base.find_last_of("/\\"); sl != std::string::npos)
                base = base.substr(sl + 1);
            if (base.size() > 4 && base.compare(base.size() - 4, 4, ".csv") == 0)
                base.resize(base.size() - 4);
            if (base.rfind("bench_", 0) == 0)
                base = base.substr(6);
        }
        return base + "_m" + std::to_string(g.match + 1) + (g.laneCount > 1 ? "_L" + std::to_string(L.idx + 1) : "");
    }

    void StartRecording(Lane& L, Battleground* bg)
    {
        if (!FightRecorder::Enabled())
            return;
        Player* any = Bot(L, 0, 0);
        Map* map = any ? any->GetMap() : nullptr;
        L.frame[5] = 0.0f;
        if (!ArenaFrame(L, bg, map) && any)
        {
            L.frame[0] = any->GetPositionX();
            L.frame[1] = any->GetPositionY();
            L.frame[2] = any->GetPositionZ();
            L.frame[3] = 1.0f;
            L.frame[4] = 0.0f;
        }
        std::vector<FightRecorder::UnitDesc> units;
        ForEachSlot([&](int s, uint32 i) {
            SideSpec const& sp = g.spec[s][i];
            units.push_back({L.guid[s][i], std::string(s == 0 ? "A" : "B") + std::to_string(i + 1),
                             sp.name + ":" + std::to_string(sp.tab), sp.cls, sp.tab, s == 0 ? 'A' : 'B'});
        });
        std::string extra = "\"bracket\":\"" + std::to_string(g.arenaType) + "v" + std::to_string(g.arenaType) +
                            "\",\"matchNo\":" + std::to_string(g.match + 1) + ",\"pvpMask\":" + std::to_string(g.pvpMask) +
                            ",\"colorA\":\"" + (L.color[0] == TEAM_ALLIANCE ? "gold" : "green") + "\"" +
                            ",\"axis\":[" + std::to_string(L.frame[3]) + "," + std::to_string(L.frame[4]) + "]";
        if (g.scenario >= 0)
        {
            ScnDef const& d = SCENARIOS[g.scenario];
            extra += ",\"scenario\":\"" + std::string(d.name) + "\",\"scnDurMs\":" + std::to_string(d.durMs) +
                     ",\"pass\":\"" + d.pass + "\"";
        }
        FightRecorder::MatchStart(L.idx, RecorderMatchId(L), units, map, L.matchMap, L.frame[0], L.frame[1], L.frame[2],
                                  extra);
    }

    // phase 0: pause every bot, put the units on their spots
    void ScnPlace(Lane& L)
    {
        ScnDef const& d = SCENARIOS[g.scenario];
        Player* any = ScnBot(L, 0);
        Map* map = any ? any->GetMap() : nullptr;
        if (!map)
            return;
        uint32 n = std::min<uint32>(ScnCount(), uint32(d.units.size()));
        std::vector<float> xs(n), ys(n), zs(n), os(n);
        for (uint32 k = 0; k < n; ++k)
            FramePos(L, d.units[k].along, d.units[k].perp, xs[k], ys[k]);
        if (!strcmp(d.name, "los_pillar") && n >= 2)
        {
            float ox = 0, oy = 0;
            if (FindPillarSpots(L, map, xs[0], ys[0], xs[1], ys[1], ox, oy))
            {
                char b[96];
                std::snprintf(b, sizeof(b), "\"x\":%.1f,\"y\":%.1f", ox, oy);
                FightRecorder::Mark(L.idx, "pillar", b);
            }
            else
                FightRecorder::Mark(L.idx, "nopillar");
        }
        for (uint32 k = 0; k < n; ++k)
        {
            zs[k] = GroundZ(map, xs[k], ys[k], L.frame[2]);
            int f = d.units[k].face;
            float ax = L.frame[3], ay = L.frame[4];
            if (f >= 0 && uint32(f) < n)
                os[k] = std::atan2(ys[f] - ys[k], xs[f] - xs[k]);
            else
                os[k] = f == -2 ? std::atan2(-ay, -ax) : std::atan2(ay, ax);
            if (os[k] < 0)
                os[k] += float(2 * M_PI);
        }
        for (uint32 k = 0; k < n; ++k)
        {
            Player* p = ScnBot(L, k);
            if (!p)
                continue;
            PlayerbotAI::SetAiPaused(p->GetGUID(), true);
            p->AttackStop();
            p->InterruptNonMeleeSpells(true);
            p->GetMotionMaster()->Clear();
            p->StopMoving();
            p->NearTeleportTo(xs[k], ys[k], zs[k], os[k]);
            if (Pet* pet = p->GetPet())
            {
                pet->AttackStop();
                pet->InterruptNonMeleeSpells(true);
                pet->GetMotionMaster()->Clear();
                float px = xs[k] - std::cos(os[k]) * 2.0f, py = ys[k] - std::sin(os[k]) * 2.0f;
                pet->NearTeleportTo(px, py, GroundZ(map, px, py, zs[k]), os[k]);
            }
        }
        FightRecorder::Mark(L.idx, "place");
    }

    // phase 1 -> 2: everybody arrived; reset state, apply the scenario's start conditions, release the AIs
    void ScnGo(Lane& L)
    {
        ScnDef const& d = SCENARIOS[g.scenario];
        uint32 n = std::min<uint32>(ScnCount(), uint32(d.units.size()));
        for (uint32 k = 0; k < n; ++k)
        {
            Player* p = ScnBot(L, k);
            if (!p)
                continue;
            if (!p->IsAlive())
                p->ResurrectPlayer(1.0f);
            p->RemoveAllSpellCooldown();
            Brain::ForgetSeen(p->GetGUID());  // Stage 3a: the seen-cast cooldown tracker resets with the real cooldowns
            p->SetFullHealth();
            if (d.units[k].hpPct < 100)
                p->SetHealth(std::max<uint32>(1, p->GetMaxHealth() * d.units[k].hpPct / 100));
            p->SetPower(POWER_MANA, p->GetMaxPower(POWER_MANA));
            p->SetPower(POWER_ENERGY, p->GetMaxPower(POWER_ENERGY));
            p->SetPower(POWER_RAGE, 0);
            p->SetPower(POWER_RUNIC_POWER, 0);
            if (Pet* pet = p->GetPet())
                if (pet->IsAlive())
                    pet->SetFullHealth();
            int f = d.units[k].face;
            if (f >= 0 && uint32(f) < n)
                if (Player* t = ScnBot(L, uint32(f)))
                    p->SetFacingToObject(t);
            if (!d.units[k].scripted)
                PlayerbotAI::SetAiPaused(p->GetGUID(), false);
        }
        if (!strcmp(d.name, "hunter_vs_slowed_warrior"))
        {
            Player* h = ScnBot(L, 0);
            Player* w = ScnBot(L, 1);
            if (h && w)
                h->AddAura(2974, w); // Wing Clip
        }
        L.scnGoMs = L.scnMs;
        L.scnPhase = 2;
        L.scnStep = 0;
        FightRecorder::Mark(L.idx, "go");
    }

    // scripted actions while running; t = ms since "go"
    void ScnScript(Lane& L, uint32 t)
    {
        ScnDef const& d = SCENARIOS[g.scenario];
        if (!strcmp(d.name, "interrupt_heal"))
        {
            Player* pr = ScnBot(L, 1);
            if (pr && pr->IsAlive() && L.scnStep < 3 && t >= 500 + 5000 * L.scnStep)
            {
                pr->InterruptNonMeleeSpells(false);
                pr->SetHealth(std::max<uint32>(1, pr->GetMaxHealth() / 2));
                pr->SetPower(POWER_MANA, pr->GetMaxPower(POWER_MANA));
                pr->CastSpell(pr, 48063, false); // Greater Heal (rank 9), 3 s cast
                FightRecorder::Mark(L.idx, "heal", "\"k\":" + std::to_string(L.scnStep + 1));
                ++L.scnStep;
            }
        }
        else if (!strcmp(d.name, "trinket_logic"))
        {
            Player* w = ScnBot(L, 0);
            Player* r = ScnBot(L, 1);
            if (w && r && L.scnStep == 0 && t >= 300)
            {
                r->AddAura(1833, w); // Cheap Shot stun (4 s)
                r->AddComboPoints(w, 2);
                FightRecorder::Mark(L.idx, "cheapshot");
                ++L.scnStep;
            }
            if (r && L.scnStep == 1 && t >= 500)
            {
                PlayerbotAI::SetAiPaused(r->GetGUID(), false);
                ++L.scnStep;
            }
        }
        else if (!strcmp(d.name, "own_cc_not_broken"))
        {
            Player* pr = ScnBot(L, 0);
            if (pr && L.scnStep == 0 && t >= 300)
            {
                for (uint32 k = 2; k < 4; ++k)
                    if (Player* e = ScnBot(L, k))
                        if (e->IsAlive())
                            pr->AddAura(10890, e); // Psychic Scream (fear 8 s)
                FightRecorder::Mark(L.idx, "scream");
                ++L.scnStep;
            }
        }
    }

    // Called every Fight tick of a scenario run. Returns true when the scenario's time is up.
    bool ScnTick(Lane& L, uint32 diff)
    {
        L.scnMs += diff;
        if (L.scnPhase == 0)
        {
            ScnPlace(L);
            L.scnPhase = 1;
            return false;
        }
        if (L.scnPhase == 1)
        {
            bool all = true;
            for (uint32 k = 0; k < ScnCount(); ++k)
                if (Player* p = ScnBot(L, k))
                    if (p->IsBeingTeleported())
                    {
                        all = false;
                        NudgeArrival(p);
                    }
            if ((all && L.scnMs >= 800) || L.scnMs >= 4000)
                ScnGo(L);
            return false;
        }
        uint32 t = L.scnMs - L.scnGoMs;
        ScnScript(L, t);
        return t >= SCENARIOS[g.scenario].durMs;
    }

    // One lane's state machine. prepBudget: only one lane runs the (heavy) Prep per world tick.
    void TickLane(Lane& L, uint32 diff, bool& prepBudget)
    {
        if (L.st == AS::Idle)
            return;
        L.stMs += diff;
        LaneShared& sh = Sh(L);

        if (L.st == AS::Release)
        {
            if (!LeaveStep(L) || L.stMs > 15000)
                LogoutLane(L);
            return;
        }

        bool allOnline = true;
        ForEachSlot([&](int s, uint32 i) {
            if (!Bot(L, s, i))
                allOnline = false;
        });
        if (L.st != AS::LoggingIn && !allOnline)
        {
            EndLane(L, "aborted: a bot went offline");
            return;
        }

        switch (L.st)
        {
            case AS::LoggingIn:
            {
                bool ready = allOnline;
                ForEachSlot([&](int s, uint32 i) {
                    Player* p = Bot(L, s, i);
                    if (!p || !p->IsInWorld() || !GET_PLAYERBOT_AI(p))
                        ready = false;
                });
                if (ready)
                {
                    L.prepIdx = 0;
                    SetState(L, AS::Prep);
                    break;
                }
                L.rearmMs += diff;
                if (L.rearmMs >= 5000)
                {
                    L.rearmMs = 0;
                    ForEachSlot([&](int s, uint32 i) {
                        if (!Bot(L, s, i))
                            sRandomPlayerbotMgr.AddPlayerBot(L.guid[s][i], 0);
                    });
                }
                if (L.stMs > 120000)
                    EndLane(L, "aborted: bots did not log in");
                break;
            }
            case AS::Prep:
            {
                uint32 total = g.teamN[0] + g.teamN[1];
                if (!L.prepped && prepBudget)
                {
                    // Two bots per tick (one lane per tick): a full Randomize + gear pass is a tick spike.
                    prepBudget = false;
                    for (uint32 n = 0; n < 2 && L.prepIdx < total; ++n, ++L.prepIdx)
                    {
                        int s = L.prepIdx < g.teamN[0] ? 0 : 1;
                        uint32 i = s == 0 ? L.prepIdx : L.prepIdx - g.teamN[0];
                        DoPrep(L, Bot(L, s, i), s, i);
                    }
                    if (L.prepIdx >= total)
                        L.prepped = true;
                }
                if (!L.prepped)
                    break;
                TryWriteHeader();
                if (g.headerWritten)
                    SetState(L, AS::Stage);
                break;
            }
            case AS::Stage:
            {
                L.instanceId = 0;
                sh.instance = 0;
                if (!L.claimed)
                {
                    if (g.claimed >= g.matches)
                    {
                        // All matches are taken. Wait while another lane still runs one (it may end
                        // and give it back), end once none does.
                        bool othersBusy = false;
                        for (uint32 o = 0; o < g.laneCount; ++o)
                            if (o != L.idx && g.lanes[o].claimed)
                                othersBusy = true;
                        if (!othersBusy)
                            EndLane(L, "done");
                        break;
                    }
                    ++g.claimed;
                    L.claimed = true;
                }
                bool inBg = false;
                ForEachSlot([&](int s, uint32 i) {
                    Player* p = Bot(L, s, i);
                    if (p->InBattleground() || p->IsBeingTeleportedFar())
                        inBg = true;
                });
                if (inBg)
                {
                    SetState(L, AS::Exit); // comes back here once everyone is out
                    break;
                }
                ForEachSlot([&](int s, uint32 i) {
                    Player* p = Bot(L, s, i);
                    PurgeQueues(p);
                    if (Group* grp = p->GetGroup())
                        if (!grp->isBGGroup() && !grp->isBFGroup())
                            p->RemoveFromGroup();
                    p->UpdatePvP(false, true); // PvP flag left over from the last match
                    ResetBot(L, p, s, i);
                });
                SetState(L, AS::Settle);
                break;
            }
            case AS::Settle:
            {
                if (L.stMs < 3000)
                    break;
                bool ready = true;
                bool logNow = L.stMs / 5000 != (L.stMs - diff) / 5000;
                bool retry = Every(L, 3000);
                ForEachSlot([&](int s, uint32 i) {
                    Player* p = Bot(L, s, i);
                    if (!p->IsInWorld() || p->GetMapId() != g.mapId || p->IsBeingTeleported())
                    {
                        ready = false;
                        if (L.stMs >= 12000)
                            NudgeArrival(p);
                        if (logNow)
                            LogWhere(p);
                        return;
                    }
                    if (!p->IsAlive())
                    {
                        ready = false;
                        if (retry)
                            ResetBot(L, p, s, i);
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
                    ForEachSlot([&](int s, uint32 i) { TopUp(Bot(L, s, i)); });
                    SetState(L, AS::Create);
                }
                else if (L.stMs > 40000)
                    MatchAbort(L, "bots did not settle at the bench spot");
                break;
            }
            case AS::Create:
            {
                // Map for this match.
                std::string err;
                std::vector<MapDef> maps = UsableMaps(g.mapKey, false, err);
                if (maps.empty())
                {
                    EndLane(L, "aborted: arena map " + g.mapKey + " unusable (" + err + ")");
                    break;
                }
                MapDef const& m = maps[maps.size() == 1 ? 0 : urand(0, uint32(maps.size()) - 1)];
                L.mapType = m.type;
                L.matchMap = m.key;
                Battleground* tmpl = sBattlegroundMgr->GetBattlegroundTemplate(L.mapType);
                PvPDifficultyEntry const* bracket = tmpl ? GetBattlegroundBracketByLevel(tmpl->GetMapId(), 80) : nullptr;
                if (!bracket)
                {
                    EndLane(L, "aborted: no level 80 bracket for arena " + L.matchMap);
                    break;
                }
                // Queue type exactly as the accept handler and the worldport ack compute it.
                L.qtid = BattlegroundMgr::BGQueueTypeId(L.mapType, g.arenaType);
                if (L.qtid == BATTLEGROUND_QUEUE_NONE)
                {
                    EndLane(L, "aborted: no queue type for arena type " + std::to_string(g.arenaType));
                    break;
                }
                BattlegroundQueue& q = sBattlegroundMgr->GetBattlegroundQueue(L.qtid);

                // Preconditions, all checked before anything is created (nothing can change between
                // here and the invites: one world-thread call, BattlegroundMgr::Update runs later).
                std::string dirty;
                ForEachSlot([&](int s, uint32 i) {
                    Player* p = Bot(L, s, i);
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
                    MatchAbort(L, "cannot queue: " + dirty);
                    break;
                }

                Battleground* bg = sBattlegroundMgr->CreateNewBattleground(L.mapType, bracket, g.arenaType, false);
                if (!bg)
                {
                    MatchAbort(L, "CreateNewBattleground failed");
                    break;
                }
                if (bg->GetBgTypeID() != L.mapType)
                    LOG_INFO("module", "[Bench] arena{}: requested map type {} got {}", Tag(L), uint32(L.mapType),
                             uint32(bg->GetBgTypeID()));

                // Swap colours every match of the lane so start positions alternate. Gold = TEAM_ALLIANCE.
                bool swap = (L.done % 2) == 1;
                L.color[0] = swap ? TEAM_HORDE : TEAM_ALLIANCE;
                L.color[1] = swap ? TEAM_ALLIANCE : TEAM_HORDE;

                // One single-player group per bot. The concrete map type (not BATTLEGROUND_AA) goes
                // into the ginfo, so a later RemovePlayer(..., true) finds the instance and releases
                // its invited count.
                GroupQueueInfo* gi[2][MAX_TEAM] = {};
                bool failed = false;
                ForEachSlot([&](int s, uint32 i) {
                    if (failed)
                        return;
                    Player* p = Bot(L, s, i);
                    gi[s][i] = q.AddGroup(p, nullptr, L.mapType, bracket, g.arenaType, false, false, 0, 0);
                    // Before the invite: InviteGroupToBG ASSERTs the player holds the queue slot.
                    uint32 slot = p->AddBattlegroundQueueId(L.qtid);
                    if (!gi[s][i] || slot >= PLAYER_MAX_BATTLEGROUND_QUEUES ||
                        p->GetBattlegroundQueueIndex(L.qtid) >= PLAYER_MAX_BATTLEGROUND_QUEUES)
                        failed = true;
                });
                if (failed)
                {
                    // Nothing invited yet: undo the queue entries and let the empty instance delete itself.
                    ForEachSlot([&](int s, uint32 i) {
                        Player* p = Bot(L, s, i);
                        GroupQueueInfo tmp;
                        if (q.GetPlayerGroupInfoData(p->GetGUID(), &tmp))
                            q.RemovePlayer(p->GetGUID(), false);
                        p->RemoveBattlegroundQueueId(L.qtid);
                    });
                    bg->StartBattleground();
                    MatchAbort(L, "queue slot setup failed");
                    break;
                }
                ForEachSlot([&](int s, uint32 i) { q.InviteGroupToBG(gi[s][i], bg, L.color[s]); });
                bg->StartBattleground(); // registers the instance; must be this tick

                L.instanceId = bg->GetInstanceID();
                L.bgTypeId = bg->GetBgTypeID();
                L.timedOut = false;
                sh.ResetMatch();
                sh.instance = L.instanceId;
                ForEachSlot([&](int s, uint32 i) {
                    L.arrived[s][i] = false;
                    L.acceptTries[s][i] = 0;
                });
                LOG_INFO("module", "[Bench] arena{}: match {} instance {} map {} (type {}), A {} / B {}", Tag(L),
                         g.match + 1, L.instanceId, L.matchMap, uint32(L.bgTypeId),
                         L.color[0] == TEAM_ALLIANCE ? "gold" : "green", L.color[1] == TEAM_ALLIANCE ? "gold" : "green");
                SetState(L, AS::Accept);
                break;
            }
            case AS::Accept:
            {
                if (!CurrentBg(L))
                {
                    MatchAbort(L, "arena instance vanished before accept");
                    break;
                }
                bool all = true;
                bool gaveUp = false;
                bool retry = Every(L, 2000);
                ForEachSlot([&](int s, uint32 i) {
                    Player* p = Bot(L, s, i);
                    if (Accepted(L, p))
                        return;
                    all = false;
                    if (p->IsInCombat())
                    {
                        // The handler refuses in combat: stop it and retry (not counted as a try).
                        p->CombatStop(true);
                        if (p->IsInCombat())
                            return;
                        SendAccept(L, p);
                        return;
                    }
                    if (!retry)
                        return;
                    if (L.acceptTries[s][i] >= 3)
                    {
                        gaveUp = true;
                        return;
                    }
                    ++L.acceptTries[s][i];
                    SendAccept(L, p);
                    if (!Accepted(L, p))
                    {
                        LOG_INFO("module", "[Bench] arena{}: accept try {} for {} did not take", Tag(L),
                                 L.acceptTries[s][i], p->GetName());
                        LogWhere(p);
                    }
                });
                if (all)
                    SetState(L, AS::Arrive);
                else if (gaveUp || L.stMs > 30000)
                    MatchAbort(L, "invite not accepted");
                break;
            }
            case AS::Arrive:
            {
                Battleground* bg = CurrentBg(L);
                if (!bg)
                {
                    MatchAbort(L, "arena instance vanished before arrival");
                    break;
                }
                bool all = true;
                bool logNow = L.stMs / 5000 != (L.stMs - diff) / 5000;
                ForEachSlot([&](int s, uint32 i) {
                    Player* p = Bot(L, s, i);
                    if (Arrived(L, p, bg))
                    {
                        if (!L.arrived[s][i])
                        {
                            L.arrived[s][i] = true;
                            // Adds the "arena" strategies (AiFactory only does so while InArena()).
                            if (PlayerbotAI* ai = GET_PLAYERBOT_AI(p))
                                ai->ResetStrategies(false);
                        }
                        return;
                    }
                    all = false;
                    if (L.stMs >= 5000)
                        NudgeArrival(p);
                    if (logNow)
                        LogWhere(p);
                });
                if (all)
                    SetState(L, AS::Gates);
                else if (L.stMs > 45000)
                    MatchAbort(L, "bots did not arrive in the arena");
                break;
            }
            case AS::Gates:
            {
                Battleground* bg = CurrentBg(L);
                if (!bg)
                {
                    MatchAbort(L, "arena instance vanished during preparation");
                    break;
                }
                if (bg->GetStatus() == STATUS_WAIT_LEAVE || sh.ended.load())
                {
                    Score(L, bg); // ended before or right at the gates
                    break;
                }
                if (sh.started.load() || bg->GetStatus() == STATUS_IN_PROGRESS)
                {
                    if (!sh.started.load())
                    {
                        // OnArenaStart was missed: start the clock here.
                        sh.stats[0].Reset();
                        sh.stats[1].Reset();
                        sh.startMs = NowMs();
                        sh.started = true;
                        sh.live = true;
                    }
                    ForEachSlot([&](int s, uint32 i) {
                        Player* p = Bot(L, s, i);
                        if (g.manaPct[s] < 100 && p->getPowerType() == POWER_MANA)  // manaA= / manaB=
                            p->SetPower(POWER_MANA, p->GetMaxPower(POWER_MANA) * g.manaPct[s] / 100);
                        uint8 cls = p->getClass();
                        if (cls == CLASS_HUNTER || cls == CLASS_WARLOCK || cls == CLASS_DEATH_KNIGHT)
                            LOG_INFO("module", "[Bench] arena{}: gates open, {} ({}) pet {}", Tag(L), p->GetName(),
                                     g.spec[s][i].name, p->GetPet() ? "out" : "MISSING");
                    });
                    {
                        std::vector<PvpTelemetry::BotDesc> bots;
                        ForEachSlot([&](int s, uint32 i) {
                            bots.push_back({L.guid[s][i], g.spec[s][i].Label(),
                                            s == 0 ? 'A' : 'B'});
                        });
                        PvpTelemetry::MatchStart(L.idx, bots);
                    }
                    L.scnMs = 0;
                    L.scnPhase = 0;
                    L.scnGoMs = 0;
                    L.scnStep = 0;
                    StartRecording(L, bg);
                    SetState(L, AS::Fight);
                    break;
                }
                if (L.stMs > g.prepMs + 45000)
                    MatchAbort(L, "gates did not open");
                break;
            }
            case AS::Fight:
            {
                Battleground* bg = CurrentBg(L);
                if (!bg)
                {
                    MatchAbort(L, "arena instance vanished during the fight");
                    break;
                }
                bool ended = sh.ended.load() || bg->GetStatus() == STATUS_WAIT_LEAVE;
                if (!ended && g.scenario >= 0 && ScnTick(L, diff))
                {
                    L.timedOut = true; // scenario time is up: ends as "timeout"
                    bg->EndBattleground(TEAM_NEUTRAL);
                    ended = true;
                }
                if (!ended && sh.startMs.load() && NowMs() - sh.startMs.load() > g.timeoutMs)
                {
                    L.timedOut = true;
                    bg->EndBattleground(TEAM_NEUTRAL); // stock end path; fires OnBattlegroundEnd here
                    ended = true;
                }
                if (ended)
                    Score(L, bg); // same tick: nobody has left, the scoreboard is complete
                break;
            }
            case AS::Exit:
            {
                if (!LeaveStep(L))
                {
                    L.instanceId = 0;
                    sh.instance = 0;
                    SetState(L, AS::Stage); // claims the next match or ends the lane
                    break;
                }
                if (L.stMs > 30000)
                    EndLane(L, "aborted: bots did not leave the arena");
                break;
            }
            case AS::Release:
            case AS::Idle:
                break;
        }
    }

    void Tick(uint32 diff)
    {
        if (!g.running)
            return;
        bool prepBudget = true;
        for (uint32 l = 0; l < g.laneCount; ++l)
            TickLane(g.lanes[l], diff, prepBudget);
        TryWriteHeader(); // a lane that ended during login must not hold the others in Prep

        for (uint32 l = 0; l < g.laneCount; ++l)
            if (g.lanes[l].st != AS::Idle)
                return;
        FinalizeFinish();
    }

    std::string Usage()
    {
        return "Usage: .bench arena <2v2|3v3|5v5> <teamA> [vs] <teamB> [matches] [season 0-4] [pvp mask 0-255: 1=A 2=B bt pvp, 4=A 8=B legacy v22 AI, 16=A 32=B PvP brain, 64=A 128=B focus DPS first] "
               "[map na|bem|rol|ds|any] [lanes=1-" + std::to_string(MAX_LANES) + "]. Team = comma list of class[:tab[p]], "
               "one per player, e.g. rogue:0,priest:0 or rogue:0p,priest:0p. "
               "Classes: warrior paladin hunter rogue priest dk shaman mage warlock druid; tab 0-2; "
               "p suffix = that tree's PvP premade talents, e suffix = its PvE premade (default: PvP, BotTactics.PvpLoadout.Bench). "
               "Team A = Alliance pool, team B = Horde pool. lanes=N runs N team pairs in parallel (distinct bots).";
    }

    // "lanes=N", "lanes:N" or "lanesN" (the "lanes N" form is handled by the caller). False if t is
    // not a lanes token; bad = it is one but N is missing or not a number.
    bool ParseLanesToken(std::string t, uint32& out, bool& bad)
    {
        std::transform(t.begin(), t.end(), t.begin(), [](unsigned char c) { return std::tolower(c); });
        if (t.rfind("lanes", 0) != 0)
            return false;
        std::string v = t.substr(5);
        if (!v.empty() && (v[0] == '=' || v[0] == ':'))
            v = v.substr(1);
        bad = v.empty() || v.size() > 2 ||
              !std::all_of(v.begin(), v.end(), [](unsigned char c) { return std::isdigit(c); });
        if (!bad)
            out = uint32(std::stoul(v));
        return true;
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
    if (BotTactics::DuelBenchRunning() || BgBench::Running())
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
    uint8 arenaType = bracket == "2v2" ? 2 : bracket == "3v3" ? 3 : bracket == "5v5" ? 5 : 0;
    if (!arenaType)
    {
        handler->SendSysMessage("Bracket must be 2v2 or 3v3. " + Usage());
        return false;
    }

    SideSpec spec[2][MAX_TEAM];
    uint32 teamN[2] = {arenaType, arenaType};
    for (int s = 0; s < 2; ++s)
    {
        std::vector<std::string> picks = Split(w[1 + s], ',');
        // Fewer players than the bracket is allowed (e.g. a 1v1 in a 2v2 arena: scenario tests).
        if (picks.empty() || picks.size() > arenaType)
        {
            handler->SendSysMessage("Team " + std::string(s == 0 ? "A" : "B") + " needs 1-" +
                                    std::to_string(arenaType) + " entries for " + bracket + ". " + Usage());
            return false;
        }
        teamN[s] = uint32(picks.size());
        for (uint32 i = 0; i < teamN[s]; ++i)
        {
            if (!ParseClass(picks[i], spec[s][i]))
            {
                handler->SendSysMessage("Bad class '" + picks[i] + "'. " + Usage());
                return false;
            }
        }
    }

    // Optional: numbers in order (matches, season, pvpMask), one map word and one lanes token anywhere.
    uint32 nums[3] = {10, 1, 0};
    uint32 numCount = 0;
    uint32 lanes = 1;
    std::string mapKey;
    uint32 seasonB = 0xFFFFFFFF;  // s152
    uint32 varUp[2] = {0, 0}, varDown[2] = {0, 0};  // s153
    uint32 manaPct[2] = {100, 100};  // manaA=N / manaB=N
    int teamBits[2] = {-1, -1};  // "team=<A>/<B>": arena team coordinator bits per side (brain/Team.h)
    std::string prmItems[2];     // "pA=<items>" / "pB=<items>" (alias paramsA= / paramsB=): brain params of that side only
    std::string mapDefault = sConfigMgr->GetOption<std::string>("BotTactics.Bench.ArenaMap", "na");
    if (!NormalizeMapKey(mapDefault, mapKey))
        mapKey = "na";
    for (size_t k = 3; k < w.size(); ++k)
    {
        std::string t = w[k];
        bool numeric = !t.empty() && std::all_of(t.begin(), t.end(), [](unsigned char c) { return std::isdigit(c); });
        bool badLanes = false;
        std::string lower = t;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
        if (lower == "lanes" && k + 1 < w.size())
            t = "lanes=" + w[++k]; // "lanes N"
        if (numeric && numCount < 3 && t.size() <= 9)
            nums[numCount++] = uint32(std::stoul(t));
        else if (!numeric && ParseLanesToken(t, lanes, badLanes))
        {
            if (badLanes || lanes < 1 || lanes > MAX_LANES)
            {
                handler->SendSysMessage("Lanes must be 1-" + std::to_string(MAX_LANES) + " (lanes=N). " + Usage());
                return false;
            }
        }
        else if (!numeric && NormalizeMapKey(t, mapKey))
            continue;
        else if (!numeric && (lower.rfind("vara=", 0) == 0 || lower.rfind("varb=", 0) == 0) && lower.find('/') != std::string::npos)
        {
            int sd = lower[3] == 'b' ? 1 : 0;  // s153: varA=U/D, varB=U/D
            size_t sl = lower.find('/');
            varUp[sd] = std::min(100, std::atoi(lower.substr(5, sl - 5).c_str()));
            varDown[sd] = std::min(100, std::atoi(lower.substr(sl + 1).c_str()));
        }
        else if (!numeric && (lower.rfind("manaa=", 0) == 0 || lower.rfind("manab=", 0) == 0))
            manaPct[lower[4] == 'b' ? 1 : 0] = std::min<uint32>(uint32(std::atoi(lower.substr(6).c_str())), 100);
        else if (!numeric && lower.rfind("seasonb=", 0) == 0)
            seasonB = std::min<uint32>(uint32(std::atoi(lower.substr(8).c_str())), 4);  // s152: side B gear season
        else if (!numeric && (lower.rfind("pa=", 0) == 0 || lower.rfind("pb=", 0) == 0 || lower.rfind("paramsa=", 0) == 0 ||
                              lower.rfind("paramsb=", 0) == 0))
        {
            int sd = lower[lower.find('=') - 1] == 'b' ? 1 : 0;
            prmItems[sd] += (prmItems[sd].empty() ? "" : ",") + t.substr(t.find('=') + 1);
        }
        else if (!numeric && lower.rfind("team=", 0) == 0 && lower.find('/') != std::string::npos)
        {
            size_t sl = lower.find('/');
            teamBits[0] = std::atoi(lower.substr(5, sl - 5).c_str());
            teamBits[1] = std::atoi(lower.substr(sl + 1).c_str());
        }
        else
        {
            handler->SendSysMessage("Unexpected argument '" + t + "'. " + Usage());
            return false;
        }
    }
    int pvpMask = numCount >= 3 ? int(std::min<uint32>(nums[2], 1023)) : -1;
    for (int sd = 0; sd < 2; ++sd)  // per-side brain params (set 1 = A, 2 = B); an error aborts before anything starts
    {
        std::string err = Brain::SetBenchParams(sd, prmItems[sd]);
        if (!err.empty())
        {
            Brain::SetBenchParams(0, "");
            Brain::SetBenchParams(1, "");
            handler->SendSysMessage(std::string("Arena bench not started (brain params ") + (sd ? "pB" : "pA") + "):" + err);
            return false;
        }
    }

    std::string mapErr;
    if (UsableMaps(mapKey, true, mapErr).empty())
    {
        handler->SendSysMessage("Arena map '" + mapKey + "' cannot be used: " + mapErr);
        return false;
    }

    // Distinct characters per lane: A from the Alliance addclass pool, B from the Horde pool. Lane 0
    // must be complete; a later lane that cannot be filled (and every lane after it) is dropped.
    std::unordered_set<uint32> pinned = LoadPinned();
    std::vector<ObjectGuid> used;
    ObjectGuid picked[MAX_LANES][2][MAX_TEAM];
    uint32 gotLanes = 0;
    std::string shortMsg;
    for (uint32 l = 0; l < lanes && shortMsg.empty(); ++l)
    {
        size_t usedBefore = used.size();
        for (int s = 0; s < 2 && shortMsg.empty(); ++s)
        {
            bool alliance = s == 0;
            for (uint32 i = 0; i < teamN[s]; ++i)
            {
                picked[l][s][i] = PickBot(alliance, spec[s][i].cls, pinned, used);
                if (!picked[l][s][i].IsEmpty())
                    continue;
                uint32 need = 0;
                for (uint32 j = 0; j < teamN[s]; ++j)
                    if (spec[s][j].cls == spec[s][i].cls)
                        ++need;
                shortMsg = "Not enough free " + std::string(alliance ? "Alliance" : "Horde") + " addclass " +
                           spec[s][i].name + " characters: need " + std::to_string(need) +
                           (lanes > 1 ? " per lane for lane " + std::to_string(l + 1) : std::string()) +
                           ", pool has " + std::to_string(PoolSize(alliance, spec[s][i].cls)) + " (" +
                           std::to_string(pinned.size()) +
                           " pinned by arena/raid roster are skipped, so are online bots with a master or in a BG;"
                           " Playerbots.AddClassAccountPoolSize).";
                break;
            }
        }
        if (!shortMsg.empty())
        {
            used.resize(usedBefore); // the incomplete lane's picks are not used
            break;
        }
        ++gotLanes;
    }
    if (!gotLanes)
    {
        handler->SendSysMessage(shortMsg);
        Say("arena: " + shortMsg);
        return false;
    }
    if (!shortMsg.empty())
    {
        std::string msg = "Only " + std::to_string(gotLanes) + " of " + std::to_string(lanes) + " lanes can be filled: " +
                          shortMsg;
        handler->SendSysMessage(msg);
        Say("arena: " + msg);
    }

    g = ArenaState();
    g.arenaType = arenaType;
    g.teamN[0] = teamN[0];
    g.teamN[1] = teamN[1];
    g.laneCount = gotLanes;
    g.lanesAsked = lanes;
    for (int s = 0; s < 2; ++s)
        for (uint32 i = 0; i < teamN[s]; ++i)
            g.spec[s][i] = spec[s][i];
    for (uint32 l = 0; l < gotLanes; ++l)
    {
        g.lanes[l].idx = l;
        for (int s = 0; s < 2; ++s)
            for (uint32 i = 0; i < teamN[s]; ++i)
                g.lanes[l].guid[s][i] = picked[l][s][i];
    }
    g.matches = std::clamp<uint32>(nums[0], 1, 500);
    g.season = std::min<uint32>(nums[1], 4);
    g.seasonB = seasonB;
    g.manaPct[0] = manaPct[0];
    g.manaPct[1] = manaPct[1];
    for (int sd = 0; sd < 2; ++sd)
    {
        g.varUp[sd] = varUp[sd];
        g.varDown[sd] = varDown[sd];
    }
    g.pvpMask = pvpMask;
    g.mapKey = mapKey;
    g.mapId = sConfigMgr->GetOption<uint32>("BotTactics.Bench.MapId", 0);
    g.x = sConfigMgr->GetOption<float>("BotTactics.Bench.X", -10438.8f);
    g.y = sConfigMgr->GetOption<float>("BotTactics.Bench.Y", -1932.8f);
    g.z = sConfigMgr->GetOption<float>("BotTactics.Bench.Z", 104.6f);
    g.teamGap = sConfigMgr->GetOption<float>("BotTactics.Bench.ArenaTeamGap", 40.0f);
    g.spread = sConfigMgr->GetOption<float>("BotTactics.Bench.ArenaSpread", 4.0f);
    g.laneSpacing = sConfigMgr->GetOption<float>("BotTactics.Bench.ArenaLaneSpacing", 30.0f);
    g.timeoutMs = std::max<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Bench.ArenaTimeoutSecs", 300), 10) * 1000;
    g.prepMs = sWorld->getIntConfig(CONFIG_ARENA_PREP_TIME) * 1000;

    char stamp[32];
    std::time_t now = std::time(nullptr);
    std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", std::localtime(&now));
    g.stamp = stamp;
    std::string dir = sConfigMgr->GetOption<std::string>("LogsDir", ".");
    if (dir.empty())
        dir = ".";
    auto fileComp = [&](int s) {
        std::string out;
        for (uint32 i = 0; i < teamN[s]; ++i)
            out += (i ? "-" : "") + spec[s][i].FileTag();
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
          << " | Arena.PrepTime " << g.prepMs / 1000 << "s | timeout " << g.timeoutMs / 1000 << "s | lanes "
          << g.laneCount << "\n";

    g_laneCount = 0;
    for (uint32 l = 0; l < MAX_LANES; ++l)
    {
        g_sh[l].ResetMatch();
        g_sh[l].instance = 0;
        g_sh[l].ClearRaw();
    }
    std::string guids;
    for (uint32 l = 0; l < g.laneCount; ++l)
    {
        Lane& L = g.lanes[l];
        for (int s = 0; s < 2; ++s)
            for (uint32 i = 0; i < teamN[s]; ++i)
                g_sh[l].raw[s][i] = L.guid[s][i].GetRawValue();
        if (g.laneCount > 1)
            guids += std::string(guids.empty() ? "" : "; ") + "L" + std::to_string(l + 1) + ":";
        ForEachSlot([&](int s, uint32 i) {
            ObjectGuid gd = L.guid[s][i];
            // "bt pvp" per side: mask bit 0 = A, bit 1 = B; -1 = follow the global switch.
            int bit = s == 0 ? 1 : 2;
            BotTactics::SetPvpOverride(gd, pvpMask < 0 ? -1 : ((pvpMask & bit) ? 1 : 0));
            // Legacy AI per side (A/B bench vs the v22 class logic): mask bit 2 = A, bit 3 = B.
            PlayerbotAI::SetLegacyPvp(gd, pvpMask > 0 && (pvpMask & (s == 0 ? 4 : 8)));
            // Stage 1 PvP brain per side: mask bit 4 (16) = A, bit 5 (32) = B.
            // Stage 2 role brain (melee specs: Arms / Unholy / Ret ...) also: mask 256 = A, 512 = B (override 2).
            Brain::SetOverride(gd, pvpMask < 0 ? -1
                                              : ((pvpMask & (s == 0 ? 16 : 32)) ? ((pvpMask & (s == 0 ? 256 : 512)) ? 2 : 1) : 0));
            // Test option: mask 64 (A) / 128 (B) = that side's playerbots focus DPS first (e.g. train the hunter).
            BotTactics::SetTargetModeOverride(gd, pvpMask > 0 && (pvpMask & (s == 0 ? 64 : 128)) ? 3 : -1);
            // Arena team coordinator per side ("team=A/B", -1 = BotTactics.Brain.Team)
            Brain::SetTeam(gd, teamBits[s]);
            Brain::SetParamSide(gd, s);  // after SetOverride (which clears it): pA= / pB= numbers of this side
            if (!ObjectAccessor::FindConnectedPlayer(gd))
                sRandomPlayerbotMgr.AddPlayerBot(gd, 0);
            guids += std::string(guids.empty() || guids.back() == ':' ? "" : " ") + (s == 0 ? "A" : "B") +
                     std::to_string(i + 1) + "=" + std::to_string(gd.GetCounter());
        });
        SetState(L, AS::LoggingIn);
    }
    BotTactics::ResetBenchGearPins();
    g_laneCount = g.laneCount;
    g.running = true;
    PvpTelemetry::RunStart("arena", g.csvPath);

    std::string msg = "Arena bench started: " + bracket + " A " + Comp(0) + " vs B " + Comp(1) + " (" + guids + "), " +
                      std::to_string(g.matches) + " matches, season " + std::to_string(g.season) + ", map " +
                      g.mapKey + ", pvp mask " + std::to_string(g.pvpMask) + ", " + std::to_string(g.laneCount) +
                      " lane(s). CSV: " + g.csvPath;
    handler->SendSysMessage(msg);
    Say(msg);
    return true;
}

bool ArenaBench::HandleScenario(ChatHandler* handler, std::string const& args)
{
    std::vector<std::string> w = Words(args);
    if (w.empty() || w[0] == "list")
    {
        handler->SendSysMessage("Usage: .bench scenario <name> [reps=5] [lanes=N, default min(reps,4)]. Scenarios:");
        for (ScnDef const& d : SCENARIOS)
            handler->SendSysMessage(std::string("  ") + d.name + ": A " + d.teamA + " vs B " + d.teamB + ", " +
                                    std::to_string(d.durMs / 1000) + " s - " + d.pass);
        return true;
    }
    int idx = -1;
    for (size_t k = 0; k < SCENARIOS.size(); ++k)
        if (w[0] == SCENARIOS[k].name)
            idx = int(k);
    if (idx < 0)
    {
        handler->SendSysMessage("Unknown scenario '" + w[0] + "' (.bench scenario list).");
        return false;
    }
    uint32 reps = 5;
    uint32 lanes = 0;
    int scnMask = -1;  // "mask=N": arena bench pvp mask for the scenario (e.g. 48 = PvP brain on both sides)
    for (size_t k = 1; k < w.size(); ++k)
    {
        bool bad = false;
        uint32 v = 0;
        if (w[k].rfind("mask=", 0) == 0 && w[k].size() > 5 &&
            std::all_of(w[k].begin() + 5, w[k].end(), [](unsigned char c) { return std::isdigit(c); }))
            scnMask = int(std::min<unsigned long>(std::stoul(w[k].substr(5)), 1023));
        else if (ParseLanesToken(w[k], v, bad) && !bad)
            lanes = v;
        else if (!w[k].empty() && std::all_of(w[k].begin(), w[k].end(), [](unsigned char c) { return std::isdigit(c); }))
            reps = uint32(std::stoul(w[k]));
    }
    reps = std::clamp<uint32>(reps, 1, 100);
    if (!lanes)
        lanes = std::min<uint32>(reps, 4);
    lanes = std::clamp<uint32>(lanes, 1, MAX_LANES);
    ScnDef const& d = SCENARIOS[idx];
    if (!FightRecorder::Enabled())
        handler->SendSysMessage("Warning: the fight recorder is off (.bench record on); this scenario cannot be evaluated.");
    std::string cmd = std::string("2v2 ") + d.teamA + " " + d.teamB + " " + std::to_string(reps) + " 1 " +
                      (scnMask >= 0 ? std::to_string(scnMask) + " " : std::string()) + d.map +
                      " lanes=" + std::to_string(lanes);
    if (!HandleCommand(handler, cmd))
        return false;
    g.scenario = idx;
    g.timeoutMs = d.durMs + 20000;
    std::string msg = std::string("Scenario ") + d.name + ": " + std::to_string(reps) + " reps on " +
                      std::to_string(g.laneCount) + " lane(s). Pass: " + d.pass;
    handler->SendSysMessage(msg);
    Say(msg);
    return true;
}

void ArenaBench::Status(ChatHandler* handler)
{
    std::ostringstream out;
    char const* st = "idle";
    if (g.running)
        st = g.laneCount == 1 ? StName(g.lanes[0].st) : (g.stopping ? "stopping" : "running");
    out << "Arena bench: " << st;
    if (g.running)
    {
        Lane const& L0 = g.lanes[0];
        out << " | " << uint32(g.arenaType) << "v" << uint32(g.arenaType) << " A " << Comp(0) << " vs B " << Comp(1)
            << " | match " << g.match << "/" << g.matches << " | wins A " << g.wins[0] << " B " << g.wins[1]
            << " draws " << g.draws << " timeouts " << g.timeouts << " aborts " << g.aborts;
        if (g.laneCount == 1)
            out << " | map " << (L0.matchMap.empty() ? g.mapKey : L0.matchMap) << " instance " << L0.instanceId;
        else
            out << " | map " << g.mapKey << " | lanes " << g.laneCount;
        out << " | " << g.csvPath;
    }
    handler->SendSysMessage(out.str());
    if (!g.running)
        return;
    for (uint32 l = 0; l < g.laneCount; ++l)
    {
        Lane const& L = g.lanes[l];
        if (g.laneCount > 1)
        {
            std::ostringstream ln;
            ln << " lane " << (l + 1) << ": " << StName(L.st);
            if (L.st == AS::Idle && !L.endReason.empty())
                ln << " (" << L.endReason << ")";
            ln << " | matches " << L.done << " | map " << (L.matchMap.empty() ? "-" : L.matchMap) << " instance "
               << L.instanceId;
            handler->SendSysMessage(ln.str());
            if (L.st == AS::Idle)
                continue;
        }
        ForEachSlot([&](int s, uint32 i) {
            std::ostringstream ln;
            Player* p = Bot(L, s, i);
            ln << "  " << (s == 0 ? "A" : "B") << (i + 1) << " " << g.spec[s][i].Label() << " guid " << L.guid[s][i].GetCounter();
            if (p)
                ln << " " << p->GetName() << " map " << p->GetMapId() << " bg " << p->GetBattlegroundId()
                   << (p->IsAlive() ? "" : " dead") << (p->IsInCombat() ? " combat" : "");
            else
                ln << " offline";
            handler->SendSysMessage(ln.str());
        });
    }
}

void ArenaBench::Stop(ChatHandler* handler)
{
    if (!g.running)
    {
        handler->SendSysMessage("Arena bench is idle.");
        return;
    }
    bool anyActive = false; // a lane not yet leaving / gone
    bool early = true;      // every such lane still logging in / preparing: nothing to leave
    for (uint32 l = 0; l < g.laneCount; ++l)
    {
        AS st = g.lanes[l].st;
        if (st == AS::Idle || st == AS::Release)
            continue;
        anyActive = true;
        if (st != AS::LoggingIn && st != AS::Prep)
            early = false;
    }
    if (g.stopping || !anyActive)
    {
        handler->SendSysMessage("Arena bench is already stopping.");
        return;
    }
    g.stopping = true;
    bool anyLeaving = false;
    for (uint32 l = 0; l < g.laneCount; ++l)
    {
        Lane& L = g.lanes[l];
        bool wasActive = L.st != AS::Idle && L.st != AS::Release;
        EndLane(L, "stopped by command");
        if (wasActive && early)
            LogoutLane(L); // nothing to leave yet
        else if (L.st != AS::Idle)
            anyLeaving = true; // this lane (or one that was already leaving) still takes its bots out
    }
    if (!anyLeaving)
    {
        FinalizeFinish();
        handler->SendSysMessage("Arena bench stopped.");
        return;
    }
    handler->SendSysMessage("Arena bench stopping: matches ended as a draw, bots leave the arena, then log out.");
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
        LaneShared* sh = LaneOfInstance(bg);
        if (!sh)
            return;
        sh->stats[0].Reset();
        sh->stats[1].Reset();
        sh->firstDeathRaw = 0;
        sh->firstDeathMs = 0;
        sh->startMs = NowMs();
        sh->live = true;
        sh->started = true;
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
        LaneShared* sh = LaneOfInstance(bg);
        if (!sh)
            return;
        sh->live = false;
        sh->winner = int(winnerTeamId);
        sh->endMs = NowMs();
        sh->ended = true;
    }

    void OnBattlegroundDestroy(Battleground* bg) override
    {
        if (LaneShared* sh = LaneOfInstance(bg))
            sh->destroyed = true;
    }
};

class BotTacticsArenaBenchPlayer : public PlayerScript
{
public:
    BotTacticsArenaBenchPlayer() : PlayerScript("BotTacticsArenaBenchPlayer", {PLAYERHOOK_ON_PLAYER_JUST_DIED}) {}

    void OnPlayerJustDied(Player* player) override
    {
        if (!player || !g_laneCount.load())
            return;
        // By the dying player's own guid (SlotOf would map a mind-controlled bot to its charmer).
        int slot = RawSlot(player->GetGUID().GetRawValue());
        if (slot < 0)
            return;
        LaneShared& sh = g_sh[slot / LANE_SLOTS];
        if (!sh.live.load())
            return;
        ++sh.stats[(slot / MAX_TEAM) % 2].deaths;
        uint64 expected = 0;
        if (sh.firstDeathRaw.compare_exchange_strong(expected, player->GetGUID().GetRawValue()))
        {
            uint64 start = sh.startMs.load();
            uint64 now = NowMs();
            sh.firstDeathMs = start && now > start ? now - start : 0;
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
        if (!spell || !info || !g_laneCount.load() || spell->IsTriggered())
            return;
        int ls = LaneSideOf(caster);
        if (ls < 0 || !g_sh[ls / 2].live.load())
            return;
        SideStats& st = g_sh[ls / 2].stats[ls % 2];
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
        if (!g_laneCount.load())
            return;
        int la = LaneSideOf(attacker);
        if (la < 0 || !g_sh[la / 2].live.load())
            return;
        // Victim must be the other side of the same lane.
        if (LaneSideOf(victim) == (la ^ 1))
            g_sh[la / 2].stats[la % 2].dmg += damage;
    }

    void OnHeal(Unit* healer, Unit* receiver, uint32& gain) override
    {
        if (!g_laneCount.load())
            return;
        int lh = LaneSideOf(healer);
        if (lh < 0 || !g_sh[lh / 2].live.load())
            return;
        if (LaneSideOf(receiver) == lh)
            g_sh[lh / 2].stats[lh % 2].heal += gain;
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
