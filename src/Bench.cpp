/*
 * mod-bot-tactics - self-test bench: bot vs bot duels with metrics.
 *
 *   .bench duel <class[:tab]> <class[:tab]> [rounds=10] [season=1]
 *   .bench status
 *   .bench stop
 *
 * Fighters are taken from the playerbots addclass pool (Alliance), logged in masterless, levelled
 * to 80, given the requested talent tab and a fixed PvP season set (mod-arena-roster gear), so
 * both sides are reproducible between runs. Each round: revive, full health/power, cooldowns and
 * arena auras reset, teleport to the bench spot, wait, then side A challenges side B to a duel.
 * Results go to <LogsDir>/bench_<stamp>.csv plus a summary in Server.log ("module" logger).
 *
 * Threading: the state machine runs on the world thread (WorldScript::OnUpdate, never concurrent
 * with map updates). Metric hooks fire on map threads and only touch atomics.
 */

#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "Pet.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "WorldPacket.h"
#include "WorldSession.h"
#include "Opcodes.h"
#include "Spell.h"
#include "SpellInfo.h"

#include "ArenaRosterGear.h"
#include "BotTactics.h"
#include "PlayerbotAI.h"
#include "PlayerbotFactory.h"
#include "Playerbots.h"
#include "RandomPlayerbotMgr.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <ctime>
#include <fstream>
#include <sstream>
#include <vector>

using namespace Acore::ChatCommands;

namespace
{
    struct ClassDef
    {
        char const* name;
        uint8 cls;
        uint8 defaultTab;
    };

    // Default talent tab per class: a common PvP spec for each.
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

    struct SideStats
    {
        std::atomic<uint64> dmg{0};
        std::atomic<uint64> heal{0};
        std::atomic<uint32> casts{0};
        std::atomic<uint32> interrupts{0};
        std::atomic<uint32> cc{0};
        std::atomic<uint32> trinket{0};

        void Reset()
        {
            dmg = 0; heal = 0; casts = 0; interrupts = 0; cc = 0; trinket = 0;
        }
    };

    enum class St
    {
        Idle,
        LoggingIn,
        Prep,
        Setup,
        Settle,
        Challenge,
        Fight,
    };

    char const* StName(St s)
    {
        switch (s)
        {
            case St::Idle: return "idle";
            case St::LoggingIn: return "logging in";
            case St::Prep: return "preparing";
            case St::Setup: return "round setup";
            case St::Settle: return "settling";
            case St::Challenge: return "challenging";
            case St::Fight: return "fighting";
        }
        return "?";
    }

    constexpr uint32 SPELL_DUEL = 7266;
    constexpr uint64 CC_MECHANIC_MASK =
        (1ULL << MECHANIC_CHARM) | (1ULL << MECHANIC_DISORIENTED) | (1ULL << MECHANIC_FEAR) |
        (1ULL << MECHANIC_ROOT) | (1ULL << MECHANIC_SILENCE) | (1ULL << MECHANIC_SLEEP) |
        (1ULL << MECHANIC_STUN) | (1ULL << MECHANIC_FREEZE) | (1ULL << MECHANIC_KNOCKOUT) |
        (1ULL << MECHANIC_POLYMORPH) | (1ULL << MECHANIC_BANISH) | (1ULL << MECHANIC_HORROR) |
        (1ULL << MECHANIC_SAPPED);

    // --- shared with hooks (map threads) ---
    std::atomic<uint64> g_raw[2]{{0}, {0}};
    std::atomic<bool> g_live{false};
    std::atomic<bool> g_duelStarted{false};
    std::atomic<bool> g_duelEnded{false};
    std::atomic<uint64> g_winnerRaw{0};
    std::atomic<int> g_endType{-1};
    SideStats g_stats[2];

    // --- world thread only ---
    struct BenchState
    {
        St st = St::Idle;
        uint32 stMs = 0;
        uint32 loginRearmMs = 0;
        SideSpec spec[2];
        ObjectGuid guid[2];
        uint32 rounds = 10;
        uint32 round = 0;
        uint32 season = 1;
        uint32 tries = 0;
        uint32 wins[2] = {0, 0};
        uint32 draws = 0;
        uint32 noStart = 0;
        uint64 sumDurMs = 0;
        uint64 sumDmg[2] = {0, 0};
        uint64 sumHeal[2] = {0, 0};
        uint32 sumInt[2] = {0, 0};
        uint32 sumCc[2] = {0, 0};
        uint32 sumTrinket[2] = {0, 0};
        std::string csvPath;
        std::ofstream csv;
        uint32 mapId = 1;
        float x = 16226.0f, y = 16257.0f, z = 13.2f, gap = 24.0f;
        uint32 timeoutMs = 150000;
        int pvpMask = -1;
    } g;

    int SideOf(Unit* u)
    {
        if (!u)
            return -1;
        Player* p = u->GetCharmerOrOwnerPlayerOrPlayerItself();
        if (!p)
            return -1;
        uint64 raw = p->GetGUID().GetRawValue();
        if (raw && raw == g_raw[0].load())
            return 0;
        if (raw && raw == g_raw[1].load())
            return 1;
        return -1;
    }

    bool ParseSide(std::string s, SideSpec& out)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
        std::string clsName = s;
        int tab = -1;
        if (size_t colon = s.find(':'); colon != std::string::npos)
        {
            clsName = s.substr(0, colon);
            std::string t = s.substr(colon + 1);
            if (t.empty() || t.size() > 1 || t[0] < '0' || t[0] > '2')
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

    ObjectGuid PickBot(uint8 cls, ObjectGuid exclude)
    {
        uint8 key = RandomPlayerbotMgr::GetTeamClassIdx(true, cls);
        std::vector<ObjectGuid> cands(sRandomPlayerbotMgr.addclassCache[key].begin(),
                                      sRandomPlayerbotMgr.addclassCache[key].end());
        std::sort(cands.begin(), cands.end(),
                  [](ObjectGuid const& a, ObjectGuid const& b) { return a.GetCounter() < b.GetCounter(); });
        for (ObjectGuid const& gd : cands)
            if (gd != exclude)
                return gd;
        return ObjectGuid::Empty;
    }

    void Say(std::string const& msg)
    {
        LOG_INFO("module", "[Bench] {}", msg);
    }

    void Finish(std::string const& why)
    {
        std::ostringstream out;
        uint32 n = g.round ? g.round : 1;
        out << why << " | pvp mask " << g.pvpMask << " | " << g.spec[0].name << ":" << uint32(g.spec[0].tab) << " vs " << g.spec[1].name << ":"
            << uint32(g.spec[1].tab) << " | rounds " << g.round << " | wins A " << g.wins[0] << " B " << g.wins[1]
            << " draws " << g.draws << " nostart " << g.noStart << " | avg dur " << (g.sumDurMs / n / 1000.0)
            << "s | avg dmg A " << g.sumDmg[0] / n << " B " << g.sumDmg[1] / n << " | avg heal A " << g.sumHeal[0] / n
            << " B " << g.sumHeal[1] / n << " | interrupts A " << g.sumInt[0] << " B " << g.sumInt[1] << " | cc A "
            << g.sumCc[0] << " B " << g.sumCc[1] << " | trinket A " << g.sumTrinket[0] << " B " << g.sumTrinket[1]
            << " | csv " << g.csvPath;
        Say(out.str());
        if (g.csv.is_open())
        {
            g.csv << "# " << out.str() << "\n";
            g.csv.close();
        }
        g_live = false;
        g_raw[0] = 0;
        g_raw[1] = 0;
        for (ObjectGuid const& gd : g.guid)
            if (!gd.IsEmpty())
            {
                BotTactics::SetPvpOverride(gd, -1);
                sRandomPlayerbotMgr.LogoutPlayerBot(gd);
            }
        g.st = St::Idle;
    }

    void ResetFighter(Player* p, float x, float o)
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
        bool ok = p->TeleportTo(g.mapId, x, g.y, g.z, o);
        LOG_INFO("module", "[Bench] teleport {} map {} -> {} ({:.1f},{:.1f},{:.1f}): {}", p->GetName(), p->GetMapId(),
                 g.mapId, x, g.y, g.z, ok ? "ok" : "REFUSED");
    }

    // Diagnostic + safety net while waiting for fighters to arrive.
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
        LOG_INFO("module", "[Bench] {}: inWorld={} map={} pos=({:.1f},{:.1f},{:.1f}) tpFar={} tpNear={} alive={}",
                 p->GetName(), p->IsInWorld(), p->GetMapId(), p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(),
                 p->IsBeingTeleportedFar(), p->IsBeingTeleportedNear(), p->IsAlive());
    }

    void TopUp(Player* p)
    {
        p->SetFullHealth();
        p->SetPower(POWER_MANA, p->GetMaxPower(POWER_MANA));
        p->SetPower(POWER_ENERGY, p->GetMaxPower(POWER_ENERGY));
        p->RemoveAllSpellCooldown();
    }

    void Record(char const* result, uint32 durMs, Player* a, Player* b)
    {
        float hp[2] = {a ? a->GetHealthPct() : 0.f, b ? b->GetHealthPct() : 0.f};
        g.csv << (g.round + 1) << "," << g.spec[0].name << ":" << uint32(g.spec[0].tab) << "," << g.spec[1].name
              << ":" << uint32(g.spec[1].tab) << "," << result << "," << g_endType.load() << "," << durMs;
        for (int s = 0; s < 2; ++s)
        {
            g.csv << "," << g_stats[s].dmg.load() << "," << g_stats[s].heal.load() << "," << g_stats[s].casts.load()
                  << "," << g_stats[s].interrupts.load() << "," << g_stats[s].cc.load() << ","
                  << g_stats[s].trinket.load() << "," << uint32(hp[s]);
            g.sumDmg[s] += g_stats[s].dmg.load();
            g.sumHeal[s] += g_stats[s].heal.load();
            g.sumInt[s] += g_stats[s].interrupts.load();
            g.sumCc[s] += g_stats[s].cc.load();
            g.sumTrinket[s] += g_stats[s].trinket.load();
        }
        g.csv << "\n";
        g.csv.flush();
        g.sumDurMs += durMs;
        ++g.round;
        Say("round " + std::to_string(g.round) + "/" + std::to_string(g.rounds) + ": " + result + " in " +
            std::to_string(durMs / 1000) + "s");
    }

    void Tick(uint32 diff)
    {
        if (g.st == St::Idle)
            return;
        g.stMs += diff;

        Player* a = ObjectAccessor::FindConnectedPlayer(g.guid[0]);
        Player* b = ObjectAccessor::FindConnectedPlayer(g.guid[1]);

        if (g.st != St::LoggingIn && (!a || !b))
        {
            Finish("aborted: a fighter went offline");
            return;
        }

        switch (g.st)
        {
            case St::LoggingIn:
            {
                bool ready = a && b && a->IsInWorld() && b->IsInWorld() && GET_PLAYERBOT_AI(a) && GET_PLAYERBOT_AI(b);
                if (ready)
                {
                    g.st = St::Prep;
                    g.stMs = 0;
                    break;
                }
                g.loginRearmMs += diff;
                if (g.loginRearmMs >= 5000)
                {
                    g.loginRearmMs = 0;
                    for (ObjectGuid const& gd : g.guid)
                        if (!ObjectAccessor::FindConnectedPlayer(gd))
                            sRandomPlayerbotMgr.AddPlayerBot(gd, 0);
                }
                if (g.stMs > 120000)
                    Finish("aborted: fighters did not log in");
                break;
            }
            case St::Prep:
            {
                Player* f[2] = {a, b};
                for (int s = 0; s < 2; ++s)
                {
                    PlayerbotFactory factory(f[s], 80, ITEM_QUALITY_EPIC, 0);
                    factory.Randomize(false);
                    PlayerbotFactory::InitTalentsBySpecNo(f[s], g.spec[s].tab, true);
                    if (PlayerbotAI* ai = GET_PLAYERBOT_AI(f[s]))
                        ai->ResetStrategies(false);
                    bool geared = ArenaRosterGear::EquipSeason(f[s], g.spec[s].tab, ArenaSeason(g.season));
                    Say(std::string(f[s]->GetName()) + " (" + g.spec[s].name + ":" + std::to_string(g.spec[s].tab) +
                        ") level " + std::to_string(f[s]->GetLevel()) + ", ilvl " +
                        std::to_string(uint32(f[s]->GetAverageItemLevel())) + (geared ? "" : " (season set incomplete)"));
                }
                g.st = St::Setup;
                g.stMs = 0;
                break;
            }
            case St::Setup:
            {
                g_live = false;
                g_duelStarted = false;
                g_duelEnded = false;
                g_winnerRaw = 0;
                g_endType = -1;
                g_stats[0].Reset();
                g_stats[1].Reset();
                // Alternate sides and challenger every round so neither fighter keeps a positional edge.
                bool swap = (g.round % 2) == 1;
                ResetFighter(a, swap ? g.x + g.gap / 2 : g.x - g.gap / 2, swap ? 3.14159265f : 0.0f);
                ResetFighter(b, swap ? g.x - g.gap / 2 : g.x + g.gap / 2, swap ? 0.0f : 3.14159265f);
                g.st = St::Settle;
                g.stMs = 0;
                break;
            }
            case St::Settle:
            {
                if (g.stMs < 8000)
                    break;
                if (!a->IsInWorld() || !b->IsInWorld() || a->GetMapId() != g.mapId || b->GetMapId() != g.mapId ||
                    a->IsBeingTeleported() || b->IsBeingTeleported())
                {
                    if (g.stMs >= 12000)
                    {
                        NudgeArrival(a);
                        NudgeArrival(b);
                    }
                    if (g.stMs / 5000 != (g.stMs - diff) / 5000)
                    {
                        LogWhere(a);
                        LogWhere(b);
                    }
                    if (g.stMs > 40000)
                        Finish("aborted: fighters did not arrive at the bench spot");
                    break;
                }
                if (!a->IsAlive() || !b->IsAlive())
                {
                    g.st = St::Setup;
                    break;
                }
                TopUp(a);
                TopUp(b);
                {
                    Player* challenger = (g.round % 2) == 1 ? b : a;
                    Player* challenged = challenger == a ? b : a;
                    SpellCastResult res = challenger->CastSpell(challenged, SPELL_DUEL, true);
                    if (res != SPELL_CAST_OK)
                        LOG_INFO("module", "[Bench] duel cast failed: SpellCastResult {} (area {})", uint32(res),
                                 challenger->GetAreaId());
                }
                ++g.tries;
                g.st = St::Challenge;
                g.stMs = 0;
                break;
            }
            case St::Challenge:
            {
                if (g_duelStarted)
                {
                    g_stats[0].Reset();
                    g_stats[1].Reset();
                    g_live = true;
                    g.tries = 0;
                    g.st = St::Fight;
                    g.stMs = 0;
                    break;
                }
                // Accept on B's behalf (same packet AcceptDuelAction sends) instead of relying on the
                // bot AI noticing the request: masterless bench bots do not always run "duel".
                Player* challenged = (g.round % 2) == 1 ? a : b;
                if (g.stMs >= 1500 && challenged->duel && challenged->duel->State == DUEL_STATE_CHALLENGED)
                {
                    ObjectGuid flag = challenged->GetGuidValue(PLAYER_DUEL_ARBITER);
                    if (!flag.IsEmpty())
                    {
                        WorldPacket packet(CMSG_DUEL_ACCEPTED, 8);
                        packet << flag;
                        challenged->GetSession()->HandleDuelAcceptedOpcode(packet);
                        LOG_INFO("module", "[Bench] duel accepted for {}", challenged->GetName());
                    }
                }
                if (g.stMs > 20000)
                {
                    if (a->duel)
                        a->DuelComplete(DUEL_INTERRUPTED);
                    if (g.tries < 3)
                    {
                        g.st = St::Setup;
                        g.stMs = 0;
                        break;
                    }
                    g.tries = 0;
                    ++g.noStart;
                    Record("nostart", 0, a, b);
                    g.st = g.round >= g.rounds ? St::Idle : St::Setup;
                    if (g.st == St::Idle)
                        Finish("done");
                    g.stMs = 0;
                }
                break;
            }
            case St::Fight:
            {
                bool ended = g_duelEnded.load();
                bool timeout = !ended && g.stMs > g.timeoutMs;
                if (!ended && !timeout)
                    break;
                g_live = false;
                uint32 dur = g.stMs;
                char const* result = "draw";
                if (timeout)
                {
                    if (a->duel)
                        a->DuelComplete(DUEL_INTERRUPTED);
                    ++g.draws;
                    result = "timeout";
                }
                else if (g_endType.load() == int(DUEL_WON) || g_endType.load() == int(DUEL_FLED))
                {
                    uint64 w = g_winnerRaw.load();
                    if (w == g.guid[0].GetRawValue())
                    {
                        ++g.wins[0];
                        result = "A";
                    }
                    else if (w == g.guid[1].GetRawValue())
                    {
                        ++g.wins[1];
                        result = "B";
                    }
                    else
                        ++g.draws;
                }
                else
                    ++g.draws;
                Record(result, dur, a, b);
                if (g.round >= g.rounds)
                {
                    Finish("done");
                    break;
                }
                g.st = St::Setup;
                g.stMs = 0;
                break;
            }
            case St::Idle:
                break;
        }
    }

    bool StartDuelBench(ChatHandler* handler, std::string const& sa, std::string const& sb, uint32 rounds,
                        uint32 season, int pvpMask)
    {
        if (g.st != St::Idle)
        {
            handler->SendSysMessage("Bench already running (.bench status / .bench stop).");
            return false;
        }
        SideSpec s[2];
        if (!ParseSide(sa, s[0]) || !ParseSide(sb, s[1]))
        {
            handler->SendSysMessage("Usage: .bench duel <class[:tab]> <class[:tab]> [rounds] [season 0-4] [btpvp mask 0-3: 1=A 2=B]. Classes: "
                                    "warrior paladin hunter rogue priest dk shaman mage warlock druid; tab 0-2.");
            return false;
        }
        ObjectGuid ga = PickBot(s[0].cls, ObjectGuid::Empty);
        ObjectGuid gb = PickBot(s[1].cls, ga);
        if (ga.IsEmpty() || gb.IsEmpty())
        {
            handler->SendSysMessage("No addclass characters for that class pair (Playerbots.AddClassAccountPoolSize).");
            return false;
        }

        g = BenchState();
        g.spec[0] = s[0];
        g.spec[1] = s[1];
        g.guid[0] = ga;
        g.guid[1] = gb;
        g.rounds = std::clamp<uint32>(rounds, 1, 500);
        g.season = std::min<uint32>(season, 4);
        g.mapId = sConfigMgr->GetOption<uint32>("BotTactics.Bench.MapId", 1);
        g.x = sConfigMgr->GetOption<float>("BotTactics.Bench.X", 16226.0f);
        g.y = sConfigMgr->GetOption<float>("BotTactics.Bench.Y", 16257.0f);
        g.z = sConfigMgr->GetOption<float>("BotTactics.Bench.Z", 13.2f);
        g.gap = sConfigMgr->GetOption<float>("BotTactics.Bench.Gap", 24.0f);
        g.timeoutMs = sConfigMgr->GetOption<uint32>("BotTactics.Bench.RoundTimeoutSecs", 150) * 1000;

        char stamp[32];
        std::time_t now = std::time(nullptr);
        std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", std::localtime(&now));
        std::string dir = sConfigMgr->GetOption<std::string>("LogsDir", ".");
        if (dir.empty())
            dir = ".";
        g.csvPath = dir + "/bench_" + stamp + "_" + s[0].name + std::to_string(s[0].tab) + "_vs_" + s[1].name +
                    std::to_string(s[1].tab) + ".csv";
        g.csv.open(g.csvPath, std::ios::out | std::ios::trunc);
        g.csv << "round,A,B,result,end_type,duration_ms,"
                 "A_dmg,A_heal,A_casts,A_interrupts,A_cc,A_trinket,A_hp_end,"
                 "B_dmg,B_heal,B_casts,B_interrupts,B_cc,B_trinket,B_hp_end\n";

        g_raw[0] = ga.GetRawValue();
        g_raw[1] = gb.GetRawValue();
        // "bt pvp" per side: mask bit 0 = A, bit 1 = B; -1 = follow the global switch.
        BotTactics::SetPvpOverride(ga, pvpMask < 0 ? -1 : ((pvpMask & 1) ? 1 : 0));
        BotTactics::SetPvpOverride(gb, pvpMask < 0 ? -1 : ((pvpMask & 2) ? 1 : 0));
        g.pvpMask = pvpMask;
        for (ObjectGuid const& gd : g.guid)
            if (!ObjectAccessor::FindConnectedPlayer(gd))
                sRandomPlayerbotMgr.AddPlayerBot(gd, 0);
        g.st = St::LoggingIn;
        g.stMs = 0;

        std::string msg = "Bench started: " + s[0].name + ":" + std::to_string(s[0].tab) + " (guid " +
                          std::to_string(ga.GetCounter()) + ") vs " + s[1].name + ":" + std::to_string(s[1].tab) +
                          " (guid " + std::to_string(gb.GetCounter()) + "), " + std::to_string(g.rounds) +
                          " rounds, season " + std::to_string(g.season) + ". CSV: " + g.csvPath;
        handler->SendSysMessage(msg);
        Say(msg);
        return true;
    }
}

class BotTacticsBenchCommand : public CommandScript
{
public:
    BotTacticsBenchCommand() : CommandScript("BotTacticsBenchCommand") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable benchTable = {
            {"duel", HandleDuel, SEC_GAMEMASTER, Console::Yes},
            {"status", HandleStatus, SEC_GAMEMASTER, Console::Yes},
            {"stop", HandleStop, SEC_GAMEMASTER, Console::Yes},
        };
        static ChatCommandTable root = {
            {"bench", benchTable},
        };
        return root;
    }

    static bool HandleDuel(ChatHandler* handler, std::string a, std::string b, Optional<uint32> rounds,
                           Optional<uint32> season, Optional<uint32> pvpMask)
    {
        return StartDuelBench(handler, a, b, rounds.value_or(10), season.value_or(1),
                              pvpMask ? int(std::min<uint32>(*pvpMask, 3)) : -1);
    }

    static bool HandleStatus(ChatHandler* handler)
    {
        std::ostringstream out;
        out << "Bench: " << StName(g.st);
        if (g.st != St::Idle)
            out << " | " << g.spec[0].name << ":" << uint32(g.spec[0].tab) << " vs " << g.spec[1].name << ":"
                << uint32(g.spec[1].tab) << " | round " << g.round << "/" << g.rounds << " | wins A " << g.wins[0]
                << " B " << g.wins[1] << " draws " << g.draws << " | " << g.csvPath;
        handler->SendSysMessage(out.str());
        return true;
    }

    static bool HandleStop(ChatHandler* handler)
    {
        if (g.st == St::Idle)
        {
            handler->SendSysMessage("Bench is idle.");
            return true;
        }
        Player* a = ObjectAccessor::FindConnectedPlayer(g.guid[0]);
        if (a && a->duel)
            a->DuelComplete(DUEL_INTERRUPTED);
        Finish("stopped by command");
        handler->SendSysMessage("Bench stopped.");
        return true;
    }
};

class BotTacticsBenchWorld : public WorldScript
{
public:
    BotTacticsBenchWorld() : WorldScript("BotTacticsBenchWorld", {WORLDHOOK_ON_UPDATE}) {}

    void OnUpdate(uint32 diff) override { Tick(diff); }
};

class BotTacticsBenchPlayer : public PlayerScript
{
public:
    BotTacticsBenchPlayer()
        : PlayerScript("BotTacticsBenchPlayer", {PLAYERHOOK_ON_DUEL_START, PLAYERHOOK_ON_DUEL_END, PLAYERHOOK_ON_SPELL_CAST})
    {
    }

    void OnPlayerDuelStart(Player* p1, Player* p2) override
    {
        if (SideOf(p1) >= 0 && SideOf(p2) >= 0)
            g_duelStarted = true;
    }

    void OnPlayerDuelEnd(Player* winner, Player* loser, DuelCompleteType type) override
    {
        if (SideOf(winner) < 0 || SideOf(loser) < 0)
            return;
        g_winnerRaw = winner->GetGUID().GetRawValue();
        g_endType = int(type);
        g_duelEnded = true;
    }

    void OnPlayerSpellCast(Player* player, Spell* spell, bool /*skipCheck*/) override
    {
        if (!g_live || !spell)
            return;
        int side = SideOf(player);
        if (side < 0)
            return;
        SpellInfo const* info = spell->GetSpellInfo();
        if (!info)
            return;
        ++g_stats[side].casts;
        if (info->HasEffect(SPELL_EFFECT_INTERRUPT_CAST))
            ++g_stats[side].interrupts;
        if (info->GetAllEffectsMechanicMask() & CC_MECHANIC_MASK)
            ++g_stats[side].cc;
        if (info->Id == 42292 || info->Id == 59752 || info->Id == 7744)
            ++g_stats[side].trinket;
    }
};

class BotTacticsBenchUnit : public UnitScript
{
public:
    BotTacticsBenchUnit() : UnitScript("BotTacticsBenchUnit", true, {UNITHOOK_ON_DAMAGE, UNITHOOK_ON_HEAL}) {}

    void OnDamage(Unit* attacker, Unit* victim, uint32& damage) override
    {
        if (!g_live)
            return;
        int side = SideOf(attacker);
        if (side >= 0 && SideOf(victim) == 1 - side)
            g_stats[side].dmg += damage;
    }

    void OnHeal(Unit* healer, Unit* receiver, uint32& gain) override
    {
        if (!g_live)
            return;
        int side = SideOf(healer);
        if (side >= 0 && SideOf(receiver) == side)
            g_stats[side].heal += gain;
    }
};

void AddSC_bot_tactics_bench()
{
    new BotTacticsBenchCommand();
    new BotTacticsBenchWorld();
    new BotTacticsBenchPlayer();
    new BotTacticsBenchUnit();
}
