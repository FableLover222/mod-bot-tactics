/*
 * mod-bot-tactics - arena team CC chaining. See BtCcChain.h for the design.
 */

#include "BtCcChain.h"
#include "BtPvp.h"
#include "BtTeam.h"

#include "AttackAction.h"
#include "Battleground.h"
#include "CreatureAI.h"
#include "GameTime.h"
#include "GenericSpellActions.h"
#include "PvpCastGate.h"
#include "Log.h"
#include "Map.h"
#include "ObjectAccessor.h"
#include "Pet.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "SharedDefines.h"
#include "Spell.h"
#include "SpellAuraDefines.h"
#include "SpellAuras.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "Unit.h"
#include "Value/ArenaCoordValues.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{
    using Names = std::vector<std::string>;

    constexpr uint64 CLAIM_GRACE_MS = 400;    // after the expected landing the live aura is the truth again
    constexpr uint64 TIMELINE_IDLE_MS = 60000;
    constexpr uint64 PRUNE_EVERY_MS = 5000;
    constexpr int32 PERMANENT_CC_MS = 60000;  // aura without duration (should not happen in arena)
    constexpr float OFF_TARGET_SCAN = 40.0f;
    constexpr float ALT_TARGET_SCAN = 50.0f;
    constexpr float AOE_BREAK_RADIUS = 12.0f;  // AoE damage near a breakable CC'd enemy is skipped

    constexpr uint64 HARD_CC_MECHANICS =
        (1ULL << MECHANIC_STUN) | (1ULL << MECHANIC_FEAR) | (1ULL << MECHANIC_CHARM) |
        (1ULL << MECHANIC_POLYMORPH) | (1ULL << MECHANIC_SAPPED) | (1ULL << MECHANIC_SLEEP) |
        (1ULL << MECHANIC_HORROR) | (1ULL << MECHANIC_KNOCKOUT) | (1ULL << MECHANIC_DISORIENTED) |
        (1ULL << MECHANIC_BANISH) | (1ULL << MECHANIC_FREEZE);

    uint64 NowMs() { return uint64(GameTime::GetGameTimeMS().count()); }

    Names const& ClassNames(std::array<Names, BtPvp::CLASS_SLOTS> const& lists, uint8 cls)
    {
        static Names const none;
        return cls < lists.size() ? lists[cls] : none;
    }

    uint64 MechanicMask(SpellInfo const* info)
    {
        uint64 m = info->GetAllEffectsMechanicMask();
        if (info->Mechanic)
            m |= 1ULL << info->Mechanic;
        return m;
    }

    bool HasAuraEffect(SpellInfo const* info, AuraType a, AuraType b = SPELL_AURA_NONE)
    {
        for (SpellEffectInfo const& eff : info->GetEffects())
            if (eff.ApplyAuraName == a || (b != SPELL_AURA_NONE && eff.ApplyAuraName == b))
                return true;
        return false;
    }

    bool IsHardCc(SpellInfo const* info)
    {
        return (MechanicMask(info) & HARD_CC_MECHANICS) || HasAuraEffect(info, SPELL_AURA_MOD_STUN, SPELL_AURA_MOD_FEAR) ||
               HasAuraEffect(info, SPELL_AURA_MOD_CONFUSE, SPELL_AURA_MOD_CHARM);
    }

    bool IsSilence(SpellInfo const* info)
    {
        return (MechanicMask(info) & (1ULL << MECHANIC_SILENCE)) ||
               HasAuraEffect(info, SPELL_AURA_MOD_SILENCE, SPELL_AURA_MOD_PACIFY_SILENCE);
    }

    // Damage removes it: TAKE_DAMAGE interrupt flag (Polymorph, Blind, Gouge, Sap, Repentance, Hex, Scatter,
    // Freezing Trap/Arrow, Hungering Cold, Dragon's Breath) or a real fear (damage-capped in 3.3.5). Horror
    // (Death Coil, Psychic Horror) does not break on damage.
    bool DamageBreaks(SpellInfo const* info)
    {
        if (info->AuraInterruptFlags & AURA_INTERRUPT_FLAG_TAKE_DAMAGE)
            return true;
        return HasAuraEffect(info, SPELL_AURA_MOD_FEAR) && !(MechanicMask(info) & (1ULL << MECHANIC_HORROR));
    }

    bool IsDamageSpell(SpellInfo const* info)
    {
        for (SpellEffectInfo const& eff : info->GetEffects())
        {
            switch (eff.Effect)
            {
                case SPELL_EFFECT_SCHOOL_DAMAGE:
                case SPELL_EFFECT_WEAPON_DAMAGE:
                case SPELL_EFFECT_WEAPON_DAMAGE_NOSCHOOL:
                case SPELL_EFFECT_NORMALIZED_WEAPON_DMG:
                case SPELL_EFFECT_WEAPON_PERCENT_DAMAGE:
                case SPELL_EFFECT_HEALTH_LEECH:
                case SPELL_EFFECT_POWER_BURN:
                    return true;
                default:
                    break;
            }
            switch (eff.ApplyAuraName)
            {
                case SPELL_AURA_PERIODIC_DAMAGE:
                case SPELL_AURA_PERIODIC_DAMAGE_PERCENT:
                case SPELL_AURA_PERIODIC_LEECH:
                    return true;
                default:
                    break;
            }
        }
        return false;
    }

    char const* SpellNameOf(uint32 id)
    {
        SpellInfo const* info = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
        return info && info->SpellName[0] ? info->SpellName[0] : "-";
    }

    char const* ClassName(uint8 cls)
    {
        static char const* const names[] = {"?",     "Warrior", "Paladin", "Hunter", "Rogue",   "Priest",
                                            "DK",    "Shaman",  "Mage",    "Warlock", "?",      "Druid"};
        return cls < 12 ? names[cls] : "?";
    }

    char const* DrGroupName(uint8 g)
    {
        switch (g)
        {
            case DIMINISHING_NONE: return "none";
            case DIMINISHING_OPENING_STUN: return "opener-stun";
            case DIMINISHING_CONTROLLED_STUN: return "stun";
            case DIMINISHING_STUN: return "rnd-stun";
            case DIMINISHING_CYCLONE: return "cyclone";
            case DIMINISHING_DISORIENT: return "incap";
            case DIMINISHING_FEAR: return "fear";
            case DIMINISHING_HORROR: return "horror";
            case DIMINISHING_SCATTER_SHOT: return "scatter";
            case DIMINISHING_SILENCE: return "silence";
            case DIMINISHING_SLEEP: return "sleep";
            case DIMINISHING_DRAGONS_BREATH: return "dragons-breath";
            case DIMINISHING_BANISH: return "banish";
            case DIMINISHING_MIND_CONTROL: return "charm";
            default: return "other";
        }
    }

    // ---- shared timeline: claims per (map, instance) and enemy guid ------------------------------------
    struct Claim
    {
        uint64 by = 0;
        uint32 spellId = 0;
        uint8 group = 0;
        uint64 castEndMs = 0;
        uint64 landMs = 0;
        uint64 endMs = 0;
    };

    struct Timeline
    {
        uint64 touchedMs = 0;
        std::unordered_map<uint64, Claim> claims;  // enemy guid -> latest chain claim on it
    };

    std::mutex g_timelineLock;
    std::unordered_map<uint64, Timeline> g_timelines;
    uint64 g_lastPruneMs = 0;

    // Arena: map id + instance id. War-band member (engaged band): "band:<id>" (top bit set, cannot collide
    // with a map key), so the band's members share one timeline wherever they stand.
    uint64 KeyOf(Player* bot)
    {
        if (!bot->InArena())
            if (std::shared_ptr<BtTeam::Info const> team = BtTeam::Get(bot))
                return (1ULL << 63) | team->bandId;
        Map* m = bot->GetMap();
        return m ? (uint64(m->GetId()) << 32) | m->GetInstanceId() : 0;
    }

    void PruneLocked(uint64 now)
    {
        if (now - g_lastPruneMs < PRUNE_EVERY_MS)
            return;
        g_lastPruneMs = now;
        for (auto it = g_timelines.begin(); it != g_timelines.end();)
        {
            if (now > it->second.touchedMs + TIMELINE_IDLE_MS)
            {
                it = g_timelines.erase(it);
                continue;
            }
            auto& claims = it->second.claims;
            for (auto c = claims.begin(); c != claims.end();)
                c = (now > c->second.landMs + CLAIM_GRACE_MS && now > c->second.endMs) ? claims.erase(c) : std::next(c);
            ++it;
        }
    }

    bool GetClaim(Player* bot, Unit* enemy, Claim& out)
    {
        uint64 key = KeyOf(bot);  // outside the timeline lock (may take the team lock)
        std::lock_guard<std::mutex> guard(g_timelineLock);
        uint64 now = NowMs();
        PruneLocked(now);
        auto t = g_timelines.find(key);
        if (t == g_timelines.end())
            return false;
        t->second.touchedMs = now;
        auto c = t->second.claims.find(enemy->GetGUID().GetRawValue());
        if (c == t->second.claims.end())
            return false;
        out = c->second;
        return true;
    }

    void PutClaim(Player* bot, Unit* enemy, Claim const& claim)
    {
        uint64 key = KeyOf(bot);
        std::lock_guard<std::mutex> guard(g_timelineLock);
        uint64 now = NowMs();
        PruneLocked(now);
        Timeline& t = g_timelines[key];
        t.touchedMs = now;
        t.claims[enemy->GetGUID().GetRawValue()] = claim;
    }

    void DropTimeline(Player* bot)
    {
        uint64 key = KeyOf(bot);
        std::lock_guard<std::mutex> guard(g_timelineLock);
        g_timelines.erase(key);
    }

    // ---- current CC on a unit: live auras + a teammate's pending claim ---------------------------------
    struct CcNow
    {
        int32 remainingMs = 0;
        uint32 spellId = 0;
        uint8 group = DIMINISHING_NONE;
        bool pending = false;
    };

    CcNow LiveCc(Unit* u, bool countSilence)
    {
        CcNow cur;
        for (auto const& [auraId, app] : u->GetAppliedAuras())
        {
            if (app->IsPositive())
                continue;
            Aura const* a = app->GetBase();
            SpellInfo const* info = a->GetSpellInfo();
            if (!IsHardCc(info) && !(countSilence && IsSilence(info)))
                continue;
            int32 d = a->GetDuration() < 0 ? PERMANENT_CC_MS : a->GetDuration();
            if (d <= cur.remainingMs)
                continue;
            cur.remainingMs = d;
            cur.spellId = info->Id;
            cur.group = uint8(GetDiminishingReturnsGroupForSpell(info, false));
        }
        return cur;
    }

    CcNow CurrentCc(Player* bot, Unit* u, bool countSilence)
    {
        CcNow cur = LiveCc(u, countSilence);
        Claim c;
        if (!GetClaim(bot, u, c))
            return cur;
        uint64 now = NowMs();
        if (now >= c.landMs + CLAIM_GRACE_MS)
            return cur;  // should have landed by now: the aura (or its absence) is the truth
        if (now < c.castEndMs)
        {
            // Still casting? An interrupted / cancelled claimer frees the slot at once.
            Player* claimer = ObjectAccessor::GetPlayer(*bot, ObjectGuid(c.by));
            if (!claimer || !claimer->IsNonMeleeSpellCast(false))
                return cur;
        }
        int32 rem = c.endMs > now ? int32(c.endMs - now) : 0;
        if (rem > cur.remainingMs)
        {
            cur.remainingMs = rem;
            cur.spellId = c.spellId;
            cur.group = c.group;
            cur.pending = true;
        }
        return cur;
    }

    bool PowerOk(Player* bot, SpellInfo const* info)
    {
        if (info->PowerType >= uint32(MAX_POWERS))
            return true;
        int32 cost = info->CalcPowerCost(bot, info->GetSchoolMask());
        return cost <= 0 || int32(bot->GetPower(Powers(info->PowerType))) >= cost;
    }

    // Off target of the chain: the enemy healer, else the closest other enemy (2-DPS comps).
    Player* FindOffTarget(Player* bot, Battleground* bg, Unit* kill)
    {
        Player* best = nullptr;
        bool bestHealer = false;
        float bestDist = OFF_TARGET_SCAN;
        for (auto const& [guid, p] : bg->GetPlayers())
        {
            if (!p || p == kill || !p->IsAlive() || p->GetBgTeamId() == bot->GetBgTeamId() ||
                !bot->IsValidAttackTarget(p))
                continue;
            float d = bot->GetDistance(p);
            if (d > OFF_TARGET_SCAN)
                continue;
            bool healer = ArenaKillTargetValue::IsHealerSpec(p);
            if (best && (bestHealer && !healer))
                continue;
            if (best && bestHealer == healer && d >= bestDist)
                continue;
            best = p;
            bestHealer = healer;
            bestDist = d;
        }
        return best;
    }

    bool IsEnemyUnit(Player* bot, Unit* u) { return u && u != bot && u->IsAlive() && bot->IsValidAttackTarget(u); }

    Player* TeamUnit(Player* bot, uint64 raw)
    {
        return raw ? ObjectAccessor::GetPlayer(*bot, ObjectGuid(raw)) : nullptr;  // map-local lookup
    }

    // War-band: the band focus first, else the closest prey member not in a breakable CC.
    Unit* BandAlternativeTarget(Player* bot, BtTeam::Info const& team, Unit* avoid)
    {
        Unit* kill = TeamUnit(bot, team.focus);
        if (kill && kill != avoid && IsEnemyUnit(bot, kill) && !BtCcChain::UnderBreakableCc(kill))
            return kill;
        Unit* best = nullptr;
        float bestDist = ALT_TARGET_SCAN;
        for (uint64 raw : team.prey)
        {
            Player* p = TeamUnit(bot, raw);
            if (!p || p == avoid || !IsEnemyUnit(bot, p))
                continue;
            float d = bot->GetDistance(p);
            if (d >= bestDist || BtCcChain::UnderBreakableCc(p))
                continue;
            best = p;
            bestDist = d;
        }
        return best;
    }

    // Not in a breakable CC, alive, attackable: the kill target first, else the closest such enemy player.
    Unit* AlternativeTarget(PlayerbotAI* ai, Player* bot, Unit* avoid)
    {
        if (!bot->InArena())
            if (std::shared_ptr<BtTeam::Info const> team = BtTeam::Get(bot))
                return BandAlternativeTarget(bot, *team, avoid);
        Unit* kill = ai->GetAiObjectContext()->GetValue<Unit*>("arena kill target")->Get();
        if (kill && kill != avoid && IsEnemyUnit(bot, kill) && !BtCcChain::UnderBreakableCc(kill))
            return kill;
        Battleground* bg = bot->GetBattleground();
        if (!bg)
            return nullptr;
        Unit* best = nullptr;
        float bestDist = ALT_TARGET_SCAN;
        for (auto const& [guid, p] : bg->GetPlayers())
        {
            if (!p || p == avoid || p->GetBgTeamId() == bot->GetBgTeamId() || !IsEnemyUnit(bot, p))
                continue;
            float d = bot->GetDistance(p);
            if (d >= bestDist || BtCcChain::UnderBreakableCc(p))
                continue;
            best = p;
            bestDist = d;
        }
        return best;
    }

    // Own-CC window (2026-11-12, live: a warlock idled through his own Fear): a damage cast / cast bar at `t` that
    // lands as our side's breakable control on `t` ends (castgate::DamageLandingMs + margin >= control left) is the
    // precast, not a break. `castLeftMs` >= 0: a cast already running with that much cast time left.
    bool PrecastLandsAfterCc(Player* bot, Unit* t, SpellInfo const* info, int32 castLeftMs = -1)
    {
        int32 const left = ai::pvp::castgate::TeamBreakableControlLeftMs(bot, t);
        if (left <= 0 || info->IsAutoRepeatRangedSpell())
            return false;
        int32 landing = ai::pvp::castgate::DamageLandingMs(bot, t, info);
        if (castLeftMs >= 0)
        {
            landing = castLeftMs;
            if (info->Speed > 0.0f)
                landing += int32(bot->GetDistance(t) / info->Speed * 1000.0f);
        }
        return landing + ai::pvp::castgate::OWN_CONTROL_LANDING_MARGIN_MS >= left;
    }

    // Something of ours still hits CC'd `u`: a melee swing, an auto-repeat shot or a damage cast landing early.
    bool StillHits(Player* bot, Unit* u)
    {
        if (bot->GetVictim() == u && bot->HasUnitState(UNIT_STATE_MELEE_ATTACKING))
            return true;
        if (Spell* sp = bot->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL); sp && sp->m_targets.GetUnitTargetGUID() == u->GetGUID())
            return true;
        if (Spell* sp = bot->GetCurrentSpell(CURRENT_GENERIC_SPELL); sp && sp->m_targets.GetUnitTargetGUID() == u->GetGUID() &&
            IsDamageSpell(sp->GetSpellInfo()) && !PrecastLandsAfterCc(bot, u, sp->GetSpellInfo(), sp->GetCastTimeRemaining()))
            return true;
        if (Spell* sp = bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL); sp && sp->m_targets.GetUnitTargetGUID() == u->GetGUID() &&
            IsDamageSpell(sp->GetSpellInfo()))
            return true;
        return false;
    }

    // Trigger -> action hand-over within one bot update (same map thread, same game-time ms).
    struct CachedDecision
    {
        uint64 bot = 0;
        uint64 ms = 0;
        bool ok = false;
        BtCcChain::Decision d;
        std::shared_ptr<BtPvp::SpellLists const> lists;  // keeps d.spell alive
    };
    thread_local CachedDecision t_cache;
}

namespace BtCcChain
{
    bool ChainOn(Player* bot)
    {
        if (bot->InArena())
            return BtPvp::Get().chainEnable;
        std::shared_ptr<BtTeam::Info const> team = BtTeam::Get(bot);
        return team && team->chain;
    }

    bool UnderBreakableCc(Unit* u)
    {
        for (auto const& [auraId, app] : u->GetAppliedAuras())
        {
            if (app->IsPositive())
                continue;
            SpellInfo const* info = app->GetBase()->GetSpellInfo();
            if (IsHardCc(info) && DamageBreaks(info))
                return true;
        }
        return false;
    }

    bool Pick(PlayerbotAI* ai, Player* bot, Unit* target, Names const& list, Unit* keepOut, bool offTarget,
              Decision& out)
    {
        if (list.empty() || !target || !target->IsAlive() || ArenaKillTargetValue::HasTurtleAura(target))
            return false;
        if (BtPvp::TeammateCastingCcOn(bot, target))  // a teammate's CC is already on its way
            return false;
        CcNow cur = CurrentCc(bot, target, offTarget);
        uint32 lead = BtPvp::Get().chainLeadMs;
        float dist = bot->GetDistance(target);
        // Breakable CC is pointless on the kill target (everyone hits it) and on a target with a DoT ticking.
        bool noBreakable = !offTarget || BtPvp::HasDamageOverTime(target);
        int los = -1;  // lazy

        struct Cand
        {
            char const* name;
            uint32 id;
            uint8 group;
            uint32 castMs;
            uint32 travelMs;
        };
        std::vector<Cand> sameGroup;

        auto accept = [&](Cand const& c)
        {
            if (!ai->CanCastSpell(c.name, target))  // last: it builds a Spell
                return false;
            out = Decision();
            out.target = target;
            out.spell = c.name;
            out.spellId = c.id;
            out.offTarget = offTarget;
            out.prevRemainingMs = cur.remainingMs;
            out.prevSpellId = cur.spellId;
            out.prevGroup = cur.group;
            out.prevPending = cur.pending;
            out.drLevel = c.group != DIMINISHING_NONE ? uint8(target->GetDiminishing(DiminishingGroup(c.group))) : 0;
            out.castMs = c.castMs;
            out.travelMs = c.travelMs;
            return true;
        };

        for (std::string const& entry : list)
        {
            char const* name = entry.c_str();
            uint32 id = BtPvp::SpellIdOf(ai, name);
            SpellInfo const* info = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
            if (!info || bot->HasSpellCooldown(id))
                continue;
            uint32 castMs = info->CalcCastTime(bot);
            uint32 travelMs = info->Speed > 0.0f ? uint32(dist / info->Speed * 1000.0f) : 0;
            // Is it my turn? The new CC must not land before (current end - lead).
            if (cur.remainingMs > int32(castMs + travelMs + lead))
                continue;
            if (!BtPvp::DrAllows(target, id))  // core level already counts a same-group CC still running
                continue;
            if (noBreakable && DamageBreaks(info))
                continue;
            if (!BtPvp::GeometryOk(bot, info, target, keepOut) || !PowerOk(bot, info))
                continue;
            if (los < 0)
                los = bot->IsWithinLOSInMap(target) ? 1 : 0;
            if (!los)
                return false;
            DiminishingGroup g = GetDiminishingReturnsGroupForSpell(info, false);
            Cand c{name, id, uint8(g), castMs, travelMs};
            // Prefer a different DR category than the CC running now (stun -> incap -> fear -> stun ...).
            if (cur.remainingMs > 0 && g != DIMINISHING_NONE && uint8(g) == cur.group)
            {
                sameGroup.push_back(c);
                continue;
            }
            if (accept(c))
                return true;
        }
        for (Cand const& c : sameGroup)
            if (accept(c))
                return true;
        return false;
    }

    bool DecideArena(PlayerbotAI* ai, Player* bot, BtPvp::SpellLists const& lists, Decision& out)
    {
        BtPvp::Settings const& s = BtPvp::Get();
        if (!s.chainEnable || !bot->InArena())
            return false;
        Battleground* bg = bot->GetBattleground();
        if (!bg)
            return false;
        if (bg->GetStatus() != STATUS_IN_PROGRESS)
        {
            if (bg->GetStatus() == STATUS_WAIT_LEAVE)
                DropTimeline(bot);  // arena over: forget its timeline
            return false;
        }
        if (ArenaKillTargetValue::IsHealerSpec(bot))  // healers keep healing
            return false;
        Unit* kill = ai->GetAiObjectContext()->GetValue<Unit*>("arena kill target")->Get();
        if (!kill || !IsEnemyUnit(bot, kill))
            return false;

        uint8 cls = bot->getClass();
        Decision a, b;
        bool hasA = false, hasB = false;

        // Kill target: stun chain once the kill window opens, or to continue a CC already running on it.
        Names const& stuns = ClassNames(lists.chainStun, cls);
        if (s.killWindowEnable && !stuns.empty() &&
            (kill->GetHealthPct() <= s.killWindowPct || LiveCc(kill, false).remainingMs > 0) &&
            BtPvp::StunStartAllowed(bot, kill))
            hasA = Pick(ai, bot, kill, stuns, nullptr, false, a);

        // Off target (healer): CC chain while the team bursts the kill target.
        Names const& ccs = ClassNames(lists.chainCc, cls);
        if (s.healerCcEnable && !ccs.empty() && kill->GetHealthPct() <= s.healerCcPct)
            if (Player* off = FindOffTarget(bot, bg, kill))
                hasB = Pick(ai, bot, off, ccs, kill, true, b);

        if (!hasA && !hasB)
            return false;
        // Both due: fill the gap that opens first; a tie goes to the healer lock.
        out = (hasA && (!hasB || a.prevRemainingMs < b.prevRemainingMs)) ? a : b;
        return true;
    }

    // War-band: kill target = the band focus (coordinator), off target = team.ccTarget (the prey healer while he is
    // not the focus, else the prey member most dangerous to the band), CC'd only by the members the coordinator
    // allowed (ccBots). Opener window, or a healer focus (stunFocusAnyHp): the focus chain starts at any HP, and a
    // healer focus also gets the class's non-breakable silences / horrors of the CC list. Gated by the band's own
    // switch (team.chain), never by the arena ones (Pvp.Chain/KillWindow/HealerCc.Enable).
    bool DecideBand(PlayerbotAI* ai, Player* bot, BtPvp::SpellLists const& lists, BtTeam::Info const& team,
                    Decision& out)
    {
        BtPvp::Settings const& s = BtPvp::Get();
        if (!team.chain || ArenaKillTargetValue::IsHealerSpec(bot))
            return false;
        Unit* kill = TeamUnit(bot, team.focus);
        if (!kill || !IsEnemyUnit(bot, kill))
            return false;

        uint8 cls = bot->getClass();
        Decision a, b;
        bool hasA = false, hasB = false;

        bool opener = NowMs() < team.openerUntilMs;
        Names const& stuns = ClassNames(lists.chainStun, cls);
        Names const& ccs = ClassNames(lists.chainCc, cls);
        if ((opener || team.stunFocusAnyHp || kill->GetHealthPct() <= s.killWindowPct ||
             LiveCc(kill, false).remainingMs > 0) &&
            BtPvp::StunStartAllowed(bot, kill))
        {
            hasA = !stuns.empty() && Pick(ai, bot, kill, stuns, nullptr, false, a);
            // Kill target: Pick drops every damage-breakable entry, so only silences / horrors / stuns remain.
            if (!hasA && team.stunFocusAnyHp && !ccs.empty())
                hasA = Pick(ai, bot, kill, ccs, nullptr, false, a);
        }

        if (team.ccTarget && team.ccTarget != team.focus && !ccs.empty() &&
            BtTeam::Contains(team.ccBots, bot->GetGUID().GetRawValue()) &&
            (opener || team.ccAnyHp || kill->GetHealthPct() <= team.healerCcPct))
            if (Player* off = TeamUnit(bot, team.ccTarget))
                if (IsEnemyUnit(bot, off) && bot->GetDistance(off) <= OFF_TARGET_SCAN)
                    hasB = Pick(ai, bot, off, ccs, kill, true, b);

        if (!hasA && !hasB)
            return false;
        out = (hasA && (!hasB || a.prevRemainingMs < b.prevRemainingMs)) ? a : b;
        return true;
    }

    bool Decide(PlayerbotAI* ai, Player* bot, BtPvp::SpellLists const& lists, Decision& out)
    {
        if (bot->InArena())
            return DecideArena(ai, bot, lists, out);
        std::shared_ptr<BtTeam::Info const> team = BtTeam::Get(bot);
        return team && DecideBand(ai, bot, lists, *team, out);
    }

    bool Cast(PlayerbotAI* ai, Player* bot, Decision const& d, char const* tag)
    {
        if (!d.target || !d.spell)
            return false;
        // Victim untouched; selection put back even when the cast fails (CastSpell restores it only on success).
        ObjectGuid sel = bot->GetTarget();
        bool ok = ai->CastSpell(d.spell, d.target);
        if (bot->GetTarget() != sel)
            bot->SetSelection(sel);

        SpellInfo const* info = sSpellMgr->GetSpellInfo(d.spellId);
        if (ok && info)
        {
            uint64 now = NowMs();
            int32 dur = info->GetMaxDuration();
            DiminishingGroup g = GetDiminishingReturnsGroupForSpell(info, false);
            if (g != DIMINISHING_NONE)
            {
                int32 limit = GetDiminishingReturnsLimitDuration(g, info);
                if (limit > 0 && dur > limit)
                    dur = limit;
                dur >>= std::min<uint8>(d.drLevel, 2);  // full / half / quarter
            }
            Claim c;
            c.by = bot->GetGUID().GetRawValue();
            c.spellId = d.spellId;
            c.group = uint8(g);
            c.castEndMs = now + d.castMs;
            c.landMs = c.castEndMs + d.travelMs;
            c.endMs = c.landMs + uint64(std::max(dur, 0));
            PutClaim(bot, d.target, c);
        }

        if (BtPvp::Get().debug)
        {
            char prev[96];
            if (d.prevRemainingMs > 0)
                snprintf(prev, sizeof(prev), "prev %s%s ends in %.1fs", SpellNameOf(d.prevSpellId),
                         d.prevPending ? " (in flight)" : "", d.prevRemainingMs / 1000.0f);
            else
                snprintf(prev, sizeof(prev), "no CC running");
            LOG_INFO("module", "[BT] chain: {} {} {} on {} ({}, {:.0f}%), {}, DR {} level {} [{}] -> {}", ClassName(bot->getClass()),
                     bot->GetName(), info ? SpellNameOf(d.spellId) : d.spell, d.target->GetName(),
                     d.offTarget ? "healer/off target" : "kill target", d.target->GetHealthPct(), prev,
                     DrGroupName(info ? uint8(GetDiminishingReturnsGroupForSpell(info, false)) : 0), d.drLevel + 1, tag,
                     ok ? "cast" : "failed");
        }
        return ok;
    }
}

bool BtCcChainTrigger::IsActive()
{
    if (!BtCcChain::ChainOn(bot))
        return false;
    uint64 now = NowMs();
    uint64 me = bot->GetGUID().GetRawValue();
    if (t_cache.bot == me && t_cache.ms == now)
        return t_cache.ok;
    std::shared_ptr<BtPvp::SpellLists const> lists = BtPvp::GetSpellLists();
    t_cache = CachedDecision();
    t_cache.bot = me;
    t_cache.ms = now;
    t_cache.lists = lists;
    t_cache.ok = lists && BtCcChain::Decide(botAI, bot, *lists, t_cache.d);
    return t_cache.ok;
}

bool BtChainCcAction::Execute(Event /*event*/)
{
    uint64 now = NowMs();
    uint64 me = bot->GetGUID().GetRawValue();
    if (t_cache.bot != me || t_cache.ms != now)  // not decided in this update: decide now
    {
        t_cache = CachedDecision();
        t_cache.bot = me;
        t_cache.ms = now;
        t_cache.lists = BtPvp::GetSpellLists();
        t_cache.ok = t_cache.lists && BtCcChain::Decide(botAI, bot, *t_cache.lists, t_cache.d);
    }
    if (!t_cache.ok)
        return false;
    std::shared_ptr<BtPvp::SpellLists const> keep = t_cache.lists;  // Cast may re-enter the cache
    BtCcChain::Decision d = t_cache.d;
    t_cache.ok = false;  // one cast per decision
    return BtCcChain::Cast(botAI, bot, d, "chain");
}

bool BtTargetInCcTrigger::IsActive()
{
    if (!BtCcChain::ChainOn(bot))
        return false;
    // Own-CC window (2026-11-12): with nobody else to hit, a victim in our breakable CC only needs action while
    // something of ours still hits it (else the bot keeps it as its target and precasts / waits).
    Unit* v = bot->GetVictim();
    if (v && BtCcChain::UnderBreakableCc(v) &&
        (!ai::pvp::castgate::OwnControlWindowOn() || StillHits(bot, v) || AlternativeTarget(botAI, bot, v)))
        return true;
    if (Pet* pet = bot->GetPet())
        if (Unit* pv = pet->GetVictim())
            if (BtCcChain::UnderBreakableCc(pv))
                return true;
    // A CC'd "current target" only matters when there is something else to hit (else the multiplier holds).
    Unit* cur = AI_VALUE(Unit*, "current target");
    return cur && cur != v && IsEnemyUnit(bot, cur) && BtCcChain::UnderBreakableCc(cur) &&
           AlternativeTarget(botAI, bot, cur) != nullptr;
}

bool BtLeaveCcTargetAction::Execute(Event /*event*/)
{
    Unit* v = bot->GetVictim();
    Unit* cur = AI_VALUE(Unit*, "current target");
    Unit* ccd = (v && BtCcChain::UnderBreakableCc(v)) ? v
              : (cur && BtCcChain::UnderBreakableCc(cur)) ? cur
                                                         : nullptr;
    Pet* pet = bot->GetPet();
    Unit* petCcd = pet && pet->GetVictim() && BtCcChain::UnderBreakableCc(pet->GetVictim()) ? pet->GetVictim() : nullptr;
    if (!ccd && !petCcd)
        return false;
    Unit* alt = AlternativeTarget(botAI, bot, ccd ? ccd : petCcd);

    if (ccd)
    {
        // Stop a damage cast / auto shot already going at the CC'd unit - not a precast that lands as the CC ends.
        for (CurrentSpellTypes type : {CURRENT_GENERIC_SPELL, CURRENT_CHANNELED_SPELL, CURRENT_AUTOREPEAT_SPELL})
        {
            Spell* sp = bot->GetCurrentSpell(type);
            if (sp && sp->m_targets.GetUnitTargetGUID() == ccd->GetGUID() && IsDamageSpell(sp->GetSpellInfo()) &&
                !(type == CURRENT_GENERIC_SPELL && PrecastLandsAfterCc(bot, ccd, sp->GetSpellInfo(), sp->GetCastTimeRemaining())))
                bot->InterruptSpell(type);
        }
        if (alt)
        {
            bot->SetSelection(alt->GetGUID());
            context->GetValue<Unit*>("current target")->Set(alt);
            bot->Attack(alt, bot->IsWithinMeleeRange(alt) || !PlayerbotAI::IsRanged(bot));
        }
        else if (!ai::pvp::castgate::OwnControlWindowOn())
        {
            bot->AttackStop();
            if (cur == ccd)
                context->GetValue<Unit*>("current target")->Set(nullptr);
        }
        else if (bot->GetVictim() == ccd && bot->HasUnitState(UNIT_STATE_MELEE_ATTACKING))
        {
            // Own-CC window (2026-11-12, live: a warlock idled through his own Fear): nobody else to hit - stop the
            // swing only; the CC'd unit stays the "current target", so the bot precasts a nuke timed to the CC's
            // end (BtNoDamageOnBreakableCcMultiplier) and uses the window for self-buffs / heals / mana meanwhile.
            bot->Attack(ccd, false);
        }
    }
    if (petCcd)
    {
        pet->AttackStop();
        if (alt && pet->AI())
            pet->AI()->AttackStart(alt);
    }
    if (BtPvp::Get().debug)
        LOG_INFO("module", "[BT] {} leaves {} (breakable CC){} -> {}", bot->GetName(),
                 (ccd ? ccd : petCcd)->GetName(), petCcd ? " +pet" : "", alt ? alt->GetName() : std::string("stop attacking"));
    return true;
}

float BtNoDamageOnBreakableCcMultiplier::GetValue(Action* action)
{
    std::shared_ptr<BtTeam::Info const> team;
    if (bot->InArena() ? !BtPvp::Get().chainEnable : (!(team = BtTeam::Get(bot)) || !team->chain))
        return 1.0f;
    bool melee = dynamic_cast<AttackAction*>(action) != nullptr;
    CastSpellAction* cast = melee ? nullptr : dynamic_cast<CastSpellAction*>(action);
    if (!melee && (!cast || dynamic_cast<CastHealingSpellAction*>(action)))
        return 1.0f;
    Unit* t = action->GetTarget();
    bool onCcd = t && t != bot && IsEnemyUnit(bot, t) && BtCcChain::UnderBreakableCc(t);
    bool aoe = cast && cast->getThreatType() == Action::ActionThreatType::Aoe;
    if (!onCcd && !aoe)
        return 1.0f;
    if (cast)
    {
        uint32 id = BtPvp::SpellIdOf(botAI, cast->getSpell().c_str());
        SpellInfo const* info = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
        if (!info || !IsDamageSpell(info))
            return 1.0f;
        // Own-CC window (2026-11-12): the precast - a single-target nuke that lands as our CC on its target ends.
        if (onCcd && !aoe && PrecastLandsAfterCc(bot, t, info))
            return 1.0f;
    }
    if (onCcd)
        return 0.0f;
    // AoE damage: skip it while an enemy in a breakable CC stands near us or near the AoE's target.
    if (team)  // war-band: the prey group
    {
        for (uint64 raw : team->prey)
        {
            Player* p = TeamUnit(bot, raw);
            if (!p || !p->IsAlive())
                continue;
            bool nearby = bot->IsWithinDist(p, AOE_BREAK_RADIUS) || (t && t->IsWithinDist(p, AOE_BREAK_RADIUS));
            if (nearby && BtCcChain::UnderBreakableCc(p))
                return 0.0f;
        }
        return 1.0f;
    }
    Battleground* bg = bot->GetBattleground();
    if (!bg)
        return 1.0f;
    for (auto const& [guid, p] : bg->GetPlayers())
    {
        if (!p || p->GetBgTeamId() == bot->GetBgTeamId() || !p->IsAlive())
            continue;
        bool nearby = bot->IsWithinDist(p, AOE_BREAK_RADIUS) || (t && t->IsWithinDist(p, AOE_BREAK_RADIUS));
        if (nearby && BtCcChain::UnderBreakableCc(p))
            return 0.0f;
    }
    return 1.0f;
}
