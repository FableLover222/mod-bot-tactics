/*
 * mod-bot-tactics - PvP brain: Marksmanship hunter = RANGED role + KIT_HUNTER + this rotation.
 */

namespace BrainImpl
{
    // Hunter instant shots (all usable on the move: Cast() turns to a target behind us for one tick). Shared by the
    // kiting state and the standing rotation. Returns true when one went out.
    bool HunterInstants(Ctx& c, Unit* t, float mana, bool kiting)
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

    bool HunterSteady(Ctx& c, Unit* t) { return Cast(c, t, H_STEADY, "steady shot"); }

    // Aspects: Viper while low (earlier when there is nothing to shoot, e.g. a bubbled healer), Dragonhawk back at
    // 50% (or at 25% for a kill target in execute range).
    bool HunterAspects(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        Player* bot = c.bot;
        uint32 dh = Rank(c, H_DRAGONHAWK);
        uint32 vip = Rank(c, H_VIPER);
        bool killWin = tgt && Hp(tgt) < 35.0f;
        bool wantViper = vip && (mana < 12.0f || (!tgt && mana < 45.0f)) && !killWin;
        if (wantViper && !onMe && !bot->HasAura(vip) && Cast(c, bot, H_VIPER, "aspect of the viper"))
            return true;
        if (dh && !bot->HasAura(dh) && !wantViper && (mana > 50.0f || !bot->HasAura(vip) || (killWin && mana > 25.0f)) &&
            Cast(c, bot, H_DRAGONHAWK, "aspect of the dragonhawk"))
            return true;
        return false;
    }

    RangedSpec const SPEC_HUNTER_MM = {&KIT_HUNTER, &HunterInstants, &HunterSteady, &HunterAspects, &AutoShot};
}  // namespace BrainImpl
