/*
 * mod-bot-tactics - PvP brain: Arms warrior = MELEE role + KIT_ARMS + this rotation.
 * Mortal Strike on cooldown at the highest known rank (playerbots casts it ~1.5/min, half rank 1), Overpower on
 * every proc, Rend kept up (Taste for Blood), Execute < 20%, Heroic Strike as rage dump, Sweeping Strikes with two
 * enemies in reach, Disarm vs a bursting / healer-training melee, Bloodrage for rage.
 */

namespace BrainImpl
{
    bool ArmsMaintain(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        // a stance is always needed (prep may leave us in none / defensive): battle
        uint32 form = bot->GetShapeshiftForm();
        if (form != FORM_BATTLESTANCE && form != FORM_BERSERKERSTANCE && c.now - c.s->lastStanceMs > 1200 &&
            bot->HasSpell(W_BATTLE) && bot->CastSpell(bot, W_BATTLE, false) == SPELL_CAST_OK)
        {
            c.s->lastStanceMs = c.now;
            Act(c, "battle stance");
        }
        // back to battle stance (Overpower / Charge) a while after a berserker-only spell
        if (form == FORM_BERSERKERSTANCE && c.now - c.s->lastStanceMs > 3000 && bot->GetPower(POWER_RAGE) <= 250 &&
            bot->CastSpell(bot, W_BATTLE, false) == SPELL_CAST_OK)
        {
            c.s->lastStanceMs = c.now;
            Act(c, "battle stance (back)");
        }
        uint32 shout = Rank(c, W_BATTLESHOUT);
        if (shout && !HasMightBlessing(bot) && !bot->HasAura(shout) && !bot->HasAura(47436) && !bot->HasAura(469) && !bot->HasAura(47440) &&
            Cast(c, bot, W_BATTLESHOUT, "battle shout"))
            return true;
        if (t && bot->GetPower(POWER_RAGE) < 200 && Hp(bot) > 50.0f && Cast(c, bot, W_BLOODRAGE, "bloodrage"))
            return false;  // off-GCD
        return false;
    }

    bool ArmsTricks(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        // Disarm an enemy melee that is bursting or training our healer (not a DK / Ret in an immunity)
        for (Player* e : c.enemies)
        {
            if (!IsMeleeP(e) || Controlled(e) || PhysImmune(e) || !bot->IsWithinMeleeRange(e) ||
                e->HasAuraType(SPELL_AURA_MOD_DISARM) || e->HasAura(A_BLADESTORM))
                continue;
            bool burst = e->HasAura(1719) || e->HasAura(R_AVENGING) || e->HasAura(51271) || e->HasAura(12292) ||
                         e->HasAura(13750) || e->HasAura(49016);
            bool onHealer = c.healer && c.healer != bot && Dist(e, c.healer) <= 5.0f && Hp(c.healer) < 60.0f;
            // v108: also our own target whenever it has its weapon (v106 duel mirror: the old Arms disarmed us once per
            // duel, we disarmed it 0.47 times - 10 s of no weapon damage on our side only)
            bool weaponDmg = e == t && Hp(e) > 20.0f && e->getClass() != CLASS_HUNTER;
            if ((burst || onHealer || weaponDmg || Hp(bot) < 40.0f) && BtPvp::DrAllows(e, Rank(c, W_DISARM)) &&
                CastM(c, e, W_DISARM, "disarm"))
                return true;
        }
        // Retaliation when a melee beats on us below 70% (battle stance; v108: was 50%, the old Arms casts it every duel);
        // v110: at once vs a melee in contact (a 1v1 warrior fight lasts ~25 s: below 70% it came too late, 0.5 per
        // fight vs the old Arms 1.0)
        if ((Hp(bot) < 70.0f || c.enemies.size() == 1) && MeleeOn(c, bot, 5.0f) && CastM(c, bot, W_RETALIATION, "retaliation"))
            return true;
        // v108: Intimidating Shout as a defensive when low and a melee is on us (time for Enraged Regeneration / a
        // potion): the rotation does not hit a target in our breakable CC
        if (Hp(bot) < 35.0f)
            if (Player* m = MeleeOn(c, bot, 6.0f))
                if (!FearImmune(m) && !PhysImmune(m) && BtPvp::DrAllows(m, Rank(c, W_INTIMIDATE)) && CastM(c, m, W_INTIMIDATE, "intimidating shout (defensive)"))
                    return true;
        // Sweeping Strikes with two enemies in reach (off-GCD)
        int n = 0;
        for (Player* e : c.enemies)
            if (bot->IsWithinMeleeRange(e) && !InBreakableCc(e))
                ++n;
        if (n >= 2 && !OurCcNear(c, 8.0f))
            CastM(c, bot, W_SWEEPING, "sweeping strikes");
        return false;
    }

    bool ArmsRotation(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        uint32 rage = bot->GetPower(POWER_RAGE) / 10;
        // kiting target out of reach: Heroic Throw (30 yd, 1 min cd; the Prot brain has it, Arms never threw)
        if (!bot->IsWithinMeleeRange(t) && Dist(bot, t) > 8.0f && CastM(c, t, W_HEROIC_THROW, "heroic throw"))
            return true;
        if (Hp(t) < 20.0f && CastM(c, t, W_EXECUTE, "execute"))
            return true;
        if (CastM(c, t, W_MORTAL, "mortal strike"))
            return true;
        if (CastM(c, t, W_OVERPOWER, "overpower"))
            return true;
        uint32 rend = Rank(c, W_REND);
        if (rend && !t->HasAura(rend, bot->GetGUID()) && !PhysImmune(t) && Hp(t) > 25.0f && CastM(c, t, W_REND, "rend"))
            return true;
        // Slam only with an instant proc (Bloodsurge-like aura 46916); Victory Rush when it lights up
        if (bot->HasAura(46916) && CastM(c, t, W_SLAM, "slam (instant)"))
            return true;
        if (CastM(c, t, W_VICTORY, "victory rush"))
            return true;
        // Heroic Strike: next-swing rage dump (off-GCD), keep rage for Mortal Strike / Pummel
        if (rage >= 40 && bot->IsWithinMeleeRange(t) && !bot->GetCurrentSpell(CURRENT_MELEE_SPELL))
            Cast(c, t, W_HEROIC, "heroic strike (rage dump)");
        return false;
    }

    MeleeSpec const SPEC_WARRIOR_ARMS = {&KIT_ARMS, &ArmsRotation, &ArmsMaintain, &ArmsTricks};
}  // namespace BrainImpl
