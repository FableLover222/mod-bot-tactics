/*
 * mod-bot-tactics - PvP brain: Protection warrior = MELEE role + KIT_PROT + these hooks (control and peel).
 *
 *   stance      defensive home (battle / berserker only for a Charge / Intercept / Pummel / Disarm dance via CastM,
 *               back 3 s later)
 *   control     Shield Bash (kit interrupt, Pummel second), Concussion Blow as the kill-window / peel stun, Shockwave
 *               when two enemies stand in front of us or the Concussion Blow is down, Disarm vs a weapon class,
 *               Spell Reflection timed on a cast at us (< 0.7 s left), Intimidating Shout via the kit
 *   peel        Intervene onto a teammate a melee beats on (8-25 yd), then the role layer's peel CC / snare
 *   survival    Shield Wall < 30%, Last Stand < 35%, Enraged Regeneration (kit), Shield Block vs a melee on us
 *   rotation    Shield Slam (also strips a magic buff), Revenge, Devastate, Concussion Blow, Thunder Clap vs two,
 *               Heroic Throw at range, Execute < 20%, Victory Rush, Heroic Strike as rage dump
 */

namespace BrainImpl
{
    enum : uint32
    {
        WP_SHIELDBASH = 72, WP_CONCUSSION = 12809, WP_SHOCKWAVE = 46968, WP_REFLECT = 23920, WP_SHIELDWALL = 871,
        WP_LASTSTAND = 12975, WP_SHIELDSLAM = 23922, WP_REVENGE = 6572, WP_DEVASTATE = 20243, WP_THUNDER = 6343,
        WP_SHIELDBLOCK = 2565, WP_EVASION = 5277
    };

    // warrior.prot_stuns bits (default 0 = the rules before; measured on bench6 vs Assassination rogue / mixed set):
    //   1 no Concussion Blow into Evasion (a dodged stun is a lost 30 s cooldown); the Shockwave goes instead
    //   2 Shockwave on a free single target in front whenever Concussion Blow is down (not only in the kill window)
    //   4 a target casting a long spell / heal inside melee range gets the stun as an interrupt (Shield Bash and Pummel down)
    // Fury / Prot R1 (FABLE_FURY_R1.md; bench6 Prot vs Frost mage 5 of 32: 66% of the duel at 5-9 yd, 60% of the melee
    // samples at 80+ rage, 0.3 Shockwaves and 7.4 Frostbolt casts per duel):
    //   8 Shockwave (10 yd cone) on a caster in front that is out of melee reach inside 8.5 yd - the stun is the gap
    //     closer in the dead zone under Charge / Intercept (8 yd minimum); Concussion Blow need not be down
    //  16 Gag Order: Heroic Throw is a 30 yd silence - on a cast (>= 1 s, out of Shield Bash reach); vs a caster target it
    //     is not thrown as a filler any more
    enum : uint32 { PS_NOEVASION = 1, PS_SHOCK = 2, PS_CASTSTUN = 4, PS_GAPSHOCK = 8, PS_GAGTHROW = 16 };
    inline bool ProtGagOrder(Player* bot) { return bot->HasSpell(12958) || bot->HasSpell(12311) || bot->HasAura(12958) || bot->HasAura(12311); }
    inline bool ProtBit(Ctx& c, uint32 bit) { return (uint32(Pm(c, PRM_PROT_STUNS)) & bit) != 0; }
    inline bool Evading(Unit* u) { return u->HasAura(WP_EVASION); }

    Kit MakeProtKit()
    {
        Kit k;
        k.interrupt[0] = WP_SHIELDBASH;
        k.interrupt[1] = W_PUMMEL;
        k.ccHealer[0] = W_INTIMIDATE;
        k.ccShort = WP_CONCUSSION;
        k.stun = WP_CONCUSSION;
        // no Hamstring: it is battle / berserker only and the stance flap (ml2 smoke: 17 battle + 17 defensive stance
        // swaps per duel) cost more than the snare
        k.gapCloser[0] = W_CHARGE;
        k.gapCloser[1] = W_INTERCEPT;
        k.defMajor = WP_SHIELDWALL;
        k.defMinor = W_ENRAGED_REGEN;
        k.antiFear = W_BERSERKER;
        k.immunityBreak = W_SHATTER;
        k.disarm = W_DISARM;
        return k;
    }
    Kit const KIT_PROT = MakeProtKit();

    bool ProtMaintain(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        uint32 form = bot->GetShapeshiftForm();
        if (form != FORM_DEFENSIVESTANCE && c.now - c.s->lastStanceMs > (form == FORM_NONE ? 0u : 3000u) &&
            !StanceHeld(c) &&
            bot->GetPower(POWER_RAGE) <= 250 && bot->HasSpell(W_DEFSTANCE) && bot->CastSpell(bot, W_DEFSTANCE, false) == SPELL_CAST_OK)
        {
            c.s->lastStanceMs = c.now;
            Act(c, "defensive stance");
        }
        // Spell Reflection on a cast at us that lands soon (shield needed; battle / defensive stance)
        for (Player* e : c.enemies)
        {
            Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            if (!sp || sp->m_targets.GetUnitTarget() != bot || sp->GetCastTimeRemaining() > 700 || Dist(bot, e) > 40.0f)
                continue;
            if (CastM(c, bot, WP_REFLECT, "spell reflection"))
                return false;  // off-GCD
        }
        float hp = Hp(bot);
        if (hp < 35.0f && MeleeOn(c, bot, 8.0f) && Cast(c, bot, WP_LASTSTAND, "last stand"))
            return false;
        uint32 shout = Rank(c, W_BATTLESHOUT);
        if (shout && !HasMightBlessing(bot) && !bot->HasAura(shout) && !bot->HasAura(47436) && !bot->HasAura(469) && !bot->HasAura(47440) &&
            Cast(c, bot, W_BATTLESHOUT, "battle shout"))
            return true;
        if (t && bot->GetPower(POWER_RAGE) < 200 && hp > 50.0f)
            Cast(c, bot, W_BLOODRAGE, "bloodrage");
        return false;
    }

    bool ProtTricks(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        // Intervene: a teammate with an enemy melee on it, 8-25 yd away (also blocks the next attack)
        for (Player* a : c.allies)
        {
            if (a == bot || Hp(a) > 80.0f)
                continue;
            Player* m = MeleeOn(c, a, 5.0f);
            float d = Dist(bot, a);
            if (m && m != t && d > 8.0f && d < 25.0f && CastM(c, a, W_INTERVENE, "intervene (peel)"))
                return true;
        }
        // PS_GAGTHROW: Heroic Throw (Gag Order: 3 s silence) into a cast we cannot reach with Shield Bash
        if (ProtBit(c, PS_GAGTHROW) && ProtGagOrder(bot))
            for (Player* e : c.enemies)
            {
                Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
                if (!sp || sp->GetCastTime() < 1000 || sp->GetCastTimeRemaining() < 300 || bot->IsWithinMeleeRange(e) ||
                    DamageImmune(e) || !Los(bot, e))
                    continue;
                if (CastM(c, e, W_HEROIC_THROW, "heroic throw (gag order)"))
                    return true;
            }
        // Disarm vs a weapon class
        for (Player* e : c.enemies)
        {
            if (!IsMeleeP(e) || Controlled(e) || PhysImmune(e) || !bot->IsWithinMeleeRange(e) ||
                e->HasAuraType(SPELL_AURA_MOD_DISARM) || e->HasAura(A_BLADESTORM))
                continue;
            bool weaponDmg = Hp(e) > 20.0f && e->getClass() != CLASS_HUNTER && e->getClass() != CLASS_DRUID;
            if (weaponDmg && BtPvp::DrAllows(e, Rank(c, W_DISARM)) && CastM(c, e, W_DISARM, "disarm"))
                return true;
        }
        // Shockwave: two enemies in front, or the stun when Concussion Blow is down and the target is free
        int front = 0;
        for (Player* e : c.enemies)
            if (Dist(bot, e) < 9.0f && bot->HasInArc(float(M_PI) / 2.0f, e) && !InBreakableCc(e) && !Controlled(e))
                ++front;
        bool concDown = OnCd(bot, Rank(c, WP_CONCUSSION));
        bool shockFree = t && ProtBit(c, PS_SHOCK) && front >= 1 && (concDown || (ProtBit(c, PS_NOEVASION) && Evading(t))) && !Controlled(t);
        bool castStun = t && ProtBit(c, PS_CASTSTUN) && front >= 1 && !Controlled(t) && OnCd(bot, Rank(c, WP_SHIELDBASH)) &&
                        OnCd(bot, Rank(c, W_PUMMEL)) && t->GetCurrentSpell(CURRENT_GENERIC_SPELL) &&
                        t->GetCurrentSpell(CURRENT_GENERIC_SPELL)->GetCastTimeRemaining() > 600;
        // PS_GAPSHOCK: the caster stands in the dead zone in front of us
        bool gapShock = t && ProtBit(c, PS_GAPSHOCK) && !IsMeleeP(t) && !bot->IsWithinMeleeRange(t) && Dist(bot, t) <= 8.5f &&
                        bot->HasInArc(float(M_PI) / 2.0f, t) && Los(bot, t) && !Controlled(t) && !InBreakableCc(t) && !PhysImmune(t);
        if (t && (shockFree || castStun || gapShock || front >= 2 || (concDown && front >= 1 && (killWindow || Hp(bot) < 50.0f || t->GetCurrentSpell(CURRENT_GENERIC_SPELL)))) &&
            !OurCcNear(c, 10.0f) && BtPvp::DrAllows(t, Rank(c, WP_SHOCKWAVE)) && CastM(c, t, WP_SHOCKWAVE, "shockwave"))
            return true;
        // Shield Block vs a melee on us
        if (MeleeOn(c, bot, 5.0f) && Hp(bot) < 80.0f)
            CastM(c, bot, WP_SHIELDBLOCK, "shield block");
        // Intimidating Shout when low with a melee on us
        if (Hp(bot) < 35.0f)
            if (Player* m = MeleeOn(c, bot, 6.0f))
                if (!FearImmune(m) && !PhysImmune(m) && BtPvp::DrAllows(m, Rank(c, W_INTIMIDATE)) &&
                    CastM(c, m, W_INTIMIDATE, "intimidating shout (defensive)"))
                    return true;
        return false;
    }

    bool ProtRotation(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        uint32 rage = bot->GetPower(POWER_RAGE) / 10;
        bool inMelee = bot->IsWithinMeleeRange(t);
        // PS_GAGTHROW: vs a caster the throw waits for a cast (ProtTricks) unless the target is nearly dead
        bool gagHold = ProtBit(c, PS_GAGTHROW) && !IsMeleeP(t) && Hp(t) > 25.0f && ProtGagOrder(bot);
        if (!inMelee && !gagHold && Dist(bot, t) > 8.0f && CastM(c, t, W_HEROIC_THROW, "heroic throw"))
            return true;
        if (Hp(t) < 20.0f && CastM(c, t, W_EXECUTE, "execute"))
            return true;
        if (CastM(c, t, WP_SHIELDSLAM, "shield slam"))
            return true;
        if (CastM(c, t, WP_REVENGE, "revenge"))
            return true;
        // Concussion Blow as a stun on a free target (DR aware) outside the kill window too: control is the job
        if (!Controlled(t) && !PhysImmune(t) && !(ProtBit(c, PS_NOEVASION) && Evading(t)) && BtPvp::DrAllows(t, Rank(c, WP_CONCUSSION)) &&
            CastM(c, t, WP_CONCUSSION, "concussion blow"))
            return true;
        if (CastM(c, t, W_VICTORY, "victory rush"))
            return true;
        int n = 0;
        for (Player* e : c.enemies)
            if (Dist(bot, e) < 8.0f && !InBreakableCc(e))
                ++n;
        if (n >= 2 && !OurCcNear(c, 10.0f) && CastM(c, bot, WP_THUNDER, "thunder clap"))
            return true;
        if (CastM(c, t, WP_DEVASTATE, "devastate"))
            return true;
        if (rage >= 50 && inMelee && !bot->GetCurrentSpell(CURRENT_MELEE_SPELL))
            Cast(c, t, W_HEROIC, "heroic strike (rage dump)");
        (void)killWindow;
        return false;
    }

    MeleeSpec const SPEC_WARRIOR_PROT = {&KIT_PROT, &ProtRotation, &ProtMaintain, &ProtTricks};
}  // namespace BrainImpl
