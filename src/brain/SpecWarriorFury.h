/*
 * mod-bot-tactics - PvP brain: Fury warrior = MELEE role + KIT_FURY + this rotation.
 * Berserker stance home (Charge / Overpower dance through CastM, back after 3 s), Bloodthirst on cooldown, Whirlwind,
 * instant Slam on Bloodsurge, Execute < 20%, Victory Rush, Heroic Strike as rage dump; Heroic Fury off roots / snares
 * (it also resets Intercept), Death Wish / Recklessness as burst, Disarm vs a weapon class, Intimidating Shout /
 * Piercing Howl via the kit, Berserker Rage pre-fear and as rage.
 */

namespace BrainImpl
{
    enum : uint32
    {
        WF_BLOODTHIRST = 23881, WF_WHIRLWIND = 1680, WF_DEATHWISH = 12292, WF_HEROICFURY = 60970, WF_BLOODSURGE = 46916
    };

    Kit MakeFuryKit()
    {
        Kit k;
        k.interrupt[0] = W_PUMMEL;
        k.ccHealer[0] = W_INTIMIDATE;
        k.ccShort = W_INTIMIDATE;
        k.slowMelee = W_HAMSTRING;
        k.slowAoe = W_HOWL;
        // Intercept only: Fury has no Juggernaut, so Charge is out-of-combat only (FuryMaintain opens with it). As an
        // in-combat gap closer it swapped to battle stance, failed, and swapped back 3 s later (rage clamp, no Intercept
        // meanwhile): mv1 Fury vs Frost mage sparring 12-20, ~2k damage in the lost rounds.
        k.gapCloser[0] = W_INTERCEPT;
        k.defMinor = W_ENRAGED_REGEN;
        k.antiFear = W_BERSERKER;
        k.burst[0] = WF_DEATHWISH;
        k.burst[1] = W_RECKLESS;
        k.immunityBreak = W_SHATTER;
        k.disarm = W_DISARM;
        return k;
    }
    Kit const KIT_FURY = MakeFuryKit();

    bool FuryMaintain(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        // opener: Charge while still out of combat (it needs battle stance; the 3 s rule below swaps back)
        if (t && !bot->IsInCombat() && Dist(bot, t) > 8.0f && Dist(bot, t) < 25.0f && CastM(c, t, W_CHARGE, "charge (opener)"))
            return true;
        uint32 form = bot->GetShapeshiftForm();
        // home stance: berserker (from none / defensive at once, from battle 3 s after the last stance swap)
        if (form != FORM_BERSERKERSTANCE && c.now - c.s->lastStanceMs > (form == FORM_BATTLESTANCE ? uint32(Pm(c, PRM_FURY_ZERKER_BACK_MS)) : 1200u) &&
            !StanceHeld(c) &&
            bot->GetPower(POWER_RAGE) <= uint32(Pm(c, PRM_FURY_ZERKER_RAGE) * 10.0f) && bot->HasSpell(W_ZERKER) && bot->CastSpell(bot, W_ZERKER, false) == SPELL_CAST_OK)
        {
            c.s->lastStanceMs = c.now;
            Act(c, "berserker stance");
        }
        uint32 shout = Rank(c, W_BATTLESHOUT);
        if (shout && !HasMightBlessing(bot) && !bot->HasAura(shout) && !bot->HasAura(47436) && !bot->HasAura(469) && !bot->HasAura(47440) &&
            Cast(c, bot, W_BATTLESHOUT, "battle shout"))
            return true;
        if (t && bot->GetPower(POWER_RAGE) < uint32(Pm(c, PRM_FURY_BLOODRAGE_RAGE) * 10.0f) && Hp(bot) > Pm(c, PRM_FURY_BLOODRAGE_HP))
        {
            Cast(c, bot, W_BLOODRAGE, "bloodrage");
            // Berserker Rage for rage when no fear class is around to save it for
            bool fearer = false;
            for (Player* e : c.enemies)
                if (e->getClass() == CLASS_PRIEST || e->getClass() == CLASS_WARLOCK || e->getClass() == CLASS_WARRIOR)
                    fearer = true;
            if (!fearer)
                Cast(c, bot, W_BERSERKER, "berserker rage (rage)");
        }
        // Heroic Fury off a root / snare while the target is out of reach (it also resets Intercept)
        if (t && Slowed(bot) && !bot->IsWithinMeleeRange(t) && Dist(bot, t) > 6.0f && Cast(c, bot, WF_HEROICFURY, "heroic fury"))
            return false;  // off-GCD
        return false;
    }

    bool FuryTricks(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        // ml9: Retaliation counters attacks from the front only - no swing from the front, walk behind (ml8 Fury vs Arms
        // sparring 14-18: ~7 attacks into each 12 s Retaliation from the front; Sub / Feral already step behind it)
        if (t && t->HasAura(W_RETALIATION) && !t->isInBack(bot) && Dist(bot, t) < 8.0f && !Controlled(t))
        {
            if (bot->GetVictim())
                bot->AttackStop();
            if (!Rooted(bot))
            {
                float o = t->GetOrientation() + float(M_PI);
                MoveTo(c, t->GetPositionX() + std::cos(o) * 1.5f, t->GetPositionY() + std::sin(o) * 1.5f, t->GetPositionZ(),
                       "behind (retaliation)");
            }
            return true;
        }
        for (Player* e : c.enemies)
        {
            if (!IsMeleeP(e) || Controlled(e) || PhysImmune(e) || !bot->IsWithinMeleeRange(e) ||
                e->HasAuraType(SPELL_AURA_MOD_DISARM) || e->HasAura(A_BLADESTORM))
                continue;
            bool weaponDmg = e == t && Hp(e) > Pm(c, PRM_FURY_DISARM_TGT_HP) && e->getClass() != CLASS_HUNTER && e->getClass() != CLASS_DRUID;
            if ((weaponDmg || Hp(bot) < Pm(c, PRM_FURY_DISARM_SELF_HP)) && BtPvp::DrAllows(e, Rank(c, W_DISARM)) && CastM(c, e, W_DISARM, "disarm"))
                return true;
        }
        if (Hp(bot) < Pm(c, PRM_FURY_INTIM_HP))
            if (Player* m = MeleeOn(c, bot, 6.0f))
                if (!FearImmune(m) && !PhysImmune(m) && BtPvp::DrAllows(m, Rank(c, W_INTIMIDATE)) &&
                    CastM(c, m, W_INTIMIDATE, "intimidating shout (defensive)"))
                    return true;
        (void)killWindow;
        return false;
    }

    bool FuryRotation(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        uint32 rage = bot->GetPower(POWER_RAGE) / 10;
        if (!bot->IsWithinMeleeRange(t) && Dist(bot, t) > Pm(c, PRM_FURY_THROW_MIN_YD) && CastM(c, t, W_HEROIC_THROW, "heroic throw"))
            return true;
        if (Hp(t) < Pm(c, PRM_FURY_EXECUTE_HP) && CastM(c, t, W_EXECUTE, "execute"))
            return true;
        if (CastM(c, t, WF_BLOODTHIRST, "bloodthirst"))
            return true;
        if (bot->HasAura(WF_BLOODSURGE) && CastM(c, t, W_SLAM, "slam (bloodsurge)"))
            return true;
        if (bot->IsWithinMeleeRange(t) && !OurCcNear(c, 9.0f) && CastM(c, bot, WF_WHIRLWIND, "whirlwind"))
            return true;
        if (CastM(c, t, W_VICTORY, "victory rush"))
            return true;
        if (rage >= uint32(Pm(c, PRM_FURY_HS_RAGE)) && bot->IsWithinMeleeRange(t) && !bot->GetCurrentSpell(CURRENT_MELEE_SPELL))
            Cast(c, t, W_HEROIC, "heroic strike (rage dump)");
        (void)killWindow;
        return false;
    }

    MeleeSpec const SPEC_WARRIOR_FURY = {&KIT_FURY, &FuryRotation, &FuryMaintain, &FuryTricks};
}  // namespace BrainImpl
