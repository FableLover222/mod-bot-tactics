/*
 * mod-bot-tactics - Stage 1 PvP brain, implementation (see Brain.h). Included once, at the end of
 * BotTacticsModule.cpp. Runs on the thread that updates the bot (map update); per-bot / per-team state lives in
 * mutex-guarded maps, a 2v2 arena is one map so both team members are updated by the same thread.
 */

#include "brain/Brain.h"

#include "AiFactory.h"
#include "Battleground.h"
#include "Config.h"
#include "GameTime.h"
#include "Item.h"
#include "Log.h"
#include "Map.h"
#include "MotionMaster.h"
#include "MoveSpline.h"
#include "ObjectAccessor.h"
#include "Pet.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "SharedDefines.h"
#include "Spell.h"
#include "SpellAuraEffects.h"
#include "SpellAuras.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "Timer.h"

#include "Pvp/BtPvp.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

// Defined in mod-playerbots PlayerbotAI.cpp (no header change: one global function pointer).
extern bool (*g_btBrainHook)(Player* bot, PlayerbotAI* ai, uint32 elapsed);

namespace BrainImpl
{
    // ------------------------------------------------------------------------------------------------
    // switches
    // ------------------------------------------------------------------------------------------------
    std::atomic<bool> g_enabled{false};
    std::mutex g_ovLock;
    std::unordered_map<uint64, int> g_overrides;
    std::atomic<uint32> g_activeTicks{0};

    int OverrideOf(uint64 raw)
    {
        std::lock_guard<std::mutex> lock(g_ovLock);
        auto it = g_overrides.find(raw);
        return it == g_overrides.end() ? -1 : it->second;
    }

    constexpr uint32 TICK_MS = 100;

    // ------------------------------------------------------------------------------------------------
    // spells (rank 1 ids; the bot's highest known rank is resolved per bot)
    // ------------------------------------------------------------------------------------------------
    enum : uint32
    {
        // hunter
        H_AUTO = 75, H_SERPENT = 1978, H_ARCANE = 3044, H_STEADY = 56641, H_AIMED = 19434, H_CHIMERA = 53209,
        H_KILL = 53351, H_SILENCE = 34490, H_SCATTER = 19503, H_CONC = 5116, H_WINGCLIP = 2974, H_RAPTOR = 2973,
        H_DISENGAGE = 781, H_DETER = 19263, H_FROSTTRAP = 13809, H_FREEZEARROW = 60192, H_RAPID = 3045,
        H_READINESS = 23989, H_MASTERSCALL = 53271, H_DRAGONHAWK = 61846, H_VIPER = 34074, H_HAWK = 13165,
        H_VIPERSTING = 3034,
        // priest
        P_SHIELD = 17, P_WEAKSOUL = 6788, P_PENANCE = 47540, P_FLASH = 2061, P_RENEW = 139, P_POM = 33076,
        P_POM_BUFF = 41635, P_SCREAM = 8122, P_PAINSUP = 33206, P_DISPEL = 527, P_FEARWARD = 6346, P_FIEND = 34433,
        P_INNERFIRE = 588, P_WAND = 5019, P_SWP = 589, P_MASSDISPEL = 32375, P_MINDBLAST = 8092, P_SMITE = 585,
        // misc
        PVP_TRINKET = 42292, EMFH = 59752, WOTF = 7744,
        // enemy auras
        A_DIVINE_SHIELD = 642, A_HOF = 1044, A_BERSERKER_RAGE = 18499, A_LICHBORNE = 49039, A_ICE_BLOCK = 45438,
        A_DETERRENCE = 19263, A_BLADESTORM = 46924, A_CLOAK = 31224
    };

    // Player interrupts (all ranks) - the world model reads their real cooldowns.
    uint32 const INTERRUPTS[] = {6552, 6554, 72, 1671, 1672, 29704, 1766, 1767, 1768, 1769, 38768, 47528,
                                 2139, 57994, 34490, 47476, 15487};

    // ------------------------------------------------------------------------------------------------
    // state
    // ------------------------------------------------------------------------------------------------
    enum class St : uint8
    {
        None,
        // hunter
        Ranged, Kite, MeleeContact, Peel, Defensive,
        // disc
        Heal, SelfSurvive, Reposition, LosBreak,
        // both
        Controlled, Approach
    };

    char const* StName(St s)
    {
        switch (s)
        {
            case St::Ranged: return "Ranged";
            case St::Kite: return "Kite";
            case St::MeleeContact: return "MeleeContact";
            case St::Peel: return "Peel";
            case St::Defensive: return "Defensive";
            case St::Heal: return "Heal";
            case St::SelfSurvive: return "SelfSurvive";
            case St::Reposition: return "Reposition";
            case St::LosBreak: return "LosBreak";
            case St::Controlled: return "Controlled";
            case St::Approach: return "Approach";
            default: return "None";
        }
    }

    struct BotState
    {
        uint8 cls = 0;
        uint8 tab = 255;
        uint32 instance = 0;
        uint32 accum = 0;
        St st = St::None;
        uint32 stSince = 0;
        std::unordered_map<uint32, uint32> rank;
        // movement owner
        bool moving = false;
        float mx = 0, my = 0, mz = 0;
        uint32 moveMs = 0;
        uint32 losPickMs = 0;
        float lx = 0, ly = 0, lz = 0;
        bool losValid = false;
        uint32 lastShieldMs = 0;
        uint32 lastBaitMs = 0;
        uint32 lastScreamTry = 0;
        uint32 kiteUntil = 0;
    };

    struct Coach
    {
        ObjectGuid kill;
        uint32 killSince = 0;
        uint32 updMs = 0;
        uint32 lastSeen = 0;
        // CC announced by a teammate (e.g. Psychic Scream in ~0.5 s): damage dealers stop hitting it now
        ObjectGuid ccPending;
        // last position where each enemy was seen (stealth memory)
        struct Seen
        {
            float x = 0, y = 0, z = 0;
            uint32 ms = 0;
        };
        std::unordered_map<uint64, Seen> seen;
        uint32 ccPendingMs = 0;
    };

    std::mutex g_stLock;
    std::unordered_map<uint64, BotState> g_states;
    std::unordered_map<uint64, Coach> g_coaches;  // key = instance id << 1 | team

    BotState& StateOf(Player* bot)
    {
        std::lock_guard<std::mutex> lock(g_stLock);
        return g_states[bot->GetGUID().GetRawValue()];
    }

    Coach& CoachOf(uint32 instance, TeamId team)
    {
        std::lock_guard<std::mutex> lock(g_stLock);
        return g_coaches[(uint64(instance) << 1) | uint64(team == TEAM_HORDE ? 1 : 0)];
    }

    // ------------------------------------------------------------------------------------------------
    // world model
    // ------------------------------------------------------------------------------------------------
    struct Ctx
    {
        Player* bot = nullptr;
        PlayerbotAI* ai = nullptr;
        Battleground* bg = nullptr;
        BotState* s = nullptr;
        Coach* co = nullptr;
        uint32 now = 0;
        std::vector<Player*> allies;   // alive, includes the bot
        std::vector<Player*> enemies;  // alive and visible
        Player* healer = nullptr;      // our healer (alive) or nullptr
        Player* partner = nullptr;     // first other ally
        // enemies we cannot see (stealth): last known position + ms since seen (world model memory, <= 10 s)
        struct Ghost
        {
            Player* p;
            float x, y, z;
            uint32 age;
        };
        std::vector<Ghost> hidden;
    };

    float Hp(Unit* u) { return u ? u->GetHealthPct() : 100.0f; }

    // Role cache (spec lookups walk the talent tree): bit 1 = known, 2 = healer, 4 = melee. Refreshed every 60 s.
    struct RoleRec
    {
        uint8 role = 0;
        uint32 ms = 0;
    };
    std::unordered_map<uint64, RoleRec> g_roles;

    uint8 RoleOf(Player* p)
    {
        uint32 now = getMSTime();
        uint64 raw = p->GetGUID().GetRawValue();
        {
            std::lock_guard<std::mutex> lock(g_stLock);
            auto it = g_roles.find(raw);
            if (it != g_roles.end() && now - it->second.ms < 60000)
                return it->second.role;
        }
        uint8 r = 1;
        if (PlayerbotAI::IsHeal(p, true))
            r |= 2;
        if (PlayerbotAI::IsMelee(p, true))
            r |= 4;
        std::lock_guard<std::mutex> lock(g_stLock);
        g_roles[raw] = RoleRec{r, now};
        return r;
    }

    bool IsHealerP(Player* p) { return p && (RoleOf(p) & 2); }
    bool IsMeleeP(Player* p) { return p && (RoleOf(p) & 4); }

    bool Controlled(Unit* u) { return BtPvp::IsControlled(u); }

    bool Rooted(Unit* u) { return u->HasAuraType(SPELL_AURA_MOD_ROOT) || u->HasUnitState(UNIT_STATE_ROOT); }

    bool Slowed(Unit* u) { return Rooted(u) || u->GetSpeedRate(MOVE_RUN) < 0.85f; }

    // Remaining ms of the longest hard control (stun / fear / incapacitate / confuse) on u; 0 = none.
    int32 HardCcLeft(Unit* u)
    {
        int32 best = 0;
        for (auto const& kv : u->GetAppliedAuras())
        {
            Aura const* a = kv.second->GetBase();
            SpellInfo const* si = a->GetSpellInfo();
            if (kv.second->IsPositive())
                continue;
            bool cc = false;
            for (SpellEffectInfo const& eff : si->GetEffects())
            {
                switch (eff.ApplyAuraName)
                {
                    case SPELL_AURA_MOD_STUN:
                    case SPELL_AURA_MOD_FEAR:
                    case SPELL_AURA_MOD_CONFUSE:
                    case SPELL_AURA_MOD_CHARM:
                    case SPELL_AURA_MOD_PACIFY_SILENCE:
                        cc = true;
                        break;
                    default:
                        break;
                }
            }
            if (!cc && !(si->GetAllEffectsMechanicMask() & ((1ULL << MECHANIC_POLYMORPH) | (1ULL << MECHANIC_SAPPED) |
                                                             (1ULL << MECHANIC_DISORIENTED) | (1ULL << MECHANIC_FREEZE) |
                                                             (1ULL << MECHANIC_HORROR))))
                continue;
            best = std::max(best, a->GetDuration());
        }
        return best;
    }

    // Breakable CC (fear / disorient / incapacitate that ends on damage) on u: nobody on our team damages it.
    bool InBreakableCc(Unit* u)
    {
        for (auto const& kv : u->GetAppliedAuras())
        {
            if (kv.second->IsPositive())
                continue;
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            if (!BtPvp::BreaksOnDamage(si))
                continue;
            if (BtPvp::IsCcSpell(si) || si->HasAura(SPELL_AURA_MOD_FEAR) || si->HasAura(SPELL_AURA_MOD_CONFUSE) ||
                si->HasAura(SPELL_AURA_MOD_STUN))
                return true;
        }
        return false;
    }

    bool DamageImmune(Unit* u)
    {
        return u->HasAura(A_DIVINE_SHIELD) || u->HasAura(A_ICE_BLOCK) || u->HasAura(A_DETERRENCE);
    }

    bool PhysImmune(Unit* u)
    {
        if (u->HasAura(A_DIVINE_SHIELD) || u->HasAura(A_ICE_BLOCK))
            return true;
        for (uint32 bop : {1022u, 5599u, 10278u})
            if (u->HasAura(bop))
                return true;
        return false;
    }

    bool FearImmune(Unit* u)
    {
        return u->HasAura(A_BERSERKER_RAGE) || u->HasAura(P_FEARWARD) || u->HasAura(A_LICHBORNE) ||
               u->HasAura(A_BLADESTORM) || u->HasAura(A_DIVINE_SHIELD) || u->HasAura(A_ICE_BLOCK);
    }

    bool Los(Unit* a, Unit* b) { return a->IsWithinLOSInMap(b); }

    float Dist(Unit* a, Unit* b) { return a->GetDistance(b); }

    // Enemy melee standing on u (within `r` yd), not hard-controlled.
    Player* MeleeOn(Ctx& c, Unit* u, float r)
    {
        Player* best = nullptr;
        float bd = r;
        for (Player* e : c.enemies)
        {
            if (!IsMeleeP(e) || Controlled(e))
                continue;
            float d = Dist(e, u);
            if (d <= bd)
            {
                bd = d;
                best = e;
            }
        }
        return best;
    }

    // Enemy whose ready interrupt can reach us before a cast of castMs ends.
    Player* InterruptThreat(Ctx& c, uint32 castMs)
    {
        Player* bot = c.bot;
        for (Player* e : c.enemies)
        {
            int32 cc = HardCcLeft(e);
            if (cc >= int32(castMs))
                continue;
            for (uint32 id : INTERRUPTS)
            {
                if (!e->HasSpell(id))
                    continue;
                if (e->GetSpellCooldownDelay(id) > castMs / 2)
                    continue;
                SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
                float r = si ? std::max(si->GetMaxRange(false), 5.0f) : 5.0f;
                float closing = 0.0f;
                if (!Rooted(e) && r <= 6.0f)
                    closing = (Slowed(e) ? 2.5f : 6.0f) * float(castMs) / 1000.0f;
                float d = Dist(e, bot);
                if (d > r + 1.5f + closing)
                    continue;
                if (d > 6.0f && !Los(e, bot))
                    continue;
                return e;
            }
        }
        // stealthed enemies: from where we last saw them, they can have walked (stealth speed ~5 yd/s) since
        for (Ctx::Ghost const& g : c.hidden)
        {
            if (g.age > 10000)
                continue;
            for (uint32 id : INTERRUPTS)
            {
                if (!g.p->HasSpell(id) || g.p->GetSpellCooldownDelay(id) > castMs / 2)
                    continue;
                SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
                float r = si ? std::max(si->GetMaxRange(false), 5.0f) : 5.0f;
                float reach = r + 1.5f + 5.0f * float(g.age + castMs) / 1000.0f;
                if (bot->GetDistance(g.x, g.y, g.z) <= std::min(reach, 25.0f))
                    return g.p;
            }
        }
        return nullptr;
    }

    // ------------------------------------------------------------------------------------------------
    // primitives
    // ------------------------------------------------------------------------------------------------
    void Act(Ctx& c, std::string const& what)
    {
        c.ai->lastExecAction = what;
        c.ai->lastExecTrigger = std::string("brain ") + StName(c.s->st);
        c.ai->lastExecMs = getMSTime();
    }

    void SetState(Ctx& c, St st)
    {
        if (c.s->st == st)
            return;
        c.s->st = st;
        c.s->stSince = c.now;
        Act(c, std::string("state ") + StName(st));
    }

    uint32 Rank(Ctx& c, uint32 first)
    {
        auto it = c.s->rank.find(first);
        if (it != c.s->rank.end())
            return it->second;
        uint32 id = sSpellMgr->GetLastSpellInChain(first);
        if (!id)
            id = first;
        uint32 found = 0;
        for (int guard = 0; id && guard < 20; ++guard)
        {
            if (c.bot->HasSpell(id))
            {
                found = id;
                break;
            }
            uint32 prev = sSpellMgr->GetPrevSpellInChain(id);
            if (prev == id)
                break;
            id = prev;
        }
        c.s->rank[first] = found;
        return found;
    }

    bool Casting(Player* bot)
    {
        return bot->GetCurrentSpell(CURRENT_GENERIC_SPELL) || bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
    }

    bool OnCd(Player* bot, uint32 id) { return !id || bot->HasSpellCooldown(id); }

    bool Ready(Ctx& c, uint32 id)
    {
        if (!id)
            return false;
        SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
        if (!si)
            return false;
        if (c.bot->HasSpellCooldown(id))
            return false;
        if (si->StartRecoveryTime && c.bot->GetGlobalCooldownMgr().HasGlobalCooldown(si))
            return false;
        int32 cost = si->CalcPowerCost(c.bot, si->GetSchoolMask());
        if (cost > 0 && int32(c.bot->GetPower(Powers(si->PowerType))) < cost)
            return false;
        return true;
    }

    bool MovingNow(Player* bot) { return bot->isMoving() || !bot->movespline->Finalized(); }

    void StopMove(Ctx& c)
    {
        Player* bot = c.bot;
        if (bot->GetMotionMaster()->GetCurrentMovementGeneratorType() != IDLE_MOTION_TYPE)
        {
            bot->GetMotionMaster()->Clear();
            bot->GetMotionMaster()->MoveIdle();
        }
        // always: after Clear() the spline can still be running (isMoving() already false) and carry us on
        bot->StopMoving();
        bot->m_movementInfo.RemoveMovementFlag(MOVEMENTFLAG_MASK_MOVING);
        c.s->moving = false;
    }

    void Face(Player* bot, Unit* t)
    {
        if (!t || t == bot)
            return;
        bot->SetOrientation(bot->GetAngle(t));
        if (!bot->IsRooted())
            bot->SendMovementFlagUpdate(true);
    }

    // Movement owner: re-issues a point only when the destination changed.
    void MoveTo(Ctx& c, float x, float y, float z, char const* why)
    {
        BotState& s = *c.s;
        if (Rooted(c.bot) || Controlled(c.bot))
            return;
        bool idle = c.bot->GetMotionMaster()->GetCurrentMovementGeneratorType() != POINT_MOTION_TYPE;
        float dd = (s.mx - x) * (s.mx - x) + (s.my - y) * (s.my - y);
        if (s.moving && !idle && dd < 4.0f && c.now - s.moveMs < 1500)
            return;
        // a moving destination (kite points follow us): re-path at most every 400 ms
        if (s.moving && !idle && dd < 36.0f && c.now - s.moveMs < 400)
            return;
        c.bot->GetMotionMaster()->Clear();
        c.bot->GetMotionMaster()->MovePoint(0, x, y, z);
        s.moving = true;
        s.mx = x;
        s.my = y;
        s.mz = z;
        s.moveMs = c.now;
        Act(c, std::string("move ") + why);
    }

    void Chase(Ctx& c, Unit* t, char const* why)
    {
        if (Rooted(c.bot) || Controlled(c.bot))
            return;
        MotionMaster* mm = c.bot->GetMotionMaster();
        if (mm->GetCurrentMovementGeneratorType() == CHASE_MOTION_TYPE && c.bot->GetVictim() == t)
            return;
        mm->Clear();
        mm->MoveChase(t);
        c.s->moving = true;
        c.s->moveMs = c.now;
        Act(c, std::string("chase ") + why);
    }

    // Walkable-ish point: ground found close to our height and a clear line from us.
    bool PointOk(Player* bot, float x, float y, float& z)
    {
        Map* map = bot->GetMap();
        float h = map->GetHeight(bot->GetPhaseMask(), x, y, bot->GetPositionZ() + 4.0f, true, 30.0f);
        if (h <= INVALID_HEIGHT + 1.0f || std::fabs(h - bot->GetPositionZ()) > 3.5f)
            return false;
        z = h;
        return map->isInLineOfSight(bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ() + 1.5f, x, y,
                                    h + 1.5f, bot->GetPhaseMask(), LINEOFSIGHT_ALL_CHECKS, VMAP::ModelIgnoreFlags::Nothing);
    }

    bool LosFromPoint(Unit* u, float x, float y, float z)
    {
        return u->GetMap()->isInLineOfSight(u->GetPositionX(), u->GetPositionY(), u->GetPositionZ() + 2.0f, x, y,
                                            z + 2.0f, u->GetPhaseMask(), LINEOFSIGHT_ALL_CHECKS,
                                            VMAP::ModelIgnoreFlags::Nothing);
    }

    // A point `dist` yd away from `from`, bent towards `toward` (may be null). Tries several angles.
    bool AwayPoint(Ctx& c, Unit* from, float dist, Unit* toward, float& ox, float& oy, float& oz)
    {
        Player* bot = c.bot;
        float base = from->GetAngle(bot);  // direction from the enemy through us
        if (toward && Dist(bot, toward) > 6.0f)
        {
            float ta = bot->GetAngle(toward);
            // blend: half way between "away" and "towards partner" unless that leads back into the enemy
            float diff = Position::NormalizeOrientation(ta - base);
            if (diff > float(M_PI))
                diff -= 2.0f * float(M_PI);
            if (std::fabs(diff) < float(M_PI) * 0.6f)
                base = Position::NormalizeOrientation(base + diff * 0.6f);
        }
        static float const offs[] = {0.0f, 0.5f, -0.5f, 1.0f, -1.0f, 1.5f, -1.5f, 2.0f, -2.0f};
        for (float o : offs)
        {
            float a = Position::NormalizeOrientation(base + o);
            float x = bot->GetPositionX() + std::cos(a) * dist;
            float y = bot->GetPositionY() + std::sin(a) * dist;
            float z;
            if (PointOk(bot, x, y, z))
            {
                ox = x;
                oy = y;
                oz = z;
                return true;
            }
        }
        return false;
    }

    // A nearby point out of `enemy`'s LOS, preferring one that keeps LOS to `keep` (our partner).
    bool LosBreakPoint(Ctx& c, Unit* enemy, Unit* keep, float& ox, float& oy, float& oz)
    {
        Player* bot = c.bot;
        float bestScore = 1e9f;
        bool found = false;
        for (float r : {4.0f, 7.0f, 10.0f, 14.0f})
            for (int k = 0; k < 16; ++k)
            {
                float a = float(k) * float(M_PI) / 8.0f;
                float x = bot->GetPositionX() + std::cos(a) * r;
                float y = bot->GetPositionY() + std::sin(a) * r;
                float z;
                if (!PointOk(bot, x, y, z))
                    continue;
                if (LosFromPoint(enemy, x, y, z))
                    continue;
                float score = r;
                if (keep && keep != bot && !LosFromPoint(keep, x, y, z))
                    score += 12.0f;
                // stay away from enemy melee
                for (Player* e : c.enemies)
                    if (IsMeleeP(e) && e->GetDistance2d(x, y) < 6.0f)
                        score += 8.0f;
                if (score < bestScore)
                {
                    bestScore = score;
                    ox = x;
                    oy = y;
                    oz = z;
                    found = true;
                }
            }
        return found;
    }

    // Face-then-cast in the same tick. Stops movement first when the spell has a cast time or needs facing.
    bool Cast(Ctx& c, Unit* tgt, uint32 first, char const* what, bool allowInterruptOwn = false)
    {
        uint32 id = Rank(c, first);
        if (!id || !Ready(c, id))
            return false;
        Player* bot = c.bot;
        SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
        if (!tgt)
            tgt = bot;
        if (!allowInterruptOwn && Casting(bot))
            return false;
        bool hostile = tgt != bot && bot->IsHostileTo(tgt);
        if (tgt != bot)
        {
            float maxR = si->GetMaxRange(!hostile, bot);
            float minR = si->GetMinRange(!hostile);
            if (maxR <= 6.0f)
            {
                if (!bot->IsWithinMeleeRange(tgt))
                    return false;
            }
            else
            {
                float d = Dist(bot, tgt);
                if (d > maxR - 0.5f || (minR > 0.0f && d < minR))
                    return false;
            }
            if (!Los(bot, tgt))
                return false;
        }
        bool hasCastTime = si->CalcCastTime(bot) > 0 || si->IsChanneled();
        bool needFace = tgt != bot && (hostile || (si->FacingCasterFlags & SPELL_FACING_FLAG_INFRONT));
        if (needFace && !bot->HasInArc(float(M_PI) * 0.8f, tgt))
        {
            if (MovingNow(bot))
                StopMove(c);
            Face(bot, tgt);
        }
        else if (hasCastTime && MovingNow(bot))
            StopMove(c);
        if (hostile)
            bot->SetSelection(tgt->GetGUID());
        SpellCastResult r = bot->CastSpell(tgt, id, false);
        if (r == SPELL_CAST_OK)
        {
            Act(c, what);
            return true;
        }
        return false;
    }

    bool CastAt(Ctx& c, Unit* where, uint32 first, char const* what)
    {
        uint32 id = Rank(c, first);
        if (!id || !Ready(c, id) || Casting(c.bot))
            return false;
        SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
        if (Dist(c.bot, where) > si->GetMaxRange(false, c.bot) - 1.0f || !Los(c.bot, where))
            return false;
        Face(c.bot, where);
        if ((si->CalcCastTime(c.bot) > 0 || si->IsChanneled()) && MovingNow(c.bot))
            StopMove(c);
        if (c.bot->CastSpell(where->GetPositionX(), where->GetPositionY(), where->GetPositionZ(), id, false) ==
            SPELL_CAST_OK)
        {
            Act(c, what);
            return true;
        }
        return false;
    }

    // PvP trinket / racial when hard-controlled and it matters.
    bool BreakCc(Ctx& c)
    {
        Player* bot = c.bot;
        int32 left = HardCcLeft(bot);
        if (left < 2500)
            return false;
        bool matters = Hp(bot) < 65.0f || (c.partner && Hp(c.partner) < 50.0f) || left > 5000;
        if (!matters)
            return false;
        if (bot->HasSpell(EMFH) && !bot->HasSpellCooldown(EMFH) &&
            bot->CastSpell(bot, EMFH, false) == SPELL_CAST_OK)
        {
            Act(c, "every man for himself");
            return true;
        }
        for (uint8 slot : {EQUIPMENT_SLOT_TRINKET1, EQUIPMENT_SLOT_TRINKET2})
        {
            Item* it = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
            if (!it)
                continue;
            ItemTemplate const* proto = it->GetTemplate();
            for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
                if (proto->Spells[i].SpellId == int32(PVP_TRINKET))
                {
                    if (bot->HasSpellCooldown(PVP_TRINKET))
                        return false;
                    if (bot->CastSpell(bot, PVP_TRINKET, false, it) == SPELL_CAST_OK)
                    {
                        Act(c, "pvp trinket");
                        return true;
                    }
                    return false;
                }
        }
        return false;
    }

    // Attack mode owner (hunter): Auto Shot on target at range, melee in contact, nothing otherwise.
    void AutoShot(Ctx& c, Unit* t)
    {
        Player* bot = c.bot;
        Spell* cur = bot->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL);
        if (!t)
        {
            if (cur)
                bot->InterruptSpell(CURRENT_AUTOREPEAT_SPELL);
            return;
        }
        if (cur && cur->m_targets.GetUnitTarget() == t)
        {
            if (!bot->HasInArc(float(M_PI) * 0.8f, t) && !MovingNow(bot))
                Face(bot, t);
            return;
        }
        // armed on another unit (e.g. one our team just feared): drop it before anything else
        if (cur)
            bot->InterruptSpell(CURRENT_AUTOREPEAT_SPELL);
        float d = Dist(bot, t);
        if (d < 5.5f || d > 34.0f || !Los(bot, t))
            return;
        if (MovingNow(bot))
            StopMove(c);  // Auto Shot fires only standing; facing the target on a running spline = backpedal
        if (bot->HasUnitState(UNIT_STATE_MELEE_ATTACKING) || bot->GetVictim() != t)
            bot->Attack(t, false);
        Face(bot, t);
        bot->SetSelection(t->GetGUID());
        if (bot->CastSpell(t, H_AUTO, false) == SPELL_CAST_OK)
            Act(c, "auto shot on");
    }

    void MeleeOnTarget(Ctx& c, Unit* t)
    {
        Player* bot = c.bot;
        if (bot->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
            bot->InterruptSpell(CURRENT_AUTOREPEAT_SPELL);
        if (bot->GetVictim() != t || !bot->HasUnitState(UNIT_STATE_MELEE_ATTACKING))
        {
            bot->SetSelection(t->GetGUID());
            bot->Attack(t, true);
            Act(c, "melee attack");
        }
        // an off-target shot (Silencing Shot on the healer) moved the selection: back to the melee target
        if (bot->GetTarget() != t->GetGUID())
            bot->SetSelection(t->GetGUID());
        if (!bot->HasInArc(float(M_PI) * 0.8f, t) && !MovingNow(bot))
            Face(bot, t);
    }

    void PetAttack(Ctx& c, Unit* t)
    {
        Pet* pet = c.bot->GetPet();
        if (!pet || !pet->IsAlive() || !pet->GetCharmInfo())
            return;
        if (!t)
        {
            if (pet->GetVictim())
            {
                pet->AttackStop();
                pet->GetCharmInfo()->SetIsCommandAttack(false);
                c.ai->PetFollow();
            }
            return;
        }
        if (pet->GetVictim() == t)
            return;
        CharmInfo* ci = pet->GetCharmInfo();
        pet->ClearUnitState(UNIT_STATE_FOLLOW);
        if (pet->GetVictim())
            pet->AttackStop();
        ci->SetIsCommandAttack(true);
        ci->SetIsAtStay(false);
        ci->SetIsFollowing(false);
        ci->SetIsCommandFollow(false);
        ci->SetIsReturning(false);
        pet->AI()->AttackStart(t);
    }

    // Pets / guardians never break our CC: the hunter pet goes passive while any enemy is in our breakable CC
    // (commanded attacks still work), any pet or guardian (Shadowfiend) hitting a CC'd unit is pulled off.
    void ControlPets(Ctx& c)
    {
        bool ourCc = false;
        for (Player* e : c.enemies)
            if (InBreakableCc(e) || (c.co->ccPending == e->GetGUID() && c.now - c.co->ccPendingMs < 1500))
                ourCc = true;
        Pet* pet = c.bot->GetPet();
        if (pet && pet->IsAlive())
        {
            ReactStates want = ourCc ? REACT_PASSIVE : REACT_DEFENSIVE;
            if (pet->GetReactState() != want)
                pet->SetReactState(want);
        }
        std::vector<Unit*> ctl(c.bot->m_Controlled.begin(), c.bot->m_Controlled.end());
        for (Unit* u : ctl)
        {
            if (!u || !u->IsAlive())
                continue;
            Unit* v = u->GetVictim();
            if (v && (InBreakableCc(v) || (c.co->ccPending == v->GetGUID() && c.now - c.co->ccPendingMs < 1500)))
            {
                u->AttackStop();
                if (CharmInfo* ci = u->GetCharmInfo())
                    ci->SetIsCommandAttack(false);
                u->GetMotionMaster()->Clear();
                u->GetMotionMaster()->MoveFollow(c.bot, 2.0f, float(M_PI));
                Act(c, "pull pet off our cc");
            }
        }
    }

    // ------------------------------------------------------------------------------------------------
    // team coach
    // ------------------------------------------------------------------------------------------------
    void UpdateCoach(Ctx& c)
    {
        Coach& co = *c.co;
        if (c.now - co.updMs < 400 && co.updMs)
            return;
        co.updMs = c.now;
        Player* cur = co.kill ? ObjectAccessor::FindPlayer(co.kill) : nullptr;
        bool curOk = cur && std::find(c.enemies.begin(), c.enemies.end(), cur) != c.enemies.end();
        Player* best = nullptr;
        float bestScore = -1e9f;
        // teammates the brain does not drive (playerbots class logic or a human) lead the focus: follow their target
        std::vector<Unit*> mateTargets;
        for (Player* a : c.allies)
        {
            uint8 cls = a->getClass();
            bool brainUnit = (cls == CLASS_HUNTER || cls == CLASS_PRIEST) && GET_PLAYERBOT_AI(a) &&
                             (cls == CLASS_HUNTER ? AiFactory::GetPlayerSpecTab(a) == 1 : AiFactory::GetPlayerSpecTab(a) == 0);
            if (brainUnit || IsHealerP(a))
                continue;
            Unit* v = a->GetVictim();
            if (!v)
                v = ObjectAccessor::GetUnit(*a, a->GetTarget());
            if (v)
                mateTargets.push_back(v);
        }
        for (Player* e : c.enemies)
        {
            float sc = 100.0f - Hp(e);
            if (std::find(mateTargets.begin(), mateTargets.end(), e) != mateTargets.end())
                sc += 80.0f;
            if (!IsHealerP(e))
                sc += 30.0f;
            if (e == cur)
                sc += 20.0f;  // sticky
            if (DamageImmune(e) || PhysImmune(e))
                sc -= 200.0f;
            if (InBreakableCc(e))
                sc -= 100.0f;
            if (sc > bestScore)
            {
                bestScore = sc;
                best = e;
            }
        }
        if (best && (!curOk || best != cur))
        {
            co.kill = best->GetGUID();
            co.killSince = c.now;
        }
    }

    // The unit our damage dealers hit now: the kill target unless it is in our breakable CC / immune.
    Player* DamageTarget(Ctx& c)
    {
        Player* k = c.co->kill ? ObjectAccessor::FindPlayer(c.co->kill) : nullptr;
        if (k && std::find(c.enemies.begin(), c.enemies.end(), k) == c.enemies.end())
            k = nullptr;
        auto pending = [&](Player* e) { return c.co->ccPending == e->GetGUID() && c.now - c.co->ccPendingMs < 1500; };
        if (k && !InBreakableCc(k) && !DamageImmune(k) && !pending(k))
            return k;
        Player* alt = nullptr;
        for (Player* e : c.enemies)
            if (e != k && !InBreakableCc(e) && !DamageImmune(e) && !pending(e))
                if (!alt || Dist(c.bot, e) < Dist(c.bot, alt))
                    alt = e;
        return alt;
    }

    // ------------------------------------------------------------------------------------------------
    // hunter executor
    // ------------------------------------------------------------------------------------------------
    // Hunter instant shots (all usable on the move: Cast() turns to a target behind us for one tick). Shared by the
    // kiting state and the standing rotation. Returns true when one went out.
    bool Instants(Ctx& c, Unit* t, float mana, bool kiting)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        float th = Hp(t);
        if (th < 20.0f && Cast(c, t, H_KILL, kiting ? "kill shot (moving)" : "kill shot"))
            return true;
        // Scatter the enemy healer while the kill target is low (healer CC), never our kill target
        for (Player* e : c.enemies)
            if (e != t && IsHealerP(e) && th < 40.0f && Dist(bot, e) <= 15.0f && !InBreakableCc(e) &&
                BtPvp::DrAllows(e, Rank(c, H_SCATTER)) && Cast(c, e, H_SCATTER, "scatter healer (kill window)"))
                return true;
        if (Cast(c, t, H_CHIMERA, kiting ? "chimera shot (moving)" : "chimera shot"))
            return true;
        if (Cast(c, t, H_AIMED, kiting ? "aimed shot (moving)" : "aimed shot"))
            return true;
        // Viper Sting the enemy healer (no damage: never breaks CC)
        for (Player* e : c.enemies)
            if (IsHealerP(e) && e->GetMaxPower(POWER_MANA) && e->GetPower(POWER_MANA) * 100 / e->GetMaxPower(POWER_MANA) > 25 &&
                !e->HasAura(Rank(c, H_VIPERSTING)) && Dist(bot, e) < 33.0f && mana > 25.0f &&
                Cast(c, e, H_VIPERSTING, "viper sting healer"))
                return true;
        // Serpent Sting only on a target our healer will not fear (non-melee)
        Player* tp = t->ToPlayer();
        if (tp && !IsMeleeP(tp) && !t->HasAura(Rank(c, H_SERPENT), bot->GetGUID()) &&
            Cast(c, t, H_SERPENT, kiting ? "serpent sting (moving)" : "serpent sting"))
            return true;
        if (Cast(c, t, H_ARCANE, kiting ? "arcane shot (moving)" : "arcane shot"))
            return true;
        return false;
    }

    void HunterTick(Ctx& c)
    {
        Player* bot = c.bot;
        BotState& s = *c.s;
        Player* tgt = DamageTarget(c);
        Player* onMe = MeleeOn(c, bot, 8.0f);
        // a free melee running at us is handled like one on us (Concussive at range, keep kiting) until it is slowed
        if (!onMe)
            if (Player* ch = MeleeOn(c, bot, 13.0f))
                if (ch->GetVictim() == bot && !Slowed(ch))
                    onMe = ch;
        // hysteresis: once kiting, keep the chasing melee as "on us" out to 12 yd (no Kite/Ranged flapping at 8 yd,
        // which re-armed Auto Shot every tick and turned the bot backwards on a running spline)
        if (!onMe && s.st == St::Kite)
            if (Player* ch = MeleeOn(c, bot, 12.0f))
                onMe = ch;
        Player* onHealer = c.healer && c.healer != bot ? MeleeOn(c, c.healer, 6.0f) : nullptr;
        // Our team just put the shot target into a breakable CC: stop shooting it (cast and Auto Shot).
        if (Spell* sp = bot->GetCurrentSpell(CURRENT_GENERIC_SPELL))
            if (Unit* st = sp->m_targets.GetUnitTarget())
                if (st != bot && InBreakableCc(st))
                {
                    bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                    Act(c, "cancel shot (target in our cc)");
                }
        if (Spell* ar = bot->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
            if (Unit* st = ar->m_targets.GetUnitTarget())
                if (InBreakableCc(st))
                    bot->InterruptSpell(CURRENT_AUTOREPEAT_SPELL);
        bool casting = Casting(bot);

        // off-GCD reflexes first ------------------------------------------------------------
        // Silencing Shot on any enemy cast (heals / CC) in range.
        for (Player* e : c.enemies)
        {
            Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            if (!sp)
                sp = e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
            if (!sp)
                continue;
            SpellInfo const* esi = sp->GetSpellInfo();
            bool channel = esi->IsChanneled();
            if (!channel && (sp->GetCastTime() < 1000 || sp->GetCastTimeRemaining() < 250))
                continue;
            // the healer: any real cast; others: CC or long casts
            if (!IsHealerP(e) && !BtPvp::IsCcSpell(esi) && sp->GetCastTime() < 1800 && !channel)
                continue;
            if (Cast(c, e, H_SILENCE, "silencing shot on cast", true))
                return;
        }

        // Guide (MM duel notes): pre-Deterrence when a gap-closer is coming - a warrior 8-25 yd out with Intercept
        // ready, or a DK within 30 yd with Death Grip ready (Deterrence deflects the grip) - before it lands, not after.
        if (!bot->HasAura(A_DETERRENCE) && Hp(bot) < 80.0f && Ready(c, Rank(c, H_DETER)))
            for (Player* e : c.enemies)
            {
                if (Controlled(e) || (e->GetVictim() != bot && e->GetTarget() != bot->GetGUID()))
                    continue;
                float de = Dist(e, bot);
                auto ready = [&](uint32 id) { return e->HasSpell(id) && e->GetSpellCooldownDelay(id) == 0; };
                bool intercept = e->getClass() == CLASS_WARRIOR && de >= 8.0f && de <= 25.0f && ready(20252);
                bool grip = e->getClass() == CLASS_DEATH_KNIGHT && de >= 5.0f && de <= 30.0f && ready(49576);
                if ((intercept || grip) && Cast(c, bot, H_DETER, intercept ? "pre-deterrence (intercept)" : "pre-deterrence (death grip)"))
                {
                    s.kiteUntil = c.now + 5000;
                    return;
                }
            }
        // Readiness only when Deterrence, Disengage and Scatter are all on cooldown (resets the spacing cycle)
        if (onMe && OnCd(bot, Rank(c, H_DETER)) && OnCd(bot, Rank(c, H_DISENGAGE)) && OnCd(bot, Rank(c, H_SCATTER)) &&
            Cast(c, bot, H_READINESS, "readiness (spacing tools down)", true))
            return;

        // Defensive --------------------------------------------------------------------------
        if (onMe && Hp(bot) < 35.0f && !bot->HasAura(A_DETERRENCE))
        {
            SetState(c, St::Defensive);
            if (Cast(c, bot, H_DETER, "deterrence"))
                return;
        }

        // Peel for our healer ------------------------------------------------------------------
        if (onHealer && !PhysImmune(onHealer))
        {
            SetState(c, St::Peel);
            // Master's Call frees a rooted / snared healer
            if (Slowed(c.healer) && Cast(c, c.healer, H_MASTERSCALL, "master's call on healer"))
                return;
            if (Hp(c.healer) < 55.0f && Hp(onHealer) > 25.0f && BtPvp::DrAllows(onHealer, Rank(c, H_FREEZEARROW)) &&
                !FearImmune(onHealer) && CastAt(c, onHealer, H_FREEZEARROW, "freezing arrow peel"))
                return;
            if (Hp(c.healer) < 70.0f && Dist(bot, onHealer) <= 15.0f && BtPvp::DrAllows(onHealer, Rank(c, H_SCATTER)) &&
                Cast(c, onHealer, H_SCATTER, "scatter shot peel"))
                return;
            if (!Slowed(onHealer) && !onHealer->HasAura(A_HOF) && Cast(c, onHealer, H_CONC, "concussive shot peel"))
                return;
        }

        // Enemy melee on me ------------------------------------------------------------------------
        if (onMe && !PhysImmune(onMe))
        {
            float d = Dist(bot, onMe);
            bool slowed = Slowed(onMe);
            int nMelee = 0;
            bool dkOnMe = false;
            for (Player* e : c.enemies)
                if (IsMeleeP(e) && !Controlled(e) && Dist(e, bot) <= 8.0f)
                {
                    ++nMelee;
                    if (e->getClass() == CLASS_DEATH_KNIGHT)
                        dkOnMe = true;
                }
            bool deter = bot->HasAura(A_DETERRENCE);
            // Two melee or a DK on us: Deterrence early, then kite to the healer / a pillar.
            if ((nMelee >= 2 || dkOnMe) && Hp(bot) < 70.0f && !deter && Cast(c, bot, H_DETER, "deterrence (2 melee / dk)"))
            {
                s.kiteUntil = c.now + 5000;
                return;
            }
            if (!deter)
            {
                // contact only to land Wing Clip (no cooldown), then Disengage and kite
                if (d <= 5.0f && !slowed && Cast(c, onMe, H_WINGCLIP, "wing clip"))
                    return;
                if (!slowed && d > 5.5f && Cast(c, onMe, H_CONC, "concussive shot self-peel"))
                    return;
                if (d <= 5.0f && Cast(c, bot, H_FROSTTRAP, "frost trap"))
                    return;
                // two melee: take the second one out (Scatter, then Freezing Arrow on it) and kite the first
                if (nMelee >= 2)
                    for (Player* e : c.enemies)
                    {
                        if (e == onMe || !IsMeleeP(e) || Controlled(e) || Dist(e, bot) > 15.0f || e == tgt)
                            continue;
                        if (BtPvp::DrAllows(e, Rank(c, H_SCATTER)) && Cast(c, e, H_SCATTER, "scatter second melee"))
                            return;
                        if (!FearImmune(e) && CastAt(c, e, H_FREEZEARROW, "freezing arrow second melee"))
                            return;
                    }
                if (d <= 6.0f && (slowed || nMelee >= 2) && !Rooted(bot) && Ready(c, Rank(c, H_DISENGAGE)))
                {
                    if (MovingNow(bot))
                        StopMove(c);
                    Face(bot, onMe);
                    if (Cast(c, bot, H_DISENGAGE, "disengage"))
                    {
                        s.kiteUntil = c.now + 2500;
                        return;
                    }
                }
                // Hamstrung / chained ourselves: Master's Call frees us
                if (Slowed(bot) && d <= 6.0f && Cast(c, bot, H_MASTERSCALL, "master's call self"))
                    return;
            }
            // Core model (owner): always mobile. Kite and shoot on the move; melee contact is a tool (Wing Clip above),
            // a state only while we are rooted and cannot move.
            if (Rooted(bot) && !deter)
                SetState(c, St::MeleeContact);
            else
                SetState(c, St::Kite);
        }
        else if (!onHealer)
            SetState(c, tgt ? St::Ranged : St::Approach);

        // Aspect / mana ----------------------------------------------------------------------------
        uint32 dh = Rank(c, H_DRAGONHAWK);
        uint32 vip = Rank(c, H_VIPER);
        float mana = bot->GetMaxPower(POWER_MANA) ? 100.0f * bot->GetPower(POWER_MANA) / bot->GetMaxPower(POWER_MANA) : 100.0f;
        // Viper while low (earlier when there is nothing to shoot, e.g. a bubbled healer), Dragonhawk back at 50%
        // (or at 25% for a kill target in execute range).
        bool killWin = tgt && Hp(tgt) < 35.0f;
        bool wantViper = vip && (mana < 12.0f || (!tgt && mana < 45.0f)) && !killWin;
        if (wantViper && !onMe && !bot->HasAura(vip) && Cast(c, bot, H_VIPER, "aspect of the viper"))
            return;
        if (dh && !bot->HasAura(dh) && !wantViper && (mana > 50.0f || !bot->HasAura(vip) || (killWin && mana > 25.0f)) &&
            Cast(c, bot, H_DRAGONHAWK, "aspect of the dragonhawk"))
            return;

        // Movement and attack mode by state -----------------------------------------------------------
        // Kite / MeleeContact need the melee; a state kept from an earlier tick (peel / immune branches) without it
        // falls back to ranged (v68 crash: onMe null in Kite).
        if (!onMe && (s.st == St::Kite || s.st == St::MeleeContact))
            SetState(c, tgt ? St::Ranged : St::Approach);
        switch (s.st)
        {
            case St::MeleeContact:
            {
                // rooted: we cannot move - melee + Raptor Strike in reach, otherwise shoot (gap tools above)
                if (Dist(bot, onMe) > 5.0f)
                {
                    tgt = tgt ? tgt : (InBreakableCc(onMe) ? nullptr : onMe);
                    break;
                }
                MeleeOnTarget(c, onMe);
                PetAttack(c, onMe);
                if (Cast(c, onMe, H_RAPTOR, "raptor strike (rooted)"))
                    return;
                return;
            }
            case St::Kite:
            {
                float d = Dist(bot, onMe);
                bool meleeFree = !Slowed(onMe) && !Controlled(onMe);
                // 9.5 / 10.5 yd band: keep the current mode (running or standing) in between
                bool running = s.moving && MovingNow(bot);
                if (d < (running ? 10.5f : 9.5f) || c.now < s.kiteUntil || (meleeFree && d < 14.0f))
                {
                    float x, y, z;
                    Unit* shotT = tgt ? tgt : (InBreakableCc(onMe) ? nullptr : onMe);
                    if (shotT)
                        PetAttack(c, shotT);
                    // (Auto Shot is armed at the next stop: arming needs facing, which would turn us backwards on the run.
                    // An armed Auto Shot / attack victim keeps the bot turned to the target on a running spline =
                    // backpedal, so both are dropped for the run.)
                    if (bot->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
                        bot->InterruptSpell(CURRENT_AUTOREPEAT_SPELL);
                    if (bot->GetVictim())
                        bot->AttackStop();
                    // shoot on the move: one instant per GCD (Cast turns to the target for one tick if it is behind)
                    if (!casting && shotT && !bot->HasAura(A_DETERRENCE) && Instants(c, shotT, mana, true))
                        return;
                    if (AwayPoint(c, onMe, 8.0f, c.healer && c.healer != bot ? c.healer : nullptr, x, y, z))
                    {
                        MoveTo(c, x, y, z, "kite");
                        return;
                    }
                    // cornered: fight where we stand
                    MeleeOnTarget(c, onMe);
                    Cast(c, onMe, H_RAPTOR, "raptor strike (cornered)");
                    return;
                }
                // far enough: stop, shoot (stop-and-go)
                if (MovingNow(bot))
                    StopMove(c);
                tgt = tgt ? tgt : (InBreakableCc(onMe) ? nullptr : onMe);
                break;
            }
            default:
                break;
        }

        if (!tgt)
        {
            // only an immune enemy left (Divine Shield / Ice Block): stay armed on it so the first shot goes out
            // the moment it drops (our priest Mass Dispels it); no pet, no damage spells
            Player* imm = nullptr;
            for (Player* e : c.enemies)
                if (DamageImmune(e) && !InBreakableCc(e))
                    imm = e;
            AutoShot(c, imm);
            PetAttack(c, nullptr);
            if (imm && Dist(bot, imm) <= 33.0f && Los(bot, imm))
            {
                if (MovingNow(bot) && c.s->moving)
                    StopMove(c);
                return;
            }
            // approach the enemy team / stay with the healer
            Player* any = nullptr;
            for (Player* e : c.enemies)
                if (!any || Dist(bot, e) < Dist(bot, any))
                    any = e;
            if (any && (Dist(bot, any) > 30.0f || !Los(bot, any)) && !InBreakableCc(any))
                MoveTo(c, any->GetPositionX(), any->GetPositionY(), any->GetPositionZ(), "approach");
            else if (MovingNow(bot) && c.s->moving)
                StopMove(c);
            return;
        }

        PetAttack(c, tgt);

        // Ranged positioning: in range + LOS of the target, healer in LOS / range.
        float dt = Dist(bot, tgt);
        bool losT = Los(bot, tgt);
        if (s.st != St::Kite && (dt > 33.0f || !losT))
        {
            Unit* anchor = tgt;
            MoveTo(c, anchor->GetPositionX(), anchor->GetPositionY(), anchor->GetPositionZ(), "to range/los");
            return;
        }
        if (dt < 6.0f && !onMe && s.st != St::MeleeContact)
        {
            // target is a non-melee too close for Auto Shot: step out
            float x, y, z;
            if (AwayPoint(c, tgt, 6.0f, nullptr, x, y, z))
            {
                MoveTo(c, x, y, z, "out of dead zone");
                return;
            }
        }
        if (c.healer && c.healer != bot && (Dist(bot, c.healer) > 35.0f || !Los(bot, c.healer)) && !onMe)
        {
            MoveTo(c, c.healer->GetPositionX(), c.healer->GetPositionY(), c.healer->GetPositionZ(), "to healer los");
            return;
        }
        else if (MovingNow(bot) && s.st != St::Kite)  // a kite spline left running would carry us backwards while we face the target
            StopMove(c);

        AutoShot(c, tgt);
        if (casting)
            return;

        // Offensive rotation (GCD) ------------------------------------------------------------------
        float th = Hp(tgt);
        bool pressured = onMe != nullptr;
        // guide: Rapid Fire early (it makes a warrior burn Shield Block / Wall), whenever we have space
        (void)th;
        if (!pressured && !Rooted(bot) && Cast(c, bot, H_RAPID, "rapid fire"))
            return;
        if (Instants(c, tgt, mana, false))
            return;
        // Steady Shot only when nothing can reach / interrupt us
        if (!pressured && !MeleeOn(c, bot, 15.0f) && !InterruptThreat(c, 1600) && !MovingNow(bot) &&
            Cast(c, tgt, H_STEADY, "steady shot"))
            return;
    }

    // ------------------------------------------------------------------------------------------------
    // disc priest executor
    // ------------------------------------------------------------------------------------------------
    bool CastSafe(Ctx& c, uint32 castMs)
    {
        // a melee next to us whose interrupt is on cooldown cannot stop the cast: heal through it
        return !InterruptThreat(c, castMs);
    }

    bool DispelUseful(Unit* u, bool friendly)
    {
        for (auto const& kv : u->GetAppliedAuras())
        {
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            if (si->Dispel != DISPEL_MAGIC)
                continue;
            if (friendly)
            {
                if (kv.second->IsPositive())
                    continue;
                if (BtPvp::IsCcSpell(si) || si->HasAura(SPELL_AURA_MOD_STUN) || si->HasAura(SPELL_AURA_MOD_FEAR) ||
                    si->HasAura(SPELL_AURA_MOD_SILENCE) || si->HasAura(SPELL_AURA_MOD_ROOT) ||
                    si->HasAura(SPELL_AURA_MOD_CONFUSE))
                    return true;
            }
            else
            {
                if (!kv.second->IsPositive())
                    continue;
                uint32 id = si->Id;
                if (id == A_HOF || id == 1022 || id == 5599 || id == 10278 || id == 53601 || id == 54428 ||
                    id == 6940 || id == 10060 || id == 12472 || id == 29166 || id == 53563)
                    return true;
            }
        }
        return false;
    }

    // Healer positioning score of a point (lower = better): keep LOS / range to our partner, break LOS to enemy
    // casters and the enemy healer (pillar play), stay out of enemy melee reach, short walk. trained = a melee is on
    // us: points that do not gain distance from it are penalised, the enemy healer's LOS weighs more (its melee
    // follows us out of its heals).
    float SpotScore(Ctx& c, Player* partner, Player* trainer, float x, float y, float z, float walk)
    {
        float sc = walk * 0.35f;
        if (partner && partner != c.bot)
        {
            if (!LosFromPoint(partner, x, y, z))
                sc += 30.0f;
            float dp = partner->GetDistance2d(x, y);
            if (dp > 28.0f)
                sc += 12.0f + (dp - 28.0f);
        }
        for (Player* e : c.enemies)
        {
            if (Controlled(e))
                continue;
            float de = e->GetDistance2d(x, y);
            if (IsMeleeP(e))
            {
                if (e == trainer)
                {
                    float now = Dist(c.bot, e);
                    if (de < now + 2.0f)
                        sc += 10.0f;
                }
                else if (de < 8.0f)
                    sc += 10.0f;
                continue;
            }
            if (de < 40.0f && LosFromPoint(e, x, y, z))
                sc += IsHealerP(e) ? (trainer ? 9.0f : 5.0f) : 7.0f;
        }
        return sc;
    }

    // Best nearby spot by SpotScore (4 / 8 / 12 yd rings); returns true when it beats staying put by `margin`.
    bool PillarSpot(Ctx& c, Player* partner, Player* trainer, float margin, float& ox, float& oy, float& oz)
    {
        Player* bot = c.bot;
        float cur = SpotScore(c, partner, trainer, bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), 0.0f);
        float best = cur;
        bool found = false;
        for (float r : {4.0f, 8.0f, 12.0f})
            for (int k = 0; k < 12; ++k)
            {
                float a = float(k) * float(M_PI) / 6.0f;
                float x = bot->GetPositionX() + std::cos(a) * r;
                float y = bot->GetPositionY() + std::sin(a) * r;
                float z;
                if (!PointOk(bot, x, y, z))
                    continue;
                float sc = SpotScore(c, partner, trainer, x, y, z, r);
                if (sc < best)
                {
                    best = sc;
                    ox = x;
                    oy = y;
                    oz = z;
                    found = true;
                }
            }
        return found && best + margin < cur;
    }

    void PriestTick(Ctx& c)
    {
        Player* bot = c.bot;
        BotState& s = *c.s;
        Player* onMe = MeleeOn(c, bot, 7.0f);
        Player* hunter = c.partner;

        // Cancel a cast that is about to be interrupted (enemy with a ready interrupt got in reach).
        if (Spell* sp = bot->GetCurrentSpell(CURRENT_GENERIC_SPELL))
        {
            int32 left = sp->GetCastTimeRemaining();
            // a shadow cast is the bait (fake cast): let them kick it, it only locks Shadow
            bool bait = sp->GetSpellInfo()->GetSchoolMask() == SPELL_SCHOOL_MASK_SHADOW;
            if (!bait && left > 250 && InterruptThreat(c, uint32(left)))
            {
                bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                Act(c, "cancel cast (interrupt threat)");
            }
            else
                return;
        }
        if (Spell* ch = bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
        {
            (void)ch;
            if (InterruptThreat(c, 600) && Hp(bot) > 30.0f)
            {
                bot->InterruptSpell(CURRENT_CHANNELED_SPELL);
                Act(c, "cancel channel (interrupt threat)");
            }
            else
                return;
        }

        // heal target: lowest ally
        Player* low = bot;
        for (Player* a : c.allies)
            if (Hp(a) < Hp(low))
                low = a;
        float lh = Hp(low);
        bool lowAttacked = MeleeOn(c, low, 6.0f) != nullptr;

        // state ---------------------------------------------------------------------------------------
        Player* casterOnMe = nullptr;
        for (Player* e : c.enemies)
            if (!IsMeleeP(e) && !IsHealerP(e) && e->GetVictim() == bot && Dist(e, bot) < 40.0f && Los(e, bot))
                casterOnMe = e;
        if (onMe)
            SetState(c, St::SelfSurvive);
        else if (casterOnMe && Hp(bot) < 70.0f)
            SetState(c, St::LosBreak);
        else if (hunter && (Dist(bot, hunter) > 28.0f || !Los(bot, hunter)))
            SetState(c, St::Reposition);
        else
            SetState(c, St::Heal);

        // emergencies (instant, usable while moving) -------------------------------------------------------
        if (lh < 35.0f && Cast(c, low, P_PAINSUP, "pain suppression"))
            return;
        if (onMe && Hp(bot) < 90.0f && !bot->HasAura(P_WEAKSOUL) && Cast(c, bot, P_SHIELD, "pw:shield self"))
            return;
        // no fear on a unit carrying a DoT / bleed (ours: Piercing Shots, Serpent Sting): it breaks at once,
        // unless we are low and need the seconds anyway
        if (onMe && Dist(bot, onMe) <= 7.0f && !FearImmune(onMe) && !InBreakableCc(onMe) &&
            (!BtPvp::HasDamageOverTime(onMe) || Hp(bot) < 40.0f) &&
            BtPvp::DrAllows(onMe, Rank(c, P_SCREAM)) && (Hp(bot) < 85.0f || c.now - s.stSince > 1500))
        {
            // announce the fear so the hunter stops shooting the target (in-flight shots break it), then fear
            // ~0.5 s later; at low HP fear at once
            uint32 sid = Rank(c, P_SCREAM);
            if (sid && Ready(c, sid))
            {
                bool announced = c.co->ccPending == onMe->GetGUID() && c.now - c.co->ccPendingMs < 1500;
                if (!announced)
                {
                    c.co->ccPending = onMe->GetGUID();
                    c.co->ccPendingMs = c.now;
                    Act(c, "announce scream");
                }
                if ((announced && c.now - c.co->ccPendingMs >= 500) || Hp(bot) < 45.0f)
                    if (Cast(c, bot, P_SCREAM, "psychic scream peel"))
                        return;
            }
        }
        if (onMe && Rank(c, P_FEARWARD) && !bot->HasAura(Rank(c, P_FEARWARD)) && IsMeleeP(onMe) &&
            onMe->getClass() == CLASS_WARRIOR && Cast(c, bot, P_FEARWARD, "fear ward self"))
            return;
        // friendly dispel of hard CC on the partner (HoJ, Repentance, Polymorph, Fear, root)
        if (hunter && Hp(low) > 25.0f && DispelUseful(hunter, true) && Cast(c, hunter, P_DISPEL, "dispel partner cc"))
            return;
        if (!Controlled(bot) && DispelUseful(bot, true) && Cast(c, bot, P_DISPEL, "dispel self"))
            return;
        if (lh < 95.0f && (lowAttacked || lh < 80.0f) && !low->HasAura(P_WEAKSOUL) && Cast(c, low, P_SHIELD, "pw:shield"))
            return;
        // trained by melee: keep instant heals rolling on ourselves (no cast can land here)
        if (onMe && Hp(bot) < 97.0f && !bot->HasAura(Rank(c, P_RENEW), bot->GetGUID()) && Cast(c, bot, P_RENEW, "renew self"))
            return;
        // Fake cast: the melee on us holds a ready interrupt. Bait it with a shadow cast (Mind Blast on it): a kick
        // locks only Shadow, and Penance / Flash Heal are safe until the interrupt is back.
        // Any interrupter in reach (warrior on us, DK with Mind Freeze at range) is baited the same way.
        if (lh < 85.0f && c.now - s.lastBaitMs > 4000)
            if (Player* thr = InterruptThreat(c, 1600))
                if (std::find(c.enemies.begin(), c.enemies.end(), thr) != c.enemies.end() && !InBreakableCc(thr) &&
                    Cast(c, thr, P_MINDBLAST, "bait mind blast (fake cast)"))
                {
                    s.lastBaitMs = c.now;
                    return;
                }

        // movement by state ----------------------------------------------------------------------------
        bool wantStill = false;
        switch (s.st)
        {
            case St::SelfSurvive:
            {
                // trained: pillar to pillar - keep LOS to the hunter (his peels), drag the melee out of its healer's
                // LOS, gain distance when it is slowed; run to the hunter when he is far
                float d = Dist(bot, onMe);
                float x, y, z;
                if (hunter && (Dist(bot, hunter) > 18.0f || !Los(bot, hunter)))
                {
                    if (AwayPoint(c, onMe, 7.0f, hunter, x, y, z))
                        MoveTo(c, x, y, z, "kite to partner");
                }
                else
                {
                    if (!s.losValid || c.now - s.losPickMs > 1200)
                    {
                        s.losValid = PillarSpot(c, hunter, onMe, 3.0f, s.lx, s.ly, s.lz);
                        s.losPickMs = c.now;
                    }
                    if (s.losValid && bot->GetDistance2d(s.lx, s.ly) > 1.5f)
                        MoveTo(c, s.lx, s.ly, s.lz, "kite pillar to pillar");
                    else if ((Slowed(onMe) || d > 4.0f) && AwayPoint(c, onMe, 8.0f, hunter, x, y, z))
                        MoveTo(c, x, y, z, "kite slowed melee");
                    else if (s.moving && MovingNow(bot))
                        StopMove(c);
                }
                break;
            }
            case St::LosBreak:
            {
                if (!s.losValid || c.now - s.losPickMs > 1500)
                {
                    s.losValid = LosBreakPoint(c, casterOnMe, hunter, s.lx, s.ly, s.lz);
                    s.losPickMs = c.now;
                }
                if (s.losValid)
                    MoveTo(c, s.lx, s.ly, s.lz, "los break (pillar)");
                break;
            }
            case St::Reposition:
            {
                if (hunter)
                    MoveTo(c, hunter->GetPositionX(), hunter->GetPositionY(), hunter->GetPositionZ(), "to partner");
                break;
            }
            default:
            {
                // walk into Mass Dispel range of a bubbled enemy
                Player* bubbled = nullptr;
                for (Player* e : c.enemies)
                    if ((e->HasAura(A_DIVINE_SHIELD) || e->HasAura(A_ICE_BLOCK)) && (Dist(bot, e) >= 27.0f || !Los(bot, e)))
                        bubbled = e;
                if (bubbled && lh > 45.0f && !OnCd(bot, Rank(c, P_MASSDISPEL)))
                {
                    MoveTo(c, bubbled->GetPositionX(), bubbled->GetPositionY(), bubbled->GetPositionZ(), "to mass dispel range");
                    break;
                }
                // keep away from enemy melee that is not on us; otherwise stand still and cast
                Player* closeMelee = MeleeOn(c, bot, 12.0f);
                float x, y, z;
                // proactive pillar play while the team is safe: a spot with LOS to the hunter and out of the enemy
                // casters' / healer's LOS (re-evaluated every 2 s, moved to only when clearly better)
                if (lh > 60.0f && !closeMelee && (!s.losValid || c.now - s.losPickMs > 2000))
                {
                    s.losValid = PillarSpot(c, hunter, nullptr, 6.0f, s.lx, s.ly, s.lz);
                    s.losPickMs = c.now;
                }
                if (lh > 60.0f && !closeMelee && s.losValid && bot->GetDistance2d(s.lx, s.ly) > 1.5f)
                    MoveTo(c, s.lx, s.ly, s.lz, "reposition (pillar)");
                else if (closeMelee && !Controlled(closeMelee) && Slowed(closeMelee) && AwayPoint(c, closeMelee, 6.0f, hunter, x, y, z))
                    MoveTo(c, x, y, z, "keep distance");
                else
                {
                    wantStill = true;
                    if (s.moving && MovingNow(bot))
                        StopMove(c);
                }
                break;
            }
        }

        // heals ------------------------------------------------------------------------------------------
        if (lh < 50.0f && CastSafe(c, 2000) && Cast(c, low, P_PENANCE, "penance"))
            return;
        if (lh < 70.0f && CastSafe(c, 1600) && (wantStill || lh < 45.0f) && Cast(c, low, P_FLASH, "flash heal"))
            return;
        // Prayer of Mending on the attacked ally
        bool pomUp = false;
        for (Player* a : c.allies)
            if (a->HasAura(P_POM_BUFF))
                pomUp = true;
        if (!pomUp && Cast(c, lowAttacked ? low : (hunter ? hunter : bot), P_POM, "prayer of mending"))
            return;
        if (lh < 90.0f && !low->HasAura(Rank(c, P_RENEW), bot->GetGUID()) && Cast(c, low, P_RENEW, "renew"))
            return;
        if (lh < 80.0f && CastSafe(c, 2000) && Cast(c, low, P_PENANCE, "penance top-up"))
            return;
        if (lh < 85.0f && CastSafe(c, 1600) && wantStill && Cast(c, low, P_FLASH, "flash heal top-up"))
            return;
        // trained and nothing else to press: no empty GCD - top ourselves up, else hit the melee with Mind Blast
        if (onMe && CastSafe(c, 2000))
        {
            if (Hp(bot) < 98.0f && Cast(c, bot, P_PENANCE, "penance self (trained)"))
                return;
            if (Hp(bot) < 92.0f && Cast(c, bot, P_FLASH, "flash heal self (trained)"))
                return;
            if (!InBreakableCc(onMe) && Cast(c, onMe, P_MINDBLAST, "mind blast (trained filler)"))
                return;
        }

        // Mass Dispel a Divine Shield / Ice Block (the only answer to it) when we are not about to be interrupted
        if (lh > 45.0f && CastSafe(c, 1700))
            for (Player* e : c.enemies)
                if (e->HasAura(A_DIVINE_SHIELD) || e->HasAura(A_ICE_BLOCK))
                {
                    if (Dist(bot, e) < 28.0f && Los(bot, e))
                    {
                        if (CastAt(c, e, P_MASSDISPEL, "mass dispel immunity"))
                            return;
                    }
                    else if (!onMe && !OnCd(bot, Rank(c, P_MASSDISPEL)))
                    {
                        MoveTo(c, e->GetPositionX(), e->GetPositionY(), e->GetPositionZ(), "to mass dispel range");
                        return;
                    }
                }

        // utility when healthy -------------------------------------------------------------------------------
        float mana = 100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA));
        for (Player* e : c.enemies)
            if (DispelUseful(e, false) && Dist(bot, e) < 30.0f && Cast(c, e, P_DISPEL, "dispel enemy buff"))
                return;
        if (Rank(c, P_INNERFIRE) && !bot->HasAura(Rank(c, P_INNERFIRE)) && lh > 70.0f && Cast(c, bot, P_INNERFIRE, "inner fire"))
            return;
        Player* dt = DamageTarget(c);
        if (mana < 55.0f && dt && Cast(c, dt, P_FIEND, "shadowfiend"))
            return;
        if (lh > 92.0f && hunter && !hunter->HasAura(P_WEAKSOUL) && MeleeOn(c, hunter, 8.0f) && Cast(c, hunter, P_SHIELD, "pw:shield partner"))
            return;

        // Damage when the team is safe (owner): nobody below 60%, no melee on us, mana to spare. Healing above
        // always came first. SW:P on the enemies (on a melee only when our Scream is far from ready or it is the last
        // enemy - a DoT breaks the fear), Mind Blast and Smite on the kill target.
        bool safe = lh >= 60.0f && !MeleeOn(c, bot, 8.0f) && mana > 30.0f;
        if (safe)
        {
            bool lastOne = c.enemies.size() == 1;
            bool screamFar = OnCd(bot, Rank(c, P_SCREAM)) && bot->GetSpellCooldownDelay(Rank(c, P_SCREAM)) > 8000;
            uint32 swp = Rank(c, P_SWP);
            for (Player* e : c.enemies)
            {
                if (InBreakableCc(e) || DamageImmune(e) || e->HasAura(swp, bot->GetGUID()))
                    continue;
                if (c.co->ccPending == e->GetGUID() && c.now - c.co->ccPendingMs < 1500)
                    continue;
                if (IsMeleeP(e) && !lastOne && !screamFar)
                    continue;
                if (Dist(bot, e) < 30.0f && Cast(c, e, P_SWP, lastOne ? "sw:pain (last enemy)" : "sw:pain"))
                    return;
            }
            if (dt && !InBreakableCc(dt))
            {
                if (CastSafe(c, 1600) && Cast(c, dt, P_MINDBLAST, lastOne ? "mind blast (last enemy)" : "mind blast (team safe)"))
                    return;
                if (lh >= 75.0f && wantStill && CastSafe(c, 2600) && Cast(c, dt, P_SMITE, lastOne ? "smite (last enemy)" : "smite (team safe)"))
                    return;
            }
        }
    }

    // ------------------------------------------------------------------------------------------------
    // entry
    // ------------------------------------------------------------------------------------------------
    bool Supported(BotState& s) { return (s.cls == CLASS_HUNTER && s.tab == 1) || (s.cls == CLASS_PRIEST && s.tab == 0); }

    bool Hook(Player* bot, PlayerbotAI* ai, uint32 elapsed)
    {
        Battleground* bg = bot->GetBattleground();
        if (!bg || !bg->isArena() || bg->GetStatus() != STATUS_IN_PROGRESS)
            return false;
        if (!bot->IsAlive() || bot->HasAura(27827))
            return false;
        uint64 raw = bot->GetGUID().GetRawValue();
        int ov = OverrideOf(raw);
        if (ov == 0 || (ov < 0 && !g_enabled.load(std::memory_order_relaxed)))
            return false;
        if (ai->IsLegacyPvp())
            return false;

        BotState& s = StateOf(bot);
        if (s.instance != bg->GetInstanceID())
        {
            uint8 cls = bot->getClass();
            s = BotState();
            s.instance = bg->GetInstanceID();
            s.cls = cls;
            s.tab = AiFactory::GetPlayerSpecTab(bot);
            s.accum = TICK_MS;
        }
        if (!Supported(s))
            return false;
        s.accum += elapsed;
        if (s.accum < TICK_MS)
            return true;
        s.accum = 0;
        g_activeTicks.fetch_add(1, std::memory_order_relaxed);

        Ctx c;
        c.bot = bot;
        c.ai = ai;
        c.bg = bg;
        c.s = &s;
        c.now = getMSTime();
        TeamId team = bot->GetBgTeamId();
        c.co = &CoachOf(bg->GetInstanceID(), team);
        for (auto const& kv : bg->GetPlayers())
        {
            Player* p = kv.second;
            if (!p || !p->IsInWorld() || p->GetMap() != bot->GetMap() || !p->IsAlive() || p->HasAura(27827))
                continue;
            if (p->GetBgTeamId() == team)
            {
                c.allies.push_back(p);
                if (p != bot && !c.partner)
                    c.partner = p;
                if (IsHealerP(p))
                    c.healer = p;
            }
            else if (bot->CanSeeOrDetect(p))
            {
                c.enemies.push_back(p);
                Coach::Seen& sn = c.co->seen[p->GetGUID().GetRawValue()];
                sn.x = p->GetPositionX();
                sn.y = p->GetPositionY();
                sn.z = p->GetPositionZ();
                sn.ms = c.now;
            }
            else
            {
                auto it = c.co->seen.find(p->GetGUID().GetRawValue());
                if (it != c.co->seen.end())
                    c.hidden.push_back({p, it->second.x, it->second.y, it->second.z, c.now - it->second.ms});
            }
        }

        UpdateCoach(c);
        ControlPets(c);

        if (Controlled(bot))
        {
            SetState(c, St::Controlled);
            BreakCc(c);
            return true;
        }
        if (s.st == St::Controlled)
            s.st = St::None;

        if (s.cls == CLASS_HUNTER)
            HunterTick(c);
        else
            PriestTick(c);
        return true;
    }
}

namespace Brain
{
    void LoadConfig() { BrainImpl::g_enabled = sConfigMgr->GetOption<bool>("BotTactics.Brain.Enable", false); }

    void Install()
    {
        g_btBrainHook = &BrainImpl::Hook;
        LOG_INFO("module", "mod-bot-tactics: PvP brain hook installed (BotTactics.Brain.Enable = {}).",
                 BrainImpl::g_enabled.load() ? 1 : 0);
    }

    bool Enabled() { return BrainImpl::g_enabled; }
    void SetEnabled(bool on) { BrainImpl::g_enabled = on; }

    void SetOverride(ObjectGuid guid, int state)
    {
        std::lock_guard<std::mutex> lock(BrainImpl::g_ovLock);
        if (state < 0)
            BrainImpl::g_overrides.erase(guid.GetRawValue());
        else
            BrainImpl::g_overrides[guid.GetRawValue()] = state;
    }

    void ClearOverrides()
    {
        std::lock_guard<std::mutex> lock(BrainImpl::g_ovLock);
        BrainImpl::g_overrides.clear();
    }

    std::string Status()
    {
        std::ostringstream o;
        size_t ov;
        {
            std::lock_guard<std::mutex> lock(BrainImpl::g_ovLock);
            ov = BrainImpl::g_overrides.size();
        }
        o << "brain " << (BrainImpl::g_enabled ? "on" : "off") << ", overrides " << ov << ", active ticks "
          << BrainImpl::g_activeTicks.load();
        return o.str();
    }
}
