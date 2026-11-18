/*
 * mod-bot-tactics - battleground bench: bot team vs bot team in one real battleground instance (WSG / AB / EotS).
 *
 *   .bench bg <wsg|ab|eots> <N per side> <matches> [pA=<brain params>] [pB=...] [sideA=<k=v,...>] [sideB=...]
 *             [season=0-4] [mask=<pvp mask, as the arena bench>] [comp=<class[:tab[p|e]],...>] [timeout=<secs>]
 *   .bench status / .bench stop   (shared with the duel / arena bench, Bench.cpp)
 *
 * Side A / side B are LOGICAL sides. Physically both teams are filled from the addclass pools, Alliance pool and
 * Horde pool, with the same class list (comp=, default: a 15-entry mixed roster, first N used). Match 1 puts side A
 * on Alliance, match 2 on Horde, and so on, so map / faction bias averages out; the per-side settings follow the
 * side (Brain.Params pA= / pB= through Brain::SetParamSide, playerbots switches sideA= / sideB= through
 * BgSideConf.h, brain / pvp mask bits through the same overrides the arena bench uses).
 *
 * One match: bots are brought to the bench spot, one battleground instance is created by the bench itself (no
 * matchmaker, so nobody else can be paired in), every bot is queued as a one-player group and invited on its
 * faction. The stock bot AI accepts the invite itself (BGStatusAction: also sets "bg role" and the BG strategy);
 * after BgAcceptWaitSecs the bench sends the accept for the bots that did not and does what the AI would have done.
 * From there everything is stock: teleport, prep, doors, objectives, end. The bench watches, reads the score board
 * and the team score when the BG ends (or ends it as a draw after the timeout) and takes the bots out.
 *
 * Per match (Server.log "[Bench] bg match ..." and the CSV): winner side + faction, final score, duration, flag
 * captures / returns (WSG), flag captures (EotS), base assaults / defends (AB), kills and deaths per side, flag
 * carrier deaths and how long the carrier lived, share of in-combat time spent away from objectives.
 * "Away" = in combat and farther than OBJ_RADIUS (2D) from every objective: WSG both flag stands + each current
 * flag carrier, AB the 5 nodes, EotS the 4 towers + the centre flag + the carrier. Sampled every 500 ms.
 *
 * Threading: like ArenaBench - the state machine runs on the world thread, hooks only touch atomics.
 */

#include "BgBench.h"

#include "Battleground.h"
#include "BattlegroundAB.h"
#include "BattlegroundEY.h"
#include "BattlegroundMgr.h"
#include "BattlegroundQueue.h"
#include "BattlegroundScore.h"
#include "BattlegroundWS.h"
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
#include "Player.h"
#include "Random.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "World.h"
#include "WorldPacket.h"
#include "WorldSession.h"

#include "ArenaRosterGear.h"
#include "BgSideConf.h"
#include "BotTactics.h"
#include "brain/Brain.h"
#include "PremadeSpec.h"
#include "PvpLoadout.h"
#include "PlayerbotAI.h"
#include "PlayerbotFactory.h"
#include "Playerbots.h"
#include "PositionValue.h"
#include "RandomPlayerbotMgr.h"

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
    constexpr uint32 MAX_N = 15;
    constexpr float OBJ_RADIUS = 40.0f;
    constexpr float FC_RADIUS = 30.0f;

    struct ClassDef
    {
        char const* name;
        uint8 cls;
        uint8 defaultTab;
    };

    ClassDef const CLASS_DEFS[] = {
        {"warrior", CLASS_WARRIOR, 0},      {"paladin", CLASS_PALADIN, 2}, {"hunter", CLASS_HUNTER, 1},
        {"rogue", CLASS_ROGUE, 0},          {"priest", CLASS_PRIEST, 0},   {"dk", CLASS_DEATH_KNIGHT, 2},
        {"deathknight", CLASS_DEATH_KNIGHT, 2}, {"shaman", CLASS_SHAMAN, 1}, {"mage", CLASS_MAGE, 2},
        {"warlock", CLASS_WARLOCK, 0},      {"druid", CLASS_DRUID, 0},
    };

    // Default roster, first N used: 10 = one of every class (holy priest + enh shaman heal a little), 15 adds
    // a second tank-ish warrior, holy priest... mixed DPS.
    char const* const DEFAULT_COMP =
        "warrior:0,priest:1,rogue:0,mage:2,warlock:0,hunter:1,dk:2,paladin:0,shaman:2,druid:0,"
        "warrior:0,priest:0,rogue:0,mage:1,shaman:1";

    struct Spec
    {
        uint8 cls = 0;
        uint8 tab = 0;
        uint8 premade = 0;
        bool pvp = false;
        std::string name;
        std::string Label() const { return name + ":" + std::to_string(tab) + (pvp ? "p" : ""); }
    };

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

    void ResolvePremade(Spec& out, bool wantPvp)
    {
        out.premade = out.tab;
        out.pvp = false;
        if (!wantPvp)
            return;
        int n = BotTacticsPremade::ResolvePvpPremade(out.cls, out.tab, nullptr);
        if (n < 0)
            return;
        out.premade = uint8(n);
        out.pvp = true;
    }

    bool ParseClass(std::string s, Spec& out)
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

    std::string Lower(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
        return s;
    }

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

    enum class BS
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

    char const* StName(BS s)
    {
        switch (s)
        {
            case BS::Idle: return "idle";
            case BS::LoggingIn: return "logging in";
            case BS::Prep: return "preparing";
            case BS::Stage: return "staging";
            case BS::Settle: return "settling at the bench spot";
            case BS::Create: return "creating the battleground";
            case BS::Accept: return "accepting invites";
            case BS::Arrive: return "porting into the battleground";
            case BS::Gates: return "battleground preparation";
            case BS::Fight: return "fighting";
            case BS::Exit: return "leaving the battleground";
            case BS::Release: return "releasing bots";
        }
        return "?";
    }

    // --- hook data (map threads), by physical group: 0 = Alliance pool, 1 = Horde pool ---
    struct GroupStats
    {
        std::atomic<uint64> dmg{0};
        std::atomic<uint64> heal{0};
        std::atomic<uint32> deaths{0};
        void Reset()
        {
            dmg = 0;
            heal = 0;
            deaths = 0;
        }
    };

    struct Shared
    {
        std::atomic<uint64> raw[2][MAX_N];
        std::atomic<bool> live{false};
        std::atomic<uint32> instance{0};
        std::atomic<bool> started{false};
        std::atomic<bool> ended{false};
        std::atomic<int> winner{int(TEAM_NEUTRAL)};
        std::atomic<uint64> startMs{0};
        std::atomic<uint64> endMs{0};
        GroupStats stats[2];

        void ResetMatch()
        {
            live = false;
            started = false;
            ended = false;
            winner = int(TEAM_NEUTRAL);
            startMs = 0;
            endMs = 0;
            stats[0].Reset();
            stats[1].Reset();
        }
        void ClearRaw()
        {
            for (int s = 0; s < 2; ++s)
                for (uint32 i = 0; i < MAX_N; ++i)
                    raw[s][i] = 0;
        }
    } g_sh;
    std::atomic<bool> g_active{false};

    uint64 NowMs()
    {
        return uint64(GameTime::GetGameTimeMS().count());
    }

    // group * MAX_N + slot, -1 = not a bench bot
    int RawSlot(uint64 raw)
    {
        if (!raw || !g_active.load())
            return -1;
        for (int s = 0; s < 2; ++s)
            for (uint32 i = 0; i < MAX_N; ++i)
                if (raw == g_sh.raw[s][i].load())
                    return int(s * MAX_N + i);
        return -1;
    }

    int GroupOf(Unit* u)
    {
        if (!u || !g_active.load())
            return -1;
        Player* p = u->GetCharmerOrOwnerPlayerOrPlayerItself();
        int slot = p ? RawSlot(p->GetGUID().GetRawValue()) : -1;
        return slot < 0 ? -1 : slot / int(MAX_N);
    }

    // --- world thread only ---
    struct Track
    {
        bool hadFlag = false;
        uint64 startMs = 0;
    };

    struct MatchWs  // world-thread per-match samples, by physical group
    {
        uint64 combatMs[2] = {0, 0};
        uint64 awayMs[2] = {0, 0};
        uint32 fcPickups[2] = {0, 0};
        uint32 fcDeaths[2] = {0, 0};
        uint64 fcDeathCarryMs[2] = {0, 0};
        Track track[2][MAX_N];
        uint32 sampleAcc = 0;
        uint32 progressAcc = 0;
        void Reset() { *this = MatchWs(); }
    };

    struct State
    {
        bool running = false;
        bool stopping = false;
        BS st = BS::Idle;
        uint32 stMs = 0;
        uint32 nextActionMs = 0;
        uint32 rearmMs = 0;
        BattlegroundTypeId type = BATTLEGROUND_WS;
        std::string typeName;
        uint32 n = 10;
        Spec spec[MAX_N];
        ObjectGuid guid[2][MAX_N];
        bool forced[2][MAX_N] = {};
        uint32 acceptTries[2][MAX_N] = {};
        uint32 matches = 2;
        uint32 claimed = 0;    // matches started or finished
        uint32 match = 0;      // matches consumed (scored + aborted)
        uint32 scored = 0;
        uint32 season = 1;
        int pvpMask = -1;
        uint32 timeoutMs = 2700000;
        uint32 acceptWaitMs = 12000;
        uint32 prepIdx = 0;
        bool prepped = false;
        bool swap = false;     // this match: side A plays Horde
        bool claimedNow = false;
        bool timedOut = false;
        uint32 instanceId = 0;
        BattlegroundTypeId bgTypeId = BATTLEGROUND_TYPE_NONE;
        BattlegroundQueueTypeId qtid = BATTLEGROUND_QUEUE_NONE;
        uint32 consecutiveAborts = 0;
        bool loggedOut = false;
        std::string endReason;
        std::string prmItems[2], sideItems[2];
        MatchWs ws;
        // totals by LOGICAL side
        uint32 wins[2] = {0, 0};
        uint32 draws = 0, timeouts = 0, aborts = 0;
        uint64 sumDurMs = 0;
        uint64 sumScore[2] = {0, 0};
        uint64 sumCaps[2] = {0, 0}, sumRet[2] = {0, 0}, sumKills[2] = {0, 0}, sumDeaths[2] = {0, 0};
        uint64 sumCombat[2] = {0, 0}, sumAway[2] = {0, 0};
        uint32 sumFcDeaths[2] = {0, 0};
        uint64 sumFcCarryMs[2] = {0, 0};
        std::string csvPath;
        std::ofstream csv;
        std::string finishWhy;
        uint32 mapId = 0;
        float x = 0.0f, y = 0.0f, z = 0.0f, teamGap = 60.0f, spread = 4.0f;
        std::vector<std::pair<float, float>> objs;   // static objectives (x, y)
    } g;

    void Say(std::string const& msg)
    {
        LOG_INFO("module", "[Bench] {}", msg);
    }

    int SideOfGroup(int grp)  // logical side (0 = A) of a physical group this match
    {
        return g.swap ? 1 - grp : grp;
    }
    int GroupOfSide(int side)
    {
        return g.swap ? 1 - side : side;
    }

    template <typename F>
    void ForEachSlot(F&& f)
    {
        for (int s = 0; s < 2; ++s)
            for (uint32 i = 0; i < g.n; ++i)
                f(s, i);
    }

    Player* Bot(int s, uint32 i)
    {
        return g.guid[s][i].IsEmpty() ? nullptr : ObjectAccessor::FindConnectedPlayer(g.guid[s][i]);
    }

    Battleground* CurrentBg()
    {
        if (!g.instanceId)
            return nullptr;
        return sBattlegroundMgr->GetBattleground(g.instanceId, g.bgTypeId);
    }

    void SetState(BS st)
    {
        g.st = st;
        g.stMs = 0;
        g.nextActionMs = 0;
    }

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
        LOG_INFO("module", "[Bench] bg: {}: inWorld={} map={} pos=({:.1f},{:.1f},{:.1f}) tpFar={} tpNear={} alive={} "
                 "combat={} bgId={} queued={}",
                 p->GetName(), p->IsInWorld(), p->GetMapId(), p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(),
                 p->IsBeingTeleportedFar(), p->IsBeingTeleportedNear(), p->IsAlive(), p->IsInCombat(),
                 p->GetBattlegroundId(), p->InBattlegroundQueue());
    }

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
            LOG_INFO("module", "[Bench] bg: {} removed from BG queue type {}", p->GetName(), uint32(qt));
        }
    }

    // Group 0 (Alliance pool) at the bench spot, group 1 teamGap yards further along Y; 5 bots per row.
    void BenchSpot(int s, uint32 i, float& x, float& y)
    {
        x = g.x + (float(i % 5) - 2.0f) * g.spread;
        y = g.y + float(s) * g.teamGap + float(i / 5) * g.spread * (s == 0 ? -1.0f : 1.0f);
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
        Brain::ForgetSeen(p->GetGUID());
        p->SetFullHealth();
        p->SetPower(POWER_MANA, p->GetMaxPower(POWER_MANA));
        p->SetPower(POWER_ENERGY, p->GetMaxPower(POWER_ENERGY));
        p->SetPower(POWER_RAGE, 0);
        p->SetPower(POWER_RUNIC_POWER, 0);
        float x, y;
        BenchSpot(s, i, x, y);
        if (!p->TeleportTo(g.mapId, x, y, g.z, s == 0 ? 1.5708f : 4.7124f))
            LOG_INFO("module", "[Bench] bg: teleport {} REFUSED", p->GetName());
    }

    void TopUp(Player* p)
    {
        p->SetFullHealth();
        p->SetPower(POWER_MANA, p->GetMaxPower(POWER_MANA));
        p->SetPower(POWER_ENERGY, p->GetMaxPower(POWER_ENERGY));
        p->RemoveAllSpellCooldown();
        Brain::ForgetSeen(p->GetGUID());
    }

    void SendAccept(Player* p)
    {
        WorldPacket pkt(CMSG_BATTLEFIELD_PORT, 1 + 1 + 4 + 2 + 1);
        pkt << uint8(0) << uint8(0) << uint32(g.bgTypeId) << uint16(0x1F90) << uint8(1);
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

    // What BGStatusAction does after accepting (for bots whose AI did not get to it): strategies, role, objectives.
    void AfterForcedJoin(Player* p)
    {
        PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
        if (!ai)
            return;
        ai->ResetStrategies(false);
        if (!p->GetBattleground())
            ai->ChangeStrategy("+bg", BOT_STATE_NON_COMBAT);
        AiObjectContext* ctx = ai->GetAiObjectContext();
        ctx->GetValue<uint32>("bg role")->Set(urand(0, 9));
        PositionMap& posMap = ctx->GetValue<PositionMap&>("position")->Get();
        PositionInfo pos = posMap["bg objective"];
        PositionInfo pos2 = posMap["bg siege"];
        pos.Reset();
        pos2.Reset();
        posMap["bg objective"] = pos;
        posMap["bg siege"] = pos2;
    }

    // Per-match side assignment: every per-bot A/B override follows the logical side of the bot's faction group.
    void ApplySides()
    {
        ForEachSlot([&](int grp, uint32 i) {
            ObjectGuid gd = g.guid[grp][i];
            if (gd.IsEmpty())
                return;
            int s = SideOfGroup(grp);
            int mask = g.pvpMask;
            BotTactics::SetPvpOverride(gd, mask < 0 ? -1 : ((mask & (s == 0 ? 1 : 2)) ? 1 : 0));
            PlayerbotAI::SetLegacyPvp(gd, mask > 0 && (mask & (s == 0 ? 4 : 8)));
            Brain::SetOverride(gd, mask < 0 ? -1 : ((mask & (s == 0 ? 16 : 32)) ? ((mask & (s == 0 ? 256 : 512)) ? 2 : 1) : 0));
            BotTactics::SetTargetModeOverride(gd, mask > 0 && (mask & (s == 0 ? 64 : 128)) ? 3 : -1);
            Brain::SetParamSide(gd, s);
            BgSideConf::SetBotSide(gd, s);
        });
    }

    void ReleaseOverrides(ObjectGuid gd)
    {
        BotTactics::SetPvpOverride(gd, -1);
        PlayerbotAI::SetLegacyPvp(gd, false);
        Brain::SetOverride(gd, -1);
        BotTactics::SetTargetModeOverride(gd, -1);
        BgSideConf::SetBotSide(gd, -1);
    }

    void CleanupMatch()
    {
        g_sh.live = false;
        if (Battleground* bg = CurrentBg())
            if (bg->GetStatus() != STATUS_WAIT_LEAVE && bg->GetPlayersSize() > 0)
                bg->EndBattleground(TEAM_NEUTRAL);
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
                q.RemovePlayer(p->GetGUID(), true);
                p->RemoveBattlegroundQueueId(g.qtid);
            }
        });
    }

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
                p->LeaveBattleground(bg);
            else if (!p->GetMap() || !p->GetMap()->IsBattlegroundOrArena())
                p->SetBattlegroundId(0, BATTLEGROUND_TYPE_NONE, PLAYER_MAX_BATTLEGROUND_QUEUES, false, false,
                                     TEAM_NEUTRAL);
        });
        return pending;
    }

    double Avg(uint64 sum, uint32 n)
    {
        return n ? double(sum) / double(n) : 0.0;
    }

    std::string Dur(uint64 ms)
    {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%um%02us", uint32(ms / 60000), uint32((ms / 1000) % 60));
        return buf;
    }

    void LogoutAll()
    {
        g_sh.live = false;
        g_sh.instance = 0;
        g_sh.ClearRaw();
        g.instanceId = 0;
        g.st = BS::Idle;
        if (g.loggedOut)
            return;
        g.loggedOut = true;
        ForEachSlot([&](int s, uint32 i) {
            ObjectGuid gd = g.guid[s][i];
            if (gd.IsEmpty())
                return;
            ReleaseOverrides(gd);
            if (Player* p = ObjectAccessor::FindConnectedPlayer(gd))
                if (p->InBattleground())
                    LOG_INFO("module", "[Bench] bg: {} still in a battleground at logout", p->GetName());
            sRandomPlayerbotMgr.LogoutPlayerBot(gd);
        });
    }

    void FinalizeFinish()
    {
        if (g.stopping)
            g.finishWhy = "stopped by command";
        else if (g.endReason.empty() || g.endReason == "done")
            g.finishWhy = "done";
        else
            g.finishWhy = g.endReason;

        uint32 n = g.scored;
        std::ostringstream out;
        out.setf(std::ios::fixed);
        out.precision(1);
        out << g.finishWhy << " | bg " << g.typeName << " " << g.n << "v" << g.n << " | pvp mask " << g.pvpMask
            << " | pA [" << (g.prmItems[0].empty() ? "-" : g.prmItems[0]) << "] pB ["
            << (g.prmItems[1].empty() ? "-" : g.prmItems[1]) << "] sideA [" << (g.sideItems[0].empty() ? "-" : g.sideItems[0])
            << "] sideB [" << (g.sideItems[1].empty() ? "-" : g.sideItems[1]) << "] | season " << g.season
            << " | matches " << g.match << "/" << g.matches << " scored " << n << " | wins A " << g.wins[0] << " B "
            << g.wins[1] << " draws " << g.draws << " timeouts " << g.timeouts << " aborts " << g.aborts
            << " | avg dur " << Avg(g.sumDurMs, n) / 1000.0 << "s | avg score A " << Avg(g.sumScore[0], n) << " B "
            << Avg(g.sumScore[1], n) << " | avg caps A " << Avg(g.sumCaps[0], n) << " B " << Avg(g.sumCaps[1], n)
            << " | avg returns A " << Avg(g.sumRet[0], n) << " B " << Avg(g.sumRet[1], n) << " | kills A "
            << g.sumKills[0] << " B " << g.sumKills[1] << " | fc deaths A " << g.sumFcDeaths[0] << " B "
            << g.sumFcDeaths[1] << " | combat away A "
            << (g.sumCombat[0] ? 100.0 * double(g.sumAway[0]) / double(g.sumCombat[0]) : 0.0) << "% B "
            << (g.sumCombat[1] ? 100.0 * double(g.sumAway[1]) / double(g.sumCombat[1]) : 0.0) << "% | csv "
            << g.csvPath;
        for (int s = 0; s < 2; ++s)
        {
            std::string unused = BgSideConf::UnusedKeys(s);
            if (!unused.empty())
                out << " | WARNING side" << (s ? "B" : "A") << " keys never read by any bot: " << unused;
        }
        Say(out.str());
        if (g.csv.is_open())
        {
            g.csv << "# " << out.str() << "\n";
            g.csv.close();
        }
        LogoutAll();
        BgSideConf::ClearAll();
        Brain::SetBenchParams(0, "");
        Brain::SetBenchParams(1, "");
        g_active = false;
        g.running = false;
    }

    void EndRun(std::string const& why)
    {
        if (g.st == BS::Release || g.st == BS::Idle)
            return;
        if (g.claimedNow)
        {
            g.claimedNow = false;
            if (g.claimed)
                --g.claimed;
        }
        g.endReason = why;
        CleanupMatch();
        SetState(BS::Release);
    }

    void Consume()
    {
        g.claimedNow = false;
        ++g.match;
    }

    // Objective points of the map (static ones; carriers are added each sample).
    void LoadObjectives()
    {
        g.objs.clear();
        if (g.type == BATTLEGROUND_WS)
        {
            g.objs.push_back({1540.423f, 1481.325f});  // Alliance flag stand
            g.objs.push_back({916.0226f, 1434.405f});  // Horde flag stand
        }
        else if (g.type == BATTLEGROUND_AB)
        {
            for (uint32 k = 0; k < BG_AB_DYNAMIC_NODES_COUNT; ++k)
                g.objs.push_back({BG_AB_NodePositions[k][0], BG_AB_NodePositions[k][1]});
        }
        else if (g.type == BATTLEGROUND_EY)
        {
            for (uint32 k = 0; k < EY_POINTS_MAX; ++k)
                g.objs.push_back({BG_EY_TriggerPositions[k][0], BG_EY_TriggerPositions[k][1]});
            g.objs.push_back({2174.782f, 1569.054f});  // centre flag
        }
    }

    bool HasFlag(Player* p)
    {
        if (g.type == BATTLEGROUND_WS)
            return p->HasAura(BG_WS_SPELL_WARSONG_FLAG) || p->HasAura(BG_WS_SPELL_SILVERWING_FLAG);
        if (g.type == BATTLEGROUND_EY)
            return p->HasAura(BG_EY_NETHERSTORM_FLAG_SPELL);
        return false;
    }

    // Every 500 ms during the fight: carriers, combat time, combat time away from objectives.
    void Sample(uint32 dt, uint64 now)
    {
        struct Pt { float x, y, r; };
        std::vector<Pt> pts;
        for (auto const& o : g.objs)
            pts.push_back({o.first, o.second, OBJ_RADIUS});
        bool flags = g.type == BATTLEGROUND_WS || g.type == BATTLEGROUND_EY;
        if (flags)
        {
            ForEachSlot([&](int s, uint32 i) {
                Player* p = Bot(s, i);
                Track& t = g.ws.track[s][i];
                bool has = p && p->IsAlive() && HasFlag(p);
                if (has)
                {
                    pts.push_back({p->GetPositionX(), p->GetPositionY(), FC_RADIUS});
                    if (!t.hadFlag)
                    {
                        t.hadFlag = true;
                        t.startMs = now;
                        ++g.ws.fcPickups[s];
                    }
                }
                else if (t.hadFlag)
                {
                    t.hadFlag = false;
                    if (p && !p->IsAlive())
                    {
                        ++g.ws.fcDeaths[s];
                        g.ws.fcDeathCarryMs[s] += now - t.startMs;
                    }
                }
            });
        }
        ForEachSlot([&](int s, uint32 i) {
            Player* p = Bot(s, i);
            if (!p || !p->IsAlive() || !p->IsInCombat())
                return;
            g.ws.combatMs[s] += dt;
            bool nearObj = false;
            float px = p->GetPositionX(), py = p->GetPositionY();
            for (Pt const& o : pts)
                if ((px - o.x) * (px - o.x) + (py - o.y) * (py - o.y) <= o.r * o.r)
                {
                    nearObj = true;
                    break;
                }
            if (!nearObj)
                g.ws.awayMs[s] += dt;
        });
    }

    struct Obj
    {
        uint32 caps = 0, ret = 0, hk = 0, kb = 0;
    };

    void Score(Battleground* bg)
    {
        g_sh.live = false;
        uint64 now = NowMs();
        TeamId winner = TEAM_NEUTRAL;
        if (g_sh.ended.load())
            winner = TeamId(g_sh.winner.load());
        else if (bg->GetWinner() == PVP_TEAM_ALLIANCE)
            winner = TEAM_ALLIANCE;
        else if (bg->GetWinner() == PVP_TEAM_HORDE)
            winner = TEAM_HORDE;
        uint64 start = g_sh.startMs.load();
        uint64 end = g_sh.endMs.load() ? g_sh.endMs.load() : now;
        uint64 dur = start && end > start ? end - start : 0;

        // by physical group
        uint32 score[2] = {bg->GetTeamScore(TEAM_ALLIANCE), bg->GetTeamScore(TEAM_HORDE)};
        Obj ob[2];
        if (Battleground::BattlegroundScoreMap const* scores = bg->GetPlayerScores())
            for (auto const& kv : *scores)
            {
                int grp = -1;
                ForEachSlot([&](int s, uint32 i) {
                    if (g.guid[s][i].GetCounter() == kv.first)
                        grp = s;
                });
                if (grp < 0 || !kv.second)
                    continue;
                BattlegroundScore const* sc = kv.second;
                ob[grp].hk += sc->GetHonorableKills();
                ob[grp].kb += sc->GetKillingBlows();
                if (auto const* w = dynamic_cast<BattlegroundWGScore const*>(sc))
                {
                    ob[grp].caps += w->GetFlagCaptures();
                    ob[grp].ret += w->GetFlagReturns();
                }
                else if (auto const* a = dynamic_cast<BattlegroundABScore const*>(sc))
                {
                    ob[grp].caps += a->GetBasesAssaulted();
                    ob[grp].ret += a->GetBasesDefended();
                }
                else if (auto const* e = dynamic_cast<BattlegroundEYScore const*>(sc))
                    ob[grp].caps += e->GetFlagCaptures();
            }

        char const* result = "draw";
        std::string reason = "score";
        int winSide = -1;
        if (g.timedOut)
        {
            result = "timeout";
            reason = "timeout";
            ++g.timeouts;
        }
        else if (winner == TEAM_ALLIANCE || winner == TEAM_HORDE)
        {
            winSide = SideOfGroup(winner == TEAM_ALLIANCE ? 0 : 1);
            result = winSide == 0 ? "A" : "B";
            ++g.wins[winSide];
        }
        else
        {
            reason = "neutral";
            ++g.draws;
        }

        // by logical side
        auto grpOf = [&](int side) { return GroupOfSide(side); };
        uint32 sc[2], kills[2], deaths[2], fcd[2], fcp[2];
        uint64 combat[2], away[2], fcCarry[2], dmg[2], heal[2];
        Obj lo[2];
        for (int sd = 0; sd < 2; ++sd)
        {
            int gp = grpOf(sd), og = 1 - gp;
            sc[sd] = score[gp];
            lo[sd] = ob[gp];
            deaths[sd] = g_sh.stats[gp].deaths.load();
            kills[sd] = g_sh.stats[og].deaths.load();
            fcd[sd] = g.ws.fcDeaths[gp];
            fcp[sd] = g.ws.fcPickups[gp];
            fcCarry[sd] = g.ws.fcDeathCarryMs[gp];
            combat[sd] = g.ws.combatMs[gp];
            away[sd] = g.ws.awayMs[gp];
            dmg[sd] = g_sh.stats[gp].dmg.load();
            heal[sd] = g_sh.stats[gp].heal.load();
            g.sumScore[sd] += sc[sd];
            g.sumCaps[sd] += lo[sd].caps;
            g.sumRet[sd] += lo[sd].ret;
            g.sumKills[sd] += kills[sd];
            g.sumDeaths[sd] += deaths[sd];
            g.sumCombat[sd] += combat[sd];
            g.sumAway[sd] += away[sd];
            g.sumFcDeaths[sd] += fcd[sd];
            g.sumFcCarryMs[sd] += fcCarry[sd];
        }
        g.sumDurMs += dur;
        ++g.scored;
        Consume();
        g.consecutiveAborts = 0;

        auto pct = [](uint64 a, uint64 b) { return b ? uint32(100 * a / b) : 0u; };
        auto avgCarry = [&](int sd) { return fcd[sd] ? uint32(fcCarry[sd] / fcd[sd] / 1000) : 0u; };
        char const* objName = g.type == BATTLEGROUND_AB ? "bases assaulted/defended" : "flag caps/returns";
        std::ostringstream o;
        o << "bg match " << g.match << "/" << g.matches << " (" << g.typeName << ", A=" << (g.swap ? "Horde" : "Alliance")
          << "): " << result << " (" << reason << ") in " << Dur(dur) << " | score A " << sc[0] << " B " << sc[1]
          << " | " << objName << " A " << lo[0].caps << "/" << lo[0].ret << " B " << lo[1].caps << "/" << lo[1].ret
          << " | kills A " << kills[0] << " B " << kills[1] << " | deaths A " << deaths[0] << " B " << deaths[1]
          << " | fc picked A " << fcp[0] << " B " << fcp[1] << " fc killed A " << fcd[0] << " B " << fcd[1]
          << " (carry before death A " << avgCarry(0) << "s B " << avgCarry(1) << "s) | combat away from objectives A "
          << pct(away[0], combat[0]) << "% B " << pct(away[1], combat[1]) << "% | dmg A " << dmg[0] << " B " << dmg[1];
        Say(o.str());

        g.csv << g.match << "," << g.typeName << "," << (g.swap ? "Horde" : "Alliance") << "," << result << ","
              << reason << "," << dur << "," << sc[0] << "," << sc[1] << "," << lo[0].caps << "," << lo[1].caps << ","
              << lo[0].ret << "," << lo[1].ret << "," << kills[0] << "," << kills[1] << "," << deaths[0] << ","
              << deaths[1] << "," << lo[0].hk << "," << lo[1].hk << "," << lo[0].kb << "," << lo[1].kb << ","
              << fcp[0] << "," << fcp[1] << "," << fcd[0] << "," << fcd[1] << "," << avgCarry(0) << ","
              << avgCarry(1) << "," << combat[0] << "," << away[0] << "," << combat[1] << "," << away[1] << ","
              << dmg[0] << "," << dmg[1] << "," << heal[0] << "," << heal[1] << "\n";
        g.csv.flush();
        SetState(BS::Exit);
    }

    void MatchAbort(std::string const& why)
    {
        CleanupMatch();
        g.csv << g.match + 1 << "," << g.typeName << "," << (g.swap ? "Horde" : "Alliance") << ",abort,abort:"
              << why << "\n";
        g.csv.flush();
        ++g.aborts;
        Consume();
        ++g.consecutiveAborts;
        Say("bg match " + std::to_string(g.match) + "/" + std::to_string(g.matches) + " abort: " + why);
        if (g.consecutiveAborts >= 2)
        {
            EndRun("aborted: " + why);
            return;
        }
        SetState(BS::Exit);
    }

    void DoPrep(Player* p, int s, uint32 i)
    {
        Spec const& sp = g.spec[i];
        PvpLoadout::Pin(p->GetGUID());
        PlayerbotFactory factory(p, 80, ITEM_QUALITY_EPIC, 0);
        factory.Randomize(false);
        PlayerbotFactory::InitTalentsBySpecNo(p, sp.premade, true);
        factory.InitGlyphs(false, sp.premade);
        if (PlayerbotAI* ai = GET_PLAYERBOT_AI(p))
            ai->ResetStrategies(false);
        BotTactics::ClearBenchBags(p);
        bool geared = ArenaRosterGear::EquipSeason(p, sp.tab, ArenaSeason(g.season));
        std::string norm = BotTactics::PinBenchGear(p, sp.Label() + "/" + std::to_string(sp.premade) + "/s" +
                                                           std::to_string(g.season) + "/v0-0") +
                           " | " + BotTactics::NormalizeBenchFighter(p);
        std::string note = std::string(s == 0 ? "Alliance" : "Horde") + std::to_string(i + 1) + " " + p->GetName() +
                           " guid " + std::to_string(p->GetGUID().GetCounter()) + " race " +
                           std::to_string(p->getRace()) + " " + sp.Label() + " premade " + std::to_string(sp.premade) +
                           " talents " + PvpLoadout::PointsText(p) + " level " + std::to_string(p->GetLevel()) +
                           " ilvl " + std::to_string(uint32(p->GetAverageItemLevel())) +
                           (geared ? "" : " (season set incomplete)") + " | " + norm;
        g.csv << "# " << note << "\n";
        Say("bg: " + note);
    }

    void WriteHeader()
    {
        g.csv << "match,type,A_faction,result,reason,duration_ms,A_score,B_score,A_caps,B_caps,A_returns,B_returns,"
                 "A_kills,B_kills,A_deaths,B_deaths,A_hk,B_hk,A_kb,B_kb,A_fc_picked,B_fc_picked,A_fc_killed,"
                 "B_fc_killed,A_fc_carry_s,B_fc_carry_s,A_combat_ms,A_away_ms,B_combat_ms,B_away_ms,"
                 "A_dmg,B_dmg,A_heal,B_heal\n";
        g.csv.flush();
    }

    void Tick1(uint32 diff)
    {
        if (g.st == BS::Idle)
            return;
        g.stMs += diff;

        if (g.st == BS::Release)
        {
            if (!LeaveStep() || g.stMs > 20000)
                LogoutAll();
            return;
        }

        bool allOnline = true;
        ForEachSlot([&](int s, uint32 i) {
            if (!Bot(s, i))
                allOnline = false;
        });
        if (g.st != BS::LoggingIn && !allOnline)
        {
            EndRun("aborted: a bot went offline");
            return;
        }

        switch (g.st)
        {
            case BS::LoggingIn:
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
                    SetState(BS::Prep);
                    break;
                }
                g.rearmMs += diff;
                if (g.rearmMs >= 5000)
                {
                    g.rearmMs = 0;
                    ForEachSlot([&](int s, uint32 i) {
                        if (!Bot(s, i))
                            sRandomPlayerbotMgr.AddPlayerBot(g.guid[s][i], 0);
                    });
                }
                if (g.stMs > 240000)
                    EndRun("aborted: bots did not log in");
                break;
            }
            case BS::Prep:
            {
                uint32 total = 2 * g.n;
                for (uint32 k = 0; k < 2 && g.prepIdx < total; ++k, ++g.prepIdx)
                {
                    int s = g.prepIdx < g.n ? 0 : 1;
                    uint32 i = s == 0 ? g.prepIdx : g.prepIdx - g.n;
                    DoPrep(Bot(s, i), s, i);
                }
                if (g.prepIdx >= total)
                {
                    WriteHeader();
                    SetState(BS::Stage);
                }
                break;
            }
            case BS::Stage:
            {
                g.instanceId = 0;
                g_sh.instance = 0;
                if (!g.claimedNow)
                {
                    if (g.claimed >= g.matches)
                    {
                        EndRun("done");
                        break;
                    }
                    ++g.claimed;
                    g.claimedNow = true;
                }
                bool inBg = false;
                ForEachSlot([&](int s, uint32 i) {
                    Player* p = Bot(s, i);
                    if (p->InBattleground() || p->IsBeingTeleportedFar())
                        inBg = true;
                });
                if (inBg)
                {
                    SetState(BS::Exit);
                    break;
                }
                g.swap = (g.match % 2) == 1;
                ApplySides();
                ForEachSlot([&](int s, uint32 i) {
                    Player* p = Bot(s, i);
                    PurgeQueues(p);
                    if (Group* grp = p->GetGroup())
                        if (!grp->isBGGroup() && !grp->isBFGroup())
                            p->RemoveFromGroup();
                    p->UpdatePvP(false, true);
                    ResetBot(p, s, i);
                });
                SetState(BS::Settle);
                break;
            }
            case BS::Settle:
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
                    ForEachSlot([&](int s, uint32 i) { TopUp(Bot(s, i)); });
                    SetState(BS::Create);
                }
                else if (g.stMs > 60000)
                    MatchAbort("bots did not settle at the bench spot");
                break;
            }
            case BS::Create:
            {
                Battleground* tmpl = sBattlegroundMgr->GetBattlegroundTemplate(g.type);
                PvPDifficultyEntry const* bracket = tmpl ? GetBattlegroundBracketByLevel(tmpl->GetMapId(), 80) : nullptr;
                if (!bracket)
                {
                    EndRun("aborted: no level 80 bracket for " + g.typeName);
                    break;
                }
                g.qtid = BattlegroundMgr::BGQueueTypeId(g.type, 0);
                if (g.qtid == BATTLEGROUND_QUEUE_NONE)
                {
                    EndRun("aborted: no queue type for " + g.typeName);
                    break;
                }
                BattlegroundQueue& q = sBattlegroundMgr->GetBattlegroundQueue(g.qtid);
                std::string dirty;
                ForEachSlot([&](int s, uint32 i) {
                    Player* p = Bot(s, i);
                    PurgeQueues(p);
                    char const* why = nullptr;
                    if (p->InBattlegroundQueue())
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
                    else if (p->GetTeamId() != (s == 0 ? TEAM_ALLIANCE : TEAM_HORDE))
                        why = "wrong faction";
                    if (why && dirty.empty())
                        dirty = std::string(p->GetName()) + " " + why;
                });
                if (!dirty.empty())
                {
                    MatchAbort("cannot queue: " + dirty);
                    break;
                }
                Battleground* bg = sBattlegroundMgr->CreateNewBattleground(g.type, bracket, 0, false);
                if (!bg)
                {
                    MatchAbort("CreateNewBattleground failed");
                    break;
                }
                GroupQueueInfo* gi[2][MAX_N] = {};
                bool failed = false;
                ForEachSlot([&](int s, uint32 i) {
                    if (failed)
                        return;
                    Player* p = Bot(s, i);
                    gi[s][i] = q.AddGroup(p, nullptr, g.type, bracket, 0, false, false, 0, 0);
                    uint32 slot = p->AddBattlegroundQueueId(g.qtid);
                    if (!gi[s][i] || slot >= PLAYER_MAX_BATTLEGROUND_QUEUES ||
                        p->GetBattlegroundQueueIndex(g.qtid) >= PLAYER_MAX_BATTLEGROUND_QUEUES)
                        failed = true;
                });
                if (failed)
                {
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
                ForEachSlot([&](int s, uint32 i) { q.InviteGroupToBG(gi[s][i], bg, s == 0 ? TEAM_ALLIANCE : TEAM_HORDE); });
                bg->StartBattleground();

                g.instanceId = bg->GetInstanceID();
                g.bgTypeId = bg->GetBgTypeID();
                g.timedOut = false;
                g_sh.ResetMatch();
                g_sh.instance = g.instanceId;
                g.ws.Reset();
                ForEachSlot([&](int s, uint32 i) {
                    g.forced[s][i] = false;
                    g.acceptTries[s][i] = 0;
                });
                Say("bg: match " + std::to_string(g.match + 1) + " instance " + std::to_string(g.instanceId) + " " +
                    g.typeName + ", A = " + (g.swap ? "Horde" : "Alliance") + ", " + std::to_string(g.n) + " per side");
                SetState(BS::Accept);
                break;
            }
            case BS::Accept:
            {
                if (!CurrentBg())
                {
                    MatchAbort("instance vanished before accept");
                    break;
                }
                bool all = true;
                bool gaveUp = false;
                bool retry = Every(2000);
                bool force = g.stMs >= g.acceptWaitMs;  // before that the bot's own AI accepts
                ForEachSlot([&](int s, uint32 i) {
                    Player* p = Bot(s, i);
                    if (Accepted(p))
                        return;
                    all = false;
                    if (!force)
                        return;
                    if (p->IsInCombat())
                    {
                        p->CombatStop(true);
                        if (p->IsInCombat())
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
                    if (Accepted(p))
                    {
                        g.forced[s][i] = true;
                        AfterForcedJoin(p);
                    }
                });
                if (all)
                {
                    uint32 forced = 0;
                    ForEachSlot([&](int s, uint32 i) { forced += g.forced[s][i] ? 1 : 0; });
                    Say("bg: all invites accepted (" + std::to_string(2 * g.n - forced) + " by the bot AI, " +
                        std::to_string(forced) + " forced by the bench)");
                    SetState(BS::Arrive);
                }
                else if (gaveUp || g.stMs > 60000)
                    MatchAbort("invite not accepted");
                break;
            }
            case BS::Arrive:
            {
                Battleground* bg = CurrentBg();
                if (!bg)
                {
                    MatchAbort("instance vanished before arrival");
                    break;
                }
                bool all = true;
                bool logNow = g.stMs / 5000 != (g.stMs - diff) / 5000;
                ForEachSlot([&](int s, uint32 i) {
                    Player* p = Bot(s, i);
                    if (Arrived(p, bg))
                        return;
                    all = false;
                    if (g.stMs >= 5000)
                        NudgeArrival(p);
                    if (logNow)
                        LogWhere(p);
                });
                if (all)
                    SetState(BS::Gates);
                else if (g.stMs > 90000)
                    MatchAbort("bots did not arrive in the battleground");
                break;
            }
            case BS::Gates:
            {
                Battleground* bg = CurrentBg();
                if (!bg)
                {
                    MatchAbort("instance vanished during preparation");
                    break;
                }
                if (bg->GetStatus() == STATUS_WAIT_LEAVE || g_sh.ended.load())
                {
                    Score(bg);
                    break;
                }
                if (g_sh.started.load() || bg->GetStatus() == STATUS_IN_PROGRESS)
                {
                    if (!g_sh.started.load())
                    {
                        g_sh.stats[0].Reset();
                        g_sh.stats[1].Reset();
                        g_sh.startMs = NowMs();
                        g_sh.started = true;
                        g_sh.live = true;
                    }
                    g.ws.Reset();
                    ForEachSlot([&](int s, uint32 i) {
                        Player* p = Bot(s, i);
                        uint8 cls = p->getClass();
                        if (cls == CLASS_HUNTER || cls == CLASS_WARLOCK || cls == CLASS_DEATH_KNIGHT)
                            if (!p->GetPet())
                                LOG_INFO("module", "[Bench] bg: gates open, {} ({}) pet MISSING", p->GetName(),
                                         g.spec[i].name);
                    });
                    Say("bg: gates open (" + g.typeName + ")");
                    SetState(BS::Fight);
                    break;
                }
                if (g.stMs > 360000)
                    MatchAbort("gates did not open");
                break;
            }
            case BS::Fight:
            {
                Battleground* bg = CurrentBg();
                if (!bg)
                {
                    MatchAbort("instance vanished during the fight");
                    break;
                }
                bool ended = g_sh.ended.load() || bg->GetStatus() == STATUS_WAIT_LEAVE;
                uint64 now = NowMs();
                if (!ended)
                {
                    g.ws.sampleAcc += diff;
                    g.ws.progressAcc += diff;
                    if (g.ws.sampleAcc >= 500)
                    {
                        Sample(g.ws.sampleAcc, now);
                        g.ws.sampleAcc = 0;
                    }
                    if (g.ws.progressAcc >= 120000)
                    {
                        g.ws.progressAcc = 0;
                        uint32 alive[2] = {0, 0};
                        ForEachSlot([&](int s, uint32 i) {
                            Player* p = Bot(s, i);
                            if (p && p->IsAlive())
                                ++alive[s];
                        });
                        Say("bg: " + Dur(now - g_sh.startMs.load()) + " score Alliance " +
                            std::to_string(bg->GetTeamScore(TEAM_ALLIANCE)) + " Horde " +
                            std::to_string(bg->GetTeamScore(TEAM_HORDE)) + " | alive Alliance " +
                            std::to_string(alive[0]) + " Horde " + std::to_string(alive[1]));
                    }
                }
                if (!ended && g_sh.startMs.load() && now - g_sh.startMs.load() > g.timeoutMs)
                {
                    g.timedOut = true;
                    bg->EndBattleground(TEAM_NEUTRAL);
                    ended = true;
                }
                if (ended)
                    Score(bg);
                break;
            }
            case BS::Exit:
            {
                if (!LeaveStep())
                {
                    g.instanceId = 0;
                    g_sh.instance = 0;
                    SetState(BS::Stage);
                    break;
                }
                if (g.stMs > 40000)
                    EndRun("aborted: bots did not leave the battleground");
                break;
            }
            case BS::Release:
            case BS::Idle:
                break;
        }
    }

    void Tick(uint32 diff)
    {
        if (!g.running)
            return;
        Tick1(diff);
        if (g.st == BS::Idle)
            FinalizeFinish();
    }

    std::string Usage()
    {
        return "Usage: .bench bg <wsg|ab|eots> <N per side> <matches> [pA=<brain params>] [pB=..] [sideA=<key=value,..>] "
               "[sideB=..] [season=0-4] [mask=<pvp mask as the arena bench>] [comp=<class[:tab[p|e]],...>] "
               "[timeout=<secs>]. Side A starts on Alliance and swaps factions every match. Classes: warrior paladin "
               "hunter rogue priest dk shaman mage warlock druid; default comp is a mixed 15-class roster, first N used.";
    }
}

bool BgBench::Running()
{
    return g.running;
}

bool BgBench::HandleCommand(ChatHandler* handler, std::string const& args)
{
    if (g.running)
    {
        handler->SendSysMessage("BG bench already running (.bench status / .bench stop).");
        return false;
    }
    if (BotTactics::DuelBenchRunning())
    {
        handler->SendSysMessage("A duel or arena bench is running; stop it first (.bench stop).");
        return false;
    }
    std::vector<std::string> w = Words(args);
    if (w.size() < 3)
    {
        handler->SendSysMessage(Usage());
        return false;
    }
    std::string tn = Lower(w[0]);
    BattlegroundTypeId type;
    std::string typeName;
    if (tn == "wsg" || tn == "ws")
        type = BATTLEGROUND_WS, typeName = "wsg";
    else if (tn == "ab")
        type = BATTLEGROUND_AB, typeName = "ab";
    else if (tn == "eots" || tn == "ey")
        type = BATTLEGROUND_EY, typeName = "eots";
    else
    {
        handler->SendSysMessage("Battleground must be wsg, ab or eots. " + Usage());
        return false;
    }
    auto isNum = [](std::string const& t) {
        return !t.empty() && t.size() <= 9 && std::all_of(t.begin(), t.end(), [](unsigned char c) { return std::isdigit(c); });
    };
    if (!isNum(w[1]) || !isNum(w[2]))
    {
        handler->SendSysMessage(Usage());
        return false;
    }
    uint32 n = uint32(std::stoul(w[1]));
    uint32 matches = std::clamp<uint32>(uint32(std::stoul(w[2])), 1, 200);
    Battleground* tmpl = sBattlegroundMgr->GetBattlegroundTemplate(type);
    if (!tmpl || !GetBattlegroundBracketByLevel(tmpl->GetMapId(), 80))
    {
        handler->SendSysMessage("This battleground has no template / level 80 bracket.");
        return false;
    }
    uint32 maxN = std::min<uint32>(tmpl->GetMaxPlayersPerTeam(), MAX_N);
    if (n < 1 || n > maxN)
    {
        handler->SendSysMessage("N per side must be 1-" + std::to_string(maxN) + " for " + typeName + ".");
        return false;
    }

    std::string prm[2], side[2], comp = DEFAULT_COMP;
    uint32 season = 1;
    int mask = -1;
    uint32 timeoutSecs = sConfigMgr->GetOption<uint32>("BotTactics.Bench.BgTimeoutSecs", 2700);
    for (size_t k = 3; k < w.size(); ++k)
    {
        std::string t = w[k];
        std::string lower = Lower(t);
        size_t eq = t.find('=');
        if (eq == std::string::npos)
        {
            handler->SendSysMessage("Unexpected argument '" + t + "'. " + Usage());
            return false;
        }
        std::string key = lower.substr(0, eq), val = t.substr(eq + 1);
        if (key == "pa" || key == "paramsa")
            prm[0] += (prm[0].empty() ? "" : ",") + val;
        else if (key == "pb" || key == "paramsb")
            prm[1] += (prm[1].empty() ? "" : ",") + val;
        else if (key == "sidea")
            side[0] += (side[0].empty() ? "" : ",") + val;
        else if (key == "sideb")
            side[1] += (side[1].empty() ? "" : ",") + val;
        else if (key == "season" && isNum(val))
            season = std::min<uint32>(uint32(std::stoul(val)), 4);
        else if (key == "mask" && isNum(val))
            mask = int(std::min<uint32>(uint32(std::stoul(val)), 1023));
        else if (key == "timeout" && isNum(val))
            timeoutSecs = std::max<uint32>(uint32(std::stoul(val)), 60);
        else if (key == "comp")
            comp = val;
        else
        {
            handler->SendSysMessage("Unexpected argument '" + t + "'. " + Usage());
            return false;
        }
    }

    std::vector<std::string> picks = Split(comp, ',');
    if (picks.size() < n)
    {
        handler->SendSysMessage("comp has " + std::to_string(picks.size()) + " entries, need " + std::to_string(n) + ".");
        return false;
    }
    Spec specs[MAX_N];
    for (uint32 i = 0; i < n; ++i)
        if (!ParseClass(picks[i], specs[i]))
        {
            handler->SendSysMessage("Bad class '" + picks[i] + "'. " + Usage());
            return false;
        }

    for (int sd = 0; sd < 2; ++sd)
    {
        std::string err = Brain::SetBenchParams(sd, prm[sd]);
        if (err.empty())
            err = BgSideConf::SetItems(sd, side[sd]);
        if (!err.empty())
        {
            Brain::SetBenchParams(0, "");
            Brain::SetBenchParams(1, "");
            BgSideConf::ClearAll();
            handler->SendSysMessage(std::string("BG bench not started (side ") + (sd ? "B" : "A") + "):" + err);
            return false;
        }
    }

    std::unordered_set<uint32> pinned = LoadPinned();
    std::vector<ObjectGuid> used;
    ObjectGuid picked[2][MAX_N];
    for (int s = 0; s < 2; ++s)
        for (uint32 i = 0; i < n; ++i)
        {
            picked[s][i] = PickBot(s == 0, specs[i].cls, pinned, used);
            if (picked[s][i].IsEmpty())
            {
                BgSideConf::ClearAll();
                Brain::SetBenchParams(0, "");
                Brain::SetBenchParams(1, "");
                handler->SendSysMessage(std::string("Not enough free ") + (s == 0 ? "Alliance" : "Horde") +
                                        " addclass " + specs[i].name + " characters for this comp.");
                return false;
            }
        }

    g = State();
    g.type = type;
    g.typeName = typeName;
    g.n = n;
    for (uint32 i = 0; i < n; ++i)
        g.spec[i] = specs[i];
    for (int s = 0; s < 2; ++s)
    {
        for (uint32 i = 0; i < n; ++i)
            g.guid[s][i] = picked[s][i];
        g.prmItems[s] = prm[s];
        g.sideItems[s] = side[s];
    }
    g.matches = matches;
    g.season = season;
    g.pvpMask = mask;
    g.timeoutMs = timeoutSecs * 1000;
    g.acceptWaitMs = sConfigMgr->GetOption<uint32>("BotTactics.Bench.BgAcceptWaitSecs", 12) * 1000;
    g.mapId = sConfigMgr->GetOption<uint32>("BotTactics.Bench.MapId", 0);
    g.x = sConfigMgr->GetOption<float>("BotTactics.Bench.X", -10438.8f);
    g.y = sConfigMgr->GetOption<float>("BotTactics.Bench.Y", -1932.8f);
    g.z = sConfigMgr->GetOption<float>("BotTactics.Bench.Z", 104.6f);
    LoadObjectives();

    char stamp[32];
    std::time_t now = std::time(nullptr);
    std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", std::localtime(&now));
    std::string dir = sConfigMgr->GetOption<std::string>("LogsDir", ".");
    if (dir.empty())
        dir = ".";
    g.csvPath = dir + "/bench_bg_" + stamp + "_" + typeName + "_" + std::to_string(n) + "v" + std::to_string(n) + ".csv";
    g.csv.open(g.csvPath, std::ios::out | std::ios::trunc);
    if (!g.csv.is_open())
    {
        handler->SendSysMessage("Cannot open " + g.csvPath);
        g = State();
        BgSideConf::ClearAll();
        return false;
    }
    g.csv << "# bg bench " << typeName << " " << n << "v" << n << " | matches " << matches << " | season " << season
          << " | pvp mask " << mask << " | pA [" << prm[0] << "] pB [" << prm[1] << "] | sideA [" << side[0]
          << "] sideB [" << side[1] << "] | timeout " << timeoutSecs << "s | comp " << comp << "\n";

    g_active = false;
    g_sh.ResetMatch();
    g_sh.instance = 0;
    g_sh.ClearRaw();
    for (int s = 0; s < 2; ++s)
        for (uint32 i = 0; i < n; ++i)
        {
            ObjectGuid gd = g.guid[s][i];
            g_sh.raw[s][i] = gd.GetRawValue();
            if (!ObjectAccessor::FindConnectedPlayer(gd))
                sRandomPlayerbotMgr.AddPlayerBot(gd, 0);
        }
    BotTactics::ResetBenchGearPins();
    g_active = true;
    g.running = true;
    SetState(BS::LoggingIn);

    std::string msg = "BG bench started: " + typeName + " " + std::to_string(n) + "v" + std::to_string(n) + ", " +
                      std::to_string(matches) + " matches, season " + std::to_string(season) + ", pvp mask " +
                      std::to_string(mask) + ", pA [" + prm[0] + "] pB [" + prm[1] + "] sideA [" + side[0] +
                      "] sideB [" + side[1] + "]. CSV: " + g.csvPath;
    handler->SendSysMessage(msg);
    Say(msg);
    return true;
}

void BgBench::Status(ChatHandler* handler)
{
    std::ostringstream out;
    out << "BG bench: " << (g.running ? StName(g.st) : "idle");
    if (g.running)
    {
        out << " | " << g.typeName << " " << g.n << "v" << g.n << " | match " << g.match << "/" << g.matches
            << " | wins A " << g.wins[0] << " B " << g.wins[1] << " draws " << g.draws << " timeouts " << g.timeouts
            << " aborts " << g.aborts << " | instance " << g.instanceId << " | " << g.csvPath;
        if (Battleground* bg = CurrentBg())
            out << " | score Alliance " << bg->GetTeamScore(TEAM_ALLIANCE) << " Horde " << bg->GetTeamScore(TEAM_HORDE);
    }
    handler->SendSysMessage(out.str());
}

void BgBench::Stop(ChatHandler* handler)
{
    if (!g.running)
    {
        handler->SendSysMessage("BG bench is idle.");
        return;
    }
    if (g.stopping || g.st == BS::Release || g.st == BS::Idle)
    {
        handler->SendSysMessage("BG bench is already stopping.");
        return;
    }
    g.stopping = true;
    bool early = g.st == BS::LoggingIn || g.st == BS::Prep;
    EndRun("stopped by command");
    if (early)
        LogoutAll();
    handler->SendSysMessage("BG bench stopping: the match ends as a draw, bots leave, then log out.");
}

class BotTacticsBgBenchWorld : public WorldScript
{
public:
    BotTacticsBgBenchWorld() : WorldScript("BotTacticsBgBenchWorld", {WORLDHOOK_ON_UPDATE}) {}
    void OnUpdate(uint32 diff) override { Tick(diff); }
};

class BotTacticsBgBenchBg : public AllBattlegroundScript
{
public:
    BotTacticsBgBenchBg()
        : AllBattlegroundScript("BotTacticsBgBenchBg",
                                {ALLBATTLEGROUNDHOOK_ON_BATTLEGROUND_START, ALLBATTLEGROUNDHOOK_ON_BATTLEGROUND_END})
    {
    }

    static bool Ours(Battleground* bg)
    {
        return g_active.load() && bg && bg->GetInstanceID() && g_sh.instance.load() == bg->GetInstanceID();
    }

    void OnBattlegroundStart(Battleground* bg) override
    {
        if (!Ours(bg))
            return;
        g_sh.stats[0].Reset();
        g_sh.stats[1].Reset();
        g_sh.startMs = NowMs();
        g_sh.live = true;
        g_sh.started = true;
    }

    void OnBattlegroundEnd(Battleground* bg, TeamId winnerTeamId) override
    {
        if (!Ours(bg))
            return;
        g_sh.live = false;
        g_sh.winner = int(winnerTeamId);
        g_sh.endMs = NowMs();
        g_sh.ended = true;
    }
};

class BotTacticsBgBenchPlayer : public PlayerScript
{
public:
    BotTacticsBgBenchPlayer() : PlayerScript("BotTacticsBgBenchPlayer", {PLAYERHOOK_ON_PLAYER_JUST_DIED}) {}

    void OnPlayerJustDied(Player* player) override
    {
        if (!player || !g_active.load() || !g_sh.live.load())
            return;
        int slot = RawSlot(player->GetGUID().GetRawValue());
        if (slot < 0)
            return;
        ++g_sh.stats[slot / int(MAX_N)].deaths;
    }
};

class BotTacticsBgBenchUnit : public UnitScript
{
public:
    BotTacticsBgBenchUnit() : UnitScript("BotTacticsBgBenchUnit", true, {UNITHOOK_ON_DAMAGE, UNITHOOK_ON_HEAL}) {}

    void OnDamage(Unit* attacker, Unit* victim, uint32& damage) override
    {
        if (!g_active.load() || !g_sh.live.load())
            return;
        int a = GroupOf(attacker);
        if (a >= 0 && GroupOf(victim) == 1 - a)
            g_sh.stats[a].dmg += damage;
    }

    void OnHeal(Unit* healer, Unit* receiver, uint32& gain) override
    {
        if (!g_active.load() || !g_sh.live.load())
            return;
        int h = GroupOf(healer);
        if (h >= 0 && GroupOf(receiver) == h)
            g_sh.stats[h].heal += gain;
    }
};

void AddSC_bot_tactics_bg_bench()
{
    new BotTacticsBgBenchWorld();
    new BotTacticsBgBenchBg();
    new BotTacticsBgBenchPlayer();
    new BotTacticsBgBenchUnit();
}
