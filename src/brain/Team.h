/*
 * mod-bot-tactics - PvP brain, arena team coordinator (included by BrainImpl.h after the Role*.h headers).
 *
 * The coach (Core.h UpdateCoach) already keeps one sticky kill target per arena team and a "CC pending" marker. This
 * layer adds team play on top of it, each piece behind its own bit so the bench can measure it on vs off:
 *
 *   TB_BURST (1)  synced burst: offensive cooldowns (Kit burst spells, Shadow Dance, Icy Veins ...) are held until a
 *                 window - the off-target in our hard CC, the kill target stunned / low, a teammate bursting - and are
 *                 not spent into a big defensive (Pain Suppression, Divine Shield, Ice Block, Deterrence, IBF ...).
 *                 A cooldown wanted for 20 s without a window goes out anyway; a bot below 45% never holds.
 *   TB_CC    (2)  CC discipline + chains: no hard CC on a target that is already in hard CC for > 1 s (overlap), none
 *                 onto a target a teammate is casting a CC at (claims), no breakable CC on the kill target a teammate is
 *                 hitting; a breakable cast-time CC announces itself (coach ccPending) so the team stops hitting it.
 *                 The chain driver puts the next CC on the off-target when ours ends (<= 0.9 s left) and opens a chain
 *                 when the kill target is low or a teammate bursts; DR: only at full / half duration (BtPvp::DrAllows).
 *   TB_PEEL  (4)  healer peel: the DPS stuns / CCs / snares an enemy on our healer (healer < 70% or 2 on it); a stun
 *                 also on the kill target, a breakable CC on it only with the healer < 40%.
 *   TB_LOS   (8)  LOS: a melee below 55% out of our healer's LOS for > 2 s walks back into it (the kill target follows).
 *
 * Switch: per bot from the arena bench (".bench arena ... team=<A bits>/<B bits>"), else BotTactics.Brain.Team (bits,
 * default 0). Arena only. Every hold / action goes to lastExecAction ("team ...") for the recorder.
 *
 * Threading: a plan per coach key (arena instance + team); all bots of one arena are on one map thread.
 */

#ifndef MOD_BOT_TACTICS_BRAIN_TEAM_H
#define MOD_BOT_TACTICS_BRAIN_TEAM_H

namespace BrainImpl
{
    enum TeamBit : uint32
    {
        TB_BURST = 1,
        TB_CC = 2,
        TB_PEEL = 4,
        TB_LOS = 8
    };

    std::atomic<uint32> g_teamCfg{0};
    std::mutex g_teamOvLock;
    std::unordered_map<uint64, uint32> g_teamOv;
    std::atomic<bool> g_anyTeamOv{false};

    struct TeamPlan
    {
        struct Claim
        {
            uint64 by = 0;
            uint32 until = 0;
        };
        std::unordered_map<uint64, Claim> claims;   // victim raw guid -> CC in flight
        std::unordered_map<uint64, uint32> burstMs; // bot -> last burst cast
        std::unordered_map<uint64, uint32> wantMs;  // bot -> first held burst (0 = none)
        std::unordered_map<uint64, uint32> peelMs;  // bot -> last peel action
        std::unordered_map<uint64, uint32> losMs;   // bot -> out of healer LOS since
    };
    std::unordered_map<uint64, TeamPlan> g_plans;

    TeamPlan& PlanOf(Ctx& c)
    {
        std::lock_guard<std::mutex> lock(g_teamOvLock);
        return g_plans[c.s->coachKey];
    }

    uint32 TeamBits(Ctx& c)
    {
        if (c.world || !c.bg)
            return 0;
        if (g_anyTeamOv.load(std::memory_order_relaxed))
        {
            std::lock_guard<std::mutex> lock(g_teamOvLock);
            auto it = g_teamOv.find(c.bot->GetGUID().GetRawValue());
            if (it != g_teamOv.end())
                return it->second;
        }
        return g_teamCfg.load(std::memory_order_relaxed);
    }

    // offensive cooldowns (first rank / single rank ids)
    bool TeamBurstSpell(uint32 id)
    {
        static std::unordered_set<uint32> const S = {51713, 14177, 13750, 51690, 1719, 46924, 12292, 12472, 12042, 11129,
                                                     49206, 49016, 47568, 19574, 3045, 53434, 47241, 47193, 10060, 31884,
                                                     50334, 16166, 2825, 32182};
        if (S.count(id))
            return true;
        uint32 first = sSpellMgr->GetFirstSpellInChain(id);
        return first && S.count(first);
    }

    bool TeamHardCcSpell(SpellInfo const* si)
    {
        if (si->HasEffect(SPELL_EFFECT_CHARGE) || si->HasEffect(SPELL_EFFECT_CHARGE_DEST) || si->HasEffect(SPELL_EFFECT_JUMP) ||
            si->HasEffect(SPELL_EFFECT_JUMP_DEST))
            return false;
        uint64 hard = (1ULL << MECHANIC_STUN) | (1ULL << MECHANIC_FEAR) | (1ULL << MECHANIC_CHARM) | (1ULL << MECHANIC_DISORIENTED) |
                      (1ULL << MECHANIC_SAPPED) | (1ULL << MECHANIC_POLYMORPH) | (1ULL << MECHANIC_HORROR) |
                      (1ULL << MECHANIC_KNOCKOUT) | (1ULL << MECHANIC_SLEEP) | (1ULL << MECHANIC_BANISH);
        if (si->GetAllEffectsMechanicMask() & hard)
            return true;
        return si->HasAura(SPELL_AURA_MOD_STUN) || si->HasAura(SPELL_AURA_MOD_FEAR) || si->HasAura(SPELL_AURA_MOD_CONFUSE);
    }

    bool TeamBreakable(SpellInfo const* si) { return BtPvp::BreaksOnDamage(si) || si->HasAura(SPELL_AURA_MOD_FEAR); }

    Player* TeamKill(Ctx& c)
    {
        Player* k = c.co->kill ? ObjectAccessor::FindPlayer(c.co->kill) : nullptr;
        if (k && std::find(c.enemies.begin(), c.enemies.end(), k) == c.enemies.end())
            k = nullptr;
        return k;
    }

    // The enemy we crowd-control: the enemy healer unless it is the kill target, else the other enemy.
    Player* TeamOff(Ctx& c, Player* kill)
    {
        Player* off = nullptr;
        for (Player* e : c.enemies)
        {
            if (e == kill)
                continue;
            if (!off || (IsHealerP(e) && !IsHealerP(off)))
                off = e;
        }
        return off;
    }

    // A big defensive on the target: a burst into it is wasted (physical / magic aware).
    bool TeamBigDefensive(Player* bot, Unit* t)
    {
        if (!t)
            return false;
        if (DamageImmune(t))
            return true;
        for (uint32 a : {33206u, 498u, 48792u, 871u, 47585u})
            if (t->HasAura(a))
                return true;
        bool physical = IsMeleeP(bot) || bot->getClass() == CLASS_HUNTER;
        if (physical && (PhysImmune(t) || t->HasAura(26669) || t->HasAura(5277)))
            return true;
        if (!physical && (t->HasAura(31224) || t->HasAura(48707)))
            return true;
        return false;
    }

    bool TeamBurstWindow(Ctx& c, TeamPlan& pl, Player*& why)
    {
        why = nullptr;
        Player* bot = c.bot;
        uint64 me = bot->GetGUID().GetRawValue();
        Player* kill = TeamKill(c);
        Player* off = TeamOff(c, kill);
        for (auto const& kv : pl.burstMs)
            if (kv.first != me && c.now - kv.second < 8000)
                return true;  // join a teammate's burst
        if (Hp(bot) < 45.0f)
            return true;
        if (!kill)
            return false;
        if (off && HardCcLeft(off) >= 2500)
            return true;
        if (HardCcLeft(kill) >= 1500 && !InBreakableCc(kill))
            return true;
        if (Hp(kill) < 40.0f)
            return true;
        if (!off && Hp(kill) < 75.0f)
            return true;
        why = kill;
        return false;
    }

    // ------------------------------------------------------------------------------------------------
    // gate: called by Cast (Core.h) right before the cast. true = hold this cast.
    // ------------------------------------------------------------------------------------------------
    bool TeamHold(Ctx& c, Unit* tgt, uint32 id, SpellInfo const* si)
    {
        uint32 bits = TeamBits(c);
        if (!bits || !si)
            return false;
        Player* bot = c.bot;
        bool hostile = tgt && tgt != bot && bot->IsHostileTo(tgt);
        if ((bits & TB_BURST) && !hostile && TeamBurstSpell(id))
        {
            TeamPlan& pl = PlanOf(c);
            uint64 me = bot->GetGUID().GetRawValue();
            Player* why = nullptr;
            bool open = TeamBurstWindow(c, pl, why);
            Player* kill = TeamKill(c);
            bool def = kill && TeamBigDefensive(bot, kill) && Hp(bot) >= 45.0f;
            uint32& want = pl.wantMs[me];
            if (!want)
                want = c.now;
            if (def || (!open && c.now - want < 20000))
            {
                Act(c, def ? "team: hold burst (defensive up)" : "team: hold burst (no window)");
                return true;
            }
            want = 0;
            return false;
        }
        if ((bits & TB_CC) && hostile && TeamHardCcSpell(si))
        {
            // overlap: the target is already in hard CC for more than 1 s
            if (HardCcLeft(tgt) > 1000)
            {
                Act(c, "team: hold cc (overlap)");
                return true;
            }
            TeamPlan& pl = PlanOf(c);
            uint64 me = bot->GetGUID().GetRawValue();
            auto it = pl.claims.find(tgt->GetGUID().GetRawValue());
            if (it != pl.claims.end() && it->second.by != me && c.now < it->second.until)
            {
                Act(c, "team: hold cc (teammate casting one)");
                return true;
            }
            // a breakable CC on the kill target while a teammate damages it: it breaks at once
            if (TeamBreakable(si) && c.co->kill == tgt->GetGUID() && !(tgt->GetVictim() == bot && Hp(bot) < 50.0f))
                for (Player* a : c.allies)
                    if (a != bot && !IsHealerP(a) && a->GetVictim() == tgt)
                    {
                        Act(c, "team: hold cc (kill target, teammate on it)");
                        return true;
                    }
        }
        return false;
    }

    // after a successful cast
    void TeamOnCast(Ctx& c, Unit* tgt, uint32 id, SpellInfo const* si)
    {
        uint32 bits = TeamBits(c);
        if (!bits || !si)
            return;
        Player* bot = c.bot;
        uint64 me = bot->GetGUID().GetRawValue();
        if ((bits & TB_BURST) && TeamBurstSpell(id))
        {
            TeamPlan& pl = PlanOf(c);
            pl.burstMs[me] = c.now;
            pl.wantMs[me] = 0;
        }
        if ((bits & TB_CC) && tgt && tgt != bot && TeamHardCcSpell(si))
        {
            int32 ct = si->CalcCastTime(bot);
            if (ct > 0)
            {
                TeamPlan& pl = PlanOf(c);
                pl.claims[tgt->GetGUID().GetRawValue()] = TeamPlan::Claim{me, c.now + uint32(ct) + 400};
                if (TeamBreakable(si))
                {
                    c.co->ccPending = tgt->GetGUID();
                    c.co->ccPendingMs = c.now;  // DamageTarget: no damage into it for 1.5 s
                }
            }
        }
    }

    // ------------------------------------------------------------------------------------------------
    // actions (called by the role ticks after survival). true = acted.
    // ------------------------------------------------------------------------------------------------
    bool TeamTryCc(Ctx& c, Player* t, uint32 first, char const* what)
    {
        if (!first || !t)
            return false;
        uint32 id = Rank(c, first);
        if (!id || OnCd(c.bot, id) || !BtPvp::DrAllows(t, id))
            return false;
        if (first == P_SCREAM)
            return false;  // AoE around us: the healer's own logic places it
        if (first == W_INTIMIDATE || first == L_HOWL)
        {
            Player* kill = TeamKill(c);
            if (FearImmune(t) || (kill && kill != t && Dist(t, kill) < 12.0f))
                return false;
        }
        return Cast(c, t, first, what);
    }

    bool TeamChain(Ctx& c, Kit const& k)
    {
        Player* bot = c.bot;
        Player* kill = TeamKill(c);
        Player* off = TeamOff(c, kill);
        if (!off || DamageImmune(off) || !kill)
            return false;
        if (IsHealerP(bot))
        {
            float low = 100.0f;
            for (Player* a : c.allies)
                low = std::min(low, Hp(a));
            if (low < 55.0f)
                return false;
        }
        int32 left = HardCcLeft(off);
        TeamPlan& pl = PlanOf(c);
        bool mateBurst = false;
        for (auto const& kv : pl.burstMs)
            if (kv.first != bot->GetGUID().GetRawValue() && c.now - kv.second < 6000)
                mateBurst = true;
        bool chain = left > 0 && left <= 900;
        bool open = left == 0 && (Hp(kill) < 60.0f || mateBurst);
        if (!chain && !open)
            return false;
        for (uint32 cc : k.ccHealer)
            if (TeamTryCc(c, off, cc, chain ? "team: cc chain (off-target)" : "team: cc off-target (burst window)"))
                return true;
        if (TeamTryCc(c, off, k.stun, chain ? "team: stun chain (off-target)" : "team: stun off-target (burst window)"))
            return true;
        if (k.ccShort != k.stun && TeamTryCc(c, off, k.ccShort, chain ? "team: cc chain (off-target)" : "team: cc off-target"))
            return true;
        return false;
    }

    bool TeamPeel(Ctx& c, Kit const& k)
    {
        Player* bot = c.bot;
        Player* h = c.healer && c.healer != bot ? c.healer : nullptr;
        if (!h || IsHealerP(bot))
            return false;
        TeamPlan& pl = PlanOf(c);
        uint32& last = pl.peelMs[bot->GetGUID().GetRawValue()];
        if (c.now - last < 1500)
            return false;
        Player* att = nullptr;
        int n = 0;
        for (Player* e : c.enemies)
        {
            if (IsHealerP(e) || Controlled(e))
                continue;
            bool on = IsMeleeP(e) ? Dist(e, h) <= 6.0f && (e->GetVictim() == h || e->GetTarget() == h->GetGUID())
                                  : (e->GetVictim() == h || e->GetTarget() == h->GetGUID()) && Dist(e, h) < 40.0f && Los(e, h);
            if (on)
            {
                ++n;
                if (!att || Dist(bot, e) < Dist(bot, att))
                    att = e;
            }
        }
        if (!att || (Hp(h) >= 70.0f && n < 2) || PhysImmune(att))
            return false;
        Player* kill = TeamKill(c);
        // a stun is fine on anyone; a breakable CC on the kill target only when the healer is in real danger
        if (k.stun && TeamTryCc(c, att, k.stun, "team: peel stun"))
        {
            last = c.now;
            return true;
        }
        bool cheapCc = att != kill || Hp(h) < 40.0f;
        if (cheapCc)
        {
            for (uint32 cc : {k.ccShort, k.ccHealer[0], k.ccHealer[1]})
                if (cc && cc != k.stun && TeamTryCc(c, att, cc, "team: peel cc"))
                {
                    last = c.now;
                    return true;
                }
        }
        if (IsMeleeP(att) && !Slowed(att) && !att->HasAura(A_HOF))
        {
            uint32 sl = bot->IsWithinMeleeRange(att) && k.slowMelee ? k.slowMelee : k.slowRanged;
            if (sl && !SnareImmune(c, att, sl) && Cast(c, att, sl, "team: peel snare"))
            {
                last = c.now;
                return true;
            }
        }
        return false;
    }

    bool TeamLos(Ctx& c)
    {
        Player* bot = c.bot;
        Player* h = c.healer && c.healer != bot ? c.healer : nullptr;
        if (!h || IsHealerP(bot) || !IsMeleeP(bot) || Rooted(bot))
            return false;
        TeamPlan& pl = PlanOf(c);
        uint32& since = pl.losMs[bot->GetGUID().GetRawValue()];
        if (Los(bot, h) && Dist(bot, h) < 38.0f)
        {
            since = 0;
            return false;
        }
        if (!since)
            since = c.now;
        Player* kill = TeamKill(c);
        if (Hp(bot) >= 55.0f || c.now - since < 2000 || (kill && Hp(kill) < 25.0f && bot->IsWithinMeleeRange(kill)))
            return false;
        MoveTo(c, h->GetPositionX(), h->GetPositionY(), h->GetPositionZ(), "team: back into healer los");
        return true;
    }

    // One call per role tick (after survival / interrupts).
    bool TeamTick(Ctx& c, Kit const& k)
    {
        uint32 bits = TeamBits(c);
        if (!bits)
            return false;
        if ((bits & TB_PEEL) && TeamPeel(c, k))
            return true;
        if ((bits & TB_CC) && TeamChain(c, k))
            return true;
        if ((bits & TB_LOS) && TeamLos(c))
            return true;
        return false;
    }
}  // namespace BrainImpl

namespace Brain
{
    void SetTeam(ObjectGuid guid, int bits)
    {
        std::lock_guard<std::mutex> lock(BrainImpl::g_teamOvLock);
        if (bits < 0)
            BrainImpl::g_teamOv.erase(guid.GetRawValue());
        else
            BrainImpl::g_teamOv[guid.GetRawValue()] = uint32(bits);
        BrainImpl::g_anyTeamOv = !BrainImpl::g_teamOv.empty();
    }
}

#endif
