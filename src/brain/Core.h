/*
 * mod-bot-tactics - PvP brain, shared core (see Brain.h): switches, world model, primitives, team coach.
 *
 * Layout (header-only, all included once at the end of BotTacticsModule.cpp through BrainImpl.h):
 *   Core.h        world model (allies / enemies / roles / CC / interrupt threats), primitives (face-then-cast,
 *                 movement owner, attack-mode owner, pets, trinket), team coach (kill target, our-CC set)
 *   ClassData.h   per-class ability tables (Kit): interrupts, CC, slows, gap closers, defensives, peels, tricks
 *   RoleRanged.h  ranged layer: kite / stand, range + LOS keeping, healer LOS, peels, shoot on the move
 *   RoleHealer.h  healer layer: fake casts, interrupt-aware casting, pillars / LOS, trained play, safe damage
 *   RoleMelee.h   melee layer: stick, gap closers, slows, interrupts, healer CC swap, peel, defensives
 *   Spec*.h       per spec: kit + rotation hooks only
 *
 * Runs on the thread that updates the bot (map update); per-bot / per-team state lives in mutex-guarded maps, a
 * 2v2 arena is one map so both team members are updated by the same thread.
 */

#include "brain/Brain.h"

#include "AiFactory.h"
#include "Battleground.h"
#include "Config.h"
#include "GameObject.h"
#include "GameTime.h"
#include "Bag.h"
#include "Item.h"
#include "Log.h"
#include "Map.h"
#include "MotionMaster.h"
#include "MoveSpline.h"
#include "PathGenerator.h"
#include "ObjectAccessor.h"
#include "Pet.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "ServerFacade.h"
#include "SharedDefines.h"
#include "Spell.h"
#include "SpellAuraEffects.h"
#include "SpellAuras.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "Timer.h"

#include "Pvp/BtPvp.h"
#include "PvpUtils.h"
#include "BattleGroundTactics.h"  // BG R1: the side's discipline of this match (BGTactics::GetBgDiscipline)
#include "BattlegroundAB.h"
#if __has_include("BgSideConf.h")
#include "BgSideConf.h"  // BG bench: per-side override of bg.focus
#define BRAIN_BG_SIDECONF 1
#endif
#include "brain/Params.h"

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
    std::atomic<bool> g_anyOverride{false};  // bench overrides exist (skip the lookup for every live bot otherwise)
    std::atomic<uint32> g_activeTicks{0};

    int OverrideOf(uint64 raw)
    {
        std::lock_guard<std::mutex> lock(g_ovLock);
        auto it = g_overrides.find(raw);
        return it == g_overrides.end() ? -1 : it->second;
    }

    constexpr uint32 TICK_MS = 100;

    // Stage 2 specs (melee role) are claimed only with override 2 (bench mask 256 / 512) or BotTactics.Brain.Melee.
    std::atomic<bool> g_meleeEnabled{false};

    // True when the brain has a spec executor for this player (defined in BrainImpl.h, spec registry).
    bool BrainDriven(Player* p);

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
        H_VIPERSTING = 3034, H_TRANQ = 19801, H_KILLCMD = 34026,
        // priest
        P_SHIELD = 17, P_WEAKSOUL = 6788, P_PENANCE = 47540, P_FLASH = 2061, P_RENEW = 139, P_POM = 33076,
        P_POM_BUFF = 41635, P_SCREAM = 8122, P_PAINSUP = 33206, P_DISPEL = 527, P_FEARWARD = 6346, P_FIEND = 34433,
        P_INNERFIRE = 588, P_WAND = 5019, P_SWP = 589, P_MASSDISPEL = 32375, P_MINDBLAST = 8092, P_SMITE = 585, P_DESPERATE = 19236, P_DEVOUR = 2944, P_SWD = 32379, P_HOLYFIRE = 14914, P_MANABURN = 8129,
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
        Controlled, Approach,
        // melee
        Stick, HealerCc, PeelMate, Survive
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
            case St::Stick: return "Stick";
            case St::HealerCc: return "HealerCc";
            case St::PeelMate: return "PeelMate";
            case St::Survive: return "Survive";
            default: return "None";
        }
    }

    struct BotState
    {
        uint8 cls = 0;
        uint8 tab = 255;
        uint32 instance = 0;
        uint8 where = 0;        // Where (arena / bg / duel / world) of the current fight
        uint64 coachKey = 0;
        uint32 lastTickMs = 0;  // outside arenas: > 5 s without a tick = a new fight
        bool petPassive = false;  // outside arenas: we set the pet passive (undone on release)
        uint32 accum = 0;
        St st = St::None;
        uint32 stSince = 0;
        std::unordered_map<uint32, uint32> rank;
        // movement owner
        bool moving = false;
        float mx = 0, my = 0, mz = 0;
        uint32 moveMs = 0;
        // core.ledge_drop: chase progress anchor (our position when it was last set) and the last ledge jump
        float cax = 0, cay = 0;
        uint32 caMs = 0;
        uint32 dropMs = 0;
        float cz = 0;            // core.reach_up: our height when the climb watch started, when, and the last full path
        uint32 czMs = 0, climbMs = 0;
        float ux = 0, uy = 0;  // core.arena_unstuck: position anchor and when it was set
        uint32 uMs = 0;
        uint32 callCcDone = 0, callPeelDone = 0;  // Calls.h: the last call this bot answered
        uint32 ohStart = 0, ohBg = 0;            // Calls.h team.opener_hold: hold start (1 = done this match), arena instance
        uint32 losPickMs = 0;
        float lx = 0, ly = 0, lz = 0;
        bool losValid = false;
        uint32 lastShieldMs = 0;
        uint32 lastBaitMs = 0;
        uint32 drinkSpell = 0;  // disc.regen: the drink aura we sat down with (0 = not drinking)
        uint32 lastRegenTryMs = 0;
        uint32 lastDotMs = 0;   // v120: last SW:Pain / Devouring Plague we put out (no re-apply into a dispel war)
        uint32 deadZoneSince = 0;  // melee: first ms snared out of reach of a kiting ranged target (0 = not)
        uint32 lastScreamTry = 0;
        uint32 kiteUntil = 0;
        uint32 petHoldUntil = 0;  // warlock.r2: the demon is on its way to / casting a Seduction - no attack order until then
        uint64 bgFocusLogged = 0;  // BG R1: the objective target last logged ("bg: focus ...")
        bool kiteRun = false;    // hunter.fable_variant HF_STAND: run phase of the kite cycle (gap not open yet)
        bool rangeRun = false;   // hunter.r3 H3_RANGE: stepping out of a 30 yd caster's reach
        uint32 rangeRunStartMs = 0;  // ... since
        uint32 rangeRunEndMs = 0;    // ... last try that did not get us out (the target follows): no new try for 12 s
        float shotFar = 0.0f;    // hunter.r3 H3_RANGE: Auto Shot is armed up to this distance (0 = 34 yd)
        bool viperLow = false;   // hunter.r3 H3_MANA: Aspect of the Viper phase (30% .. 60% mana)
        float hmHp[6] = {};      // hunter.vs_melee HM_DETER: our health %, one sample per 500 ms (3 s)
        uint32 hmHpMs = 0;       // ... last sample (0 = none yet)
        uint8 hmHpI = 0;         // ... ring index
        uint32 ctrlEndMs = 0;    // last ms a loss of control on us ended (BrainImpl)
        // melee
        ObjectGuid swapTo;       // local target override (unreachable kill target / healer CC swap)
        uint32 swapUntil = 0;
        uint32 noLosSince = 0;   // kill target out of LOS since (0 = in LOS)
        uint32 lastStanceMs = 0;
        uint32 armsReserveMs = 0;    // arms.ms_uptime: last ms a rage spender was skipped for Mortal Strike
        ObjectGuid armsTwoH;         // arms.reflect: the two-hander we took off for one-hander + shield (empty = it is on)
        uint32 armsTwoHEntry = 0;    // arms.reflect: item entry of the two-hander last seen in the main hand
        bool armsVsCaster = false;   // arms.r3: our target is a non-melee (the r3 rules act only then)
        uint32 armsShieldMs = 0;     // arms.reflect: last weapon swap (1.5 s weapon-change timer)
        uint32 armsKitMs = 0;        // arms.reflect bit 2: last bag check for the one-hander + shield
        uint32 armsDefUntil = 0;     // arms.def bit 4: Defensive Stance held until (0 = no hold)
        uint32 stanceFor = 0;        // warrior: spell the last stance swap was made for, until it goes out (StanceFor)
        uint32 stanceForUntil = 0;   // ... the stance is held for it until then
        uint32 swapBlockSpell = 0;   // ... a swap for this spell expired without the cast: no new swap for it until
        uint32 swapBlockUntil = 0;
        uint32 lastGapMs = 0;
        uint32 shoutRunUntil = 0;    // team.shout_run: Charge / Intercept onto the enemy healer went out, the Shout follows until then
        uint32 lastTeamDispelMs = 0; // disc.team_dispel: last offensive Dispel Magic on the kill target
        uint32 kickDenySince = 0;    // healer.kick_trade: a needed heal has been blocked by a ready kick since (0 = not)
        uint32 engageMs = 0;         // team.burst_hold: first melee contact with a target in this fight
        uint32 lastRfMs = 0;         // hpal.cds: last Righteous Fury cast (no re-buy into a dispeller)
        uint32 discMs[3] = {0, 0, 0}; // core.shared_cd_fix: our last Recklessness / Retaliation / Shield Wall
        uint32 raiseDeadMs = 0;       // last Raise Dead (SpecDkUnholy RaiseDeadReady: the core resets its cooldown)
        uint32 kickTradeUntil = 0;   // ... casts are not held / cancelled for a kick until then
        uint32 lastPeelMs = 0;
        // team.leash / team.healer_range (Cohesion.h)
        bool cohWalk = false;          // walking back to the healer / to the hurt teammate
        uint32 cohWalkStart = 0;       // ... since
        uint32 cohBlockUntil = 0;      // gave up (no progress): no new walk before
        uint32 cohHealerCcSince = 0;   // our healer has been in hard CC since (0 = free)
        uint32 cohAccum = 0;           // old-AI path: ms since the last check
        uint32 cohInst = 0;            // arena instance the fields above belong to
        // team.healer_reach (RoleRanged.h HealerReachStep)
        uint32 reachUntil = 0;         // walking into / standing in reach of the enemy healer until (leash widened to 38 yd)
        uint32 reachStart = 0;         // the current walk began (0 = not walking)
        uint32 reachBlockUntil = 0;    // a walk that did not arrive within 7 s: no new one before
        uint32 lastAntiFearMs = 0;
        uint32 lastPotionTryMs = 0;
        uint32 lastBreakMs = 0;      // Disc R3: last PvP trinket / Every Man for Himself use
        // warrior anti-stealth AoE (RoleMelee WarriorAntiStealth): the disappearance being answered (enemy + the ms it
        // was last seen), tries spent on it, time of the last try
        uint64 asKey = 0;
        uint32 asSeenMs = 0;
        uint32 asLastMs = 0;
        uint8 asTries = 0;
    };

    struct Coach
    {
        ObjectGuid kill;
        uint32 killSince = 0;
        // team.follow_human: the human leader's current target and since when it holds
        ObjectGuid leadTgt;
        uint32 leadSince = 0;
        // team.lock (HEALER_LOCKDOWN_DESIGN.md, Fable 2026-11-28): the enemy healer we keep in CC and free of DoTs
        ObjectGuid lockTgt;
        uint32 lockSince = 0;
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

    // An explicit command of the bot's master (party chat "attack" / "tank attack" / "pull", the raid-target icon the
    // bot follows - skull by default - or "follow"): kept apart from BotState, which a new fight resets, so an order
    // given just before the fight still holds. Written and read on the bot's map thread only.
    struct Order
    {
        ObjectGuid tgt;           // the ordered kill target (an enemy player) or empty
        uint32 ms = 0;            // when it was given
        uint32 badSince = 0;      // first ms it was out of reach / immune / not attackable (0 = usable)
        bool fromRti = false;     // the target came from the raid-target icon (cleared with the icon)
        ObjectGuid rtiSeen;       // icon target at the last look (a change = a new command)
        uint32 freeUntil = 0;     // "follow": the brain lets playerbots move the bot until then
        uint32 pendSince = 0;     // chat commands waiting for the engine since (brain hands the bot back briefly)
        uint32 callCc = 0;        // owner call "cc": CC the enemy healer now (ms given, 0 = none)
        uint32 callPeel = 0;      // owner call "peel": CC the enemy beating on our healer now
    };

    std::mutex g_stLock;
    std::unordered_map<uint64, BotState> g_states;
    std::unordered_map<uint64, Order> g_orders;

    Order& OrderOf(Player* bot)
    {
        std::lock_guard<std::mutex> lock(g_stLock);
        return g_orders[bot->GetGUID().GetRawValue()];
    }
    std::unordered_map<uint64, Coach> g_coaches;  // key = instance id << 1 | team

    BotState& StateOf(Player* bot)
    {
        std::lock_guard<std::mutex> lock(g_stLock);
        return g_states[bot->GetGUID().GetRawValue()];
    }

    // key: arena = instance id << 1 | team; outside arenas the hook builds one per map instance + group (or bot),
    // so a coach is only ever used by bots of one map = one update thread. References stay valid (no erase).
    Coach& CoachByKey(uint64 key)
    {
        std::lock_guard<std::mutex> lock(g_stLock);
        return g_coaches[key];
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
        bool world = false;            // outside arenas (duel / world / bg): smaller position scans, no arena data
        // duel area: the core starts a 10 s "fled" countdown beyond 50 yd from the duel flag (cancelled back
        // within 40). Every brain move is kept within `br` of the flag; beyond `br + 6` the bot walks back first.
        bool bounded = false;
        float bx = 0, by = 0, br = 36.0f;
        std::vector<Player*> allies;   // alive, includes the bot
        std::vector<Player*> enemies;  // alive and visible
        Player* healer = nullptr;      // our healer (alive) or nullptr
        Player* partner = nullptr;     // first other ally
        Player* order = nullptr;       // the master's ordered target (Order), alive and visible, or nullptr
        uint32 callCc = 0, callPeel = 0;  // the master's team calls (Order.callCc / callPeel, Calls.h), ms given
        // BG R1 (bg.focus): the objective target of this tick (BgFocusTarget), looked up once
        bool bgFocusDone = false;
        Player* bgFocus = nullptr;
        // enemies we cannot see (stealth): last known position + ms since seen (world model memory, <= 10 s)
        struct Ghost
        {
            Player* p;
            float x, y, z;
            uint32 age;
        };
        std::vector<Ghost> hidden;
        // tunable numbers for this bot and spec (brain/Params.h; set in Hook): read with Pm(c, PRM_...)
        std::atomic<float> const* pv = g_prm[0][0];
    };

    inline float Pm(Ctx const& c, Prm p) { return c.pv[p].load(std::memory_order_relaxed); }

    // ctl.peel_long_hp: a self-peel line for a 2-minute CC (Psychic Horror, Death Coil) capped at the long-CC line
    inline float LongPeelLine(Ctx const& c, float line)
    {
        float const l = Pm(c, PRM_CTL_PEEL_LONG_HP);
        return l > 0.0f ? std::min(line, l) : line;
    }

    // team.dispel_must (StealWorth in SpecMageFrost.h)
    inline bool DispMust(Ctx const& c) { return Pm(c, PRM_TEAM_DISPEL_MUST) > 0.5f; }

    // Pet casts from the brain (core.pet_cd, Fable 2026-11-29). Spell::SendSpellCooldown leaves the creature cooldown to
    // its callers (PetHandler.cpp, PetAI.cpp: AddSpellCooldown after a good cast); a bare pet->CastSpell never starts it,
    // so Spell::CheckCast's creature HasSpellCooldown check never fired (Gnaw every ~4 s instead of 60 s).
    inline void BtPetCd(Ctx const& c, Unit* pet, uint32 id)
    {
        if (!(Pm(c, PRM_CORE_PET_CD) > 0.5f) || !pet)
            return;
        Creature* cr = pet->ToCreature();
        SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
        if (cr && si && !si->IsCooldownStartedOnEvent())
            cr->AddSpellCooldown(id, 0, 0);
    }
    inline SpellCastResult BtPetCast(Ctx const& c, Unit* pet, Unit* t, uint32 id, bool trig)
    {
        SpellCastResult r = pet->CastSpell(t, id, trig);
        if (r == SPELL_CAST_OK)
            BtPetCd(c, pet, id);
        return r;
    }
    inline SpellCastResult BtPetCast(Ctx const& c, Unit* pet, float x, float y, float z, uint32 id, bool trig)
    {
        SpellCastResult r = pet->CastSpell(x, y, z, id, trig);
        if (r == SPELL_CAST_OK)
            BtPetCd(c, pet, id);
        return r;
    }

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

    // brain/CcWindow.h: the unit our own CC is on that the current role tick may hit anyway (kill it low / the window ends)
    thread_local Unit* g_ccHitThrough = nullptr;

    // A root and nothing more (no stun / fear / confuse / charm / silence / pacify effect on the spell).
    bool RootOnly(SpellInfo const* si)
    {
        bool root = false;
        for (SpellEffectInfo const& eff : si->GetEffects())
            switch (eff.ApplyAuraName)
            {
                case SPELL_AURA_MOD_ROOT:
                    root = true;
                    break;
                case SPELL_AURA_MOD_STUN:
                case SPELL_AURA_MOD_FEAR:
                case SPELL_AURA_MOD_CONFUSE:
                case SPELL_AURA_MOD_CHARM:
                case SPELL_AURA_MOD_SILENCE:
                case SPELL_AURA_MOD_PACIFY_SILENCE:
                case SPELL_AURA_MOD_PACIFY:
                    return false;
                default:
                    break;
            }
        return root;
    }

    // Breakable CC (fear / disorient / incapacitate that ends on damage) on u: nobody on our team damages it.
    bool InBreakableCc(Unit* u)
    {
        if (u && u == g_ccHitThrough)
            return false;
        for (auto const& kv : u->GetAppliedAuras())
        {
            if (kv.second->IsPositive())
                continue;
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            if (!BtPvp::BreaksOnDamage(si))
                continue;
            // core.root_not_cc (owner 3v3 parena_20261127_121645): a root (Frost Nova, the elemental's Freeze,
            // Entangling Roots) is no CC to protect - Blue's own Nova on the rogue Red was killing made the team drop
            // Red's target and hit the warlock until Red died. A rooted kill target is hit (shatter), not left alone.
            if (RootOnly(si))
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

    // Cloak of Shadows (rogue): immune to spells for 5 s; physical hits still land (so not part of DamageImmune)
    bool SpellImmune(Ctx const& c, Unit* u)
    {
        return DamageImmune(u) || (Pm(c, PRM_CORE_CLOAK_IMMUNE) > 0.5f && u->HasAura(31224));
    }

    // core.cloak_immune, shared cast gate: a harmful spell of a magic school (or a wand shot) on a target under Cloak of
    // Shadows (31224) is resisted for sure. Physical / weapon-school abilities (Kidney Shot, Steady Shot, melee) still go.
    bool CloakBlocks(Ctx const& c, Unit* tgt, SpellInfo const* si)
    {
        if (!tgt || tgt == c.bot || !si || Pm(c, PRM_CORE_CLOAK_IMMUNE) <= 0.5f || !tgt->HasAura(31224))
            return false;
        if (si->IsPositive() || !c.bot->IsHostileTo(tgt))
            return false;
        return (si->GetSchoolMask() & SPELL_SCHOOL_MASK_MAGIC) || si->Id == P_WAND;
    }

    // core.cloak_aoe (DISC_DUEL_R1.md): the same gate for a harmful magic AoE centred on us (Psychic Scream, Frost Nova,
    // Howl of Terror, Hungering Cold, Thunderstorm, Dragon's Breath / Cone of Cold in front ...). CloakBlocks only sees a
    // cast's target, and these are cast on ourselves: the owner's Disc duels had 2 of 14 Screams go into his Cloak of
    // Shadows (31224, 90% spell resist), the 26 s cooldown wasted. No cast when every enemy player in its reach is under
    // Cloak / a full immunity / immune to it (an AoE with nobody in reach keeps the old behaviour).
    bool AoeAllResist(Ctx const& c, SpellInfo const* si)
    {
        if (!si || Pm(c, PRM_CORE_CLOAK_AOE) <= 0.5f || si->IsPositive() || !(si->GetSchoolMask() & SPELL_SCHOOL_MASK_MAGIC))
            return false;
        float radius = 0.0f;
        bool cone = false;
        for (SpellEffectInfo const& eff : si->GetEffects())
        {
            if (!eff.IsEffect())
                continue;
            for (Targets t : {eff.TargetA.GetTarget(), eff.TargetB.GetTarget()})
            {
                bool const cn = t == TARGET_UNIT_CONE_ENEMY_24 || t == TARGET_UNIT_CONE_ENEMY_54 || t == TARGET_UNIT_CONE_ENEMY_104;
                if (t == TARGET_UNIT_SRC_AREA_ENEMY || cn)
                {
                    radius = std::max(radius, eff.CalcRadius(c.bot));
                    cone = cone || cn;
                }
            }
        }
        if (radius <= 0.0f)
            return false;
        uint32 inReach = 0;
        for (Player* e : c.enemies)
        {
            if (c.bot->GetDistance(e) > radius || (cone && !c.bot->HasInArc(float(M_PI) / 2.0f, e)))
                continue;
            ++inReach;
            if (!e->HasAura(31224) && !DamageImmune(e) && !e->IsImmunedToSpell(si, c.bot))
                return false;  // somebody in reach takes it
        }
        return inReach > 0;
    }

    // an enemy of the arena team that is alive but not visible now (stealth / vanish, or never seen since the gates)
    bool EnemyUnseen(Ctx& c)
    {
        if (!c.hidden.empty())
            return true;
        return c.bg && c.bg->isArena() &&
               c.bg->GetAlivePlayersCountByTeam(c.bot->GetBgTeamId() == TEAM_ALLIANCE ? TEAM_HORDE : TEAM_ALLIANCE) >
                   c.enemies.size();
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
               u->HasAura(A_BLADESTORM) || u->HasAura(A_DIVINE_SHIELD) || u->HasAura(A_ICE_BLOCK) ||
               u->HasAura(WOTF); // Will of the Forsaken: 5 s fear / charm / sleep immunity (spell 7744)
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
    // kickOnly (v122, healers): melee-range kicks only (Pummel, Kick, Mind Freeze, Rebuke, Shield Bash). A ranged
    // interrupt (Counterspell, Silence, Wind Shear) ready all duel long meant no cast-time heal at all; a ranged kick only
    // locks that school.
    Player* InterruptThreat(Ctx& c, uint32 castMs, bool kickOnly = false)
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
                // (v83 tried ignoring a warrior's Pummel outside Berserker stance: the old AI stance-danced and kicked
                // 1.9 / min instead of 0.4, hunter+Disc vs HPal+Arms fell to 8/32 - a warrior always counts)
                SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
                float r = si ? std::max(si->GetMaxRange(false), 5.0f) : 5.0f;
                // (v133: a ranged interrupt on a short cooldown - Wind Shear, 6 s - still counts: waiting it out is cheap,
                // casting into it cost the Disc 17 interrupted casts per round vs Resto shaman, 0-16)
                if (kickOnly && r > 10.0f && (!si || std::max(si->RecoveryTime, si->CategoryRecoveryTime) >= 10000))
                    continue;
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
        if (!c.ai)
            return;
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
        // a finished projectile cast (SPELL_STATE_DELAYED: the bolt in the air) is not a cast, the next one may start
        Spell* g = bot->GetCurrentSpell(CURRENT_GENERIC_SPELL);
        return (g && g->getState() != SPELL_STATE_DELAYED) || bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
    }

    bool OnCd(Player* bot, uint32 id) { return !id || bot->HasSpellCooldown(id); }

    // core.shared_cd_fix (arena R1c, default 0). Recklessness, Retaliation and Shield Wall have a 5 min cooldown of
    // their own and share a 12 s category cooldown (Spell.dbc: RecoveryTime 300000, category 132, CategoryRecoveryTime
    // 12000). The core writes the 12 s over the other two spells' running cooldown (Player::AddSpellAndCategoryCooldowns
    // -> _AddSpellCooldown replaces the entry), so each cast makes the others ready again 12 s later. Arena replays
    // 2026-11-20/21: 1743 re-casts of Recklessness / Retaliation inside one match, every one less than 80 s after the
    // previous (Retaliation 10.6 s, Recklessness 29.2, Retaliation 42.4, Recklessness 58.1 ...). Retail 3.3.5: 5 min
    // each. With the switch on the brain keeps the real cooldown itself (per fight).
    int SharedCdSlot(uint32 id)
    {
        uint32 first = sSpellMgr->GetFirstSpellInChain(id);
        if (!first)
            first = id;
        return first == 1719 ? 0 : first == 20230 ? 1 : first == 871 ? 2 : -1;
    }

    bool SharedCdHeld(Ctx& c, uint32 id)
    {
        int slot = SharedCdSlot(id);
        if (slot < 0 || Pm(c, PRM_CORE_SHARED_CD_FIX) < 0.5f || !c.s->discMs[slot])
            return false;
        SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
        int32 rec = si ? int32(si->RecoveryTime) : 300000;
        c.bot->ApplySpellMod(id, SPELLMOD_COOLDOWN, rec);
        return c.now - c.s->discMs[slot] < uint32(std::max(rec, 0));
    }

    bool Ready(Ctx& c, uint32 id)
    {
        if (SharedCdHeld(c, id))
            return false;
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

    // core.forced_move (R3): a Charge / Intercept / Feral Charge, a Disengage leap, a knockback or a Death Grip pull is a
    // spline the core runs in MOTION_SLOT_CONTROLLED. Our next movement order (MotionMaster::Clear() wipes every slot,
    // then MoveChase / MovePoint launches a run-speed spline) ended it after one tick: bench5 2026-11-22, 224 Charges /
    // Intercepts cast from 14-18 yd were still 6-9 yd away 0.7 s later (the warrior walked at 7 yd/s while its stun ran
    // out), 117 Disengages moved the hunter 7-8 yd in 0.7 s and left it 3-6 yd from the melee. A player cannot steer
    // during these either. true = the core is moving us: no movement order, no stop.
    bool ForcedMove(Ctx& c)
    {
        // our own ledge jump (core.ledge_drop) runs like a forced spline: nothing may clear it mid-air
        if (c.s->dropMs && c.now - c.s->dropMs < 2500 && !c.bot->movespline->Finalized())
            return true;
        if (Pm(c, PRM_CORE_FORCED_MOVE) < 0.5f)
            return false;
        Player* bot = c.bot;
        if (bot->movespline->Finalized())
            return false;
        if (bot->HasUnitState(UNIT_STATE_CHARGING))
            return true;
        return bot->GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_CONTROLLED) == EFFECT_MOTION_TYPE;
    }

    void StopMove(Ctx& c)
    {
        Player* bot = c.bot;
        if (ForcedMove(c))
            return;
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
        // no heartbeat while a spline runs when BotTactics.SmoothMove.Enable (it snaps the bot on the clients)
        ServerFacade::instance().SendFacingHeartbeat(bot, true);
    }

    bool PointOk(Player* bot, float x, float y, float& z);

    // Duel area: a destination beyond c.br from the flag is pulled onto the circle; when that leaves almost no
    // step (we already stand on the edge) we slide along the edge instead, to the side away from the enemy.
    void ClampToArea(Ctx& c, float& x, float& y, float& z)
    {
        if (!c.bounded)
            return;
        float dx = x - c.bx, dy = y - c.by;
        float d = std::sqrt(dx * dx + dy * dy);
        if (d <= c.br)
            return;
        float px = c.bx + dx * c.br / d, py = c.by + dy * c.br / d;
        Player* bot = c.bot;
        float step = std::hypot(px - bot->GetPositionX(), py - bot->GetPositionY());
        if (step < 4.0f)
        {
            float a0 = std::atan2(bot->GetPositionY() - c.by, bot->GetPositionX() - c.bx);
            float da = 9.0f / c.br; // ~9 yd along the edge
            float best = -1.0f;
            for (float sgn : {1.0f, -1.0f})
            {
                float a = a0 + sgn * da;
                float qx = c.bx + std::cos(a) * (c.br - 2.0f), qy = c.by + std::sin(a) * (c.br - 2.0f);
                float closest = 1e9f;
                for (Player* e : c.enemies)
                    closest = std::min(closest, e->GetDistance2d(qx, qy));
                if (closest > best)
                {
                    best = closest;
                    px = qx;
                    py = qy;
                }
            }
        }
        x = px;
        y = py;
        float gz;
        if (PointOk(bot, x, y, gz))
            z = gz;
    }

    // Disengage leaps ~18 yd opposite to the facing. Duel area (v97): of the facings straight at the melee and turned
    // up to 90 degrees either way, the one whose landing stays within c.br + 4 of the flag and lands farthest from
    // the enemies (the leap then runs along the circle instead of out of it); false = every landing is outside.
    bool LeapFacing(Ctx& c, Unit* from, float& facing)
    {
        Player* bot = c.bot;
        float const base = bot->GetAngle(from);
        facing = base;
        if (!c.bounded)
            return true;
        float best = -1.0f;
        bool found = false;
        for (float off : {0.0f, 0.35f, -0.35f, 0.7f, -0.7f, 1.05f, -1.05f, 1.4f, -1.4f, 1.57f, -1.57f})
        {
            float const f = base + off;
            float const lx = bot->GetPositionX() - 18.0f * std::cos(f), ly = bot->GetPositionY() - 18.0f * std::sin(f);
            if (std::hypot(lx - c.bx, ly - c.by) > c.br + 4.0f)
                continue;
            float closest = 1e9f;
            for (Player* e : c.enemies)
                closest = std::min(closest, e->GetDistance2d(lx, ly));
            if (closest > best + 0.5f) // ties keep the smaller turn
            {
                best = closest;
                facing = f;
                found = true;
            }
        }
        return found;
    }

    // Movement owner: re-issues a point only when the destination changed.
    void MoveTo(Ctx& c, float x, float y, float z, char const* why)
    {
        BotState& s = *c.s;
        if (Rooted(c.bot) || Controlled(c.bot) || ForcedMove(c))
            return;
        ClampToArea(c, x, y, z);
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

    // core.ledge_drop: the chase target stands below a ledge we cannot path down from (owner, Dalaran Sewers
    // 2026-11-24: the Unholy DK stood 28 s on the edge of its start platform, 3-4 yd across and 6 yd above the priest,
    // its chase spline stepping forward and back; the navmesh has no link for the drop, a player just walks off).
    // After 2.5 s of chasing without moving 2 yd, out of melee range, the target >= 2.5 yd lower and <= 15 yd away
    // across, in line of sight: jump down onto the ground under the target.
    // core.arena_unstuck (owner 2026-11-27, Dalaran Sewers 114243: the Resto shaman Kojane stood on the start ledge for
    // the whole match - no walkable path down, only the drop; LedgeDrop above only runs for a melee chasing its target).
    // Any bot, any arena: it has not moved 2 yd for 5 s, is not casting / channeling / controlled, and its nearest
    // teammate (else nearest enemy) is 15+ yd away and 2.5-25 yd below it in sight: jump down next to that unit.
    bool ArenaUnstuck(Ctx& c)
    {
        Player* bot = c.bot;
        BotState& s = *c.s;
        if (Pm(c, PRM_CORE_ARENA_UNSTUCK) < 0.5f || !c.bg || !c.bg->isArena())
            return false;
        // (v2, owner 2026-11-27 Dalaran Sewers 122254: Pure and Blue hung on the start ledge 60 s, then stood 15 s in
        // the water channel under it. v1 never fired: they shuffled inside a few yards (the 2 yd anchor reset), the
        // nearest teammate was the other stuck bot (< 15 yd), and water was excluded. Now: within 5 yd for 4 s, no
        // enemy fighting us at our level, and the fight (most other players) on another level -> jump to the
        // nearest teammate there (else enemy), down or up out of the channel.)
        if (!s.uMs || std::hypot(bot->GetPositionX() - s.ux, bot->GetPositionY() - s.uy) > 5.0f)
        {
            s.ux = bot->GetPositionX();
            s.uy = bot->GetPositionY();
            s.uMs = c.now;
            return false;
        }
        if (c.now - s.uMs < 4000 || c.now - s.dropMs < 4000 || Casting(bot) ||
            bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL) || Controlled(bot) || Rooted(bot) || bot->IsUnderWater() ||
            bot->GetVehicle() || bot->GetTransport() || bot->HasUnitState(UNIT_STATE_JUMPING))
            return false;
        float const bz = bot->GetPositionZ();
        int other = 0, level = 0;
        for (Player* a : c.allies)
            if (a != bot && a->IsAlive())
            {
                ++other;
                if (std::fabs(a->GetPositionZ() - bz) > 2.5f)
                    ++level;
            }
        for (Player* e : c.enemies)
        {
            ++other;
            if (std::fabs(e->GetPositionZ() - bz) > 2.5f)
                ++level;
            else if (Dist(bot, e) < 10.0f)
                return false;  // an enemy is fighting us up here: not stuck
        }
        if (!other || level * 2 < other)
            return false;
        Unit* ref = nullptr;
        auto pick = [&](Player* u) {
            float const d2 = bot->GetExactDist2d(u);
            float const dz = u->GetPositionZ() - bz;
            if (std::fabs(dz) <= 2.5f || dz < -25.0f || dz > 10.0f || d2 < 4.0f || d2 > 45.0f || !bot->IsWithinLOSInMap(u))
                return;
            if (!ref || Dist(bot, u) < Dist(bot, ref))
                ref = u;
        };
        for (Player* a : c.allies)
            if (a != bot && a->IsAlive())
                pick(a);
        if (!ref)
            for (Player* e : c.enemies)
                pick(e);
        if (!ref)
            return false;
        float const gz = bot->GetMap()->GetHeight(bot->GetPhaseMask(), ref->GetPositionX(), ref->GetPositionY(),
                                                  ref->GetPositionZ() + 2.0f, true, 10.0f);
        if (gz <= INVALID_HEIGHT + 1.0f)
            return false;
        MotionMaster* mm = bot->GetMotionMaster();
        mm->Clear();
        bool const up = gz > bz;
        mm->MoveJump(ref->GetPositionX(), ref->GetPositionY(), gz, 10.0f, up ? 12.0f : 5.0f);
        s.dropMs = c.now;
        s.uMs = 0;
        s.moving = true;
        s.moveMs = c.now;
        Act(c, up ? "jump up (stuck below the fight)" : "jump down (stuck above the team)");
        return true;
    }

    // core.ds_pipe_ban (owner 2026-12-02 10:47, live parena_20261202_104629: Holy paladin + Unholy DK walked to the tip
    // of their Dalaran start pipe, 6 yd above the floor, and stood there 30 s; the navmesh has no link down, a player
    // jumps): after the gates open no bot stays in a Dalaran start pipe (above z 12, 44+ yd across from the middle).
    // At the tip it jumps down toward the middle, deeper inside it walks to the tip first. Every bot, enemies seen or
    // not. The tip and landing points are playerbots' (BattleGroundTactics.cpp BATTLEGROUND_DS, its teleport fix).
    bool DalaranPipeBan(Ctx& c)
    {
        Player* bot = c.bot;
        BotState& s = *c.s;
        if (Pm(c, PRM_CORE_DS_PIPE_BAN) < 0.5f || !c.bg || !c.bg->isArena() || bot->GetMapId() != 617 ||
            c.bg->GetStatus() != STATUS_IN_PROGRESS || !bot->IsAlive())
            return false;
        float const cx = 1291.58f, cy = 790.87f;
        float const bx = bot->GetPositionX(), by = bot->GetPositionY(), bz = bot->GetPositionZ();
        if (bz < 12.0f || std::hypot(bx - cx, by - cy) < 44.0f)
            return false;
        if ((s.dropMs && c.now - s.dropMs < 2500) || Controlled(bot) || bot->GetVehicle() ||
            bot->HasUnitState(UNIT_STATE_JUMPING))
            return false;
        bool const east = bx > cx;
        float const tx = east ? 1333.07f : 1250.13f, ty = east ? 817.18f : 764.79f, tz = 13.35f;
        if (std::hypot(bx - tx, by - ty) > 4.0f)
        {
            if (!Casting(bot) && !bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
            {
                MoveTo(c, tx, ty, tz, "out of the start pipe");
                return true;
            }
            return false;
        }
        // jump 8 yd toward the middle from the tip, onto the floor
        float const d = std::hypot(cx - tx, cy - ty);
        float const lx = tx + (cx - tx) / d * 8.0f, ly = ty + (cy - ty) / d * 8.0f;
        float lz = bot->GetMap()->GetHeight(bot->GetPhaseMask(), lx, ly, tz, true, 20.0f);
        if (lz <= INVALID_HEIGHT + 1.0f || lz > tz - 2.0f)
            lz = 7.1f;
        if (Casting(bot))
            bot->InterruptNonMeleeSpells(false);
        MotionMaster* mm = bot->GetMotionMaster();
        mm->Clear();
        mm->MoveJump(lx, ly, lz, 10.0f, 5.0f);
        s.dropMs = c.now;
        s.uMs = 0;
        s.moving = true;
        s.moveMs = c.now;
        Act(c, "jump down (start pipe banned)");
        return true;
    }

    // core.no_enemy_move (owner 2026-12-02: vs two stealthers both enemy bots stood at their start - Nagrand priest +
    // mage 12 s, Lordaeron Feral + Disc 15 s, Dalaran DK + paladin - "no more waiting at the beginning"; with no enemy
    // seen the role code had nothing to approach and stood): an arena after the gates, no enemy visible, nobody of our
    // own team in stealth (their opener hold stays), we are not stealthed: walk to our side's spot by the middle pillar
    // (playerbots' arena positions, BattleGroundTactics.cpp: melee / healer / ranged spots per team side) and wait there.
    bool NoEnemyMove(Ctx& c)
    {
        Player* bot = c.bot;
        if (Pm(c, PRM_CORE_NO_ENEMY_MOVE) < 0.5f || !c.bg || !c.bg->isArena() ||
            c.bg->GetStatus() != STATUS_IN_PROGRESS || !c.enemies.empty() || !bot->IsAlive() ||
            bot->HasStealthAura() || bot->HasInvisibilityAura() || Casting(bot) ||
            bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
            return false;
        for (Player* a : c.allies)
            if (a != bot && a->IsAlive() && (a->HasStealthAura() || a->HasInvisibilityAura()))
                return false;
        int const pref = IsHealerP(bot) ? 6 : IsMeleeP(bot) ? 3 : 9;
        Position const* sp = c.bg->GetTeamStartPosition(bot->GetBgTeamId());
        float const sy = sp ? sp->GetPositionY() : 0.0f;
        float x = 0.0f, y = 0.0f, z = 0.0f;
        auto pick = [&](bool sideA, float const (*a)[3], float const (*b)[3]) {
            float const (*t)[3] = sideA ? a : b;
            int const i = pref == 3 ? 0 : pref == 6 ? 1 : 2;
            x = t[i][0];
            y = t[i][1];
            z = t[i][2];
        };
        switch (bot->GetMapId())
        {
            case 562:  // Blade's Edge
            {
                static float const a[3][3] = {{6226.65f, 264.36f, 1.31f}, {6239.89f, 261.11f, 0.89f}, {6235.60f, 258.27f, 0.89f}};
                static float const b[3][3] = {{6265.72f, 271.92f, 3.65f}, {6239.89f, 261.11f, 0.89f}, {6250.50f, 266.66f, 2.63f}};
                pick(sy < 240.0f, a, b);
                break;
            }
            case 572:  // Ruins of Lordaeron
            {
                static float const a[3][3] = {{1262.14f, 1657.63f, 33.76f}, {1266.85f, 1663.52f, 34.04f}, {1274.07f, 1656.36f, 34.58f}};
                static float const b[3][3] = {{1261.93f, 1669.27f, 34.25f}, {1266.85f, 1663.52f, 34.04f}, {1266.37f, 1672.40f, 34.21f}};
                pick(sy < 1600.0f, a, b);
                break;
            }
            case 559:  // Nagrand
            {
                static float const a[3][3] = {{4068.85f, 2911.98f, 12.99f}, {4056.99f, 2919.75f, 13.51f}, {4056.27f, 2905.33f, 12.90f}};
                static float const b[3][3] = {{4043.66f, 2927.93f, 13.17f}, {4056.99f, 2919.75f, 13.51f}, {4054.80f, 2934.28f, 13.72f}};
                pick(sy < 2870.0f, a, b);
                break;
            }
            case 617:  // Dalaran: the floor by the middle (the start pipes: DalaranPipeBan)
                x = 1291.58f;
                y = 790.87f;
                z = 7.8f;
                break;
            case 618:  // Ring of Valor
                x = 764.65f;
                y = -283.85f;
                z = 28.28f;
                break;
            default:
                return false;
        }
        // a few yards apart per bot, so a team does not stack on one point
        float const ang = float(bot->GetGUID().GetCounter() % 8) * float(M_PI) / 4.0f;
        x += std::cos(ang) * 2.5f;
        y += std::sin(ang) * 2.5f;
        if (std::hypot(bot->GetPositionX() - x, bot->GetPositionY() - y) < 4.0f)
            return false;
        MoveTo(c, x, y, z, "no enemy seen: to the middle pillar");
        return true;
    }

    bool LedgeDrop(Ctx& c, Unit* t)
    {
        Player* bot = c.bot;
        BotState& s = *c.s;
        if (Pm(c, PRM_CORE_LEDGE_DROP) < 0.5f)
            return false;
        if (!s.caMs || std::hypot(bot->GetPositionX() - s.cax, bot->GetPositionY() - s.cay) > 2.0f ||
            c.now - s.caMs > 6000 || bot->IsWithinMeleeRange(t))
        {
            s.cax = bot->GetPositionX();
            s.cay = bot->GetPositionY();
            s.caMs = c.now;
            return false;
        }
        if (c.now - s.caMs < 2500 || c.now - s.dropMs < 4000 || bot->IsInWater() || bot->GetVehicle() ||
            bot->GetTransport())
            return false;
        float const dz = t->GetPositionZ() - bot->GetPositionZ();
        if (dz > -2.5f || dz < -25.0f || bot->GetExactDist2d(t) > 15.0f || !bot->IsWithinLOSInMap(t))
            return false;
        float const gz = bot->GetMap()->GetHeight(bot->GetPhaseMask(), t->GetPositionX(), t->GetPositionY(),
                                                  t->GetPositionZ() + 2.0f, true, 10.0f);
        if (gz <= INVALID_HEIGHT + 1.0f)
            return false;
        MotionMaster* mm = bot->GetMotionMaster();
        mm->Clear();
        mm->MoveJump(t->GetPositionX(), t->GetPositionY(), gz, 8.0f, 4.0f);
        s.dropMs = c.now;
        s.caMs = 0;
        s.moving = true;
        s.moveMs = c.now;
        Act(c, "chase ledge drop");
        return true;
    }

    // core.reach_up (owner 2026-12-02, Blade's Edge parena_143952: he stood on the bridge, z 11, and the Feral paced 4 yd
    // under him at z 3-6 for 40 s - the chase path ended at the nearest point below, never at the ramp; he kited all
    // three and won): a chase target 3.5+ yd above us within 25 yd across, and no height gained for 2.5 s -> a full
    // path with a long length limit; if it really reaches the target (the ramp round), follow it as one spline.
    bool ReachUp(Ctx& c, Unit* t)
    {
        Player* bot = c.bot;
        BotState& s = *c.s;
        if (Pm(c, PRM_CORE_REACH_UP) < 0.5f || !t || bot->IsInWater() || bot->GetVehicle() || bot->GetTransport())
            return false;
        float const dz = t->GetPositionZ() - bot->GetPositionZ();
        if (dz < 3.5f || bot->GetExactDist2d(t) > 25.0f)
        {
            s.czMs = 0;
            return false;
        }
        if (!s.czMs || bot->GetPositionZ() > s.cz + 1.0f)
        {
            s.cz = bot->GetPositionZ();
            s.czMs = c.now;
            return false;
        }
        if (c.now - s.czMs < 2500 || c.now - s.climbMs < 3000)
            return false;
        s.climbMs = c.now;
        PathGenerator path(bot);
        path.SetPathLengthLimit(300.0f);
        if (!path.CalculatePath(t->GetPositionX(), t->GetPositionY(), t->GetPositionZ(), false) ||
            !(path.GetPathType() & PATHFIND_NORMAL) || path.GetPath().size() < 2)
        {
            Act(c, "reach up: no full path");
            return false;
        }
        Movement::PointsArray pts = path.GetPath();
        MotionMaster* mm = bot->GetMotionMaster();
        mm->Clear();
        mm->MoveSplinePath(&pts);
        s.moving = true;
        s.moveMs = c.now;
        s.czMs = 0;
        Act(c, "reach up: full path to the target above");
        return true;
    }

    void Chase(Ctx& c, Unit* t, char const* why)
    {
        if (Rooted(c.bot) || Controlled(c.bot) || ForcedMove(c))
            return;
        if (LedgeDrop(c, t))
            return;
        if (ReachUp(c, t))
            return;
        MotionMaster* mm = c.bot->GetMotionMaster();
        // a chase that cannot path (pillar / no LOS) leaves us standing: re-issue it after 1.2 s without movement
        // (v78 Arms mirror: 6 timeouts with our warrior frozen 15-30 yd from the last enemy)
        if (mm->GetCurrentMovementGeneratorType() == CHASE_MOTION_TYPE && c.bot->GetVictim() == t &&
            (MovingNow(c.bot) || c.bot->IsWithinMeleeRange(t) || c.now - c.s->moveMs < 1200))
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

    // mage.peel bit 8 (MAGE_PEEL_R1.md): the kite step from the melee `from` that drags it toward our healer `heal`
    // and keeps us in her sight and range (owner 3v3 16:27: our Frost mage kited the Feral away from our Disc 19 times,
    // toward her 9; the winning Fire mage of 16:36 dragged our rogue to its Disc 107 / 76 and her Psychic Scream (8 yd)
    // caught him). AwayPoint only bends toward the healer when she lies within 108 degrees of "straight away" and never
    // checks her sight. Candidates: 16 directions at `dist`; each must open the gap to the melee by 2 yd or more.
    // Cost: yards beyond 12 from her, +15 out of her sight, +25 beyond 35 yd (heal range 40), +6 on top of her (<4 yd),
    // +8 per other enemy melee within 6 yd of the point, minus 0.4 per yard of gap gained.
    // minH > 0 (mage.peel_kite_min, R1 bench: "toward her" got our Disc killed more - the melee followed us onto her):
    // no pull to 12 yd; a band of minH..30 yd from her, in her sight.
    bool HealerKitePoint(Ctx& c, Unit* from, Unit* heal, float dist, float& ox, float& oy, float& oz, float minH = 0.0f)
    {
        Player* bot = c.bot;
        float const d0 = Dist(bot, from);
        float best = 1e9f;
        bool found = false;
        for (int k = 0; k < 16; ++k)
        {
            float const a = float(k) * float(M_PI) / 8.0f;
            float x = bot->GetPositionX() + std::cos(a) * dist;
            float y = bot->GetPositionY() + std::sin(a) * dist;
            float z;
            if (!PointOk(bot, x, y, z))
                continue;
            float const dm = from->GetDistance(x, y, z);
            if (dm < d0 + 2.0f)
                continue;
            float const dh = heal->GetDistance(x, y, z);
            float cost = -0.4f * (dm - d0);
            if (minH <= 0.0f)
                cost += std::max(0.0f, dh - 12.0f) + (dh < 4.0f ? 6.0f : 0.0f);
            else  // mage.peel_kite_min: stay in her range and sight, but not closer than minH (the melee is not dragged onto her)
                cost += std::max(0.0f, dh - 30.0f) + (dh < minH ? (minH - dh) * 1.5f : 0.0f);
            if (!LosFromPoint(heal, x, y, z))
                cost += 15.0f;
            if (dh > 35.0f)
                cost += 25.0f;
            for (Player* e : c.enemies)
                if (e != from && IsMeleeP(e) && !Controlled(e) && e->GetDistance(x, y, z) < 6.0f)
                    cost += 8.0f;
            if (cost < best)
            {
                best = cost;
                ox = x;
                oy = y;
                oz = z;
                found = true;
            }
        }
        return found;
    }

    // A nearby point out of `enemy`'s LOS, preferring one that keeps LOS to `keep` (our partner).
    bool LosBreakPoint(Ctx& c, Unit* enemy, Unit* keep, float& ox, float& oy, float& oz)
    {
        Player* bot = c.bot;
        float bestScore = 1e9f;
        bool found = false;
        // outside arenas (open world: no pillar data, raycasts cost more): half the directions
        for (float r : {4.0f, 7.0f, 10.0f, 14.0f})
            for (int k = 0; k < 16; k += c.world ? 2 : 1)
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

    // team coordinator (brain/Team.h): hold a cast / record it; the per-tick team actions
    struct Kit;
    bool TeamHold(Ctx& c, Unit* tgt, uint32 id, SpellInfo const* si);
    void TeamOnCast(Ctx& c, Unit* tgt, uint32 id, SpellInfo const* si);
    bool TeamTick(Ctx& c, Kit const& k);
    bool CtlTick(Ctx& c, Kit const& k);  // Control.h (ctl.mode)
    bool CtlHealerPeel(Ctx& c);         // Control.h: a healer's instant peel before its heals
    Player* CtlGoTarget(Ctx& c);        // Control.h (ctl.r3 bit 2): the kill target our healer damages in a go
    bool AntiRestealth(Ctx& c);  // AntiRestealth.h (core.anti_restealth)

    uint32 TeamBits(Ctx& c);
    float TeamCoachAdjust(Ctx& c, Player* e);  // kill-target score term (TB_FOCUS)
    bool TeamKeepClean(Ctx& c, Unit* e);  // team.lock bit 1 (below)
    // rsham.r6 bit 1 (SpecShamanResto.h RShamHealFirstNow): set while a Resto shaman's emergency / utility layer runs with a
    // teammate low and a heal castable - Cast refuses the non-heals there (Frost Shock, Earthbind, Purge, Earth Shield,
    // Hex, kept-up Grounding, Mana Spring, Water Shield, Heroism / Bloodlust)
    thread_local bool g_rshHealFirst = false;
    bool RShamFirstBlocked(uint32 id, char const* what)
    {
        uint32 const f = sSpellMgr->GetFirstSpellInChain(id);
        switch (f)
        {
            case 8056: case 2484: case 370: case 974: case 51514: case 5675: case 52127: case 32182: case 2825:
                return true;
            case 8177:
                return what && std::strstr(what, "kept up");
            default:
                return false;
        }
    }
    // a spell that damages its target (direct or over time) and is not itself a CC (Death Coil, Shadowfury pass)
    bool LockDamages(SpellInfo const* si)
    {
        if (!si)
            return false;
        bool dmg = false;
        for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
        {
            SpellEffectInfo const& ef = si->Effects[i];
            if (ef.Effect == SPELL_EFFECT_SCHOOL_DAMAGE || ef.Effect == SPELL_EFFECT_HEALTH_LEECH ||
                ef.Effect == SPELL_EFFECT_WEAPON_DAMAGE || ef.Effect == SPELL_EFFECT_NORMALIZED_WEAPON_DMG ||
                ef.Effect == SPELL_EFFECT_WEAPON_PERCENT_DAMAGE || ef.Effect == SPELL_EFFECT_WEAPON_DAMAGE_NOSCHOOL)
                dmg = true;
            if (ef.Effect == SPELL_EFFECT_APPLY_AURA)
                switch (ef.ApplyAuraName)
                {
                    case SPELL_AURA_PERIODIC_DAMAGE:
                    case SPELL_AURA_PERIODIC_LEECH:
                    case SPELL_AURA_PERIODIC_DAMAGE_PERCENT:
                        dmg = true;
                        break;
                    case SPELL_AURA_MOD_FEAR:
                    case SPELL_AURA_MOD_STUN:
                    case SPELL_AURA_MOD_CONFUSE:
                    case SPELL_AURA_MOD_SILENCE:
                    case SPELL_AURA_MOD_PACIFY_SILENCE:
                        return false;  // a CC: allowed (its own damage is part of it)
                    default:
                        break;
                }
        }
        return dmg;
    }
    // Face-then-cast in the same tick. Stops movement first when the spell has a cast time or needs facing.
    bool Cast(Ctx& c, Unit* tgt, uint32 first, char const* what, bool allowInterruptOwn = false)
    {
        uint32 id = Rank(c, first);
        if (!id || !Ready(c, id))
            return false;
        if (g_rshHealFirst && RShamFirstBlocked(id, what))
            return false;
        Player* bot = c.bot;
        if ((first == 2825 || first == 32182) && Pm(c, PRM_CORE_HEROISM_MIN_ENEMIES) > 0.5f && (bot->duel || (bot->GetMap() && !bot->GetMap()->Instanceable())) &&
            c.enemies.size() < size_t(Pm(c, PRM_CORE_HEROISM_MIN_ENEMIES)))  // hotfix 2026-11-18: no Heroism / Bloodlust on one enemy in the world / a duel
            return false;
        if (bot->duel && Pm(c, PRM_CORE_NO_DUEL_LOH) > 0.5f && sSpellMgr->GetFirstSpellInChain(id) == 633)  // hotfix 2026-11-18: no Lay on Hands in a duel
            return false;
        SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
        if (!tgt)
            tgt = bot;
        if (!allowInterruptOwn && Casting(bot))
            return false;
        bool hostile = tgt != bot && bot->IsHostileTo(tgt);
        if (hostile && CloakBlocks(c, tgt, si))
            return false;
        // team.lock bit 32 (v3, Fable review q20): nothing that damages the kept-clean healer, from any rule (Corruption,
        // Flame Shock, Devouring Plague still landed on it 0.5-0.8 times per match) - its CC breaks / it is not CC'd at all
        if (hostile && (uint32(Pm(c, PRM_TEAM_LOCK)) & 32u) && TeamKeepClean(c, tgt) && LockDamages(si))
            return false;
        if (!hostile && AoeAllResist(c, si))  // core.cloak_aoe: our AoE would only hit a Cloak of Shadows
            return false;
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
        // v113 (Stage 3a): no CC into an immunity (Bladestorm, Divine Shield, Berserker Rage vs fear, AMS vs magic,
        // Lichborne ...) or full diminishing returns; gap closers (Charge / Intercept / Death Grip) are not held
        if (hostile && BtPvp::IsCcSpell(si) && !si->HasEffect(SPELL_EFFECT_CHARGE) && !si->HasEffect(SPELL_EFFECT_CHARGE_DEST) &&
            !si->HasEffect(SPELL_EFFECT_JUMP) && !si->HasEffect(SPELL_EFFECT_JUMP_DEST) && !si->HasEffect(SPELL_EFFECT_PULL_TOWARDS) &&
            !si->HasEffect(SPELL_EFFECT_PULL_TOWARDS_DEST) && (tgt->IsImmunedToSpell(si, bot) || !BtPvp::DrAllows(tgt, id)))
            return false;
        // the master's ordered target is being killed: no CC on it that damage breaks at once (Polymorph, Blind,
        // Fear, ...) - unless it is beating us down
        if (hostile && tgt == c.order && BtPvp::IsCcSpell(si) && BtPvp::BreaksOnDamage(si) &&
            !(tgt->GetVictim() == bot && Hp(bot) < 50.0f))
            return false;
        if (TeamHold(c, tgt, id, si))
            return false;
        if (hostile)
            bot->SetSelection(tgt->GetGUID());
        SpellCastResult r = bot->CastSpell(tgt, id, false);
        if (r == SPELL_CAST_OK)
        {
            if (int slot = SharedCdSlot(id); slot >= 0)
                c.s->discMs[slot] = c.now ? c.now : 1;
            TeamOnCast(c, tgt, id, si);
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

    // The PvP medallion (42292) when worn and ready; it shares its cooldown with Every Man for Himself.
    Item* MedallionReady(Player* bot)
    {
        if (bot->HasSpellCooldown(PVP_TRINKET) || (bot->HasSpell(EMFH) && bot->HasSpellCooldown(EMFH)))
            return nullptr;
        for (uint8 slot : {EQUIPMENT_SLOT_TRINKET1, EQUIPMENT_SLOT_TRINKET2})
        {
            Item* it = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
            if (!it)
                continue;
            ItemTemplate const* proto = it->GetTemplate();
            for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
                if (proto->Spells[i].SpellId == int32(PVP_TRINKET))
                    return it;
        }
        return nullptr;
    }

    // Every Man for Himself (human) or the medallion: removes loss of control and movement impairing effects.
    bool UseMedallion(Ctx& c, char const* why)
    {
        Player* bot = c.bot;
        if (Pm(c, PRM_CORE_NO_TRINKET_SAP) > 0.5f && ai::pvp::IsSapped(bot))
            return false;
        if (bot->HasSpell(EMFH) && !bot->HasSpellCooldown(EMFH) && bot->CastSpell(bot, EMFH, false) == SPELL_CAST_OK)
        {
            Act(c, std::string("every man for himself (") + why + ")");
            c.s->lastBreakMs = c.now;
            return true;
        }
        Item* it = MedallionReady(bot);
        if (it && bot->CastSpell(bot, PVP_TRINKET, false, it) == SPELL_CAST_OK)
        {
            Act(c, std::string("pvp trinket (") + why + ")");
            c.s->lastBreakMs = c.now;
            return true;
        }
        return false;
    }

    bool EnemyTrinketUp(Player* e);
    bool GuardBurst(Unit* e);  // SpecPriestDisc.h
    uint32 SeenCdLeft(Player* e, uint32 spell);

    // Disc R3: the enemy's finisher stun is ready by what we saw (rogue Kidney Shot, feral Maim) - the stun that
    // follows its opener stun (Cheap Shot / Pounce)
    bool StunFinisherReady(Player* e)
    {
        if (e->getClass() == CLASS_ROGUE)
            return (e->HasSpell(408) || e->HasSpell(8643)) && SeenCdLeft(e, 408) == 0;
        if (e->getClass() == CLASS_DRUID)
            return e->HasSpell(22570) || e->HasSpell(49802);
        return false;
    }

    // Disc R3: our own PvP trinket / Every Man for Himself is ready
    bool OwnBreakReady(Player* bot)
    {
        return MedallionReady(bot) != nullptr || (bot->HasSpell(EMFH) && !bot->HasSpellCooldown(EMFH) && !bot->HasSpellCooldown(PVP_TRINKET));
    }

    // disc.guard: an enemy DPS is on ally a (its victim, or its target within reach) while a is hard-CC'd (>= 1.5 s
    // left: 1) or the attacker has a burst cooldown running (2); 0 = no danger. Immune / walled allies: 0.
    uint32 DiscAllyDanger(Ctx& c, Player* a)
    {
        if (DamageImmune(a) || a->HasAura(P_PAINSUP) || a->HasAura(871) || a->HasAura(48792) || a->HasAura(498))
            return 0;
        bool attacked = false, burst = false;
        for (Player* e : c.enemies)
        {
            if (Controlled(e) || IsHealerP(e))
                continue;
            if (e->GetVictim() != a && !(e->GetTarget() == a->GetGUID() && Dist(e, a) < (IsMeleeP(e) ? 8.0f : 40.0f)))
                continue;
            attacked = true;
            if (GuardBurst(e))
                burst = true;
        }
        if (!attacked)
            return 0;
        return (HardCcLeft(a) >= 1500 ? 1u : 0u) | (burst ? 2u : 0u);
    }

    // PvP trinket / racial when hard-controlled and it matters.
    // v106: Will of the Forsaken first on a fear / charm / sleep (its own cooldown); the medallion from 2 s left (was
    // 2.5 s: an Intercept / Gnaw / Concussion Blow stun on a low bot was never broken) and also when two enemies
    // are on us (the old AI's "burst" rule).
    // core.trinket_fix bit 1: every hard control on u ends on damage (Frag Bomb, Gouge, Blind, Polymorph ...)
    bool CcOnlyBreaksOnDamage(Unit* u)
    {
        bool any = false;
        for (auto const& kv : u->GetAppliedAuras())
        {
            if (kv.second->IsPositive())
                continue;
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            bool cc = si->HasAura(SPELL_AURA_MOD_STUN) || si->HasAura(SPELL_AURA_MOD_FEAR) ||
                      si->HasAura(SPELL_AURA_MOD_CONFUSE) || si->HasAura(SPELL_AURA_MOD_CHARM) ||
                      si->HasAura(SPELL_AURA_MOD_PACIFY_SILENCE) ||
                      (si->GetAllEffectsMechanicMask() & ((1ULL << MECHANIC_POLYMORPH) | (1ULL << MECHANIC_SAPPED) |
                                                          (1ULL << MECHANIC_DISORIENTED) | (1ULL << MECHANIC_FREEZE) |
                                                          (1ULL << MECHANIC_HORROR)));
            if (!cc)
                continue;
            if (!BtPvp::BreaksOnDamage(si))
                return false;
            any = true;
        }
        return any;
    }

    // a damage-over-time of an enemy ticks on u
    bool HostileDotOn(Unit* u)
    {
        for (AuraEffect const* eff : u->GetAuraEffectsByType(SPELL_AURA_PERIODIC_DAMAGE))
        {
            Unit* cu = eff->GetCaster();
            if (cu && u->IsHostileTo(cu))
                return true;
        }
        return false;
    }

    bool BreakCc(Ctx& c)
    {
        Player* bot = c.bot;
        int32 left = HardCcLeft(bot);
        // core.trinket_desperate_hp (night 2026-11-27, Mac 3v3 Aff + SP + RSham vs melee: 30 of 247 warlock deaths came
        // inside a stun with the medallion ready - Kidney Shot / Gnaw / Maim at 5-40% HP; the 2 s minimum and the
        // "short stun, still above 50%" hold never let it go). Below this HP with an enemy on us, any hard CC with at
        // least 0.5 s left is broken at once (Sap and the owner's Cheap Shot rule still hold).
        float const desperateHp = Pm(c, PRM_CORE_TRINKET_DESPERATE_HP);
        if (desperateHp > 0.0f && Hp(bot) < desperateHp && left >= 500 && !bot->HasAura(1833) &&
            !(Pm(c, PRM_CORE_NO_TRINKET_SAP) > 0.5f && ai::pvp::IsSapped(bot)))
        {
            bool onUs = false;
            for (Player* e : c.enemies)
                if (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID())
                    onUs = true;
            for (Player* e : c.enemies)
                if (Pet* p = e->GetPet())
                    if (p->IsAlive() && p->GetVictim() == bot)
                        onUs = true;
            if (onUs)
                return UseMedallion(c, "desperate");
        }
        if (left < int32(Pm(c, PRM_CORE_TRINKET_MIN_CC_MS)))
            return false;
        // Owner 2026-11-27: "bots never use the trinket against Cheap Shot, that's pointless" (Mac 3v3 Aff + SP + RSham vs
        // RMP: the warlock trinketed the opener Cheap Shot at 100% and died in the Kidney Shot 6 s later). When Cheap Shot
        // is the only hard control on us, the trinket stays.
        if (bot->HasAura(1833))
        {
            bool other = false;
            for (auto const& kv : bot->GetAppliedAuras())
            {
                Aura const* a = kv.second->GetBase();
                if (kv.second->IsPositive() || a->GetId() == 1833)
                    continue;
                SpellInfo const* si = a->GetSpellInfo();
                if (BtPvp::IsCcSpell(si) && !RootOnly(si) && !si->HasAura(SPELL_AURA_MOD_SILENCE))
                    other = true;
            }
            if (!other)
            {
                Act(c, "hold trinket (cheap shot)");
                return false;
            }
        }
        // (owner 3v3 parena_20261127_143548: Blue broke the first 10 s Polymorph at once with Every Man for Himself at
        // full HP with nobody in danger, then sat Deep Freeze + Kidney + Cheap Shot under a train 30 s later with nothing
        // left.) A CC that ends on damage, healthy (>= 80%), no enemy on us, every teammate above 60%: keep the break.
        if (c.bg && c.bg->isArena() && CcOnlyBreaksOnDamage(bot) && Hp(bot) >= 80.0f)
        {
            bool danger = false;
            for (Player* a : c.allies)
                if (a != bot && a->IsAlive() && Hp(a) < 60.0f)
                    danger = true;
            for (Player* e : c.enemies)
                if (e->GetVictim() == bot)
                    danger = true;
            if (!danger)
            {
                Act(c, "hold trinket (breakable cc, team safe)");
                return false;
            }
        }
        uint32 const tfix = uint32(Pm(c, PRM_CORE_TRINKET_FIX));
        if ((tfix & 1u) && CcOnlyBreaksOnDamage(bot) && HostileDotOn(bot))
        {
            Act(c, "hold trinket (dot breaks the cc)");
            return false;
        }
        if (bot->HasSpell(WOTF) && !bot->HasSpellCooldown(WOTF) &&
            (bot->HasAuraType(SPELL_AURA_MOD_FEAR) || bot->HasAuraType(SPELL_AURA_MOD_CHARM) ||
             bot->HasAuraWithMechanic(1ULL << MECHANIC_SLEEP)) &&
            bot->CastSpell(bot, WOTF, false) == SPELL_CAST_OK)
        {
            Act(c, "will of the forsaken");
            return true;
        }
        int on = 0;
        for (Player* e : c.enemies)
            if (e->GetVictim() == bot || (e->GetTarget() == bot->GetGUID() && !((tfix & 2u) && IsHealerP(e))))
                ++on;
        // disc.guard bit 4 (Disc R1): the partner is in danger earlier than "below 50%" - below disc.guard_ps_hp + 5 while
        // it is hard-CC'd itself (>= 1.5 s: it has no defensive) with an enemy on it. Our heal / PS is its only answer.
        // (R2: redone - R1 asked for the partner hard-CC'd at the same moment as us AND its attacker's GetVictim; it fired
        // once in 1000+ matches. Now: an enemy DPS on the partner that is CC'd or that has a burst cooldown running.)
        bool partnerLow = c.partner && Hp(c.partner) < 50.0f;
        bool guardBreak = false;
        if (!partnerLow && c.partner && c.partner != bot && bot->getClass() == CLASS_PRIEST && AiFactory::GetPlayerSpecTab(bot) == 0 &&
            (uint32(Pm(c, PRM_DISC_GUARD)) & 4u) && Hp(c.partner) < Pm(c, PRM_DISC_GUARD_PS_HP) + 5.0f && DiscAllyDanger(c, c.partner))
            partnerLow = guardBreak = true;
        // core.trinket_chain (Disc R3, stun chains). Replay parena_20261119_154937: the Disc broke the rogue's Cheap Shot
        // (2.8 s left) and sat the 5 s Kidney Shot 1.2 s later with nothing left. Opener stun (Cheap Shot / Pounce) from
        // an enemy whose finisher stun is ready: hold above core.trinket_chain_hp while the partner is free and the
        // attacker has no burst cooldown up; a Kidney Shot / Maim or a stun from a bursting enemy is broken below 85%.
        char const* chainWhy = nullptr;
        bool chainBurst = false;
        uint32 const chainBits = uint32(Pm(c, PRM_CORE_TRINKET_CHAIN));
        if ((chainBits & 2u) || ((chainBits & 1u) && IsHealerP(bot)))
        {
            Player* opener = nullptr;
            bool finisher = false, burstStun = false;
            for (AuraEffect const* ae : bot->GetAuraEffectsByType(SPELL_AURA_MOD_STUN))
            {
                Unit* cu = ae->GetCaster();
                Player* cp = cu ? cu->ToPlayer() : nullptr;
                if (!cp || !cp->IsAlive() || !bot->IsHostileTo(cp))
                    continue;
                uint32 first = sSpellMgr->GetFirstSpellInChain(ae->GetId());
                if (first == 408 || first == 22570)
                    finisher = true;
                else if ((first == 1833 || first == 9005) && StunFinisherReady(cp) && !Controlled(cp) && Dist(cp, bot) < 10.0f)
                    opener = cp;
                if (GuardBurst(cp) && !Controlled(cp))
                    burstStun = true;
            }
            bool partnerFree = c.partner && c.partner != bot && c.partner->IsAlive() && !Controlled(c.partner);
            // (owner 3v3 2026-11-25 16:48: a Frost mage at 100% trinketed Cheap Shot at once with 2-3 of us targeting it -
            // the hold also covers several attackers while we are healthy)
            if (opener && !finisher && !burstStun && (on < 2 || Hp(bot) >= 80.0f) && !partnerLow && partnerFree &&
                Hp(bot) >= Pm(c, PRM_CORE_TRINKET_CHAIN_HP))
            {
                Act(c, "hold trinket (stun chain: finisher stun ready)");
                return false;
            }
            if (on >= 1 && Hp(bot) < 85.0f)
                chainWhy = burstStun ? "stun chain: burst stun" : (finisher ? "stun chain: finisher stun" : nullptr);
            chainBurst = on >= 1 && Hp(bot) < 85.0f && burstStun;
        }
        // core.trinket_train_hold (SPRIEST_R2): a healthy healer keeps the medallion for the stun that kills - a short
        // stun (<= 3 s) above 80% is sat out even with 2+ enemies on us (3v3 vs warrior + UH + HPal: the Resto shaman
        // trinketed Intercept at 99% and sat the ghoul's Gnaw at 60% with nothing left)
        if (Pm(c, PRM_CORE_TRINKET_TRAIN_HOLD) > 0.5f && IsHealerP(bot) && on >= 2 && Hp(bot) >= 80.0f && left <= 3000 &&
            !partnerLow && !chainWhy && !guardBreak)
        {
            Act(c, "hold trinket (short stun, healthy)");
            return false;
        }
        // core.trinket_cleave_hp (Fable 2026-11-30: the warlock trinketed the first Kidney at 60%+ with our healer free in
        // 48-60 of 64 matches, median 13 s, and died 51-60 s later inside the cooldown): two enemies on us, a finisher stun
        // or a long CC break it only below the line, with our healer CC'd / dead, a partner low or a bursting stunner.
        float const tch = Pm(c, PRM_CORE_TRINKET_CLEAVE_HP);
        bool const healerOut = c.healer && c.healer != bot && (!c.healer->IsAlive() || Controlled(c.healer));
        bool const cleaveOk = !(tch > 0.0f) || Hp(bot) < tch || partnerLow || healerOut || chainBurst || guardBreak;
        bool matters = Hp(bot) < Pm(c, PRM_CORE_TRINKET_HP) || partnerLow || (chainWhy && cleaveOk) ||
                       (left > int32(Pm(c, PRM_CORE_TRINKET_LONG_CC_MS)) && cleaveOk) || (on >= 2 && cleaveOk);
        if (!matters || (left < int32(Pm(c, PRM_CORE_TRINKET_SHORT_CC_MS)) && Hp(bot) >= Pm(c, PRM_CORE_TRINKET_SHORT_HP) && on < 2 && !guardBreak))
            return false;
        // v113 (Stage 3a): save ours while the enemy still has its own (seen-cast tracker) and we are not in danger - its
        // trinket would answer our next CC, ours is worth more for its kill attempt; a long control (> 6 s) still breaks
        // (Disc: hold only above 75% - vs a Frost mage it held through Deep Freeze at 51% and died in the shatter combo)
        float holdHp = bot->getClass() == CLASS_PRIEST && AiFactory::GetPlayerSpecTab(bot) == 0 ? 75.0f : 50.0f;
        if (Hp(bot) >= holdHp && on < 2 && !partnerLow && left <= int32(Pm(c, PRM_CORE_TRINKET_HOLD_CC_MS)))
            for (Player* e : c.enemies)
                if (EnemyTrinketUp(e) && Hp(e) > 35.0f)
                {
                    Act(c, "hold trinket (enemy trinket up)");
                    return false;
                }
        // rogues: every enemy on us is immune (a bubbled Ret's Hammer of Justice) - nothing to do with the freedom; keep
        // the trinket for the stun after the bubble (A/B together with the rogue Kidney chain fix: Assa 15% -> 26% over
        // Arms / Unholy / Frost mage / Ret / Enh, 32 duels each)
        if (bot->getClass() == CLASS_ROGUE && Hp(bot) >= 35.0f && on >= 1 && on < 2)
        {
            bool allImmune = true;
            for (Player* e : c.enemies)
                if ((e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()) && !DamageImmune(e))
                    allImmune = false;
            if (allImmune)
            {
                Act(c, "hold trinket (enemy immune)");
                return false;
            }
        }
        return UseMedallion(c, guardBreak ? "guard: partner in danger" : (chainWhy ? chainWhy : "cc"));
    }

    // Racial heals / defensives and healing consumables (v106: the brain used none - bench v106 duels: the old Arms
    // drank 0.6 healing potions per duel and used Gift of the Naaru / Stoneform / Escape Artist, the brain none).
    uint32 const GIFT_NAARU[] = {28880, 59542, 59543, 59544, 59545, 59547, 59548};
    uint32 const BLOOD_FURY[] = {20572, 33697, 33702};
    enum : uint32
    {
        ESCAPE_ARTIST = 20589, BERSERKING = 26297, RACIAL_STONEFORM = 20594
    };

    // Best instant healing consumable in the bags (potion / healthstone: a use spell with an instant heal).
    Item* FindHealItem(Player* bot, bool healthstoneOnly = false)
    {
        Item* best = nullptr;
        int32 bestAmt = 0;
        auto consider = [&](Item* it)
        {
            if (!it)
                return;
            ItemTemplate const* p = it->GetTemplate();
            if (p->Class != ITEM_CLASS_CONSUMABLE || p->RequiredLevel > bot->GetLevel())
                return;
            if (healthstoneOnly && p->Name1.find("Healthstone") == std::string::npos)
                return;
            for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
            {
                if (p->Spells[i].SpellId <= 0 || p->Spells[i].SpellTrigger != ITEM_SPELLTRIGGER_ON_USE)
                    continue;
                SpellInfo const* si = sSpellMgr->GetSpellInfo(p->Spells[i].SpellId);
                if (!si)
                    continue;
                for (SpellEffectInfo const& eff : si->GetEffects())
                    if (eff.Effect == SPELL_EFFECT_HEAL && eff.BasePoints > bestAmt)
                    {
                        bestAmt = eff.BasePoints;
                        best = it;
                    }
            }
        };
        for (uint8 s = INVENTORY_SLOT_ITEM_START; s < INVENTORY_SLOT_ITEM_END; ++s)
            consider(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, s));
        for (uint8 b = INVENTORY_SLOT_BAG_START; b < INVENTORY_SLOT_BAG_END; ++b)
            if (Bag* bag = bot->GetBagByPos(b))
                for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                    consider(bag->GetItemByPos(j));
        return best;
    }

    bool UseHealItem(Ctx& c)
    {
        Player* bot = c.bot;
        // hotfix 2026-11-18: no potions in a duel; a warlock's own healthstone is fine
        bool const duelBan = bot->duel && Pm(c, PRM_CORE_NO_DUEL_POTIONS) > 0.5f;
        if (duelBan && bot->getClass() != CLASS_WARLOCK)
            return false;
        if (c.now - c.s->lastPotionTryMs < 2000)
            return false;
        c.s->lastPotionTryMs = c.now;
        Item* it = FindHealItem(bot, duelBan);
        if (!it)
            return false;
        for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
        {
            _Spell const& sp = it->GetTemplate()->Spells[i];
            if (sp.SpellId <= 0 || sp.SpellTrigger != ITEM_SPELLTRIGGER_ON_USE)
                continue;
            if (bot->HasSpellCooldown(sp.SpellId))
                return false;
            if (bot->CastSpell(bot, sp.SpellId, false, it) == SPELL_CAST_OK)
            {
                Act(c, "healing potion");
                return true;
            }
            return false;
        }
        return false;
    }

    uint32 KnownOf(Player* bot, std::initializer_list<uint32> ids)
    {
        for (uint32 id : ids)
            if (bot->HasSpell(id))
                return id;
        return 0;
    }

    // Self sustain from racials and consumables; true = used something (most are off-GCD, the caller goes on).
    bool RacialSustain(Ctx& c, bool attacked)
    {
        Player* bot = c.bot;
        float hp = Hp(bot);
        // Gift of the Naaru (draenei): a heal over 15 s
        if (hp < Pm(c, PRM_CORE_NAARU_HP) && attacked)
            for (uint32 id : GIFT_NAARU)
                if (bot->HasSpell(id) && !bot->HasSpellCooldown(id) && bot->CastSpell(bot, id, false) == SPELL_CAST_OK)
                {
                    Act(c, "gift of the naaru");
                    return true;
                }
        // Stoneform (dwarf): +10% armor for 8 s, bleeds / poisons / diseases gone
        if (hp < Pm(c, PRM_CORE_STONEFORM_HP) && attacked && bot->HasSpell(RACIAL_STONEFORM) && !bot->HasSpellCooldown(RACIAL_STONEFORM) &&
            bot->CastSpell(bot, RACIAL_STONEFORM, false) == SPELL_CAST_OK)
        {
            Act(c, "stoneform");
            return true;
        }
        // healing potion / healthstone low (the old AI drinks at ~35-40%)
        if ((hp < Pm(c, PRM_CORE_POTION_HP) && attacked) || hp < Pm(c, PRM_CORE_POTION_HP_ANY))
            if (UseHealItem(c))
                return true;
        return false;
    }

    // ------------------------------------------------------------------------------------------------
    // Stage 3a world model: enemy cooldowns from SEEN casts (what a player can know: a cast it saw, plus the usual
    // PvP-talented cooldown). Fed by Brain::OnSpellCast (PlayerScript, every player cast; a hash lookup for the rest).
    // ------------------------------------------------------------------------------------------------
    struct SeenCdDef
    {
        uint32 spell;  // rank 1 / the spell
        uint32 group;  // shared cooldown key (the medallion and Every Man for Himself share one)
        uint32 cdMs;
    };
    SeenCdDef const SEEN_CDS[] = {
        {42292, 42292, 120000}, {59752, 42292, 120000}, {7744, 7744, 120000},               // medallion / EMFH / WotF
        {642, 642, 240000},     {498, 498, 180000},     {1022, 1022, 180000}, {853, 853, 40000},  // bubble, DP, HoP, HoJ
        {20066, 20066, 60000},  {1044, 1044, 25000},    {31884, 31884, 120000},                     // Repentance, HoF, AW
        {45438, 45438, 240000}, {1953, 1953, 15000},    {2139, 2139, 24000},  {122, 122, 20000},    // Ice Block, Blink, CS, Nova
        {100, 100, 15000},      {20252, 20252, 20000},  {5246, 5246, 120000}, {676, 676, 60000},    // Charge, Intercept, IS, Disarm
        {46924, 46924, 90000},  {1719, 1719, 300000},   {20230, 20230, 300000},                     // Bladestorm, Reck, Retal
        {48707, 48707, 45000},  {48792, 48792, 120000}, {49576, 49576, 25000}, {47476, 47476, 120000}, // AMS, IBF, Grip, Strang.
        {49039, 49039, 120000}, {19263, 19263, 90000},  {19503, 19503, 30000}, {781, 781, 16000},   // Lichborne, Deter, Scatter, Diseng.
        {8122, 8122, 26000},    {33206, 33206, 144000}, {47585, 47585, 120000},                     // Scream, Pain Supp, Dispersion
        {31224, 31224, 90000},  {1856, 1856, 120000},   {408, 408, 20000},    {2094, 2094, 120000}, {5277, 5277, 120000}, // rogue
        {51514, 51514, 45000},  {8177, 8177, 13000},                                                 // Hex, Grounding
    };

    std::mutex g_seenLock;
    std::unordered_map<uint32, SeenCdDef const*> g_seenBySpell;  // every rank -> def (built once)
    std::unordered_map<uint64, std::unordered_map<uint32, uint32>> g_seenUsedAt;  // player guid -> group -> ms
    std::atomic<bool> g_seenBuilt{false};

    void BuildSeen()
    {
        for (SeenCdDef const& d : SEEN_CDS)
        {
            uint32 id = sSpellMgr->GetLastSpellInChain(d.spell);
            if (!id)
                id = d.spell;
            for (int guard = 0; id && guard < 20; ++guard)
            {
                g_seenBySpell[id] = &d;
                uint32 prev = sSpellMgr->GetPrevSpellInChain(id);
                if (!prev || prev == id)
                    break;
                id = prev;
            }
            g_seenBySpell[d.spell] = &d;
        }
        g_seenBuilt.store(true, std::memory_order_release);
    }

    // every player cast on the server: the lookup is lock-free (the table is built once in Brain::Install and only read
    // after), the lock only for a tracked spell
    void SeenCast(Player* p, uint32 spellId)
    {
        if (!g_seenBuilt.load(std::memory_order_acquire))
            return;
        auto it = g_seenBySpell.find(spellId);
        if (it == g_seenBySpell.end())
            return;
        std::lock_guard<std::mutex> lock(g_seenLock);
        g_seenUsedAt[p->GetGUID().GetRawValue()][it->second->group] = getMSTime() | 1u;
    }

    void SeenForget(uint64 raw)
    {
        std::lock_guard<std::mutex> lock(g_seenLock);
        g_seenUsedAt.erase(raw);
    }

    // ms until the enemy's spell (any rank / its shared group) is ready again by what we saw; 0 = ready / never seen
    uint32 SeenCdLeft(Player* e, uint32 spell)
    {
        if (!g_seenBuilt.load(std::memory_order_acquire))
            return 0;
        auto d = g_seenBySpell.find(spell);
        if (d == g_seenBySpell.end())
            return 0;
        std::lock_guard<std::mutex> lock(g_seenLock);
        if (d == g_seenBySpell.end())
            return 0;
        auto u = g_seenUsedAt.find(e->GetGUID().GetRawValue());
        if (u == g_seenUsedAt.end())
            return 0;
        auto g = u->second.find(d->second->group);
        if (g == u->second.end())
            return 0;
        uint32 since = getMSTimeDiff(g->second, getMSTime());
        return since >= d->second->cdMs ? 0 : d->second->cdMs - since;
    }

    // The enemy can still break a control: it wears the medallion / is human, and we have not seen it used.
    bool EnemyTrinketUp(Player* e)
    {
        bool has = e->HasSpell(EMFH);
        for (uint8 slot : {EQUIPMENT_SLOT_TRINKET1, EQUIPMENT_SLOT_TRINKET2})
            if (Item* it = e->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
                    if (it->GetTemplate()->Spells[i].SpellId == int32(PVP_TRINKET))
                        has = true;
        return has && SeenCdLeft(e, PVP_TRINKET) == 0;
    }

    // The enemy has a full immunity it has not used yet (Divine Shield / Ice Block; Forbearance / Hypothermia = down).
    bool EnemyImmunityUp(Player* e)
    {
        if (e->getClass() == CLASS_PALADIN)
            return e->HasSpell(642) && !e->HasAura(25771) && SeenCdLeft(e, 642) == 0;
        if (e->getClass() == CLASS_MAGE)
            return e->HasSpell(45438) && !e->HasAura(41425) && SeenCdLeft(e, 45438) == 0;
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
        if (d < 5.5f || d > (c.s->shotFar > 34.0f ? c.s->shotFar : 34.0f) || !Los(bot, t))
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

    bool TeamKeepClean(Ctx& c, Unit* e);  // team.lock bit 1 (below)

    void PetAttack(Ctx& c, Unit* t)
    {
        if (t && TeamKeepClean(c, t))
            t = nullptr;  // team.lock bit 1: no pet on the lock target
        Pet* pet = c.bot->GetPet();
        if (!pet || !pet->IsAlive() || !pet->GetCharmInfo())
            return;
        // warlock.fable_variant AF_SUCC (256, Affliction): a Succubus casting / channelling Seduction is left alone - an
        // attack or follow order moved it and ended the channel (17 of 30 Seductions were broken by the demon itself)
        if (c.bot->getClass() == CLASS_WARLOCK && c.s->tab == 0 && (uint32(Pm(c, PRM_WARLOCK_FABLE_VARIANT)) & 256u))
            for (CurrentSpellTypes st : {CURRENT_GENERIC_SPELL, CURRENT_CHANNELED_SPELL})
                if (Spell* ps = pet->GetCurrentSpell(st))
                    if (ps->GetSpellInfo()->Id == 6358)
                        return;
        if (c.now < c.s->petHoldUntil)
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
            if (!c.world)
            {
                if (pet->GetReactState() != want)
                    pet->SetReactState(want);
            }
            else if (ourCc && pet->GetReactState() != REACT_PASSIVE)
            {
                // outside arenas only our own change is undone (the owner's / playerbots' setting stays)
                pet->SetReactState(REACT_PASSIVE);
                c.s->petPassive = true;
            }
            else if (!ourCc && c.s->petPassive)
            {
                pet->SetReactState(REACT_DEFENSIVE);
                c.s->petPassive = false;
            }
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
    // BG R1: objective-aware focus (BotTactics.Brain.Params bg.focus, default 0; BG bench: BgSideConf "bg.focus")
    // In a battleground the damage target is, in this order: an enemy capping a node / flag in reach (one hit stops the
    // cast), the enemy flag carrier, an enemy healer at a contested objective. The side's discipline of this match
    // (rolled at match start by the playerbots BG layer, 0-100) is the chance a bot follows the call - per bot and
    // target, re-rolled every 20 s - so a pug side focuses imperfectly and a sloppy one hardly at all.
    // ------------------------------------------------------------------------------------------------
    bool BgFocusOn(Player* bot, std::atomic<float> const* pv)
    {
        uint32 mask = uint32(pv[PRM_BG_FOCUS].load(std::memory_order_relaxed) + 0.5f);
        bool on = (mask & (bot->GetBgTeamId() == TEAM_ALLIANCE ? 1u : 2u)) != 0;
#ifdef BRAIN_BG_SIDECONF
        on = BgSideConf::GetBool(bot->GetGUID(), "bg.focus", on);
#endif
        return on;
    }

    bool BgCarriesFlag(Player* p)
    {
        return p->HasAura(23333) || p->HasAura(23335) || p->HasAura(34976);  // Warsong / Silverwing / Netherstorm flag
    }

    bool BgCapping(Player* p)
    {
        Spell* sp = p->GetCurrentSpell(CURRENT_GENERIC_SPELL);
        return sp && sp->GetSpellInfo() && sp->GetSpellInfo()->Id == 21651;  // Opening (banner / flag click)
    }

    // 0 none, 1 flag carrier, 2 capping, 3 healer at a contested objective
    uint8 BgObjectiveKind(Ctx& c, Player* e)
    {
        if (BgCapping(e))
            return 2;
        if (BgCarriesFlag(e))
            return 1;
        if (!IsHealerP(e))
            return 0;
        // a healer next to a flag carrier of either side or to somebody capping
        for (Player* o : c.enemies)
            if (o != e && (BgCarriesFlag(o) || BgCapping(o)) && Dist(o, e) <= 30.0f)
                return 3;
        for (Player* a : c.allies)
            if ((BgCarriesFlag(a) || BgCapping(a)) && Dist(a, e) <= 30.0f)
                return 3;
        // Arathi Basin: within 40 yd of a node somebody has assaulted
        if (c.bg->GetBgTypeID(true) == BATTLEGROUND_AB)
        {
            BattlegroundAB* ab = static_cast<BattlegroundAB*>(c.bg);
            for (uint8 n = 0; n < BG_AB_DYNAMIC_NODES_COUNT; ++n)
            {
                uint8 st = ab->GetCapturePointInfo(n)._state;
                if ((st == BG_AB_NODE_STATE_ALLY_CONTESTED || st == BG_AB_NODE_STATE_HORDE_CONTESTED) &&
                    e->GetExactDist2d(BG_AB_NodePositions[n][0], BG_AB_NodePositions[n][1]) <= 40.0f)
                    return 3;
            }
        }
        return 0;
    }

    Player* BgFocusTarget(Ctx& c)
    {
        if (c.bgFocusDone)
            return c.bgFocus;
        c.bgFocusDone = true;
        if (!c.bg || c.bg->isArena() || !c.world || c.bot->duel || !BgFocusOn(c.bot, c.pv))
            return nullptr;
        uint32 discipline = BGTactics::GetBgDiscipline(c.bg, c.bot->GetBgTeamId(), c.bot);
        bool melee = IsMeleeP(c.bot);
        Player* best = nullptr;
        uint8 bestKind = 0;
        int bestRank = 0;
        float bestDist = 0.0f;
        for (Player* e : c.enemies)
        {
            uint8 kind = BgObjectiveKind(c, e);
            if (!kind || InBreakableCc(e) || DamageImmune(e))
                continue;
            float d = Dist(c.bot, e);
            // in reach only: a capper is stopped now or not at all; getting to a far carrier is the BG layer's job
            if (d > (kind == 2 ? (melee ? 20.0f : 40.0f) : 45.0f) || (kind == 2 && !melee && !Los(c.bot, e)))
                continue;
            // imperfect focus: this bot hears / follows the call for this target in this 20 s slice or it does not
            uint32 h = (c.bot->GetGUID().GetCounter() ^ (e->GetGUID().GetCounter() << 16)) * 2654435761u +
                       (c.now / 20000) * 40503u;
            h ^= h >> 15;
            h *= 2246822519u;
            h ^= h >> 13;
            if (h % 100 >= discipline)
                continue;
            int rank = kind == 2 ? 3 : kind == 1 ? 2 : 1;
            if (!best || rank > bestRank || (rank == bestRank && d < bestDist))
            {
                best = e;
                bestKind = kind;
                bestRank = rank;
                bestDist = d;
            }
        }
        c.bgFocus = best;
        if (best && c.s->bgFocusLogged != best->GetGUID().GetRawValue())
        {
            c.s->bgFocusLogged = best->GetGUID().GetRawValue();
            LOG_INFO("module", "[Brain] bg: focus {} bot={} -> {} ({:.0f} yd, {:.0f}%) inst={} team={} discipline={}",
                     bestKind == 2 ? "capper" : bestKind == 1 ? "fc" : "healer", c.bot->GetName(), best->GetName(), bestDist,
                     Hp(best), c.bg->GetInstanceID(), c.bot->GetBgTeamId() == TEAM_ALLIANCE ? "A" : "H", discipline);
        }
        return best;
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
        // team.lock: exactly one enemy healer alive, not our kill target -> it is the lock target (kept CC'd and clean)
        if (Pm(c, PRM_TEAM_LOCK) > 0.5f && c.bg && c.bg->isArena() && !c.bot->duel)
        {
            Player* lh = nullptr;
            int healers = 0;
            for (Player* e : c.enemies)
                if (IsHealerP(e) && e->IsAlive())
                {
                    ++healers;
                    lh = e;
                }
            if (healers == 1 && lh->GetGUID() != co.kill)
            {
                if (co.lockTgt != lh->GetGUID())
                {
                    co.lockTgt = lh->GetGUID();
                    co.lockSince = c.now;
                }
            }
            else if (healers != 0 || !co.lockTgt || !ObjectAccessor::FindPlayer(co.lockTgt) ||
                     !ObjectAccessor::FindPlayer(co.lockTgt)->IsAlive())
                co.lockTgt.Clear();
        }
        else
            co.lockTgt.Clear();
        // team.follow_human (TEAM3V3_PURE_BLUE_R1.md). Owner 3v3 parena_20261126_125121: Red (human) sat on the MM hunter,
        // Blue's Frostbolts went to the Ret (13-46 s) and the Disc (46-68 s) - the score below (100 - HP, sticky, focus_sync)
        // let Blue's own damage pull the kill target off the human's. With the key the human's target IS the kill target
        // once he has held it team.follow_ms (a tab / misclick does not flip the team). Not while it is immune, in our
        // breakable CC or out of his reach, and not while he is CC'd or has no target: then the coach keeps its own pick.
        // Value 2 (bench only): a brain melee DPS of our team stands in for the human.
        if (uint32 const fh = uint32(Pm(c, PRM_TEAM_FOLLOW_HUMAN)); fh && c.bg && c.bg->isArena() && !c.bot->duel)
        {
            Player* lead = nullptr;
            for (Player* a : c.allies)
                if (a != c.bot && !IsHealerP(a) && IsRealPlayer(a))
                {
                    lead = a;
                    break;
                }
            if (!lead && (fh & 2u))
                for (Player* a : c.allies)
                    if (!IsHealerP(a) && IsMeleeP(a) && BrainDriven(a))
                    {
                        lead = a;
                        break;
                    }
            // (owner 3v3 parena_20261127_121645: Red was Polymorphed on the rogue he was killing - the coach picked
            // its own target meanwhile. While the human is CC'd the target he held stays the kill target.)
            if (lead && Controlled(lead) && co.leadTgt && co.leadSince && c.now - co.leadSince >= uint32(Pm(c, PRM_TEAM_FOLLOW_MS)))
                if (Player* held = ObjectAccessor::FindPlayer(co.leadTgt))
                    if (held->IsAlive() && held->GetBattleground() == c.bg && !DamageImmune(held))
                    {
                        if (co.kill != held->GetGUID())
                        {
                            co.kill = held->GetGUID();
                            co.killSince = c.now;
                        }
                        return;
                    }
            if (lead && !Controlled(lead))
            {
                Unit* lt = lead->GetVictim();
                if (!lt)
                    lt = ObjectAccessor::GetUnit(*lead, lead->GetTarget());
                Player* lp = (lt && lt->GetTypeId() == TYPEID_PLAYER) ? lt->ToPlayer() : nullptr;
                // (owner 3v3 parena_20261127_130339: Red killed the Shadow priest 77-111 s, Blue shot the Disc
                // 96-106 s with the priest at 11-18%. The coach is updated by whichever teammate ticks first, and
                // c.enemies is THAT bot's view: Pure behind a pillar did not see the priest, cleared the human's
                // target and restarted its follow_ms hold every 400 ms. The human's target counts when HE can hit it.)
                if (lp && (!lp->IsAlive() || lp->GetBattleground() != c.bg || !lead->IsValidAttackTarget(lp)))
                    lp = nullptr;
                if (!lp)
                {
                    co.leadTgt.Clear();
                    co.leadSince = 0;
                }
                else if (Controlled(lp) && co.kill && co.kill != lp->GetGUID() && ObjectAccessor::FindPlayer(co.kill) &&
                         Pm(c, PRM_TEAM_FOLLOW_HUMAN) > 0.5f)
                {
                    // (owner 2026-11-27 arena 113120: the human Kidneys / Blinds the enemy mage between hits on his
                    // kill target - his target flips mage <-> priest and the team flipped with it. A target he holds in
                    // a stun / CC is controlled, not killed: the kill target stays.)
                }
                else
                {
                    if (co.leadTgt != lp->GetGUID())
                    {
                        co.leadTgt = lp->GetGUID();
                        co.leadSince = c.now;
                    }
                    if (c.now - co.leadSince >= uint32(Pm(c, PRM_TEAM_FOLLOW_MS)) && !DamageImmune(lp) && !InBreakableCc(lp) &&
                        Dist(lead, lp) < 45.0f)
                    {
                        if (co.kill != lp->GetGUID())
                        {
                            co.kill = lp->GetGUID();
                            co.killSince = c.now;
                        }
                        return;
                    }
                }
            }
        }
        Player* cur = co.kill ? ObjectAccessor::FindPlayer(co.kill) : nullptr;
        bool curOk = cur && std::find(c.enemies.begin(), c.enemies.end(), cur) != c.enemies.end();
        // (same 130339 fix, coach side: a kill target alive in our arena that only THIS bot cannot see is no reason to
        // switch - a teammate that sees it updates the coach. Before, one bot behind a pillar flipped the team.)
        if (cur && !curOk && c.bg && c.bg->isArena() && cur->IsAlive() && cur->GetBattleground() == c.bg)
        {
            auto it = co.seen.find(cur->GetGUID().GetRawValue());
            if (it != co.seen.end() && c.now - it->second.ms < 3000)
                return;
        }
        Player* best = nullptr;
        float bestScore = -1e9f;
        // teammates the brain does not drive (playerbots class logic or a human) lead the focus: follow their target
        std::vector<Unit*> mateTargets;
        std::vector<Player*> brainMelee;  // our brain melee: the kill target should be one they can reach
        for (Player* a : c.allies)
        {
            bool brainUnit = BrainDriven(a);
            if (brainUnit && IsMeleeP(a))
                brainMelee.push_back(a);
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
            // sticky (v77: 35, was 20 - the hunter ping-ponged Ret / DK at 7.8 swaps per minute). v83: 20 on a healer
            // - after a CC on the warrior the kill target moved to the Holy paladin and stayed there (v81 vs
            // HPal+Arms: 12/32, the hunter shot the paladin 60% of the priest's last 20 s; v74 brain 28/32)
            // v86: teams without brain melee (hunter + Disc) keep the v74 coach exactly (sticky 20, no class terms)
            bool meleeTeam = !brainMelee.empty();
            // team.ranged_focus (RSHAM_DK_REVIEW.md, Fable 2026-12-02: Shadowplay vs MM/DK/Disc, the priest's target
            // flips hunter <-> DK 8.7 times per minute; all 5 wins killed the hunter first, priest on the hunter 71% vs
            // 45% in the losses): a stronger sticky term, and the DK (Anti-Magic Shell / IBF / self-heals) is not
            // the kill target while another enemy DPS lives and the DK is above 35%
            float const rangedFocus = meleeTeam ? 0.0f : Pm(c, PRM_TEAM_RANGED_FOCUS);
            if (e == cur)
                sc += meleeTeam ? 35.0f : (rangedFocus > 0.0f ? rangedFocus : 20.0f);
            if (rangedFocus > 0.0f && e->getClass() == CLASS_DEATH_KNIGHT && !IsHealerP(e) && Hp(e) > 35.0f)
                for (Player* o : c.enemies)
                    if (o != e && !IsHealerP(o) && o->IsAlive())
                    {
                        sc -= 20.0f;
                        break;
                    }
            if (DamageImmune(e) || PhysImmune(e))
                sc -= 200.0f;
            // team.lock bit 2: the enemy healer is not our kill target while an enemy DPS lives (unless it is low)
            if ((uint32(Pm(c, PRM_TEAM_LOCK)) & 2u) && IsHealerP(e) && Hp(e) >= 35.0f)
                for (Player* o : c.enemies)
                    if (o != e && !IsHealerP(o) && o->IsAlive())
                    {
                        sc -= 500.0f;
                        break;
                    }
            if (InBreakableCc(e))
                sc -= 100.0f;
            sc += TeamCoachAdjust(c, e);
            // the master ordered this target ("attack" / skull): it is the kill target (the CC / immunity terms above
            // still let DamageTarget hit something else while our own CC holds it)
            if (e == c.order)
                sc += 1000.0f;
            // v79: defensive depth (melee mirror: every kill was a Ret; the DK has IBF / AMS / Lichborne / Pact).
            // A paladin whose bubble is locked (Forbearance / Avenging Wrath marker) is the softest target; a DK in
            // Icebound Fortitude is the hardest.
            if (meleeTeam && e->getClass() == CLASS_PALADIN && !IsHealerP(e))
                sc += (e->HasAura(25771) || e->HasAura(61987)) ? 25.0f : 10.0f;
            if (meleeTeam && e->HasAura(48792))
                sc -= 25.0f;
            // melee teams: reach matters (an enemy around a pillar / far away costs the uptime of both melee)
            if (!brainMelee.empty())
            {
                float closest = 60.0f;
                for (Player* m : brainMelee)
                    closest = std::min(closest, Dist(m, e) + (Los(m, e) ? 0.0f : 10.0f));
                sc -= std::min(closest, 40.0f) * 0.6f;
            }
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

    // team.lock bit 1: e is the lock target (the enemy healer kept free of our damage so its Fear / Hex hold)
    bool TeamKeepClean(Ctx& c, Unit* e)
    {
        return e && c.co && c.co->lockTgt && (uint32(Pm(c, PRM_TEAM_LOCK)) & 1u) && e->GetGUID() == c.co->lockTgt;
    }

    // team.lock bit 4: the Hex -> Fear cycle on the lock target runs (TeamChain.h TeamLockdown); the older healer Fear /
    // Hex rules yield to it
    bool TeamLockActive(Ctx& c)
    {
        return c.co && c.co->lockTgt && (uint32(Pm(c, PRM_TEAM_LOCK)) & 4u);
    }

    // team.tremor_fear: an enemy Tremor Totem stands within 30 yd of u (its pulse breaks a Fear at once)
    // core.pillar_kite (PILLAR_KITE_DESIGN.md 2.1): the arena's pillars, built once per map from line-of-sight rays on a 1 yd
    // grid around the arena center (midpoint of the two start positions). A cell is blocked when sight across it fails on
    // both axes at chest height; 4-connected blocked groups of 8-200 cells that do not touch the grid edge are pillars
    // (centroid, radius = farthest cell + 0.5). Ring of Valor (618) moves its pillars: none there.
    struct PkPillar
    {
        float x, y, r, z;
    };
    std::vector<PkPillar> const& ArenaPillars(Ctx& c)
    {
        static std::mutex mx;
        static std::unordered_map<uint32, std::vector<PkPillar>> cache;
        static std::vector<PkPillar> const none;
        Battleground* bg = c.bg;
        if (!bg || !bg->isArena())
            return none;
        uint32 const mapId = c.bot->GetMapId();
        {
            std::lock_guard<std::mutex> g(mx);
            auto it = cache.find(mapId);
            if (it != cache.end())
                return it->second;
        }
        std::vector<PkPillar> out;
        Position const* pa = bg->GetTeamStartPosition(TEAM_ALLIANCE);
        Position const* pb = bg->GetTeamStartPosition(TEAM_HORDE);
        if (mapId != 618 && pa && pb)
        {
            Map* map = c.bot->GetMap();
            uint32 const ph = c.bot->GetPhaseMask();
            float const cx = (pa->GetPositionX() + pb->GetPositionX()) * 0.5f, cy = (pa->GetPositionY() + pb->GetPositionY()) * 0.5f;
            float cz = map->GetHeight(ph, cx, cy, std::max(pa->GetPositionZ(), pb->GetPositionZ()) + 4.0f, true, 40.0f);
            if (cz <= INVALID_HEIGHT + 1.0f)
                cz = (pa->GetPositionZ() + pb->GetPositionZ()) * 0.5f;
            int const N = 91;  // +-45 yd
            std::vector<uint8> blk(N * N, 0);
            auto los = [&](float x1, float y1, float x2, float y2)
            {
                return map->isInLineOfSight(x1, y1, cz + 1.5f, x2, y2, cz + 1.5f, ph, LINEOFSIGHT_ALL_CHECKS, VMAP::ModelIgnoreFlags::Nothing);
            };
            for (int i = 0; i < N; ++i)
                for (int j = 0; j < N; ++j)
                {
                    float const x = cx - 45.0f + i, y = cy - 45.0f + j;
                    if (!los(x - 1.0f, y, x + 1.0f, y) && !los(x, y - 1.0f, x, y + 1.0f))
                        blk[i * N + j] = 1;
                }
            std::vector<int> comp(N * N, -1);
            for (int s0 = 0; s0 < N * N; ++s0)
            {
                if (!blk[s0] || comp[s0] >= 0)
                    continue;
                std::vector<int> cells{s0};
                comp[s0] = s0;
                bool edge = false;
                for (size_t k = 0; k < cells.size(); ++k)
                {
                    int const i = cells[k] / N, j = cells[k] % N;
                    if (i == 0 || j == 0 || i == N - 1 || j == N - 1)
                        edge = true;
                    int const nb[4][2] = {{i - 1, j}, {i + 1, j}, {i, j - 1}, {i, j + 1}};
                    for (auto const& q : nb)
                    {
                        if (q[0] < 0 || q[1] < 0 || q[0] >= N || q[1] >= N)
                            continue;
                        int const id = q[0] * N + q[1];
                        if (blk[id] && comp[id] < 0)
                        {
                            comp[id] = s0;
                            cells.push_back(id);
                        }
                    }
                }
                if (edge || cells.size() < 8 || cells.size() > 200)
                    continue;
                float sx = 0, sy = 0;
                for (int id : cells)
                {
                    sx += cx - 45.0f + id / N;
                    sy += cy - 45.0f + id % N;
                }
                PkPillar p{sx / cells.size(), sy / cells.size(), 0.0f, cz};
                for (int id : cells)
                    p.r = std::max(p.r, std::hypot(cx - 45.0f + id / N - p.x, cy - 45.0f + id % N - p.y));
                p.r += 0.5f;
                out.push_back(p);
            }
            std::string lg;
            for (PkPillar const& p : out)
                lg += " (" + std::to_string(int(p.x)) + "," + std::to_string(int(p.y)) + " r" + std::to_string(int(p.r * 10) / 10.0f).substr(0, 3) + ")";
            LOG_INFO("module", "[Brain] map {}: {} pillars{}", mapId, out.size(), lg);
        }
        std::lock_guard<std::mutex> g(mx);
        return cache.emplace(mapId, std::move(out)).first->second;
    }

    // the nearest pillar whose edge is within reach yd of u (nullptr = none)
    PkPillar const* PkNearest(Ctx& c, Unit* u, float reach)
    {
        PkPillar const* best = nullptr;
        float bd = 1e9f;
        for (PkPillar const& p : ArenaPillars(c))
        {
            float const d = std::hypot(u->GetPositionX() - p.x, u->GetPositionY() - p.y) - p.r;
            if (d <= reach && d < bd)
            {
                bd = d;
                best = &p;
            }
        }
        return best;
    }

    // a ring point of pillar p at angle a: floor found within 3.5 yd of our height (no sight from us needed - that is the
    // point), our healer sees it and is within pk_healer_max, no free enemy melee within 6 yd
    bool PkRingPoint(Ctx& c, PkPillar const& p, float a, float& ox, float& oy, float& oz)
    {
        Player* bot = c.bot;
        float const rr = p.r + Pm(c, PRM_CORE_PK_BAND);
        float x = p.x + std::cos(a) * rr, y = p.y + std::sin(a) * rr;
        float h = bot->GetMap()->GetHeight(bot->GetPhaseMask(), x, y, bot->GetPositionZ() + 4.0f, true, 30.0f);
        if (h <= INVALID_HEIGHT + 1.0f || std::fabs(h - bot->GetPositionZ()) > 3.5f)
            return false;
        Player* hl = c.healer;
        if (hl && hl != bot && hl->IsAlive() &&
            (hl->GetDistance2d(x, y) > Pm(c, PRM_CORE_PK_HEALER_MAX) || !LosFromPoint(hl, x, y, h)))
            return false;
        for (Player* e : c.enemies)
            if (IsMeleeP(e) && !Controlled(e) && !InBreakableCc(e) && e->GetDistance2d(x, y) < 6.0f)
                return false;
        float z = h;
        ClampToArea(c, x, y, z);
        ox = x;
        oy = y;
        oz = h;
        return true;
    }

    // rule B (2.4): the orbit step around the pillar, away from the chaser m (60 degrees ahead; the other way if blocked)
    bool PkOrbitPoint(Ctx& c, Unit* m, float& ox, float& oy, float& oz)
    {
        PkPillar const* p = PkNearest(c, c.bot, Pm(c, PRM_CORE_PK_REACH));
        if (!p)
            return false;
        float const tb = std::atan2(c.bot->GetPositionY() - p->y, c.bot->GetPositionX() - p->x);
        float const tm = std::atan2(m->GetPositionY() - p->y, m->GetPositionX() - p->x);
        float diff = tb - tm;
        while (diff > float(M_PI))
            diff -= 2.0f * float(M_PI);
        while (diff < -float(M_PI))
            diff += 2.0f * float(M_PI);
        float const sgn = diff >= 0.0f ? 1.0f : -1.0f;
        float const step = float(M_PI) / 3.0f;
        for (float dir : {sgn, -sgn})
        {
            float x, y, z;
            if (!PkRingPoint(c, *p, tb + dir * step, x, y, z))
                continue;
            bool crowd = false;  // not into another free enemy melee
            for (Player* e : c.enemies)
                if (e != m && IsMeleeP(e) && !Controlled(e) && e->GetDistance2d(x, y) < 8.0f)
                    crowd = true;
            if (crowd)
                continue;
            ox = x;
            oy = y;
            oz = z;
            return true;
        }
        return false;
    }

    // rule A (2.3): the anchor spot on the nearest pillar's ring before contact, lowest cost; false = stay
    bool PkAnchorPoint(Ctx& c, Unit* kill, float& ox, float& oy, float& oz)
    {
        Player* bot = c.bot;
        PkPillar const* p = PkNearest(c, bot, Pm(c, PRM_CORE_PK_ANCHOR_WALK));
        if (!p)
            return false;
        float const edge = std::hypot(bot->GetPositionX() - p->x, bot->GetPositionY() - p->y) - p->r;
        Player* eh = nullptr;
        for (Player* e : c.enemies)
            if (IsHealerP(e))
                eh = e;
        Player* mate = nullptr;  // our other ranged DPS
        for (Player* a : c.allies)
            if (a != bot && a->IsAlive() && !IsHealerP(a) && !IsMeleeP(a))
                mate = a;
        auto cost = [&](float x, float y, float z, float walk)
        {
            float k = 0.35f * walk;
            if (kill && !LosFromPoint(kill, x, y, z))
                k += 12.0f;
            if (eh && !LosFromPoint(eh, x, y, z))
                k -= 6.0f;
            for (Player* e : c.enemies)
                if (!IsMeleeP(e) && !IsHealerP(e) && !LosFromPoint(e, x, y, z))
                    k -= 5.0f;
            if (mate && mate->GetDistance2d(x, y) < 8.0f)
                k += 8.0f;
            if (c.healer && c.healer != bot)
                k += std::max(0.0f, c.healer->GetDistance2d(x, y) - 20.0f);
            return k;
        };
        float const here = edge <= 6.0f ? cost(bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), 0.0f) : 1e9f;
        float best = 1e9f;
        for (int i = 0; i < 12; ++i)
        {
            float x, y, z;
            if (!PkRingPoint(c, *p, float(i) * float(M_PI) / 6.0f, x, y, z))
                continue;
            float const k = cost(x, y, z, bot->GetDistance2d(x, y));
            if (k < best)
            {
                best = k;
                ox = x;
                oy = y;
                oz = z;
            }
        }
        return best < here - 4.0f && bot->GetDistance2d(ox, oy) > 1.5f;
    }

    // core.pillar_kite (PILLAR_KITE_DESIGN.md 3): a teammate other than us with a free enemy melee within 8 yd of him, or below 60%
    bool PkTrainedPartner(Ctx& c)
    {
        for (Player* a : c.allies)
        {
            if (a == c.bot || !a->IsAlive())
                continue;
            if (Hp(a) < 60.0f)
                return true;
            for (Player* e : c.enemies)
                if (IsMeleeP(e) && !Controlled(e) && !InBreakableCc(e) && Dist(e, a) <= 8.0f)
                    return true;
        }
        return false;
    }

    // an enemy shaman's Tremor Totem alive within r yd of u (nullptr = none)
    Creature* EnemyTremor(Ctx& c, Unit* u, float r)
    {
        if (!u)
            return nullptr;
        for (Player* e : c.enemies)
        {
            if (e->getClass() != CLASS_SHAMAN)
                continue;
            for (uint8 i = SUMMON_SLOT_TOTEM_FIRE; i < MAX_TOTEM_SLOT; ++i)
            {
                ObjectGuid g = e->m_SummonSlot[i];
                if (!g)
                    continue;
                Creature* tot = e->GetMap()->GetCreature(g);
                if (tot && tot->IsAlive() && sSpellMgr->GetFirstSpellInChain(tot->GetUInt32Value(UNIT_CREATED_BY_SPELL)) == 8143 &&
                    Dist(tot, u) <= r)
                    return tot;
            }
        }
        return nullptr;
    }

    bool TremorNear(Ctx& c, Unit* u)
    {
        return Pm(c, PRM_TEAM_TREMOR_FEAR) > 0.5f && EnemyTremor(c, u, 30.0f);
    }

    // team.tremor_kill (Fable review q23: not fearing into a Tremor is half of the play, killing the totem is the other):
    // a warlock's demon kills an enemy Tremor Totem standing within 30 yd of an enemy (its pulse covers them), then goes
    // back to its work. The totem has a handful of HP: one or two demon hits. Arena only, every warlock spec, both sides.
    bool TeamTremorKill(Ctx& c)
    {
        if (Pm(c, PRM_TEAM_TREMOR_KILL) < 0.5f || !c.bg || !c.bg->isArena() || c.bot->getClass() != CLASS_WARLOCK)
            return false;
        thread_local std::unordered_map<uint64, uint64> sent;  // bot -> totem the demon was sent to
        uint64& mine = sent[c.bot->GetGUID().GetRawValue()];
        Pet* pet = c.bot->GetPet();
        if (!pet || !pet->IsAlive() || !pet->GetCharmInfo() || Controlled(pet))
        {
            mine = 0;
            return false;
        }
        Creature* tot = nullptr;
        for (Player* e : c.enemies)
            if ((tot = EnemyTremor(c, e, 30.0f)))
                break;
        if (!tot || Dist(pet, tot) > 40.0f)
        {
            if (mine)
            {
                mine = 0;
                c.s->petHoldUntil = 0;  // our hold ends with the totem: the usual pet orders take over
            }
            return false;
        }
        if (mine == tot->GetGUID().GetRawValue() && pet->GetVictim() == tot)
            return false;  // on it; the hold below keeps the other pet orders off
        c.s->petHoldUntil = 0;
        PetAttack(c, tot);
        c.s->petHoldUntil = c.now + 4000;
        mine = tot->GetGUID().GetRawValue();
        Act(c, "pet: kill tremor totem");
        return false;  // the demon's order only: the warlock's own tick goes on
    }

    bool LockPeelFirst(Ctx& c);  // TeamChain.h
    // the older healer Fear / Hex rules yield to the lockdown: always (v2), or only while the cycle can act (team.lock bit 32)
    bool TeamLockOwns(Ctx& c)
    {
        if (!TeamLockActive(c))
            return false;
        if (!(uint32(Pm(c, PRM_TEAM_LOCK)) & 32u))
            return true;
        return !LockPeelFirst(c);
    }

    // The unit our damage dealers hit now: the kill target unless it is in our breakable CC / immune.
    Player* DamageTarget(Ctx& c)
    {
        Player* k = c.co->kill ? ObjectAccessor::FindPlayer(c.co->kill) : nullptr;
        if (k && std::find(c.enemies.begin(), c.enemies.end(), k) == c.enemies.end())
            k = nullptr;
        auto pending = [&](Player* e) { return c.co->ccPending == e->GetGUID() && c.now - c.co->ccPendingMs < 1500; };
        // team.follow_human: the human's CURRENT target (held team.follow_ms) beats an older "attack" order (owner
        // 2026-11-27: his attack macro helped "sometimes" - the order held its target up to 120 s with +1000, so after
        // he switched, Blue stayed on the old one)
        if (c.order && Pm(c, PRM_TEAM_FOLLOW_HUMAN) > 0.5f && c.co->leadTgt && c.co->leadTgt != c.order->GetGUID() &&
            c.co->leadSince && c.now - c.co->leadSince >= uint32(Pm(c, PRM_TEAM_FOLLOW_MS)))
            c.order = nullptr;
        // the master's order first (the coach is shared with bots that did not get it, e.g. a battleground raid);
        // our own breakable CC on it is not broken - the fallbacks below take over meanwhile
        if (c.order && !InBreakableCc(c.order) && !DamageImmune(c.order) && !pending(c.order))
            return c.order;
        // BG R1 (bg.focus): the battleground objective target ahead of the coach's kill target
        if (Player* obj = BgFocusTarget(c))
            if (!pending(obj))
                return obj;
        if (k && !InBreakableCc(k) && !DamageImmune(k) && !pending(k))
            return k;
        Player* alt = nullptr;
        for (Player* e : c.enemies)
            if (e != k && !InBreakableCc(e) && !DamageImmune(e) && !pending(e) && !TeamKeepClean(c, e))
                if (!alt || Dist(c.bot, e) < Dist(c.bot, alt))
                    alt = e;
        return alt;
    }

    // TEAM3V3_PURE_BLUE_R1: how many enemies work on ally a now - enemy players (not in hard / our breakable CC) whose
    // victim or target it is (a melee within 8 yd, a ranged one within 40 yd), plus enemy pets in melee on it (a DK
    // ghoul, a hunter pet). meleeOut: the free enemy melee player closest to a, if any.
    int PressCount(Ctx& c, Player* a, Player** meleeOut = nullptr)
    {
        int n = 0;
        Player* mel = nullptr;
        for (Player* e : c.enemies)
        {
            if (Controlled(e) || InBreakableCc(e))
                continue;
            if (e->GetVictim() != a && e->GetTarget() != a->GetGUID())
                continue;
            float const d = Dist(e, a);
            if (IsMeleeP(e) ? d > 8.0f : d > 40.0f)
                continue;
            ++n;
            if (IsMeleeP(e) && (!mel || d < Dist(mel, a)))
                mel = e;
        }
        for (Player* e : c.enemies)
            if (Pet* p = e->GetPet())
                if (p->IsAlive() && p->GetVictim() == a && p->GetDistance(a) < 6.0f && !p->HasUnitState(UNIT_STATE_CONTROLLED))
                    ++n;
        if (meleeOut)
            *meleeOut = mel;
        return n;
    }

    // ally a is under pressure: 2+ enemies on it, or below hpLine with one
    bool AllyPressed(Ctx& c, Player* a, float hpLine)
    {
        int const n = PressCount(c, a);
        return n >= 2 || (n >= 1 && Hp(a) < hpLine);
    }

}  // namespace BrainImpl

