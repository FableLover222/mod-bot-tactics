/*
 * mod-bot-tactics - fight recorder implementation (see FightRecorder.h). Included ONCE, at the end of
 * PvpTelemetry.cpp (keeps the module's source list unchanged). Everything lives in namespace FrImpl.
 */

#include "FightRecorder.h"

#include "Bag.h"
#include "Battleground.h"
#include "Chat.h"
#include "Config.h"
#include "GameTime.h"
#include "Item.h"
#include "Log.h"
#include "Map.h"
#include "MoveSpline.h"
#include "ObjectAccessor.h"
#include "Pet.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "Spell.h"
#include "SpellAuraEffects.h"
#include "SpellAuras.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "Timer.h"

#include "AiFactory.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <algorithm>
#include <cstdio>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_set>

namespace FrImpl
{
    constexpr uint32 frBENCHL = 8;  // lanes 0-7: arena / duel bench
    constexpr uint32 frMAXL = 16;  // lanes 8-15: duels with a real player on a live realm (BotTactics.Recorder.PlayerDuels)
    constexpr uint32 frMAXU = 24;  // units per lane (players + pets)
    constexpr uint32 frSAMPLE_MS = 200;
    constexpr size_t frFLUSH_BYTES = 256 * 1024;

    constexpr uint64 frMb(Mechanics m) { return 1ULL << m; }
    constexpr uint64 frHARD_MASK = frMb(MECHANIC_CHARM) | frMb(MECHANIC_DISORIENTED) | frMb(MECHANIC_FEAR) | frMb(MECHANIC_SLEEP) |
                                 frMb(MECHANIC_STUN) | frMb(MECHANIC_KNOCKOUT) | frMb(MECHANIC_POLYMORPH) |
                                 frMb(MECHANIC_BANISH) | frMb(MECHANIC_HORROR) | frMb(MECHANIC_SAPPED);
    constexpr uint64 frROOTM = frMb(MECHANIC_ROOT) | frMb(MECHANIC_FREEZE);
    constexpr uint64 frSILM = frMb(MECHANIC_SILENCE);
    constexpr uint64 frDISM = frMb(MECHANIC_DISARM);
    constexpr uint64 frSNAREM = frMb(MECHANIC_SNARE);
    constexpr uint64 frEVENT_MASK = frHARD_MASK | frROOTM | frSILM | frDISM | frSNAREM;

    // Interrupts (first ranks): Kick, Pummel, Shield Bash, Mind Freeze, Counterspell, Wind Shear, Silencing Shot,
    // Strangulate, Spell Lock (felhunter), Arcane Torrent.
    uint32 const frINTERRUPTS[] = {1766, 6552, 72, 47528, 2139, 57994, 34490, 47476, 19244, 28730};

    // Key defensives (first ranks) shown as "df".
    uint32 const frDEFENSIVES[] = {642,   498,   1022,  6940,  1044,  31821, 45438, 66,    48792, 48707, 51052, 49039,
                                 5277,  31224, 1856,  22812, 61336, 33206, 47585, 47788, 871,   12975, 23920, 55694,
                                 46924, 19263, 5384,  53271, 30823, 8178,  6229,  42292, 59752, 7744,  20594, 18499,
                                 3411,  10060, 64205, 34471, 19574, 2983,  11305, 26669, 1784,  58984};

    char const* frMechName(uint32 m)
    {
        switch (m)
        {
            case MECHANIC_CHARM: return "charm";
            case MECHANIC_DISORIENTED: return "disorient";
            case MECHANIC_FEAR: return "fear";
            case MECHANIC_SLEEP: return "sleep";
            case MECHANIC_STUN: return "stun";
            case MECHANIC_KNOCKOUT: return "incap";
            case MECHANIC_POLYMORPH: return "poly";
            case MECHANIC_BANISH: return "banish";
            case MECHANIC_HORROR: return "horror";
            case MECHANIC_SAPPED: return "sap";
            case MECHANIC_ROOT: return "root";
            case MECHANIC_FREEZE: return "freeze";
            case MECHANIC_SILENCE: return "silence";
            case MECHANIC_DISARM: return "disarm";
            case MECHANIC_SNARE: return "snare";
            default: return "other";
        }
    }

    char const* frFirstMechName(uint64 mask)
    {
        // hard CC first, then root / silence / disarm / snare
        static uint32 const order[] = {MECHANIC_STUN,   MECHANIC_POLYMORPH, MECHANIC_FEAR,   MECHANIC_HORROR,
                                       MECHANIC_SAPPED, MECHANIC_KNOCKOUT,  MECHANIC_SLEEP,  MECHANIC_DISORIENTED,
                                       MECHANIC_CHARM,  MECHANIC_BANISH,    MECHANIC_FREEZE, MECHANIC_ROOT,
                                       MECHANIC_SILENCE, MECHANIC_DISARM,   MECHANIC_SNARE};
        for (uint32 m : order)
            if (mask & (1ULL << m))
                return frMechName(m);
        return "other";
    }

    uint64 frNowMs() { return uint64(GameTime::GetGameTimeMS().count()); }

    // --- background writer ---
    struct frWriter
    {
        std::mutex m;
        std::condition_variable cv;
        std::deque<std::pair<std::string, std::string>> q; // (path, data) appended
        std::thread th;
        bool stop = false;
        bool started = false;

        void Run()
        {
            std::unique_lock<std::mutex> lk(m);
            while (true)
            {
                cv.wait(lk, [this] { return stop || !q.empty(); });
                if (q.empty() && stop)
                    return;
                auto job = std::move(q.front());
                q.pop_front();
                lk.unlock();
                std::ofstream f(job.first, std::ios::out | std::ios::app | std::ios::binary);
                if (f.is_open())
                    f.write(job.second.data(), std::streamsize(job.second.size()));
                lk.lock();
            }
        }

        void Push(std::string const& path, std::string&& data)
        {
            if (data.empty())
                return;
            std::lock_guard<std::mutex> lk(m);
            if (!started)
            {
                started = true;
                th = std::thread([this] { Run(); });
            }
            q.emplace_back(path, std::move(data));
            cv.notify_one();
        }

        ~frWriter()
        {
            {
                std::lock_guard<std::mutex> lk(m);
                stop = true;
            }
            cv.notify_one();
            if (th.joinable())
                th.join();
        }
    };
    frWriter frg_writer;

    struct frURec
    {
        ObjectGuid guid;
        std::string id, name, spec;
        char side = 'A';
        bool healer = false;
        bool pet = false;
        bool alive = true;
        bool havePrev = false;
        float px = 0, py = 0;
        uint32 lastActMs = 0;
        uint32 interrupts[4] = {}; // known interrupt spell ids (players) / pet spell ids
        uint32 nInt = 0;
        int lastHitBy = -1;        // unit index of the last interrupt / silence / stun caster on this unit
        uint64 lastHitMs = 0;
        uintptr_t lastBrkAura = 0;
        uint64 dmgDone = 0;        // damage dealt to the other side this match (sample field "dmg")
        uint64 healDone = 0;       // effective healing (no overheal) given to our own side this match (sample field "hl")
        uint64 dmgTaken = 0;       // damage taken from the other side (player duel summary)
        int lastDmgFrom = -1;      // unit index of the last damage source (other side)
        uint64 lastDmgMs = 0;
    };

    struct frLRec
    {
        std::mutex mx;
        bool active = false;
        uint64 startMs = 0;
        uint32 lastSampleMs = 0;
        std::string path;
        std::string buf;
        frURec u[frMAXU];
        bool duel = false;         // player-duel lane (extra sample fields, spell names, aura events)
        ObjectGuid duelA, duelB;   // the two duelists
        int pkind = 0;             // player lane: 0 duel, 1 arena (whole match), 2 dynamic (world PvP / battleground, around the human)
        uint32 bgInst = 0;         // arena: battleground instance id
        uint64 lastActive = 0;     // dynamic: last ms the human was in a PvP fight
        std::unordered_set<uint32> named; // spell ids already given an "sn" line
        uint32 n = 0;
    };

    frLRec frg_lanes[frMAXL];
    std::atomic<uint64> frg_raw[frMAXL * frMAXU];
    std::atomic<uint32> frg_activeLanes{0};
    int frg_override = -1; // -1 config, 0 off, 1 on
    bool frg_cdOn = false;  // BotTactics.Recorder.Cooldowns: "cd" line per player at match end (loss analyzer)

    // Cooldowns checked by the "cd" line on top of frDEFENSIVES (first ranks): Lay on Hands, Desperate Prayer, Shield
    // Block, Retaliation, Vampiric Blood, Rune Tap, Frenzied Regeneration, Feint, War Stomp, Gift of the Naaru,
    // Arcane Torrent, Will of the Forsaken already in frDEFENSIVES.
    uint32 const frCDEXTRA[] = {633, 19236, 2565, 20230, 55233, 48982, 22842, 1966, 20549, 28880, 28730};
    uint32 frg_tickAcc = 0;
    std::unordered_set<uint32> frg_def;
    std::map<uint32, std::vector<std::pair<float, float>>> frg_obstacles;

    // ---- duels with a real player (BotTactics.Recorder.PlayerDuels) ----
    // 0 off, 1 every duel with a real player (or self-bot), 2 every duel (bot vs bot too: bench test). Refreshed by
    // frTick every 5 s, so the map-thread hooks never read the config.
    std::atomic<int> frg_pdMode{0};     // BotTactics.Recorder.RealPlayer
    std::atomic<uint32> frg_rpFlags{15}; // 1 duels, 2 arena, 4 battleground, 8 world PvP
    std::atomic<uint64> frg_testRaw{0}; // BotTactics.Recorder.TestPlayer (a bot counted as a human, bench tests)
    uint32 frg_scanAcc = 0;
    std::atomic<uint32> frg_duelLanes{0}; // active lanes >= frBENCHL
    struct frDuelEv
    {
        bool start = false;
        ObjectGuid a, b;      // start: the two duelists; end: winner / loser
        int type = 0;         // DuelCompleteType (end)
    };
    std::mutex frg_dqm;
    std::deque<frDuelEv> frg_dq;
    uint32 frg_pdAcc = 5000;
    constexpr uint64 frDUEL_MAX_MS = 15 * 60 * 1000;

    // ---- small JSON helpers ----
    void frEsc(std::string& out, std::string const& s)
    {
        out += '"';
        for (char c : s)
        {
            if (c == '"' || c == '\\')
            {
                out += '\\';
                out += c;
            }
            else if (uint8(c) < 0x20)
                out += ' ';
            else
                out += c;
        }
        out += '"';
    }

    void frNum(std::string& out, char const* key, double v, int dec)
    {
        char b[64];
        std::snprintf(b, sizeof(b), ",\"%s\":%.*f", key, dec, v);
        out += b;
    }

    void frInt(std::string& out, char const* key, int64 v)
    {
        char b[64];
        std::snprintf(b, sizeof(b), ",\"%s\":%lld", key, (long long)v);
        out += b;
    }

    void frStr(std::string& out, char const* key, std::string const& v)
    {
        out += ",\"";
        out += key;
        out += "\":";
        frEsc(out, v);
    }

    void frBeginLine(std::string& out, uint32 t)
    {
        char b[32];
        std::snprintf(b, sizeof(b), "{\"t\":%u", t);
        out += b;
    }

    // ---- lookups (any thread) ----
    int frRawIndex(uint64 raw)
    {
        if (!raw || !frg_activeLanes.load(std::memory_order_relaxed))
            return -1;
        for (uint32 i = 0; i < frMAXL * frMAXU; ++i)
            if (frg_raw[i].load(std::memory_order_relaxed) == raw)
                return int(i);
        return -1;
    }

    // Unit -> global index (lane * frMAXU + unit). A pet that is not registered yet maps to its owner.
    int frIndexOf(Unit const* u)
    {
        if (!u)
            return -1;
        int i = frRawIndex(u->GetGUID().GetRawValue());
        if (i >= 0)
            return i;
        if (!u->IsPlayer())
            if (ObjectGuid o = u->GetCharmerOrOwnerGUID())
                return frRawIndex(o.GetRawValue());
        return -1;
    }

    std::string frIdOfRaw(frLRec const& L, uint64 raw)
    {
        if (!raw)
            return std::string();
        for (uint32 i = 0; i < L.n; ++i)
            if (L.u[i].guid.GetRawValue() == raw)
                return L.u[i].id;
        return "?";
    }

    std::string frIdOfUnit(frLRec const& L, Unit const* u)
    {
        if (!u)
            return std::string();
        std::string id = frIdOfRaw(L, u->GetGUID().GetRawValue());
        if (id == "?" && !u->IsPlayer())
            if (ObjectGuid o = u->GetCharmerOrOwnerGUID())
            {
                std::string oid = frIdOfRaw(L, o.GetRawValue());
                if (oid != "?")
                    return oid + "p";
            }
        return id;
    }

    // the unit's own id (a pet not yet registered: owner id + "p")
    std::string frSelfId(frLRec const& L, int gidx, Unit const* u)
    {
        frURec const& r = L.u[gidx % frMAXU];
        if (r.guid == u->GetGUID())
            return r.id;
        return r.id + "p";
    }

    // player-duel lanes: the spell's name once per lane, so a replay is readable without the DBC
    void frNameSp(frLRec& L, uint32 sp)
    {
        if (!L.duel || !sp || !L.named.insert(sp).second)
            return;
        SpellInfo const* si = sSpellMgr->GetSpellInfo(sp);
        frBeginLine(L.buf, uint32(frNowMs() - L.startMs));
        L.buf += ",\"e\":\"sn\"";
        frInt(L.buf, "sp", sp);
        frStr(L.buf, "n", si && si->SpellName[0] ? std::string(si->SpellName[0]) : std::string("?"));
        L.buf += "}\n";
    }

    // player-duel lanes: every visible aura applied / removed on a duelist (buffs, DoTs, stealth, absorbs, trinkets)
    void frGenericAura(Unit* unit, Aura const* aura, bool apply, int mode)
    {
        SpellInfo const* si = aura->GetSpellInfo();
        if (si->IsPassive() || si->HasAttribute(SPELL_ATTR0_DO_NOT_DISPLAY))
            return;
        int vi = frIndexOf(unit);
        if (vi < 0 || vi / int(frMAXU) < int(frBENCHL))
            return;
        frLRec& L = frg_lanes[vi / frMAXU];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active || !L.duel)
            return;
        frNameSp(L, si->Id);
        frBeginLine(L.buf, uint32(frNowMs() - L.startMs));
        L.buf += apply ? ",\"e\":\"ba\"" : ",\"e\":\"br\"";
        frStr(L.buf, "u", frSelfId(L, vi, unit));
        frInt(L.buf, "sp", si->Id);
        if (apply)
        {
            frStr(L.buf, "by", frIdOfRaw(L, aura->GetCasterGUID().GetRawValue()));
            frInt(L.buf, "pos", si->IsPositive() ? 1 : 0);
            frInt(L.buf, "d", aura->GetDuration());
        }
        else
            frInt(L.buf, "rm", mode);
        L.buf += "}\n";
    }

    void frFlushIfBig(frLRec& L)
    {
        if (L.buf.size() >= frFLUSH_BYTES)
        {
            std::string data;
            data.swap(L.buf);
            frg_writer.Push(L.path, std::move(data));
        }
    }

    bool frIsHealerSpec(uint8 cls, uint8 tab)
    {
        return (cls == CLASS_PRIEST && tab <= 1) || (cls == CLASS_PALADIN && tab == 0) ||
               (cls == CLASS_SHAMAN && tab == 2) || (cls == CLASS_DRUID && tab == 2);
    }

    void frKnownInterrupts(Unit* u, frURec& r)
    {
        r.nInt = 0;
        for (uint32 first : frINTERRUPTS)
        {
            uint32 known = 0;
            for (SpellInfo const* s = sSpellMgr->GetSpellInfo(first); s; s = s->GetNextRankSpell())
            {
                bool has = false;
                if (Player* p = u->ToPlayer())
                    has = p->HasSpell(s->Id);
                else if (Pet* pet = u->ToPet())
                    has = pet->HasSpell(s->Id);
                if (has)
                    known = s->Id;
            }
            if (known && r.nInt < 4)
                r.interrupts[r.nInt++] = known;
        }
    }

    // ms until the unit's first interrupt is ready; -1 = it has none
    int32 frInterruptReadyMs(Unit* u, frURec const& r, uint32& spell)
    {
        int32 best = -1;
        spell = 0;
        for (uint32 i = 0; i < r.nInt; ++i)
        {
            int32 ms = 0;
            if (Player* p = u->ToPlayer())
                ms = int32(p->GetSpellCooldownDelay(r.interrupts[i]));
            else if (u->HasSpellCooldown(r.interrupts[i]))
                ms = 9999;
            if (best < 0 || ms < best)
            {
                best = ms;
                spell = r.interrupts[i];
            }
        }
        return best;
    }

    void frAddUnitToLane(frLRec& L, uint32 lane, Unit* u, std::string const& id, std::string const& spec, char side,
                       bool healer, bool pet)
    {
        if (L.n >= frMAXU)
            return;
        frURec& r = L.u[L.n];
        r = frURec();
        r.guid = u->GetGUID();
        r.id = id;
        r.name = u->GetName();
        r.spec = spec;
        r.side = side;
        r.healer = healer;
        r.pet = pet;
        frKnownInterrupts(u, r);
        frg_raw[lane * frMAXU + L.n] = r.guid.GetRawValue();
        ++L.n;
    }

    // ---- sampling (world thread, lane locked) ----
    void frSampleUnit(frLRec& L, uint32 t, frURec& r, Unit* u, Unit* healer)
    {
        std::string& o = L.buf;
        frBeginLine(o, t);
        frStr(o, "u", r.id);
        bool alive = u->IsAlive() && !u->HasAura(27827); // Spirit of Redemption counts as dead
        if (!alive)
        {
            frInt(o, "dd", 1);
            o += "}\n";
            if (r.alive)
            {
                r.alive = false;
                frBeginLine(o, t);
                o += ",\"e\":\"die\"";
                frStr(o, "u", r.id);
                o += "}\n";
            }
            r.havePrev = false;
            return;
        }
        r.alive = true;
        float x = u->GetPositionX(), y = u->GetPositionY(), ori = u->GetOrientation();
        frNum(o, "x", x, 2);
        frNum(o, "y", y, 2);
        frNum(o, "z", u->GetPositionZ(), 2);
        frNum(o, "o", ori, 3);
        frInt(o, "hp", int64(u->GetHealthPct() + 0.5f));
        Powers pt = u->getPowerType();
        uint32 maxp = u->GetMaxPower(pt);
        frInt(o, "pw", maxp ? int64(100.0 * u->GetPower(pt) / maxp + 0.5) : 0);
        if (L.duel)
        {
            frInt(o, "hpa", int64(u->GetHealth()));
            if (u->HasStealthAura())
                frInt(o, "st", 1);
            if (u->IsInCombat())
                frInt(o, "cmb", 1);
        }

        Unit* tgt = nullptr;
        if (ObjectGuid tg = u->GetTarget())
            tgt = ObjectAccessor::GetUnit(*u, tg);
        if (!tgt)
            tgt = u->GetVictim();
        if (tgt)
        {
            frStr(o, "tg", frIdOfUnit(L, tgt));
            frNum(o, "d", u->GetDistance(tgt), 1);
            frInt(o, "los", u->IsWithinLOSInMap(tgt) ? 1 : 0);
            frInt(o, "inf", u->HasInArc(float(M_PI), tgt) ? 1 : 0);
            if (L.duel && tgt != u && !tgt->CanSeeOrDetect(u))
                frInt(o, "hid", 1); // the target cannot see us (stealth / vanish)
        }
        if (healer && healer != u && healer->IsAlive())
        {
            frInt(o, "lh", u->IsWithinLOSInMap(healer) ? 1 : 0);
            frNum(o, "dh", u->GetDistance(healer), 1);
        }

        // cast / channel
        if (Spell* s = u->GetCurrentSpell(CURRENT_GENERIC_SPELL))
        {
            if (s->getState() == SPELL_STATE_PREPARING)
            {
                frInt(o, "cs", s->GetSpellInfo()->Id);
                frInt(o, "cr", s->GetCastTimeRemaining());
            }
        }
        if (Spell* s = u->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
        {
            if (s->getState() == SPELL_STATE_CASTING || s->getState() == SPELL_STATE_PREPARING)
            {
                frInt(o, "ch", s->GetSpellInfo()->Id);
                frInt(o, "cr", s->GetCastTimeRemaining());
            }
        }
        // auto attack on AND the victim in melee range (GetVictim alone stays set at any distance)
        if (Unit* v = u->GetVictim())
            if (u->IsWithinMeleeRange(v))
                frInt(o, "aa", 1);
        if (u->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
            frInt(o, "as", 1);
        // hunter: main-hand swing timer while melee attacking (a jump up between samples = a swing; HUNTER_MELEE_R1.md)
        if (u->getClass() == CLASS_HUNTER && u->HasUnitState(UNIT_STATE_MELEE_ATTACKING))
            frInt(o, "at", u->getAttackTimer(BASE_ATTACK));

        // movement: flags + geometric direction relative to facing
        uint32 mf = u->GetUnitMovementFlags();
        bool spline = u->movespline && !u->movespline->Finalized();
        std::string fl;
        if (mf & MOVEMENTFLAG_FORWARD) fl += 'F';
        if (mf & MOVEMENTFLAG_BACKWARD) fl += 'B';
        if (mf & (MOVEMENTFLAG_STRAFE_LEFT | MOVEMENTFLAG_STRAFE_RIGHT)) fl += 'S';
        if (spline) fl += 'p';
        if (!fl.empty())
            frStr(o, "mf", fl);
        if (r.havePrev)
        {
            float dx = x - r.px, dy = y - r.py;
            float dist = std::sqrt(dx * dx + dy * dy);
            if (dist > 0.25f) // > 1.25 yd/s
            {
                float ang = std::atan2(dy, dx) - ori;
                while (ang > float(M_PI)) ang -= float(2 * M_PI);
                while (ang < -float(M_PI)) ang += float(2 * M_PI);
                float a = std::fabs(ang);
                frStr(o, "mv", a < float(M_PI) / 4 ? "F" : a > 3 * float(M_PI) / 4 ? "B" : "S");
                frNum(o, "spd", dist * 1000.0f / frSAMPLE_MS, 1);
            }
        }
        r.px = x;
        r.py = y;
        r.havePrev = true;

        // CC / root / silence / defensives
        int32 hardRem = 0, rootRem = 0, silRem = 0, disRem = 0;
        char const* hardName = nullptr;
        uint32 hardSpell = 0;
        std::string df;
        for (auto const& kv : u->GetAppliedAuras())
        {
            AuraApplication const* app = kv.second;
            Aura const* a = app->GetBase();
            SpellInfo const* si = a->GetSpellInfo();
            if (!app->IsPositive())
            {
                uint64 mm = si->GetAllEffectsMechanicMask();
                if (mm & frEVENT_MASK)
                {
                    int32 rem = a->GetDuration() < 0 ? 99999 : a->GetDuration();
                    if ((mm & frHARD_MASK) && rem > hardRem)
                    {
                        hardRem = rem;
                        hardName = frFirstMechName(mm & frHARD_MASK);
                        hardSpell = si->Id;
                    }
                    if ((mm & frROOTM) && rem > rootRem)
                        rootRem = rem;
                    if ((mm & frSILM) && rem > silRem)
                        silRem = rem;
                    if ((mm & frDISM) && rem > disRem)
                        disRem = rem;
                }
            }
            else if (frg_def.count(si->GetFirstRankSpell()->Id))
            {
                if (!df.empty())
                    df += ',';
                df += std::to_string(si->GetFirstRankSpell()->Id);
            }
        }
        if (hardName)
        {
            frStr(o, "cc", hardName);
            frInt(o, "ccr", hardRem);
            frInt(o, "ccs", hardSpell);
        }
        if (rootRem)
            frInt(o, "rt", rootRem);
        if (silRem)
            frInt(o, "sil", silRem);
        if (disRem)
            frInt(o, "dis", disRem);
        int32 rate = int32(u->GetSpeedRate(MOVE_RUN) * 100.0f + 0.5f);
        if (rate != 100)
            frInt(o, "sr", rate);
        int im = 0;
        if (u->HasAuraType(SPELL_AURA_SCHOOL_IMMUNITY)) im |= 1;
        if (u->HasAuraType(SPELL_AURA_DAMAGE_IMMUNITY)) im |= 2;
        if (u->HasAuraType(SPELL_AURA_MECHANIC_IMMUNITY)) im |= 4;
        if (im)
            frInt(o, "im", im);
        if (!df.empty())
        {
            o += ",\"df\":[";
            o += df;
            o += "]";
        }
        uint32 ik = 0;
        int32 ir = frInterruptReadyMs(u, r, ik);
        if (ir >= 0)
        {
            frInt(o, "ir", ir);
            frInt(o, "ik", ik);
        }
        if (r.dmgDone)
        {
            frInt(o, "dmg", int64(r.dmgDone));
        }
        if (r.healDone)
            frInt(o, "hl", int64(r.healDone));

        // bot decision
        if (Player* p = u->ToPlayer())
            if (PlayerbotAI* ai = GET_PLAYERBOT_AI(p))
                if (ai->lastExecMs && ai->lastExecMs != r.lastActMs)
                {
                    r.lastActMs = ai->lastExecMs;
                    frStr(o, "act", ai->lastExecAction);
                    frStr(o, "trg", ai->lastExecTrigger);
                }
        o += "}\n";
        if (L.duel)
        {
            for (auto ct : {CURRENT_GENERIC_SPELL, CURRENT_CHANNELED_SPELL})
                if (Spell* cs = u->GetCurrentSpell(ct))
                    frNameSp(L, cs->GetSpellInfo()->Id);
            frNameSp(L, hardSpell);
        }
    }

    void frSampleLane(uint32 lane, frLRec& L)
    {
        uint32 t = uint32(frNowMs() - L.startMs);
        // register pets that appeared (world thread: safe to touch players)
        uint32 bots = L.n;
        for (uint32 i = 0; i < bots; ++i)
        {
            frURec& r = L.u[i];
            if (r.pet)
                continue;
            Player* p = ObjectAccessor::FindConnectedPlayer(r.guid);
            if (!p || !p->IsInWorld())
                continue;
            if (Pet* pet = p->GetPet())
            {
                bool known = false;
                for (uint32 k = 0; k < L.n; ++k)
                    if (L.u[k].guid == pet->GetGUID())
                        known = true;
                if (!known && L.n < frMAXU)
                {
                    // a re-summoned pet gets a new guid: reuse the id
                    frAddUnitToLane(L, lane, pet, r.id + "p", "pet", r.side, false, true);
                    std::string& o = L.buf;
                    frBeginLine(o, t);
                    o += ",\"e\":\"pet\"";
                    frStr(o, "u", r.id + "p");
                    frStr(o, "name", pet->GetName());
                    frInt(o, "entry", pet->GetEntry());
                    o += "}\n";
                }
            }
        }
        // healer per side
        Unit* healer[2] = {nullptr, nullptr};
        for (uint32 i = 0; i < L.n; ++i)
            if (L.u[i].healer && !healer[L.u[i].side == 'A' ? 0 : 1])
                healer[L.u[i].side == 'A' ? 0 : 1] = ObjectAccessor::FindConnectedPlayer(L.u[i].guid);
        for (uint32 i = 0; i < L.n; ++i)
        {
            frURec& r = L.u[i];
            Unit* u = nullptr;
            if (!r.pet)
                u = ObjectAccessor::FindConnectedPlayer(r.guid);
            else
            {
                // pet: through its owner (same map)
                for (uint32 k = 0; k < L.n && !u; ++k)
                    if (!L.u[k].pet && L.u[k].side == r.side && r.id == L.u[k].id + "p")
                        if (Player* ow = ObjectAccessor::FindConnectedPlayer(L.u[k].guid))
                            if (Pet* pet = ow->GetPet())
                                if (pet->GetGUID() == r.guid)
                                    u = pet;
            }
            if (!u || !u->IsInWorld())
                continue;
            frSampleUnit(L, t, r, u, healer[r.side == 'A' ? 0 : 1]);
        }
        frFlushIfBig(L);
    }

    void frProcessDuelEvents(); // defined after the API (needs MatchStart / MatchEnd)
    void frScanPlayers();

    void frTick(uint32 diff)
    {
        frg_pdAcc += diff;
        if (frg_pdAcc >= 5000)
        {
            frg_pdAcc = 0;
            frg_pdMode = sConfigMgr->GetOption<int32>("BotTactics.Recorder.RealPlayer", 0);
            uint32 fl = 0;
            fl |= sConfigMgr->GetOption<bool>("BotTactics.Recorder.RealPlayer.Duels", true) ? 1 : 0;
            fl |= sConfigMgr->GetOption<bool>("BotTactics.Recorder.RealPlayer.Arena", true) ? 2 : 0;
            fl |= sConfigMgr->GetOption<bool>("BotTactics.Recorder.RealPlayer.Bg", true) ? 4 : 0;
            fl |= sConfigMgr->GetOption<bool>("BotTactics.Recorder.RealPlayer.World", true) ? 8 : 0;
            frg_rpFlags = fl;
            std::string tn = sConfigMgr->GetOption<std::string>("BotTactics.Recorder.TestPlayer", "");
            Player* tp = tn.empty() ? nullptr : ObjectAccessor::FindPlayerByName(tn);
            frg_testRaw = tp ? tp->GetGUID().GetRawValue() : 0;
        }
        frProcessDuelEvents();
        frg_scanAcc += diff;
        if (frg_scanAcc >= 1000 && frg_pdMode.load() > 0)
        {
            frg_scanAcc = 0;
            frScanPlayers();
        }
        if (!frg_activeLanes.load())
            return;
        frg_tickAcc += diff;
        if (frg_tickAcc < frSAMPLE_MS)
            return;
        frg_tickAcc = 0;
        uint32 stale = 0; // duel lanes to close (bit per lane)
        for (uint32 l = 0; l < frMAXL; ++l)
        {
            frLRec& L = frg_lanes[l];
            std::lock_guard<std::mutex> lk(L.mx);
            if (!L.active)
                continue;
            frSampleLane(l, L);
            if (L.duel && L.pkind == 0 && (frNowMs() - L.startMs > frDUEL_MAX_MS || !ObjectAccessor::FindConnectedPlayer(L.duelA) ||
                           !ObjectAccessor::FindConnectedPlayer(L.duelB)))
                stale |= 1u << l;
        }
        for (uint32 l = frBENCHL; l < frMAXL; ++l)
            if (stale & (1u << l))
                FightRecorder::MatchEnd(l, frNowMs() - frg_lanes[l].startMs > frDUEL_MAX_MS ? "timeout" : "left",
                                        frNowMs() - frg_lanes[l].startMs);
    }

    void frRecountActive()
    {
        uint32 n = 0;
        for (uint32 l = 0; l < frMAXL; ++l)
            n += frg_lanes[l].active ? 1 : 0; // world thread; hooks only read the atomic
        frg_activeLanes = n;
        uint32 d = 0;
        for (uint32 l = frBENCHL; l < frMAXL; ++l)
            d += frg_lanes[l].active ? 1 : 0;
        frg_duelLanes = d;
    }

    // Loss analyzer: which defensives / racials / on-use items (trinkets, potions, healthstones) a player still had
    // ready when the match ended. "rdy" / "cdn" = class spells ready / on cooldown (first-rank ids), "irdy" / "icdn" =
    // item on-use spells (spell ids), "pot" = a potion was used this combat. World thread, lane locked.
    void frCooldownLine(frLRec& L, uint32 t, frURec const& r, Player* p)
    {
        std::string rdy, cdn, irdy, icdn;
        auto add = [](std::string& s, uint32 id)
        {
            if (!s.empty())
                s += ',';
            s += std::to_string(id);
        };
        std::unordered_set<uint32> seen;
        auto spell = [&](uint32 first)
        {
            uint32 known = 0;
            for (SpellInfo const* s = sSpellMgr->GetSpellInfo(first); s; s = s->GetNextRankSpell())
                if (p->HasSpell(s->Id))
                    known = s->Id;
            if (!known || !seen.insert(first).second)
                return;
            add(p->HasSpellCooldown(known) ? cdn : rdy, first);
        };
        for (uint32 id : frDEFENSIVES)
            if (SpellInfo const* si = sSpellMgr->GetSpellInfo(id))
                spell(si->GetFirstRankSpell()->Id);
        for (uint32 id : frCDEXTRA)
            spell(id);
        std::unordered_set<uint32> iseen;
        auto item = [&](Item* it)
        {
            if (!it)
                return;
            ItemTemplate const* proto = it->GetTemplate();
            for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
            {
                _Spell const& sp = proto->Spells[i];
                if (sp.SpellId <= 0 || sp.SpellTrigger != ITEM_SPELLTRIGGER_ON_USE || !iseen.insert(uint32(sp.SpellId)).second)
                    continue;
                add(p->HasSpellCooldown(uint32(sp.SpellId)) ? icdn : irdy, uint32(sp.SpellId));
            }
        };
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
            item(p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot));
        for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
            if (Item* it = p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                if (it->GetTemplate()->Class == ITEM_CLASS_CONSUMABLE)
                    item(it);
        for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END; ++bag)
            if (Bag* b = p->GetBagByPos(bag))
                for (uint32 slot = 0; slot < b->GetBagSize(); ++slot)
                    if (Item* it = b->GetItemByPos(uint8(slot)))
                        if (it->GetTemplate()->Class == ITEM_CLASS_CONSUMABLE)
                            item(it);
        std::string& o = L.buf;
        frBeginLine(o, t);
        o += ",\"e\":\"cd\"";
        frStr(o, "u", r.id);
        o += ",\"rdy\":[" + rdy + "],\"cdn\":[" + cdn + "],\"irdy\":[" + irdy + "],\"icdn\":[" + icdn + "]";
        frInt(o, "pot", p->GetLastPotionId() ? 1 : 0);
        o += "}\n";
    }

    void frCloseLane(uint32 lane, frLRec& L, std::string const& result, uint64 durMs)
    {
        // caller holds L.mx
        frBeginLine(L.buf, uint32(frNowMs() - L.startMs));
        frInt(L.buf, "end", 1);
        frStr(L.buf, "result", result);
        frInt(L.buf, "dur", int64(durMs));
        L.buf += "}\n";
        std::string data;
        data.swap(L.buf);
        frg_writer.Push(L.path, std::move(data));
        L.active = false;
        for (uint32 i = 0; i < frMAXU; ++i)
            frg_raw[lane * frMAXU + i] = 0;
        L.n = 0;
    }
}

// ---------------------------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------------------------

bool FightRecorder::Enabled()
{
    if (FrImpl::frg_override >= 0)
        return FrImpl::frg_override == 1;
    return sConfigMgr->GetOption<bool>("BotTactics.Recorder.Enable", false);
}

std::vector<std::pair<float, float>> const& FightRecorder::Obstacles(Map* map, float cx, float cy, float cz)
{
    static std::vector<std::pair<float, float>> const empty;
    if (!map)
        return empty;
    auto it = FrImpl::frg_obstacles.find(map->GetId());
    if (it != FrImpl::frg_obstacles.end())
        return it->second;
    std::vector<std::pair<float, float>>& out = FrImpl::frg_obstacles[map->GetId()];
    uint32 phase = PHASEMASK_NORMAL;
    for (float dx = -50.0f; dx <= 50.0f; dx += 2.0f)
        for (float dy = -50.0f; dy <= 50.0f; dy += 2.0f)
        {
            float x = cx + dx, y = cy + dy;
            float hi = map->GetHeight(phase, x, y, cz + 25.0f, true, 60.0f);
            if (hi <= INVALID_HEIGHT + 1.0f)
                continue;
            float lo = map->GetHeight(phase, x, y, cz + 2.0f, true, 10.0f);
            if (lo <= INVALID_HEIGHT + 1.0f || hi - lo > 2.5f)
                out.emplace_back(x, y);
        }
    LOG_INFO("module", "[Recorder] map {}: {} obstacle cells around ({:.1f},{:.1f},{:.1f})", map->GetId(), out.size(),
             cx, cy, cz);
    return out;
}

std::string FightRecorder::MatchStart(uint32 lane, std::string const& matchId, std::vector<UnitDesc> const& units,
                                      Map* map, std::string const& mapKey, float cx, float cy, float cz,
                                      std::string const& extraHeader)
{
    using namespace FrImpl; // names are fr-prefixed (shares a TU with PvpTelemetry.cpp)
    if (lane >= frMAXL || (lane < frBENCHL && !Enabled()))
        return std::string();
    frg_cdOn = sConfigMgr->GetOption<bool>("BotTactics.Recorder.Cooldowns", false);
    if (frg_def.empty())
        for (uint32 id : frDEFENSIVES)
            if (SpellInfo const* si = sSpellMgr->GetSpellInfo(id))
                frg_def.insert(si->GetFirstRankSpell()->Id);

    std::string dir = sConfigMgr->GetOption<std::string>("LogsDir", ".");
    if (dir.empty())
        dir = ".";
    dir += "/replays";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    frLRec& L = frg_lanes[lane];
    std::lock_guard<std::mutex> lk(L.mx);
    if (L.active)
        frCloseLane(lane, L, "superseded", 0);
    L.buf.clear();
    L.duel = lane >= frBENCHL;
    L.named.clear();
    L.duelA = L.duelB = ObjectGuid::Empty;
    L.n = 0;
    L.path = dir + "/" + matchId + ".jsonl";
    {
        // truncate
        std::ofstream f(L.path, std::ios::out | std::ios::trunc);
    }
    for (UnitDesc const& d : units)
    {
        Player* p = ObjectAccessor::FindConnectedPlayer(d.guid);
        if (!p)
            continue;
        frAddUnitToLane(L, lane, p, d.id, d.spec, d.side, frIsHealerSpec(d.cls, d.tab), false);
        if (Pet* pet = p->GetPet())
            frAddUnitToLane(L, lane, pet, d.id + "p", "pet", d.side, false, true);
    }

    std::string& o = L.buf;
    o += "{\"hdr\":1";
    frStr(o, "match", matchId);
    frInt(o, "map", map ? map->GetId() : 0);
    frStr(o, "mapKey", mapKey);
    frInt(o, "lane", lane + 1);
    frInt(o, "sampleMs", frSAMPLE_MS);
    std::string compA, compB;
    for (UnitDesc const& d : units)
        (d.side == 'A' ? compA : compB) += ((d.side == 'A' ? compA : compB).empty() ? "" : "+") + d.spec;
    o += ",\"comp\":{\"A\":";
    frEsc(o, compA);
    o += ",\"B\":";
    frEsc(o, compB);
    o += "}";
    o += ",\"units\":[";
    for (uint32 i = 0; i < L.n; ++i)
    {
        frURec const& r = L.u[i];
        o += i ? ",{" : "{";
        o += "\"id\":";
        frEsc(o, r.id);
        frStr(o, "name", r.name);
        frStr(o, "spec", r.spec);
        o += ",\"side\":\"";
        o += r.side;
        o += "\"";
        frInt(o, "guid", int64(r.guid.GetCounter()));
        frInt(o, "healer", r.healer ? 1 : 0);
        frInt(o, "pet", r.pet ? 1 : 0);
        o += "}";
    }
    o += "]";
    char b[128];
    std::snprintf(b, sizeof(b), ",\"center\":[%.2f,%.2f,%.2f]", cx, cy, cz);
    o += b;
    o += ",\"obstacles\":[";
    bool first = true;
    if (lane < frBENCHL) // player duels: no obstacle grid (cheap, and the timeline does not draw a map)
        for (auto const& c : Obstacles(map, cx, cy, cz))
    {
        std::snprintf(b, sizeof(b), "%s[%.0f,%.0f]", first ? "" : ",", c.first, c.second);
        o += b;
        first = false;
    }
    o += "],\"cell\":2";
    o += ",\"intRange\":{";
    first = true;
    for (uint32 id : frINTERRUPTS)
        for (SpellInfo const* s = sSpellMgr->GetSpellInfo(id); s; s = s->GetNextRankSpell())
        {
            std::snprintf(b, sizeof(b), "%s\"%u\":%.1f", first ? "" : ",", s->Id, s->GetMaxRange(false));
            o += b;
            first = false;
        }
    o += "}";
    if (!extraHeader.empty())
    {
        o += ",";
        o += extraHeader;
    }
    o += "}\n";
    L.startMs = frNowMs();
    L.active = true;
    frRecountActive();
    return L.path;
}

void FightRecorder::Mark(uint32 lane, std::string const& name, std::string const& extra)
{
    using namespace FrImpl; // names are fr-prefixed (shares a TU with PvpTelemetry.cpp)
    if (lane >= frMAXL)
        return;
    frLRec& L = frg_lanes[lane];
    std::lock_guard<std::mutex> lk(L.mx);
    if (!L.active)
        return;
    frBeginLine(L.buf, uint32(frNowMs() - L.startMs));
    L.buf += ",\"e\":\"mk\"";
    frStr(L.buf, "n", name);
    if (!extra.empty())
    {
        L.buf += ",";
        L.buf += extra;
    }
    L.buf += "}\n";
}

void FightRecorder::MatchEnd(uint32 lane, std::string const& result, uint64 durMs)
{
    using namespace FrImpl; // names are fr-prefixed (shares a TU with PvpTelemetry.cpp)
    if (lane >= frMAXL)
        return;
    {
        frLRec& L = frg_lanes[lane];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active)
            return;
        frSampleLane(lane, L); // final state
        if ((frg_cdOn || L.duel) && result != "abort")
        {
            uint32 t = uint32(frNowMs() - L.startMs);
            for (uint32 i = 0; i < L.n; ++i)
                if (!L.u[i].pet)
                    if (Player* p = ObjectAccessor::FindConnectedPlayer(L.u[i].guid))
                        frCooldownLine(L, t, L.u[i], p);
        }
        frCloseLane(lane, L, result, durMs);
    }
    frRecountActive();
}

void FightRecorder::Discard(uint32 lane)
{
    MatchEnd(lane, "abort", 0);
}

bool FightRecorder::HandleCommand(ChatHandler* handler, std::string const& args)
{
    using namespace FrImpl; // names are fr-prefixed (shares a TU with PvpTelemetry.cpp)
    std::string a;
    for (char c : args)
        if (!std::isspace(static_cast<unsigned char>(c)))
            a += char(std::tolower(static_cast<unsigned char>(c)));
    if (a == "on" || a == "off")
    {
        frg_override = a == "on" ? 1 : 0;
        handler->SendSysMessage(std::string("Fight recorder ") + a + " (from the next match).");
        return true;
    }
    std::string msg = std::string("Fight recorder: ") + (Enabled() ? "on" : "off") +
                      (frg_override < 0 ? " (config BotTactics.Recorder.Enable)" : " (set by command)") +
                      " | lanes recording " + std::to_string(frg_activeLanes.load());
    handler->SendSysMessage(msg);
    return true;
}

// ---------------------------------------------------------------------------------------------
// PvP fights with a real player (BotTactics.Recorder.RealPlayer): duels, arena matches, battlegrounds, world PvP.
// Duels are hook driven (the PlayerScript only queues start / end); the rest is found by a 1 s scan of the real players
// on the world thread (frScanPlayers). Lanes 8-15, header "kind": "pduel" / "parena" / "pdyn".
//   pduel   one duel, 2 players (+ pets)
//   parena  the whole arena match, every player of the match
//   pdyn    battleground / world PvP: the human, his group, and the enemy players who fight him within 40 yd
//           ("join" events when more units come in; ends 12 s after the last fight activity)
// Extras over the bench format: spell names ("sn"), every aura ("ba" / "br"), a "snap" of every unit at the start,
// stealth / combat / "hid" (target cannot see us) in the samples, "duelend" (duels), "cd" lines at the end.
// ---------------------------------------------------------------------------------------------

namespace FrImpl
{
    bool frHuman(Player* p)
    {
        if (!p)
            return false;
        uint64 t = frg_testRaw.load(std::memory_order_relaxed);
        if (t && p->GetGUID().GetRawValue() == t)
            return true;
        return p->GetSession() && (IsRealPlayer(p) || IsSelfBot(p));
    }

    std::string frSpecOf(Player* p)
    {
        static char const* const names[] = {"?",      "warrior", "paladin", "hunter", "rogue", "priest",
                                            "dk",     "shaman",  "mage",    "warlock", "?",    "druid"};
        uint8 c = p->getClass();
        return std::string(c < 12 ? names[c] : "?") + ":" + std::to_string(AiFactory::GetPlayerSpecTab(p));
    }

    std::string frClean(std::string s)
    {
        for (char& c : s)
            if (!std::isalnum(static_cast<unsigned char>(c)))
                c = '_';
        return s;
    }

    std::string frStamp()
    {
        char stamp[32];
        std::time_t now = std::time(nullptr);
        std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", std::localtime(&now));
        return stamp;
    }

    uint32 frFreeLane()
    {
        for (uint32 l = frBENCHL; l < frMAXL; ++l)
            if (!frg_lanes[l].active)
                return l;
        LOG_INFO("module", "[Recorder] PvP fight not recorded: all {} player lanes busy", frMAXL - frBENCHL);
        return frMAXL;
    }

    // hp / power and every aura already up, per registered unit (lane locked)
    void frSnapshot(frLRec& L)
    {
        for (uint32 i = 0; i < L.n; ++i)
        {
            if (L.u[i].pet)
                continue;
            Player* p = ObjectAccessor::FindConnectedPlayer(L.u[i].guid);
            if (!p || !p->IsInWorld())
                continue;
            for (Unit* u : {static_cast<Unit*>(p), static_cast<Unit*>(p->GetPet())})
            {
                if (!u)
                    continue;
                int ui = -1;
                for (uint32 k = 0; k < L.n; ++k)
                    if (L.u[k].guid == u->GetGUID())
                        ui = int(k);
                if (ui < 0)
                    continue;
                std::vector<uint32> ids;
                for (auto const& kv : u->GetAppliedAuras())
                {
                    SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
                    if (!si->IsPassive() && !si->HasAttribute(SPELL_ATTR0_DO_NOT_DISPLAY))
                        ids.push_back(si->Id);
                }
                for (uint32 sp : ids)
                    frNameSp(L, sp);
                std::string& o = L.buf;
                frBeginLine(o, uint32(frNowMs() - L.startMs));
                o += ",\"e\":\"snap\"";
                frStr(o, "u", L.u[ui].id);
                frInt(o, "hpa", int64(u->GetHealth()));
                frInt(o, "hpm", int64(u->GetMaxHealth()));
                Powers pt = u->getPowerType();
                frInt(o, "pt", int(pt));
                frInt(o, "pwa", int64(u->GetPower(pt)));
                frInt(o, "pwm", int64(u->GetMaxPower(pt)));
                frInt(o, "lvl", u->GetLevel());
                o += ",\"au\":[";
                for (size_t k = 0; k < ids.size(); ++k)
                    o += (k ? "," : "") + std::to_string(ids[k]);
                o += "]}\n";
            }
        }
    }

    // a unit that joins a running lane (dynamic fights); lane locked
    void frJoinUnit(frLRec& L, uint32 lane, Player* x, char side)
    {
        uint32 cnt = 0;
        for (uint32 k = 0; k < L.n; ++k)
            if (!L.u[k].pet && L.u[k].side == side)
                ++cnt;
        std::string id = std::string(1, side) + std::to_string(cnt + 1);
        uint32 before = L.n;
        frAddUnitToLane(L, lane, x, id, frSpecOf(x), side, frIsHealerSpec(x->getClass(), AiFactory::GetPlayerSpecTab(x)), false);
        if (L.n == before)
            return;
        if (Pet* pet = x->GetPet())
            frAddUnitToLane(L, lane, pet, id + "p", "pet", side, false, true);
        std::string& o = L.buf;
        frBeginLine(o, uint32(frNowMs() - L.startMs));
        o += ",\"e\":\"join\"";
        frStr(o, "u", id);
        frStr(o, "name", x->GetName());
        frStr(o, "spec", frSpecOf(x));
        o += ",\"side\":\"";
        o += side;
        o += "\"";
        frInt(o, "lvl", x->GetLevel());
        frInt(o, "hpa", int64(x->GetHealth()));
        frInt(o, "hpm", int64(x->GetMaxHealth()));
        o += "}\n";
    }

    // ---- duel ----
    void frDuelBegin(ObjectGuid ga, ObjectGuid gb)
    {
        int mode = frg_pdMode.load();
        if (mode <= 0 || !(frg_rpFlags.load() & 1))
            return;
        Player* pa = ObjectAccessor::FindConnectedPlayer(ga);
        Player* pb = ObjectAccessor::FindConnectedPlayer(gb);
        if (!pa || !pb || !pa->IsInWorld() || !pb->IsInWorld())
            return;
        bool ha = frHuman(pa), hb = frHuman(pb);
        if (mode < 2 && !ha && !hb)
            return;
        if (!ha && hb)
            std::swap(pa, pb);
        if (frIndexOf(pa) >= 0 || frIndexOf(pb) >= 0) // a bench lane already records them
            return;
        uint32 lane = frFreeLane();
        if (lane >= frMAXL)
            return;
        std::vector<FightRecorder::UnitDesc> units;
        units.push_back({pa->GetGUID(), "A1", frSpecOf(pa), pa->getClass(), AiFactory::GetPlayerSpecTab(pa), 'A'});
        units.push_back({pb->GetGUID(), "B1", frSpecOf(pb), pb->getClass(), AiFactory::GetPlayerSpecTab(pb), 'B'});
        std::string id = "pduel_" + frStamp() + "_" + frClean(pa->GetName()) + "_vs_" + frClean(pb->GetName());
        std::string extra = "\"kind\":\"pduel\",\"humanA\":" + std::to_string(frHuman(pa) ? 1 : 0) +
                            ",\"humanB\":" + std::to_string(frHuman(pb) ? 1 : 0) + ",\"lvA\":" +
                            std::to_string(pa->GetLevel()) + ",\"lvB\":" + std::to_string(pb->GetLevel()) +
                            ",\"zone\":" + std::to_string(pa->GetZoneId()) + ",\"area\":" + std::to_string(pa->GetAreaId());
        float cx = (pa->GetPositionX() + pb->GetPositionX()) * 0.5f, cy = (pa->GetPositionY() + pb->GetPositionY()) * 0.5f,
              cz = (pa->GetPositionZ() + pb->GetPositionZ()) * 0.5f;
        std::string path = FightRecorder::MatchStart(lane, id, units, pa->GetMap(), "pduel", cx, cy, cz, extra);
        if (path.empty())
            return;
        LOG_INFO("module", "[Recorder] player duel {} vs {} -> {}", pa->GetName(), pb->GetName(), path);
        frLRec& L = frg_lanes[lane];
        std::lock_guard<std::mutex> lk(L.mx);
        L.pkind = 0;
        L.duelA = pa->GetGUID();
        L.duelB = pb->GetGUID();
        frSnapshot(L);
    }

    void frDuelFinish(ObjectGuid winner, ObjectGuid loser, int type)
    {
        for (uint32 l = frBENCHL; l < frMAXL; ++l)
        {
            frLRec& L = frg_lanes[l];
            std::string result;
            uint64 dur = 0;
            {
                std::lock_guard<std::mutex> lk(L.mx);
                if (!L.active || !L.duel || L.pkind != 0 ||
                    !((L.duelA == winner && L.duelB == loser) || (L.duelA == loser && L.duelB == winner)))
                    continue;
                int wi = -1, li = -1;
                for (uint32 k = 0; k < L.n; ++k)
                {
                    if (L.u[k].guid == winner)
                        wi = int(k);
                    if (L.u[k].guid == loser)
                        li = int(k);
                }
                dur = frNowMs() - L.startMs;
                result = (type == DUEL_INTERRUPTED || wi < 0) ? "interrupted" : std::string(1, L.u[wi].side);
                std::string& o = L.buf;
                frBeginLine(o, uint32(dur));
                o += ",\"e\":\"duelend\"";
                frInt(o, "type", type); // 0 interrupted, 1 won, 2 fled
                if (wi >= 0)
                    frStr(o, "w", L.u[wi].id);
                if (li >= 0)
                {
                    frStr(o, "l", L.u[li].id);
                    frURec const& lr = L.u[li];
                    if (lr.lastDmgFrom >= 0 && dur - (lr.lastDmgMs - L.startMs) < 6000)
                        frStr(o, "by", L.u[lr.lastDmgFrom].id);
                }
                o += ",\"dsum\":{";
                for (uint32 k = 0; k < L.n; ++k)
                    o += (k ? ",\"" : "\"") + L.u[k].id + "\":[" + std::to_string(L.u[k].dmgDone) + "," +
                         std::to_string(L.u[k].dmgTaken) + "]";
                o += "}}\n";
            }
            FightRecorder::MatchEnd(l, result, dur);
            LOG_INFO("module", "[Recorder] player duel lane {} closed: {} after {} ms", l + 1, result, dur);
            return;
        }
    }

    void frProcessDuelEvents()
    {
        std::deque<frDuelEv> q;
        {
            std::lock_guard<std::mutex> lk(frg_dqm);
            if (frg_dq.empty())
                return;
            q.swap(frg_dq);
        }
        for (frDuelEv const& e : q)
        {
            if (e.start)
                frDuelBegin(e.a, e.b);
            else
                frDuelFinish(e.a, e.b, e.type);
        }
    }

    // ---- arena / battleground / world PvP ----
    bool frEngagedWith(Player* x, Player* h)
    {
        auto mine = [&](Unit* v)
        {
            Player* o = v ? v->GetCharmerOrOwnerPlayerOrPlayerItself() : nullptr;
            return o && (o == h || (h->GetGroup() && o->GetGroup() == h->GetGroup()));
        };
        if (mine(x->GetVictim()))
            return true;
        if (Pet* pet = x->GetPet())
            if (mine(pet->GetVictim()))
                return true;
        if (x->GetTarget() == h->GetGUID())
            return true;
        if (Unit* hv = h->GetVictim())
            if (hv->GetCharmerOrOwnerPlayerOrPlayerItself() == x)
                return true;
        return false;
    }

    bool frHasEngaged(Player* h, std::vector<Player*> const& all)
    {
        for (Player* x : all)
            if (x != h && x->GetMap() == h->GetMap() && x->IsAlive() && x->IsInCombat() && h->GetDistance(x) < 40.0f &&
                h->IsValidAttackTarget(x) && frEngagedWith(x, h))
                return true;
        return false;
    }

    // adds the enemies fighting the human and his group; true while a hostile member is in combat near him
    bool frDynCollect(uint32 lane, Player* h, std::vector<Player*> const& all, bool inBg)
    {
        frLRec& L = frg_lanes[lane];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active)
            return false;
        bool active = false;
        for (Player* x : all)
        {
            if (x == h || x->GetMap() != h->GetMap())
                continue;
            float d = h->GetDistance(x);
            if (d > 60.0f)
                continue;
            int idx = -1;
            for (uint32 k = 0; k < L.n; ++k)
                if (L.u[k].guid == x->GetGUID())
                    idx = int(k);
            if (idx >= 0)
            {
                if (L.u[idx].side == 'B' && x->IsAlive() && x->IsInCombat())
                    active = true;
                continue;
            }
            if (d > 40.0f || L.n >= frMAXU - 4)
                continue;
            if (h->IsValidAttackTarget(x))
            {
                if (x->IsAlive() && x->IsInCombat() && frEngagedWith(x, h))
                {
                    frJoinUnit(L, lane, x, 'B');
                    active = true;
                }
            }
            else if (h->GetGroup() && x->GetGroup() == h->GetGroup())
                frJoinUnit(L, lane, x, 'A');
            else if (inBg && x->IsAlive() && x->IsInCombat() && x->GetBgTeamId() == h->GetBgTeamId())
                frJoinUnit(L, lane, x, 'A');
        }
        return active;
    }

    void frStartArena(Player* h, Battleground* bg)
    {
        uint32 lane = frFreeLane();
        if (lane >= frMAXL)
            return;
        std::vector<FightRecorder::UnitDesc> units;
        units.push_back({h->GetGUID(), "A1", frSpecOf(h), h->getClass(), AiFactory::GetPlayerSpecTab(h), 'A'});
        uint32 a = 1, b = 0;
        for (auto const& kv : bg->GetPlayers())
        {
            Player* p = kv.second;
            if (!p || p == h || !p->IsInWorld())
                continue;
            bool same = p->GetBgTeamId() == h->GetBgTeamId();
            units.push_back({p->GetGUID(), std::string(same ? "A" : "B") + std::to_string(same ? ++a : ++b),
                             frSpecOf(p), p->getClass(), AiFactory::GetPlayerSpecTab(p), same ? 'A' : 'B'});
        }
        std::string id = "parena_" + frStamp() + "_" + frClean(h->GetName()) + "_" + std::to_string(bg->GetArenaType()) + "v" +
                         std::to_string(bg->GetArenaType());
        std::string extra = "\"kind\":\"parena\",\"arenaType\":" + std::to_string(bg->GetArenaType()) +
                            ",\"bgInst\":" + std::to_string(bg->GetInstanceID());
        std::string path = FightRecorder::MatchStart(lane, id, units, h->GetMap(), "parena", h->GetPositionX(),
                                                     h->GetPositionY(), h->GetPositionZ(), extra);
        if (path.empty())
            return;
        LOG_INFO("module", "[Recorder] arena match of {} -> {}", h->GetName(), path);
        frLRec& L = frg_lanes[lane];
        std::lock_guard<std::mutex> lk(L.mx);
        L.pkind = 1;
        L.bgInst = bg->GetInstanceID();
        L.duelA = h->GetGUID();
        L.duelB = ObjectGuid::Empty;
        frSnapshot(L);
    }

    void frStartDyn(Player* h, std::vector<Player*> const& all, bool inBg)
    {
        uint32 lane = frFreeLane();
        if (lane >= frMAXL)
            return;
        std::vector<FightRecorder::UnitDesc> units;
        units.push_back({h->GetGUID(), "A1", frSpecOf(h), h->getClass(), AiFactory::GetPlayerSpecTab(h), 'A'});
        std::string id = std::string(inBg ? "pbg_" : "pworld_") + frStamp() + "_" + frClean(h->GetName());
        std::string extra = std::string("\"kind\":\"pdyn\",\"where\":\"") + (inBg ? "bg" : "world") + "\",\"zone\":" +
                            std::to_string(h->GetZoneId()) + ",\"area\":" + std::to_string(h->GetAreaId());
        std::string path = FightRecorder::MatchStart(lane, id, units, h->GetMap(), "pdyn", h->GetPositionX(),
                                                     h->GetPositionY(), h->GetPositionZ(), extra);
        if (path.empty())
            return;
        LOG_INFO("module", "[Recorder] PvP fight of {} ({}) -> {}", h->GetName(), inBg ? "bg" : "world", path);
        frLRec& L = frg_lanes[lane];
        {
            std::lock_guard<std::mutex> lk(L.mx);
            L.pkind = 2;
            L.duelA = h->GetGUID();
            L.duelB = ObjectGuid::Empty;
            L.lastActive = frNowMs();
            L.bgInst = inBg ? 1 : 0;
        }
        frDynCollect(lane, h, all, inBg);
        std::lock_guard<std::mutex> lk(L.mx);
        frSnapshot(L);
    }

    // once a second, world thread
    void frScanPlayers()
    {
        uint32 flags = frg_rpFlags.load();
        std::vector<Player*> all, hs;
        for (auto const& [guid, p] : ObjectAccessor::GetPlayers())
        {
            if (!p || !p->IsInWorld())
                continue;
            all.push_back(p);
            if (frHuman(p))
                hs.push_back(p);
        }
        uint64 now = frNowMs();
        // running arena / dynamic lanes
        for (uint32 l = frBENCHL; l < frMAXL; ++l)
        {
            frLRec& L = frg_lanes[l];
            if (!L.active || !L.duel || L.pkind == 0)
                continue;
            Player* h = ObjectAccessor::FindConnectedPlayer(L.duelA);
            std::string res;
            if (L.pkind == 1)
            {
                Battleground* bg = h ? h->GetBattleground() : nullptr;
                if (!h || !bg || bg->GetInstanceID() != L.bgInst)
                    res = "left";
                else if (bg->GetStatus() != STATUS_IN_PROGRESS)
                {
                    PvPTeamId w = bg->GetWinner();
                    res = (w == PVP_TEAM_ALLIANCE || w == PVP_TEAM_HORDE)
                              ? ((w == PVP_TEAM_ALLIANCE ? TEAM_ALLIANCE : TEAM_HORDE) == h->GetBgTeamId() ? "A" : "B")
                              : "end";
                }
                else if (now - L.startMs > 40ull * 60 * 1000)
                    res = "timeout";
            }
            else
            {
                if (!h)
                    res = "left";
                else
                {
                    bool act = frDynCollect(l, h, all, L.bgInst != 0);
                    if (act && h->IsInCombat())
                        L.lastActive = now;
                    if (now - L.lastActive > 12000)
                        res = "end";
                    else if (now - L.startMs > frDUEL_MAX_MS)
                        res = "timeout";
                }
            }
            if (!res.empty())
            {
                uint64 dur = now - L.startMs;
                FightRecorder::MatchEnd(l, res, dur);
                LOG_INFO("module", "[Recorder] PvP lane {} closed: {} after {} ms", l + 1, res, dur);
            }
        }
        // new fights
        for (Player* h : hs)
        {
            if (h->duel || frIndexOf(h) >= 0)
                continue;
            Battleground* bg = h->GetBattleground();
            if (bg && bg->isArena())
            {
                if ((flags & 2) && bg->GetStatus() == STATUS_IN_PROGRESS)
                    frStartArena(h, bg);
                continue;
            }
            if (bg)
            {
                if (!(flags & 4) || bg->GetStatus() != STATUS_IN_PROGRESS)
                    continue;
            }
            else if (!(flags & 8) || h->GetMap()->Instanceable())
                continue;
            if (!h->IsAlive() || !h->IsInCombat())
                continue;
            if (frHasEngaged(h, all))
                frStartDyn(h, all, bg != nullptr);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------------------------

class BotTacticsRecorderWorld : public WorldScript
{
public:
    BotTacticsRecorderWorld() : WorldScript("BotTacticsRecorderWorld", {WORLDHOOK_ON_UPDATE}) {}
    void OnUpdate(uint32 diff) override { FrImpl::frTick(diff); }
};

class BotTacticsRecorderSpell : public AllSpellScript
{
public:
    BotTacticsRecorderSpell()
        : AllSpellScript("BotTacticsRecorderSpell",
                         {ALLSPELLHOOK_CAN_PREPARE, ALLSPELLHOOK_ON_PREPARE, ALLSPELLHOOK_ON_CAST,
                          ALLSPELLHOOK_ON_CAST_CANCEL})
    {
    }

    // interrupt casts: was the target casting when the interrupt started?
    bool CanPrepare(Spell* spell, SpellCastTargets const* targets, AuraEffect const* /*triggeredByAura*/) override
    {
        using namespace FrImpl; // names are fr-prefixed (shares a TU with PvpTelemetry.cpp)
        if (!frg_activeLanes.load(std::memory_order_relaxed) || !spell || spell->IsTriggered())
            return true;
        SpellInfo const* info = spell->GetSpellInfo();
        if (!info || !info->HasEffect(SPELL_EFFECT_INTERRUPT_CAST))
            return true;
        Unit* caster = spell->GetCaster() ? spell->GetCaster()->ToUnit() : nullptr;
        int gi = frIndexOf(caster);
        if (gi < 0)
            return true;
        Unit* t = spell->m_targets.GetUnitTarget();
        if (!t && targets)
            t = targets->GetUnitTarget();
        frLRec& L = frg_lanes[gi / frMAXU];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active)
            return true;
        bool casting = t && t != caster && t->IsNonMeleeSpellCast(false, false, true);
        frNameSp(L, info->Id);
        frBeginLine(L.buf, uint32(frNowMs() - L.startMs));
        L.buf += ",\"e\":\"ia\"";
        frStr(L.buf, "u", frSelfId(L, gi, caster));
        frInt(L.buf, "sp", info->Id);
        if (t)
            frStr(L.buf, "tg", frIdOfUnit(L, t));
        frInt(L.buf, "ld", casting ? 1 : 0);
        if (casting)
        {
            Spell* ts = t->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            if (!ts)
                ts = t->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
            if (ts)
                frInt(L.buf, "tsp", ts->GetSpellInfo()->Id);
        }
        L.buf += "}\n";
        return true;
    }

    void OnSpellPrepare(Spell* spell, Unit* caster, SpellInfo const* info) override
    {
        using namespace FrImpl; // names are fr-prefixed (shares a TU with PvpTelemetry.cpp)
        if (!frg_activeLanes.load(std::memory_order_relaxed) || !spell || !caster || !info || spell->IsTriggered())
            return;
        if (spell->GetCastTime() <= 0 || spell->getState() != SPELL_STATE_PREPARING)
            return;
        int gi = frIndexOf(caster);
        if (gi < 0)
            return;
        frLRec& L = frg_lanes[gi / frMAXU];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active)
            return;
        frNameSp(L, info->Id);
        frBeginLine(L.buf, uint32(frNowMs() - L.startMs));
        L.buf += ",\"e\":\"cs\"";
        frStr(L.buf, "u", frSelfId(L, gi, caster));
        frInt(L.buf, "sp", info->Id);
        if (Unit* t = spell->m_targets.GetUnitTarget())
            frStr(L.buf, "tg", frIdOfUnit(L, t));
        frInt(L.buf, "ct", spell->GetCastTime());
        L.buf += "}\n";
    }

    void OnSpellCast(Spell* spell, Unit* caster, SpellInfo const* info, bool /*skipCheck*/) override
    {
        using namespace FrImpl; // names are fr-prefixed (shares a TU with PvpTelemetry.cpp)
        // auto-repeat shots (Auto Shot, wand) are cast with triggered flags: keep them
        if (!frg_activeLanes.load(std::memory_order_relaxed) || !spell || !caster || !info ||
            (spell->IsTriggered() && !info->IsAutoRepeatRangedSpell()))
            return;
        int gi = frIndexOf(caster);
        if (gi < 0)
            return;
        frLRec& L = frg_lanes[gi / frMAXU];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active)
            return;
        Unit* t = spell->m_targets.GetUnitTarget();
        uint64 mm = info->GetAllEffectsMechanicMask();
        frNameSp(L, info->Id);
        frBeginLine(L.buf, uint32(frNowMs() - L.startMs));
        L.buf += ",\"e\":\"ok\"";
        frStr(L.buf, "u", frSelfId(L, gi, caster));
        frInt(L.buf, "sp", info->Id);
        if (t)
            frStr(L.buf, "tg", frIdOfUnit(L, t));
        if (mm & frHARD_MASK)
            frInt(L.buf, "hcc", 1);
        if (info->HasEffect(SPELL_EFFECT_INTERRUPT_CAST))
            frInt(L.buf, "int", 1);
        L.buf += "}\n";
        // remember who hit the target with an interrupt / silence / stun (cast-cancel attribution)
        if (t && (info->HasEffect(SPELL_EFFECT_INTERRUPT_CAST) || (mm & (frHARD_MASK | frSILM))))
        {
            int ti = frIndexOf(t);
            if (ti >= 0 && ti / int(frMAXU) == gi / int(frMAXU))
            {
                L.u[ti % frMAXU].lastHitBy = gi % frMAXU;
                L.u[ti % frMAXU].lastHitMs = frNowMs();
            }
        }
    }

    void OnSpellCastCancel(Spell* spell, Unit* caster, SpellInfo const* info, bool bySelf) override
    {
        using namespace FrImpl; // names are fr-prefixed (shares a TU with PvpTelemetry.cpp)
        if (!frg_activeLanes.load(std::memory_order_relaxed) || !spell || !caster || !info || spell->IsTriggered() ||
            spell->IsAutoRepeat())
            return;
        int gi = frIndexOf(caster);
        if (gi < 0)
            return;
        frLRec& L = frg_lanes[gi / frMAXU];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active)
            return;
        frURec& r = L.u[gi % frMAXU];
        frNameSp(L, info->Id);
        frBeginLine(L.buf, uint32(frNowMs() - L.startMs));
        L.buf += ",\"e\":\"cx\"";
        frStr(L.buf, "u", frSelfId(L, gi, caster));
        frInt(L.buf, "sp", info->Id);
        frInt(L.buf, "self", bySelf ? 1 : 0);
        frInt(L.buf, "rem", spell->GetCastTimeRemaining());
        if (r.lastHitBy >= 0 && frNowMs() - r.lastHitMs < 1000)
            frStr(L.buf, "by", L.u[r.lastHitBy].id);
        L.buf += "}\n";
    }
};

class BotTacticsRecorderUnit : public UnitScript
{
public:
    BotTacticsRecorderUnit()
        : UnitScript("BotTacticsRecorderUnit", true, {UNITHOOK_ON_DAMAGE, UNITHOOK_ON_HEAL, UNITHOOK_ON_AURA_APPLY, UNITHOOK_ON_AURA_REMOVE})
    {
    }

    // effective healing on our own side (sample field "hl"): the part of the heal that fills missing health
    void OnHeal(Unit* healer, Unit* receiver, uint32& gain) override
    {
        using namespace FrImpl;
        if (!frg_activeLanes.load(std::memory_order_relaxed) || !gain || !healer || !receiver)
            return;
        int hi = frIndexOf(healer);
        int ri = frIndexOf(receiver);
        if (hi < 0 || ri < 0 || hi / int(frMAXU) != ri / int(frMAXU))
            return;
        uint32 const missing = receiver->GetMaxHealth() > receiver->GetHealth() ? receiver->GetMaxHealth() - receiver->GetHealth() : 0;
        uint32 const eff = std::min(gain, missing);
        if (!eff)
            return;
        frLRec& L = frg_lanes[hi / frMAXU];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active || L.u[ri % frMAXU].side != L.u[hi % frMAXU].side)
            return;
        L.u[hi % frMAXU].healDone += eff;
    }

    // damage into a breakable CC that the attacker's own team applied
    void OnDamage(Unit* attacker, Unit* victim, uint32& damage) override
    {
        using namespace FrImpl; // names are fr-prefixed (shares a TU with PvpTelemetry.cpp)
        if (!frg_activeLanes.load(std::memory_order_relaxed) || !damage || !attacker || !victim)
            return;
        int vi = frIndexOf(victim);
        if (vi < 0)
            return;
        int ai = frIndexOf(attacker);
        if (ai < 0 || ai / int(frMAXU) != vi / int(frMAXU))
            return;
        frLRec& L = frg_lanes[ai / frMAXU];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active)
            return;
        frURec& ar = L.u[ai % frMAXU];
        if (L.u[vi % frMAXU].side == ar.side)
            return;
        ar.dmgDone += damage;
        {
            frURec& vr = L.u[vi % frMAXU];
            vr.dmgTaken += damage;
            vr.lastDmgFrom = ai % frMAXU;
            vr.lastDmgMs = frNowMs();
        }
        for (AuraType type : {SPELL_AURA_MOD_CONFUSE, SPELL_AURA_MOD_FEAR, SPELL_AURA_MOD_STUN, SPELL_AURA_TRANSFORM})
            for (AuraEffect const* eff : victim->GetAuraEffectsByType(type))
            {
                Aura const* aura = eff->GetBase();
                SpellInfo const* si = aura->GetSpellInfo();
                if (!(si->GetAllEffectsMechanicMask() & frHARD_MASK))
                    continue;
                bool breakable = (si->AuraInterruptFlags & AURA_INTERRUPT_FLAG_TAKE_DAMAGE) || type == SPELL_AURA_MOD_FEAR;
                if (!breakable)
                    continue;
                int ci = frRawIndex(aura->GetCasterGUID().GetRawValue());
                if (ci < 0)
                    if (Unit* c = aura->GetCaster())
                        ci = frIndexOf(c);
                if (ci < 0 || ci / int(frMAXU) != ai / int(frMAXU) || L.u[ci % frMAXU].side != ar.side)
                    continue;
                uintptr_t key = reinterpret_cast<uintptr_t>(aura);
                if (key == ar.lastBrkAura)
                    return;
                ar.lastBrkAura = key;
                frBeginLine(L.buf, uint32(frNowMs() - L.startMs));
                L.buf += ",\"e\":\"brk\"";
                frStr(L.buf, "u", frSelfId(L, ai, attacker));
                frStr(L.buf, "tg", frIdOfUnit(L, victim));
                frInt(L.buf, "sp", si->Id);
                frStr(L.buf, "by", L.u[ci % frMAXU].id);
                frInt(L.buf, "dmg", damage);
                L.buf += "}\n";
                return;
            }
    }

    void OnAuraApply(Unit* unit, Aura* aura) override
    {
        using namespace FrImpl; // names are fr-prefixed (shares a TU with PvpTelemetry.cpp)
        if (!frg_activeLanes.load(std::memory_order_relaxed) || !unit || !aura)
            return;
        SpellInfo const* si = aura->GetSpellInfo();
        uint64 mm = si->GetAllEffectsMechanicMask() & frEVENT_MASK;
        bool slow = !mm && si->HasAura(SPELL_AURA_MOD_DECREASE_SPEED) && !si->IsPositive();
        if (!mm && !slow)
        {
            if (frg_duelLanes.load(std::memory_order_relaxed))
                frGenericAura(unit, aura, true, 0);
            return;
        }
        int vi = frIndexOf(unit);
        if (vi < 0)
            return;
        frLRec& L = frg_lanes[vi / frMAXU];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active)
            return;
        frNameSp(L, si->Id);
        frBeginLine(L.buf, uint32(frNowMs() - L.startMs));
        L.buf += ",\"e\":\"aa\"";
        frStr(L.buf, "u", frSelfId(L, vi, unit));
        frInt(L.buf, "sp", si->Id);
        frStr(L.buf, "by", frIdOfRaw(L, aura->GetCasterGUID().GetRawValue()));
        frStr(L.buf, "m", mm ? frFirstMechName(mm) : "snare");
        if (mm & frHARD_MASK)
            frInt(L.buf, "hard", 1);
        frInt(L.buf, "d", aura->GetDuration());
        L.buf += "}\n";
    }

    void OnAuraRemove(Unit* unit, AuraApplication* aurApp, AuraRemoveMode mode) override
    {
        using namespace FrImpl; // names are fr-prefixed (shares a TU with PvpTelemetry.cpp)
        if (!frg_activeLanes.load(std::memory_order_relaxed) || !unit || !aurApp)
            return;
        SpellInfo const* si = aurApp->GetBase()->GetSpellInfo();
        uint64 mm = si->GetAllEffectsMechanicMask() & frEVENT_MASK;
        bool slow = !mm && si->HasAura(SPELL_AURA_MOD_DECREASE_SPEED) && !si->IsPositive();
        if (!mm && !slow)
        {
            if (frg_duelLanes.load(std::memory_order_relaxed))
                frGenericAura(unit, aurApp->GetBase(), false, int(mode));
            return;
        }
        int vi = frIndexOf(unit);
        if (vi < 0)
            return;
        frLRec& L = frg_lanes[vi / frMAXU];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active)
            return;
        frNameSp(L, si->Id);
        frBeginLine(L.buf, uint32(frNowMs() - L.startMs));
        L.buf += ",\"e\":\"ar\"";
        frStr(L.buf, "u", frSelfId(L, vi, unit));
        frInt(L.buf, "sp", si->Id);
        frInt(L.buf, "rm", int(mode));
        L.buf += "}\n";
    }
};

class BotTacticsRecorderPlayer : public PlayerScript
{
public:
    BotTacticsRecorderPlayer() : PlayerScript("BotTacticsRecorderPlayer", {PLAYERHOOK_ON_DUEL_START, PLAYERHOOK_ON_DUEL_END}) {}

    // Map threads: filter (cheap) and queue; frTick does the work.
    void OnPlayerDuelStart(Player* p1, Player* p2) override { Queue(p1, p2, true, 0); }
    void OnPlayerDuelEnd(Player* winner, Player* loser, DuelCompleteType type) override { Queue(winner, loser, false, int(type)); }

private:
    static void Queue(Player* a, Player* b, bool start, int type)
    {
        using namespace FrImpl;
        int mode = frg_pdMode.load(std::memory_order_relaxed);
        if (mode <= 0 || !a || !b)
            return;
        if (mode < 2 && !frHuman(a) && !frHuman(b))
            return;
        frDuelEv e;
        e.start = start;
        e.a = a->GetGUID();
        e.b = b->GetGUID();
        e.type = type;
        std::lock_guard<std::mutex> lk(frg_dqm);
        if (frg_dq.size() < 64)
            frg_dq.push_back(e);
    }
};

void AddSC_bot_tactics_fight_recorder()
{
    new BotTacticsRecorderPlayer();
    new BotTacticsRecorderWorld();
    new BotTacticsRecorderSpell();
    new BotTacticsRecorderUnit();
}
