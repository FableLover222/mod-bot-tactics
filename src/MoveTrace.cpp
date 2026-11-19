/*
 * mod-bot-tactics - MoveTrace: what a client is told about a bot's movement (diagnostic, default off).
 *
 * Why: the owner sees bots (druid "Eki" in arena, a mage in the open world) "teleport" / rubber-band on his client
 * while the server-side position (fight recorder, 200 ms) is smooth. The client only knows what the movement
 * packets say, so this hooks ServerScript::OnPacketSent (fires for every session, bots included) and, for one
 * observer, keeps a model of the client's view of every bot in sight:
 *   - SMSG_MONSTER_MOVE: the unit follows that path, at constant speed, for the packet's duration;
 *   - MSG_MOVE_* (heartbeat, set speed, teleport ...): the unit stands at the packet position and, with
 *     FORWARD / BACKWARD / STRAFE flags, runs along its orientation at its speed (client dead reckoning).
 * Each new packet's position is compared with where that model had the unit at that moment: the difference is the
 * snap the client shows. Lines go to <LogsDir>/MoveTrace.log; MSG_MOVE_* packets about a moving bot also log
 * the call stack (Windows, rate-limited per stack) so we see who sent them.
 *
 * Keys: BotTactics.MoveTrace.Enable (0), BotTactics.MoveTrace.Observer ("" = every session with a real client
 * socket; else comma-separated character names, e.g. a bench bot), BotTactics.MoveTrace.MinSnap (1.0 yd, smaller
 * snaps are counted, not logged), BotTactics.MoveTrace.Stacks (1).
 */
#include "BotTactics.h"

#include "Config.h"
#include "GameTime.h"
#include "Log.h"
#include "MoveSpline.h"
#include "ObjectAccessor.h"
#include "Opcodes.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "ServerFacade.h"
#include "Timer.h"
#include "World.h"
#include "WorldPacket.h"
#include "WorldSession.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")
#endif

namespace
{
    std::atomic<bool> g_enable{false};
    std::mutex g_mutex;
    std::set<std::string> g_observers; // empty = real clients
    float g_minSnap = 1.0f;
    bool g_stacks = true;
    FILE* g_file = nullptr;

    enum class OpKind : uint8 { None, MonsterMove, Status, SplineSpeed, Self };
    std::array<OpKind, NUM_MSG_TYPES> g_kind{};
    std::array<std::string, NUM_MSG_TYPES> g_name{};
    bool g_kindReady = false;

    struct Vec { float x = 0, y = 0, z = 0; };

    struct ClientView
    {
        // spline
        bool spline = false;
        std::vector<Vec> pts;
        uint32 startMs = 0, durMs = 0;
        // status
        Vec pos;
        float o = 0;
        uint32 flags = 0;
        uint32 recvMs = 0;
        bool known = false;
    };

    struct Stats
    {
        uint32 mm = 0, stops = 0, status = 0, statusWhileSpline = 0, snaps1 = 0, snaps3 = 0, snaps8 = 0;
        float maxSnap = 0;
    };

    std::unordered_map<uint64, ClientView> g_views; // key = observer low << 32 | mover low
    std::map<std::string, Stats> g_stats;            // mover name
    std::unordered_map<uint32, uint32> g_stackCount; // stack hash -> count
    uint32 g_lastSummary = 0;

    void Out(std::string const& s)
    {
        if (!g_file)
        {
            std::string dir = sConfigMgr->GetOption<std::string>("LogsDir", "");
            if (!dir.empty() && dir.back() != '/' && dir.back() != '\\')
                dir += '/';
            g_file = std::fopen((dir + "MoveTrace.log").c_str(), "a");
            if (!g_file)
                return;
        }
        std::fprintf(g_file, "%u %s\n", getMSTime(), s.c_str());
        std::fflush(g_file);
    }

    void BuildKinds()
    {
        for (uint32 i = 0; i < NUM_MSG_TYPES; ++i)
        {
            std::string n = GetOpcodeNameForLogging(Opcodes(i));
            std::string bare = n.size() > 1 ? n.substr(1, n.find(' ') - 1) : n;
            g_name[i] = bare;
            OpKind k = OpKind::None;
            if (bare == "SMSG_MONSTER_MOVE")
                k = OpKind::MonsterMove;
            else if (bare.rfind("MSG_MOVE_", 0) == 0 && bare.find("ACK") == std::string::npos &&
                     bare != "MSG_MOVE_WORLDPORT_ACK" && bare != "MSG_MOVE_TIME_SKIPPED" &&
                     bare != "MSG_MOVE_TELEPORT_ACK")
                k = OpKind::Status;
            else if (bare.rfind("SMSG_SPLINE_", 0) == 0)
                k = OpKind::SplineSpeed;
            else if (bare.rfind("SMSG_FORCE_", 0) == 0 || bare.rfind("SMSG_MOVE_", 0) == 0)
                k = OpKind::Self;
            g_kind[i] = k;
        }
        g_kindReady = true;
    }

    float Dist2(Vec const& a, Vec const& b) { return std::hypot(a.x - b.x, a.y - b.y); }

    // where the client draws the unit at nowMs; dirOut = direction of travel (radians) if moving
    Vec Predict(ClientView const& v, uint32 nowMs, Player* mover, float* dirOut)
    {
        if (v.spline && !v.pts.empty())
        {
            if (v.pts.size() == 1 || v.durMs == 0)
                return v.pts.back();
            float total = 0;
            for (size_t i = 1; i < v.pts.size(); ++i)
                total += std::hypot(v.pts[i].x - v.pts[i - 1].x, v.pts[i].y - v.pts[i - 1].y);
            float frac = std::min(1.0f, float(getMSTimeDiff(v.startMs, nowMs)) / float(v.durMs));
            float want = total * frac, run = 0;
            for (size_t i = 1; i < v.pts.size(); ++i)
            {
                float seg = std::hypot(v.pts[i].x - v.pts[i - 1].x, v.pts[i].y - v.pts[i - 1].y);
                if (run + seg >= want || i + 1 == v.pts.size())
                {
                    float f = seg > 0.001f ? std::min(1.0f, (want - run) / seg) : 1.0f;
                    if (dirOut && frac < 1.0f)
                        *dirOut = std::atan2(v.pts[i].y - v.pts[i - 1].y, v.pts[i].x - v.pts[i - 1].x);
                    return Vec{v.pts[i - 1].x + (v.pts[i].x - v.pts[i - 1].x) * f,
                               v.pts[i - 1].y + (v.pts[i].y - v.pts[i - 1].y) * f,
                               v.pts[i - 1].z + (v.pts[i].z - v.pts[i - 1].z) * f};
                }
                run += seg;
            }
            return v.pts.back();
        }
        Vec p = v.pos;
        float dt = float(getMSTimeDiff(v.recvMs, nowMs)) / 1000.0f;
        float fwd = 0, side = 0;
        if (v.flags & MOVEMENTFLAG_FORWARD)
            fwd = mover ? mover->GetSpeed(MOVE_RUN) : 7.0f;
        else if (v.flags & MOVEMENTFLAG_BACKWARD)
            fwd = -(mover ? mover->GetSpeed(MOVE_RUN_BACK) : 4.5f);
        if (v.flags & MOVEMENTFLAG_STRAFE_LEFT)
            side = mover ? mover->GetSpeed(MOVE_RUN) : 7.0f;
        else if (v.flags & MOVEMENTFLAG_STRAFE_RIGHT)
            side = -(mover ? mover->GetSpeed(MOVE_RUN) : 7.0f);
        if (fwd != 0 || side != 0)
        {
            dt = std::min(dt, 10.0f);
            p.x += (std::cos(v.o) * fwd + std::cos(v.o + float(M_PI) / 2) * side) * dt;
            p.y += (std::sin(v.o) * fwd + std::sin(v.o + float(M_PI) / 2) * side) * dt;
            if (dirOut)
                *dirOut = std::atan2(std::sin(v.o) * fwd + std::sin(v.o + float(M_PI) / 2) * side,
                                     std::cos(v.o) * fwd + std::cos(v.o + float(M_PI) / 2) * side);
        }
        return p;
    }

    std::string Stack()
    {
#ifdef _WIN32
        void* frames[28];
        ULONG hash = 0;
        USHORT n = CaptureStackBackTrace(3, 28, frames, &hash);
        uint32& cnt = g_stackCount[hash];
        ++cnt;
        if (cnt > 3 && (cnt & (cnt - 1)) != 0) // first 3, then at powers of two
            return " stack#" + std::to_string(hash) + " x" + std::to_string(cnt);
        static bool init = false;
        HANDLE proc = GetCurrentProcess();
        if (!init)
        {
            SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
            SymInitialize(proc, nullptr, TRUE);
            init = true;
        }
        std::ostringstream ss;
        ss << " stack#" << hash << " x" << cnt << " <";
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
        int shown = 0;
        for (USHORT i = 0; i < n && shown < 14; ++i)
        {
            SYMBOL_INFO* si = reinterpret_cast<SYMBOL_INFO*>(buf);
            si->SizeOfStruct = sizeof(SYMBOL_INFO);
            si->MaxNameLen = 255;
            DWORD64 disp = 0;
            if (SymFromAddr(proc, DWORD64(frames[i]), &disp, si))
            {
                std::string nm = si->Name;
                if (nm.find("MoveTrace") != std::string::npos || nm.find("ScriptMgr") != std::string::npos ||
                    nm.find("SendPacket") != std::string::npos || nm.find("SendMessageToSet") != std::string::npos ||
                    nm.find("Visit") != std::string::npos || nm.find("ScriptRegistry") != std::string::npos)
                    continue;
                ss << nm;
                IMAGEHLP_LINE64 line{};
                line.SizeOfStruct = sizeof(line);
                DWORD ld = 0;
                if (SymGetLineFromAddr64(proc, DWORD64(frames[i]), &ld, &line))
                {
                    std::string f = line.FileName ? line.FileName : "";
                    size_t sl = f.find_last_of("/\\");
                    ss << '@' << (sl == std::string::npos ? f : f.substr(sl + 1)) << ':' << line.LineNumber;
                }
                ss << " | ";
                ++shown;
            }
        }
        ss << '>';
        return ss.str();
#else
        return "";
#endif
    }

    bool ReadPacked(WorldPacket& p, uint64& g)
    {
        try { p.readPackGUID(g); } catch (...) { return false; }
        return true;
    }

    void Summary(uint32 now)
    {
        if (getMSTimeDiff(g_lastSummary, now) < 30000)
            return;
        g_lastSummary = now;
        for (auto const& [name, s] : g_stats)
        {
            char b[320];
            std::snprintf(b, sizeof(b),
                          "SUMMARY %s monster_move %u (stops %u) status %u status_while_spline %u snaps>=1 %u >=3 %u "
                          ">=8 %u max %.1f",
                          name.c_str(), s.mm, s.stops, s.status, s.statusWhileSpline, s.snaps1, s.snaps3, s.snaps8,
                          s.maxSnap);
            Out(b);
        }
        g_stats.clear();
    }

    void Handle(WorldSession* session, WorldPacket const& packet)
    {
        uint16 opc = packet.GetOpcode();
        if (opc >= NUM_MSG_TYPES)
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_kindReady)
            BuildKinds();
        OpKind kind = g_kind[opc];
        if (kind == OpKind::None)
            return;
        Player* obs = session ? session->GetPlayer() : nullptr;
        if (!obs)
            return;
        if (g_observers.empty() ? session->IsSocketClosed() : !g_observers.count(obs->GetName()))
            return;

        WorldPacket p(packet);
        p.rpos(0);
        uint64 raw = 0;
        if (!ReadPacked(p, raw))
            return;
        ObjectGuid guid(raw);
        if (!guid.IsPlayer() || guid == obs->GetGUID())
            return; // bots are players; the observer's own packets are its own business
        Player* mover = ObjectAccessor::FindPlayer(guid);
        std::string name = mover ? mover->GetName() : ("guid" + std::to_string(guid.GetCounter()));
        uint32 now = getMSTime();
        uint64 key = (uint64(obs->GetGUID().GetCounter()) << 32) | guid.GetCounter();
        ClientView& v = g_views[key];
        Stats& st = g_stats[name];
        float dir = -100.0f;
        Vec pred = v.known ? Predict(v, now, mover, &dir) : Vec{};
        bool srvSpline = mover && mover->movespline && !mover->movespline->Finalized();
        char b[700];
        std::string extra;

        try
        {
            if (kind == OpKind::MonsterMove)
            {
                uint8 unk;
                Vec s;
                uint32 id;
                uint8 type;
                p >> unk >> s.x >> s.y >> s.z >> id >> type;
                float snap = v.known ? Dist2(pred, s) : 0.0f;
                ++st.mm;
                if (type == 1)
                {
                    ++st.stops;
                    v = ClientView{};
                    v.known = true;
                    v.pos = s;
                    v.recvMs = now;
                    extra = "STOP";
                }
                else
                {
                    if (type == 2) { float a, c, d; p >> a >> c >> d; }
                    else if (type == 3) { uint64 t; p >> t; }
                    else if (type == 4) { float a; p >> a; }
                    uint32 flags, dur, count;
                    p >> flags;
                    if (flags & 0x00200000) { uint8 an; uint32 t; p >> an >> t; }
                    p >> dur;
                    if (flags & 0x00000800) { float a; uint32 t; p >> a >> t; }
                    p >> count;
                    std::vector<Vec> pts{s};
                    if (flags & (0x00002000 | 0x00040000))
                    {
                        for (uint32 i = 0; i < count && i < 512; ++i)
                        {
                            Vec q;
                            p >> q.x >> q.y >> q.z;
                            pts.push_back(q);
                        }
                    }
                    else
                    {
                        Vec dst;
                        p >> dst.x >> dst.y >> dst.z;
                        Vec mid{(s.x + dst.x) / 2, (s.y + dst.y) / 2, (s.z + dst.z) / 2};
                        for (uint32 i = 1; i < count && i < 512; ++i)
                        {
                            uint32 pk;
                            p >> pk;
                            auto sx = [](int32 val, int bits) { int32 m = 1 << (bits - 1); return (val ^ m) - m; };
                            float ox = sx(int32(pk & 0x7FF), 11) * 0.25f;
                            float oy = sx(int32((pk >> 11) & 0x7FF), 11) * 0.25f;
                            float oz = sx(int32((pk >> 22) & 0x3FF), 10) * 0.25f;
                            pts.push_back(Vec{mid.x - ox, mid.y - oy, mid.z - oz});
                        }
                        pts.push_back(dst);
                    }
                    float len = 0;
                    for (size_t i = 1; i < pts.size(); ++i)
                        len += std::hypot(pts[i].x - pts[i - 1].x, pts[i].y - pts[i - 1].y);
                    v = ClientView{};
                    v.known = true;
                    v.spline = true;
                    v.pts = pts;
                    v.startMs = now;
                    v.durMs = dur;
                    v.pos = s;
                    v.recvMs = now;
                    std::snprintf(b, sizeof(b), "MOVE id %u type %u dur %u pts %zu len %.1f spd %.1f dest %.1f,%.1f,%.1f",
                                  id, type, dur, pts.size(), len, dur ? len * 1000.0f / dur : 0.0f, pts.back().x,
                                  pts.back().y, pts.back().z);
                    extra = b;
                }
                if (snap > 0.0f)
                {
                    if (snap >= 1.0f) ++st.snaps1;
                    if (snap >= 3.0f) ++st.snaps3;
                    if (snap >= 8.0f) ++st.snaps8;
                    st.maxSnap = std::max(st.maxSnap, snap);
                }
                if (snap >= g_minSnap || g_minSnap <= 0.0f)
                {
                    std::snprintf(b, sizeof(b), "SNAP %.1f obs %s mover %s SMSG_MONSTER_MOVE start %.1f,%.1f client %.1f,%.1f %s",
                                  snap, obs->GetName().c_str(), name.c_str(), s.x, s.y, pred.x, pred.y, extra.c_str());
                    Out(b);
                }
                else
                {
                    std::snprintf(b, sizeof(b), "pkt obs %s mover %s SMSG_MONSTER_MOVE snap %.1f %s", obs->GetName().c_str(),
                                  name.c_str(), snap, extra.c_str());
                    Out(b);
                }
            }
            else if (kind == OpKind::Status)
            {
                uint32 flags, time;
                uint16 flags2;
                Vec s;
                float o;
                p >> flags >> flags2 >> time >> s.x >> s.y >> s.z >> o;
                float snap = v.known ? Dist2(pred, s) : 0.0f;
                ++st.status;
                bool wasSpline = v.spline;
                if (srvSpline || wasSpline)
                    ++st.statusWhileSpline;
                float dAng = -1;
                if (dir > -99.0f)
                {
                    dAng = std::fabs(o - dir);
                    while (dAng > float(M_PI)) dAng = std::fabs(dAng - 2 * float(M_PI));
                }
                v = ClientView{};
                v.known = true;
                v.pos = s;
                v.o = o;
                v.flags = flags;
                v.recvMs = now;
                if (snap >= 1.0f) ++st.snaps1;
                if (snap >= 3.0f) ++st.snaps3;
                if (snap >= 8.0f) ++st.snaps8;
                st.maxSnap = std::max(st.maxSnap, snap);
                bool moving = flags & (MOVEMENTFLAG_FORWARD | MOVEMENTFLAG_BACKWARD | MOVEMENTFLAG_STRAFE_LEFT |
                                       MOVEMENTFLAG_STRAFE_RIGHT);
                std::snprintf(b, sizeof(b),
                              "%s %.1f obs %s mover %s %s flags 0x%X%s pos %.1f,%.1f o %.2f client %.1f,%.1f "
                              "travel_vs_facing %.2f srv_spline %d client_spline %d srvspd %.1f",
                              snap >= g_minSnap ? "SNAP" : "pkt", snap, obs->GetName().c_str(), name.c_str(),
                              g_name[opc].c_str(), flags, moving ? " MOVING" : "", s.x, s.y, o, pred.x, pred.y, dAng,
                              srvSpline ? 1 : 0, wasSpline ? 1 : 0, mover ? mover->GetSpeed(MOVE_RUN) : 0.0f);
                std::string line = b;
                if (g_stacks && (srvSpline || wasSpline || moving || snap >= g_minSnap))
                    line += Stack();
                Out(line);
            }
            else if (kind == OpKind::SplineSpeed)
            {
                std::snprintf(b, sizeof(b), "pkt obs %s mover %s %s srv_spline %d", obs->GetName().c_str(),
                              name.c_str(), g_name[opc].c_str(), srvSpline ? 1 : 0);
                Out(b);
            }
        }
        catch (...)
        {
        }
        Summary(now);
    }

    class MoveTraceServer : public ServerScript
    {
    public:
        MoveTraceServer() : ServerScript("bt_movetrace_server", {SERVERHOOK_ON_PACKET_SENT}) {}

        void OnPacketSent(WorldSession* session, WorldPacket const& packet) override
        {
            if (!g_enable.load(std::memory_order_relaxed))
                return;
            Handle(session, packet);
        }
    };

    class MoveTraceWorld : public WorldScript
    {
    public:
        MoveTraceWorld() : WorldScript("bt_movetrace_world", {WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_STARTUP}) {}
        void OnAfterConfigLoad(bool) override { Load(); }
        void OnStartup() override { Load(); }

        static void Load()
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_enable = sConfigMgr->GetOption<bool>("BotTactics.MoveTrace.Enable", false, false);
            g_minSnap = sConfigMgr->GetOption<float>("BotTactics.MoveTrace.MinSnap", 1.0f, false);
            g_stacks = sConfigMgr->GetOption<bool>("BotTactics.MoveTrace.Stacks", true, false);
            g_observers.clear();
            std::stringstream ss(sConfigMgr->GetOption<std::string>("BotTactics.MoveTrace.Observer", "", false));
            std::string item;
            while (std::getline(ss, item, ','))
            {
                item.erase(0, item.find_first_not_of(" \t"));
                item.erase(item.find_last_not_of(" \t") + 1);
                if (!item.empty())
                    g_observers.insert(item);
            }
            g_views.clear();
            ServerFacade::smoothMove = sConfigMgr->GetOption<bool>("BotTactics.SmoothMove.Enable", false, false);
            if (g_enable)
                LOG_INFO("module", "mod-bot-tactics: MoveTrace on ({} observer names)", g_observers.size());
            LOG_INFO("module", "mod-bot-tactics: SmoothMove {}", ServerFacade::smoothMove ? "on" : "off");
        }
    };
}

void AddSC_bot_tactics_movetrace()
{
    new MoveTraceServer();
    new MoveTraceWorld();
}
