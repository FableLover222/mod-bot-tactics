/*
 * mod-bot-tactics - PvP brain: Balance druid = RANGED role + KIT_DRUID_BALANCE + these hooks.
 * Moonfire / Insect Swarm on the move (the kite), Starfire / Wrath by Eclipse when the cast can finish, Typhoon and
 * Nature's Grasp on a melee next to us, Entangling Roots then kite, Cyclone with DR (kill window / duel reset),
 * Starfall when no breakable CC is near, Barkskin, Innervate, shifting out of roots (Cat Form, then Moonkin again).
 *
 * Druid R1 (FABLE_DRUID_RB_R1.md), key druid.balance, bits BA_* below, all off by default. Replays 2026-11-16..19
 * (brain Balance): 2v2 Balance + Disc vs Assassination rogue + Disc 67 wins of 352, the druid dies first in 278 of 279
 * losses - 71% of its samples are the kite, 0.7 cast-time spells and 0.33 Force of Nature per 116 s match, 20.8 s of
 * stuns on it per match with 1.45 Barkskins; duels vs the melee that snare (death knights 3-45, Fury / Protection
 * warrior 1-31, Enhancement 0-16, Retribution 0-16): 48-72% kite samples, 0.0-0.2 cast-time spells per duel.
 */

namespace BrainImpl
{
    enum : uint32
    {
        B_WRATH = 5176, B_STARFIRE = 2912, B_MOONFIRE = 8921, B_SWARM = 5570, B_STARFALL = 48505, B_TYPHOON = 50516,
        B_CYCLONE = 33786, B_ROOTS = 339, B_MOONKIN = 24858, B_BARKSKIN = 22812, B_INNERVATE = 29166,
        B_GRASP = 16689, B_TREANTS = 33831, B_FAERIE = 770, B_CAT = 768, B_REJUV = 774, B_REGROWTH = 8936,
        B_HT = 5185, B_NOURISH = 50464, B_LIFEBLOOM = 33763, B_SWIFTMEND = 18562, B_WILDGROWTH = 48438,
        B_REMOVECURSE = 2782, B_ABOLISHPOISON = 2893, B_NS = 17116, B_TREE = 33891, B_BASH = 5211, B_BEAR = 5487,
        B_THORNS = 467, B_PROWL = 5215,
        BA_SOLAR = 48517, BA_LUNAR = 48518
    };

    // druid.balance bits (Druid R1; all off by default)
    enum : uint32
    {
        BA_TREANTS = 1,  // Force of Nature also with a melee on us and into a target below 60% (the layer: only unpressured)
        BA_STUN = 2,     // Barkskin inside a stun / fear while attacked (DruidCasterControlled, SpecDruidResto.h)
        BA_STAND = 4,    // snared under a melee that is not: no kite - stand, Wrath while its kick is down, instants otherwise
        BA_BAIT = 8,     // ... its kick is ready: a Starfire as bait (Arcane: a kick on it leaves Nature free), stopped early
        BA_SHIFT = 16    // a root / snare is shifted off Moonkin to Moonkin in one GCD (not Cat Form and back); a snare
                         // only while the melee near us is slowed / rooted itself (the shift then opens a gap)
    };
    uint32 BalanceBits(Ctx& c) { return uint32(Pm(c, PRM_DRUID_BALANCE)); }

    Kit MakeBalanceKit()
    {
        Kit k;
        k.ccHealer[0] = B_CYCLONE;
        k.burst[0] = B_TREANTS;
        return k;
    }
    Kit const KIT_DRUID_BALANCE = MakeBalanceKit();

    // druid.forms bits (Params.h)
    uint32 DruidForms(Ctx& c) { return uint32(Pm(c, PRM_DRUID_FORMS) + 0.5f); }

    struct DruidMem
    {
        uint32 ccMs = 0;
        uint32 shiftMs = 0;
        // Druid R1 (druid.balance / druid.resto)
        uint32 baitMs = 0;      // our fake cast started (BA_BAIT / RD_JUKE)
        uint32 baitStopMs = 0;  // ... and is stopped this long after its start
        uint32 freeUntil = 0;   // BA_BAIT: the bait drew no kick - cast through until then
        uint32 poisonMs = 0;    // RD_POISON: our last Abolish Poison
        bool standing = false;  // BA_STAND: for the one "stand" line in the replay
    };
    std::mutex g_druidLock;
    std::unordered_map<uint64, DruidMem> g_druid;
    DruidMem& DruidOf(Ctx& c)
    {
        std::lock_guard<std::mutex> lock(g_druidLock);
        return g_druid[c.bot->GetGUID().GetRawValue()];
    }

    // Shapeshift out of a root / snare: any form change frees us (Cat Form, instant); the caller's form comes back next.
    bool DruidShiftFree(Ctx& c, char const* why)
    {
        DruidMem& dm = DruidOf(c);
        if (c.now - dm.shiftMs < 1500)
            return false;
        if (Cast(c, c.bot, B_CAT, why))
        {
            dm.shiftMs = c.now;
            return true;
        }
        return false;
    }

    // Cyclone / Roots on a unit when the cast can finish (DR, no DoT of ours on a Roots target is not needed)
    bool DruidCc(Ctx& c, Player* e, uint32 spell, char const* why, bool selfPeel = false)
    {
        DruidMem& dm = DruidOf(c);
        if (c.now - dm.ccMs < 1500 || InBreakableCc(e) || Controlled(e) || !BtPvp::DrAllows(e, Rank(c, spell)) ||
            (selfPeel ? InterruptThreat(c, CastMsOf(c, spell) + 200) != nullptr : !MageCastOk(c, CastMsOf(c, spell))))
            return false;
        if (Cast(c, e, spell, why))
        {
            dm.ccMs = c.now;
            return true;
        }
        return false;
    }

    bool BalanceRotation(Ctx& c, Unit* t, float mana, bool moving);

    // BA_SHIFT: out of Moonkin Form and straight back in - one GCD and 13% of base mana, frees roots and snares
    // (the Cat Form detour: two GCDs, 35% + 13%)
    bool BalancePowershift(Ctx& c, char const* why)
    {
        Player* bot = c.bot;
        DruidMem& dm = DruidOf(c);
        uint32 mk = Rank(c, B_MOONKIN);
        if (!mk || !Ready(c, mk) || Casting(bot) || c.now - dm.shiftMs < 1500)
            return false;
        if (bot->GetShapeshiftForm() != FORM_NONE)
            bot->RemoveAurasByType(SPELL_AURA_MOD_SHAPESHIFT);
        if (Cast(c, bot, B_MOONKIN, why))
        {
            dm.shiftMs = c.now;
            return true;
        }
        return false;
    }

    // BA_SHIFT: we are snared and shifting it off opens a gap - a melee within 20 yd that is slowed / rooted / controlled
    // and no free one within 10 yd (a snare a free melee re-applies with its next hit is not worth the mana); every 6 s
    bool BalanceSnareGap(Ctx& c)
    {
        Player* bot = c.bot;
        if (!Slowed(bot) || c.now - DruidOf(c).shiftMs < 6000)
            return false;
        bool held = false;
        for (Player* e : c.enemies)
        {
            if (!IsMeleeP(e) || Dist(bot, e) > 20.0f)
                continue;
            if (Controlled(e) || Slowed(e))
                held = true;
            else if (Dist(bot, e) < 10.0f)
                return false;
        }
        return held;
    }

    // BA_STAND: the kite gains nothing - we are snared and the melee in contact is not (death knights, Hamstring,
    // Crippling Poison, Frost Shock: 48-72% of the samples were the kite, at half speed with our back to the melee)
    bool BalanceStand(Ctx& c, Player* onMe)
    {
        Player* bot = c.bot;
        if (!(BalanceBits(c) & BA_STAND) || !onMe || PhysImmune(onMe) || Dist(bot, onMe) > 8.0f)
            return false;
        return Slowed(bot) && !Slowed(onMe);
    }

    // BA_STAND, a cast in flight while we stand under the melee: 1 = keep it going, 0 = go on with the tick
    // (CasterInFlight would drop every cast "because the melee arrives")
    int BalanceStandInFlight(Ctx& c)
    {
        Player* bot = c.bot;
        if (Spell* cs = CastingNow(bot))
        {
            int32 left = cs->GetCastTimeRemaining();
            if (c.now >= DruidOf(c).freeUntil && left > 200 && KickThreat(c, uint32(left)))
            {
                bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                Act(c, "cancel cast (interrupt threat)");
                return 0;
            }
            return 1;
        }
        return 0;
    }

    // BA_BAIT: standing under a melee whose kick is ready - a Starfire as fake cast, once per kick cooldown. Starfire is
    // Arcane: a kick on it locks Moonfire / Starfire / Starfall and leaves Wrath, Cyclone, Roots and Typhoon castable
    // while the kick is down (the brain's opponents kick in the tick the cast starts).
    bool BalanceBait(Ctx& c)
    {
        if (!(BalanceBits(c) & BA_BAIT))
            return false;
        Player* bot = c.bot;
        DruidMem& dm = DruidOf(c);
        if (c.now < dm.freeUntil || bot->HasAuraType(SPELL_AURA_MOD_SILENCE))
            return false;
        Player* k = KickThreat(c, 1700);
        if (!k || (dm.baitMs && c.now - dm.baitMs < 9000) || DamageImmune(k) || InBreakableCc(k))
            return false;
        if (!Cast(c, k, B_STARFIRE, "bait cast (fake starfire)"))
            return false;
        dm.baitMs = c.now ? c.now : 1;
        dm.baitStopMs = 800 + c.now % 300;
        return true;
    }

    // BA_BAIT, our fake cast in flight: true = keep it going this tick. Stopped before it ends (no mana spent); a kick
    // that came has put the kicker's interrupt on cooldown, one that did not come opens the cast-through window.
    bool BalanceBaitInFlight(Ctx& c)
    {
        if (!(BalanceBits(c) & BA_BAIT))
            return false;
        Player* bot = c.bot;
        Spell* cs = CastingNow(bot);
        if (!cs || cs->GetSpellInfo()->Id != Rank(c, B_STARFIRE))
            return false;
        DruidMem& dm = DruidOf(c);
        if (!dm.baitStopMs || !dm.baitMs || c.now - dm.baitMs > 2500)
            return false;  // a real Starfire
        if (c.now - dm.baitMs < dm.baitStopMs)
            return true;
        bot->InterruptSpell(CURRENT_GENERIC_SPELL);
        dm.baitStopMs = 0;
        dm.freeUntil = c.now + 5000;
        Act(c, "fake cast: stop (no interrupt came)");
        return false;
    }

    bool BalanceMaintain(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        Player* bot = c.bot;
        float hp = Hp(bot);
        bool attacked = AttackersOf(c, bot) > 0 || onMe;
        uint32 const bits = BalanceBits(c);
        bool const stand = BalanceStand(c, onMe);
        if (BalanceBaitInFlight(c))
            return true;
        if (stand ? BalanceStandInFlight(c) != 0 : CasterInFlight(c, 0) != 0)
            return true;
        RacialSustain(c, attacked);
        // out of the form we left for a root: back into Moonkin
        uint32 mk = Rank(c, B_MOONKIN);
        bool inCat = bot->GetShapeshiftForm() == FORM_CAT;
        if (bits & BA_SHIFT)
        {
            // one GCD, Moonkin to Moonkin: a root with a melee near / under attack, a snare when the shift opens a gap
            bool const root = Rooted(bot);
            if (!Controlled(bot) && (root ? (MeleeOn(c, bot, 12.0f) || attacked) : BalanceSnareGap(c)) &&
                BalancePowershift(c, root ? "powershift (root)" : "powershift (snare)"))
                return true;
        }
        else if (Rooted(bot) && !Controlled(bot) && (MeleeOn(c, bot, 12.0f) || attacked) && DruidShiftFree(c, "shift out of root"))
            return true;
        if (mk && !bot->HasAura(mk) && (inCat ? c.now - DruidOf(c).shiftMs > 300 : true) && Cast(c, bot, B_MOONKIN, "moonkin form"))
            return true;
        // Barkskin (off the GCD) when hit hard
        if (attacked && hp < 60.0f)
            Cast(c, bot, B_BARKSKIN, "barkskin", true);
        // Typhoon / Nature's Grasp on a free melee next to us
        if (Player* m = MeleeOn(c, bot, 9.0f))
            if (!Rooted(m) && !InBreakableCc(m))
            {
                if (Cast(c, m, B_TYPHOON, "typhoon"))
                {
                    c.s->kiteUntil = c.now + 2000;
                    return true;
                }
                uint32 ng = Rank(c, B_GRASP);
                if (ng && !bot->HasAura(ng) && Cast(c, bot, B_GRASP, "nature's grasp"))
                    return true;
            }
        // BA_TREANTS: Force of Nature under pressure too (instant; the layer casts it only with no melee on us: 0.33 per
        // 2v2 match vs rogue + priest, none in 144 duels vs an Assassination rogue) and into a target below 60%
        if ((bits & BA_TREANTS) && tgt && (onMe || Hp(tgt) < 60.0f) && !InBreakableCc(tgt) && !DamageImmune(tgt) &&
            Dist(bot, tgt) < 30.0f && Los(bot, tgt) && Cast(c, bot, B_TREANTS, "force of nature"))
            return true;
        // Entangling Roots a free melee at range (then the kite opens), Cyclone the melee on us when low
        for (Player* e : c.enemies)
            if (IsMeleeP(e) && !Rooted(e) && !Controlled(e) && !e->HasAura(A_HOF) && Dist(bot, e) > 8.0f && Dist(bot, e) < 25.0f &&
                DruidCc(c, e, B_ROOTS, "entangling roots"))
                return true;
        if (onMe && hp < 50.0f && DruidCc(c, onMe, B_CYCLONE, "cyclone (self-peel)", true))
            return true;
        // Cyclone: team kill window on the healer / the other enemy
        if (c.enemies.size() >= 2 && tgt && Hp(tgt) < 50.0f)
            for (Player* e : c.enemies)
                if (e != tgt && IsHealerP(e) && DruidCc(c, e, B_CYCLONE, "cyclone (healer)"))
                    return true;
        // Starfall: enemies in reach and none of them in our breakable CC
        bool ccNear = false, enemyNear = false;
        for (Player* e : c.enemies)
        {
            if (Dist(bot, e) < 36.0f)
                enemyNear = true;
            if (InBreakableCc(e) && Dist(bot, e) < 40.0f)
                ccNear = true;
        }
        if (enemyNear && !ccNear && mk && bot->HasAura(mk) && Cast(c, bot, B_STARFALL, "starfall"))
            return true;
        if (mana < 30.0f && Cast(c, bot, B_INNERVATE, "innervate self"))
            return true;
        // remove curses / poisons on ourselves (form-free spells only when out of Moonkin is cheap: skip in form)
        // BA_STAND: hold the position and cast under the melee (the layer would kite with the instants only). The tick
        // ends here, so the kite of the layer does not run; the peels above (Typhoon, Nature's Grasp, Cyclone) came first.
        if (bits & BA_STAND)
        {
            DruidMem& dm = DruidOf(c);
            if (stand)
            {
                if (!dm.standing)
                    Act(c, "stand and cast (no kite to win)");
                dm.standing = true;
                if (MovingNow(bot) && c.s->moving)
                    StopMove(c);
                Unit* t = tgt;
                if (!t || Dist(bot, t) > 34.0f || !Los(bot, t))
                    t = onMe;
                if (!Casting(bot))
                {
                    if (BalanceBait(c))
                        return true;
                    g_castUnderMelee = true;
                    bool const did = BalanceRotation(c, t, mana, false);
                    g_castUnderMelee = false;
                    if (!did && !InBreakableCc(t) && !DamageImmune(t))
                    {
                        // the bait drew no kick: Wrath through the window; otherwise Moonfire as on the kite
                        if (c.now < dm.freeUntil && Cast(c, t, B_WRATH, "wrath (bait not kicked)"))
                            return true;
                        if (mana > 40.0f)
                            Cast(c, t, B_MOONFIRE, "moonfire (standing)");
                    }
                }
                return true;
            }
            dm.standing = false;
        }
        return false;
    }

    bool BalanceRotation(Ctx& c, Unit* t, float mana, bool moving)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        uint32 mf = Rank(c, B_MOONFIRE), is = Rank(c, B_SWARM);
        if (is && !t->HasAura(is, bot->GetGUID()) && Cast(c, t, B_SWARM, "insect swarm"))
            return true;
        if (mf && !t->HasAura(mf, bot->GetGUID()) && Cast(c, t, B_MOONFIRE, "moonfire"))
            return true;
        if (!moving)
        {
            bool lunar = bot->HasAura(BA_LUNAR), solar = bot->HasAura(BA_SOLAR);
            uint32 nuke = lunar ? B_STARFIRE : B_WRATH;
            // (g_castUnderMelee = BA_STAND, standing under a melee: the short cast, a 3 s Starfire is pushed back)
            if (!lunar && !solar && Hp(t) > 30.0f && !g_castUnderMelee && MageCastOk(c, CastMsOf(c, B_STARFIRE)))
                nuke = B_STARFIRE;
            if (LockCast(c, t, nuke, nuke == B_STARFIRE ? "starfire" : "wrath"))
                return true;
            if (nuke != B_WRATH && LockCast(c, t, B_WRATH, "wrath"))
                return true;
        }
        // the kite: Moonfire refresh / other enemies dotted
        for (Player* e : c.enemies)
            if (e != t && mf && !InBreakableCc(e) && !DamageImmune(e) && !e->HasAura(mf, bot->GetGUID()) &&
                Dist(bot, e) < 30.0f && Los(bot, e) && Cast(c, e, B_MOONFIRE, "moonfire (2nd)"))
                return true;
        if (moving && mana > 40.0f && Cast(c, t, B_MOONFIRE, "moonfire (kite)"))
            return true;
        return false;
    }

    RangedSpec const SPEC_DRUID_BALANCE = {&KIT_DRUID_BALANCE, &BalanceRotation, nullptr, &BalanceMaintain, nullptr};
}  // namespace BrainImpl
