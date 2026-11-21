/*
 * mod-bot-tactics - PvP brain: Fire mage = RANGED role + the mage layer (SpecMageFrost.h) + this rotation.
 * Hot Streak Pyroblast, Living Bomb upkeep, Fireball when it can finish (Frostbolt is the fake cast), Dragon's
 * Breath / Blast Wave on a melee in front of us, Fire Blast / Ice Lance / Cone of Cold on the move, Combustion burst.
 */

namespace BrainImpl
{
    Kit MakeMageFireKit()
    {
        Kit k = MakeMageKit();
        k.interrupt[0] = 0;  // Counterspell goes out from AfKick (the spec reflex, same place in the tick): mage.af bit 4
        return k;
    }
    Kit const KIT_MAGE_FIRE = MakeMageFireKit();

    MageFlavor const FLAVOR_FIRE = {SPELL_SCHOOL_MASK_FIRE, M_FROSTBOLT, M_MOLTEN, M_MOLTEN};

    // ------------------------------------------------------------------------------------------------
    // mage.af (bits; 0 = the rules before) - Arcane and Fire, round 1 (E:\WoW\build\FABLE_MAGE_AF_R1.md). Bench
    // replays 11-16..19: under a melee both trees kite 25-60 moves per duel and cast nothing (Fire: 0.1-0.2 Fireballs,
    // Arcane: 0.4-0.75 Arcane Blasts per duel vs Unholy / Feral / Ret), mana 75% -> 40% -> 18% in the first 20 s
    // (Mana Shield), then the wand; vs Disc 0 wins of 112 with Counterspell spent on a Mind Blast at 5 s.
    //   AF_STAND   snared under a melee we cannot leave (or it has Hand of Freedom, or Frost Nova and Blink are both
    //              down): stand and cast - Fire Scorches, Arcane Blasts. Its kick ready: one bait cast first (Fire:
    //              Frostbolt above 50% health, Arcane: Scorch), un-kicked -> the real casts for 9 s.
    //   AF_SCORCH  Fire: Scorch (1.5 s) instead of an untalented 3.5 s Fireball while something hits us (pushback) or
    //              the Fireball could not finish before the melee arrives.
    //   AF_KICK    duel vs a healer: Counterspell waits for a cast of its healing school once it is below 80%.
    //   AF_DISPEL  Fire: Living Bomb taken off twice in a row is not bought again for 25 s; Arcane: Slow at most
    //              every 8 s (Hand of Freedom, powershifts and Cleanse ate 2-5 Slows per duel).
    //   AF_MANA    Mana Shield is dropped below 40% mana: the rest of the bar is for spells.
    // ------------------------------------------------------------------------------------------------
    enum : uint32 { AF_STAND = 1, AF_SCORCH = 2, AF_KICK = 4, AF_DISPEL = 8, AF_MANA = 16 };

    struct AfMem
    {
        uint32 baitMs = 0;      // AF_STAND: start of the last bait cast
        uint32 baitCastMs = 0;  // ... its cast time
        uint32 lbMs = 0;        // AF_DISPEL: our last Living Bomb
        uint64 lbTgt = 0;       // ... its target
        uint32 lbLost = 0;      // ... Living Bombs in a row that were taken off early
        uint32 lbHoldMs = 0;    // ... no Living Bomb before this time
        uint32 slowMs = 0;      // AF_DISPEL: last Slow
    };
    std::mutex g_afLock;
    std::unordered_map<uint64, AfMem> g_af;
    // set while the stand-and-cast rule runs our rotation: the cast gate is decided there, not by MageCastOk
    thread_local bool g_afStand = false;

    AfMem& AfOf(Ctx& c)
    {
        std::lock_guard<std::mutex> lock(g_afLock);
        return g_af[c.bot->GetGUID().GetRawValue()];
    }

    inline bool AfOn(Ctx& c, uint32 bit) { return (uint32(Pm(c, PRM_MAGE_AF)) & bit) != 0; }

    // something hits us right now (cast pushback)
    bool AfUnderFire(Ctx& c)
    {
        for (Player* e : c.enemies)
            if (!Controlled(e) && !InBreakableCc(e) && (e->GetVictim() == c.bot || e->GetTarget() == c.bot->GetGUID()))
                return true;
        return false;
    }

    // AF_STAND: a free melee is on us and walking wins nothing
    bool AfStandNow(Ctx& c)
    {
        if (!AfOn(c, AF_STAND))
            return false;
        Player* bot = c.bot;
        Player* on = MeleeOn(c, bot, 8.0f);
        if (!on || Rooted(on) || Controlled(on) || InBreakableCc(on) || PhysImmune(on) || on->HasAura(A_BLADESTORM) ||
            Hp(bot) < 30.0f)
            return false;
        return on->HasAura(A_HOF) || Slowed(bot) || (OnCd(bot, Rank(c, M_NOVA)) && OnCd(bot, Rank(c, M_BLINK)));
    }

    // the bait went through un-kicked: the real casts are free for a while (a bait that was kicked needs no rule -
    // the kick is on cooldown then and KickThreat is gone)
    bool AfKickFree(Ctx& c)
    {
        AfMem& m = AfOf(c);
        return m.baitMs && c.now - m.baitMs >= m.baitCastMs + 150 && c.now - m.baitMs < 9000 + m.baitCastMs;
    }

    // Our cast under the melee stays (MageReflexes would drop it: "the melee arrives"). A cast of the main school with
    // a ready kick in reach and no bait before it is left to MageReflexes, which cancels it.
    bool AfHoldCast(Ctx& c, uint32 mainSchool)
    {
        Player* bot = c.bot;
        Spell* cs = CastingNow(bot);
        if (!cs || !AfStandNow(c))
            return false;
        int32 left = cs->GetCastTimeRemaining();
        bool mainCast = uint32(cs->GetSpellInfo()->GetSchoolMask()) == mainSchool;
        if (mainCast && left > 200 && KickThreat(c, uint32(left)) && !AfKickFree(c))
            return false;
        return true;
    }

    // AF_MANA: Mana Shield off below 40% mana (a new one needs 45%)
    void AfManaShield(Ctx& c, float mana)
    {
        if (AfOn(c, AF_MANA) && mana < 40.0f && c.bot->HasAuraType(SPELL_AURA_MANA_SHIELD))
        {
            c.bot->RemoveAurasByType(SPELL_AURA_MANA_SHIELD);
            Act(c, "cancel mana shield (mana)");
        }
    }

    // AF_STAND: hold the position and run the rotation. bait = the fake cast for a ready kick (0 = instants only),
    // castMs = the cast we want to get through.
    bool AfStand(Ctx& c, Player* tgt, Player* onMe, float mana, uint32 bait, uint32 castMs, bool (*rot)(Ctx&, Unit*, float, bool))
    {
        Player* bot = c.bot;
        if (!tgt || !onMe || InBreakableCc(tgt) || DamageImmune(tgt) || !AfStandNow(c))
            return false;
        if (MovingNow(bot) && c.s->moving)
            StopMove(c);
        if (Casting(bot))
            return true;
        if (KickThreat(c, castMs + 200) && !AfKickFree(c))
        {
            AfMem& m = AfOf(c);
            // (not at once: a short, per-mage reaction time; one bait per 2.5 s)
            uint32 const delay = 300 + uint32((bot->GetGUID().GetCounter() * 7 + c.now / 3000) % 400);
            if (bait && Rank(c, bait) && c.now - m.baitMs > 2500 + delay && Cast(c, tgt, bait, "bait cast (stand)"))
            {
                m.baitMs = c.now;
                m.baitCastMs = CastMsOf(c, bait);
                return true;
            }
            rot(c, tgt, mana, true);  // instants while the kick is ready
            return true;
        }
        g_afStand = true;
        rot(c, tgt, mana, false);
        g_afStand = false;
        return true;
    }

    // Counterspell (the spec reflex; the kit carries no interrupt). AF_KICK: in a duel vs a healer a Counterspell on a
    // Mind Blast at full health buys nothing - it waits for a cast of the healing school (a heal, or Smite / Holy Fire:
    // the lock is the same) once the healer is below 80%. Everything else is the shared reflex as before.
    bool AfKick(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        Player* e = c.enemies.size() == 1 ? c.enemies[0] : nullptr;
        if (e && IsHealerP(e) && AfOn(c, AF_KICK))
        {
            uint32 id = Rank(c, M_CS);
            Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            if (!sp)
                sp = e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
            if (!id || !sp || !Ready(c, id) || InBreakableCc(e))
                return false;
            SpellInfo const* esi = sp->GetSpellInfo();
            if (!esi->IsChanneled() && (sp->GetCastTime() < 1000 || sp->GetCastTimeRemaining() < 250))
                return false;
            uint32 const healSchool = e->getClass() == CLASS_PRIEST || e->getClass() == CLASS_PALADIN
                                          ? uint32(SPELL_SCHOOL_MASK_HOLY) : uint32(SPELL_SCHOOL_MASK_NATURE);
            if (!(uint32(esi->GetSchoolMask()) & healSchool) || Hp(e) >= 80.0f)
                return false;
            return Cast(c, e, M_CS, "counterspell (healing school)", true);
        }
        if (InterruptReflex(c, KIT_MAGE_FROST, "silencing shot on cast"))
            return true;
        return MageKick(c, tgt, onMe, mana);
    }

    bool FireRotation(Ctx& c, Unit* t, float mana, bool moving);

    bool FireMaintain(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        Player* bot = c.bot;
        AfManaShield(c, mana);
        if (AfHoldCast(c, SPELL_SCHOOL_MASK_FIRE))
            return true;
        if (MageReflexes(c, tgt, onMe, mana, FLAVOR_FIRE))
            return true;
        // Dragon's Breath (disorient, breaks on damage) / Blast Wave on a free melee close in front: then kite
        if (Player* m = MeleeOn(c, bot, 8.0f))
            if (!Rooted(m) && !InBreakableCc(m) && !PhysImmune(m))
            {
                if (BtPvp::DrAllows(m, Rank(c, M_DRAGONS)) && Cast(c, m, M_DRAGONS, "dragon's breath"))
                {
                    c.s->kiteUntil = c.now + 2500;
                    return true;
                }
                if (!Slowed(m) && Cast(c, bot, M_BLASTWAVE, "blast wave"))
                {
                    c.s->kiteUntil = c.now + 1500;
                    return true;
                }
            }
        // AF_STAND (a Frost lock would take Ice Block and Frost Nova: the Frostbolt bait only while we are healthy)
        return AfStand(c, tgt, onMe, mana, Hp(bot) >= 50.0f ? uint32(M_FROSTBOLT) : 0u, CastMsOf(c, M_SCORCH), &FireRotation);
    }

    bool FireRotation(Ctx& c, Unit* t, float mana, bool moving)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        float th = Hp(t);
        // Hot Streak: instant Pyroblast
        bool fireWard = HasWard(t, M_FIREWARD);  // a Fire Ward eats fire and (Frost Warding) reflects it: our own spell killed us (casters18 draw)
        if (!fireWard && bot->HasAura(MA_HOTSTREAK) && InstantNow(c, M_PYRO) && Cast(c, t, M_PYRO, moving ? "hot streak pyro (moving)" : "hot streak pyro"))
            return true;
        if (!fireWard && th < 15.0f && Cast(c, t, M_FIREBLAST, "fire blast (execute)"))
            return true;
        uint32 lb = Rank(c, M_LIVINGBOMB);
        // AF_DISPEL: a Living Bomb that is gone long before its 12 s was taken off (Dispel Magic, Cleanse, Cloak of
        // Shadows: 3.3 of 5.1 per duel vs Disc). Two in a row: none for 25 s, then one more try.
        bool lbHold = false;
        if (lb && AfOn(c, AF_DISPEL))
        {
            AfMem& m = AfOf(c);
            uint64 const tg = t->GetGUID().GetRawValue();
            if (m.lbMs && (m.lbTgt != tg || c.now - m.lbMs > 60000))
                m.lbMs = m.lbLost = 0;
            if (!bot->IsInCombat())  // (a new fight)
                m.lbHoldMs = m.lbLost = 0;
            if (m.lbMs && c.now - m.lbMs > 1500 && !t->HasAura(lb, bot->GetGUID()))
            {
                if (c.now - m.lbMs < 10500)
                {
                    if (++m.lbLost >= 2)
                    {
                        m.lbHoldMs = c.now + 25000;
                        m.lbLost = 1;
                    }
                }
                else
                    m.lbLost = 0;
                m.lbMs = 0;
            }
            lbHold = c.now < m.lbHoldMs && m.lbTgt == tg;
        }
        if (!lbHold && !fireWard && lb && !t->HasAura(lb, bot->GetGUID()) && Cast(c, t, M_LIVINGBOMB, moving ? "living bomb (moving)" : "living bomb"))
        {
            if (AfOn(c, AF_DISPEL))
            {
                AfMem& m = AfOf(c);
                m.lbMs = c.now;
                m.lbTgt = t->GetGUID().GetRawValue();
            }
            return true;
        }
        if (MageFrozen(c, t) && Cast(c, t, M_ICELANCE, "ice lance (frozen)"))
            return true;
        // Fire Blast on cooldown: an instant hit that also rolls Hot Streak (casters11: Fire stood in 3.8 s Fireballs
        // and used Fire Blast only on the move - 9 Fireballs in 76 s vs a Shadow priest)
        if (!fireWard && mana > 25.0f && Cast(c, t, M_FIREBLAST, "fire blast"))
            return true;
        if (!moving)
        {
            uint32 ms = CastMsOf(c, M_FIREBALL);
            // AF_STAND: under the melee the cast is Scorch. AF_SCORCH: also at range while something hits us or the
            // long Fireball could not finish (an untalented Fireball is 3.5 s: 6.6 started per duel vs Disc, 4.5 s each
            // with the pushback)
            bool const stand = g_afStand;
            uint32 const scMs = fireWard ? 0 : CastMsOf(c, M_SCORCH);
            bool const scorch = scMs && (stand || (AfOn(c, AF_SCORCH) && ms >= 2500 && (AfUnderFire(c) || !MageCastOk(c, ms))));
            if (scorch)
                ms = scMs;
            if (stand || MageCastOk(c, ms))
            {
                if (!stand && MageRangedBait(c, t, ms, FLAVOR_FIRE.baitSpell))
                    return true;
                if (MageToRange(c, t, scorch ? M_SCORCH : M_FIREBALL))
                    return true;
                // a Fire Ward up on the target eats Fireballs: Frostbolt through it
                uint32 main = HasWard(t, 543) ? M_FROSTBOLT : (scorch ? M_SCORCH : (Rank(c, M_FFB) && MageFrozen(c, t) ? M_FFB : M_FIREBALL));
                if (Cast(c, t, main, main == M_SCORCH ? "scorch" : "fireball"))
                    return true;
                // Fire locked out (a Counterspell landed): Frostbolt until it is back
                if (main != M_FROSTBOLT && Ready(c, Rank(c, M_FIREBALL)) && Cast(c, t, M_FROSTBOLT, "frostbolt (fire locked)"))
                    return true;
            }
            else if (MageBait(c, t, FLAVOR_FIRE.baitSpell))
                return true;
        }
        Player* tp = t->ToPlayer();
        if (tp && IsMeleeP(tp) && Dist(bot, t) <= 9.0f && !Slowed(t) && Cast(c, t, M_CONE, "cone of cold"))
            return true;
        if (!fireWard && Cast(c, t, M_FIREBLAST, moving ? "fire blast (moving)" : "fire blast"))
            return true;
        if (mana > 35.0f && Cast(c, t, M_ICELANCE, moving ? "ice lance (moving)" : "ice lance"))
            return true;
        return false;
    }

    RangedSpec const SPEC_MAGE_FIRE = {&KIT_MAGE_FIRE, &FireRotation, nullptr, &FireMaintain, &MageWand, &AfKick};
}  // namespace BrainImpl
