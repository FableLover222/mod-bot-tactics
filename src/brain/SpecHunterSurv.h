/*
 * mod-bot-tactics - PvP brain: Survival hunter = RANGED role + KIT_HUNTER + the shared hunter layer of SpecHunterMM.h
 * (instants, Steady Shot, aspects, Auto Shot, caster reflexes) + these Survival pieces:
 *   Explosive Shot on cooldown and on every Lock and Load proc, Black Arrow (not on a target in our breakable CC),
 *   Wyvern Sting as a peel on a melee beating on us (sleep -> walk out; damage breaks it, the role layer skips a target
 *   in our breakable CC) and on an enemy healer in the kill window.
 */

namespace BrainImpl
{
    enum : uint32
    {
        HS_EXPLOSIVE = 53301, HS_BLACKARROW = 3674, HS_WYVERN = 19386, HS_LNL = 56453
    };

    bool HunterSurvRotation(Ctx& c, Unit* t, float mana, bool moving)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        // Wyvern Sting: the enemy healer while our kill target is low, or a melee on us when we are hurt (peel)
        for (Player* e : c.enemies)
        {
            if (InBreakableCc(e) || Controlled(e) || Dist(bot, e) > 35.0f || !BtPvp::DrAllows(e, Rank(c, HS_WYVERN)))
                continue;
            bool healer = e != t && IsHealerP(e) && Hp(t) < 40.0f;
            bool peel = IsMeleeP(e) && Dist(bot, e) < 8.0f && Hp(bot) < 60.0f && Hp(e) > 30.0f;
            if ((healer || peel) && Cast(c, e, HS_WYVERN, healer ? "wyvern sting (healer)" : "wyvern sting (peel)"))
                return true;
        }
        float th = Hp(t);
        if (th < 20.0f && Cast(c, t, H_KILL, moving ? "kill shot (moving)" : "kill shot"))
            return true;
        // Lock and Load: free Explosive Shots, no cooldown
        if (bot->HasAura(HS_LNL) && Cast(c, t, HS_EXPLOSIVE, "explosive shot (lock and load)"))
            return true;
        if (Cast(c, t, HS_EXPLOSIVE, moving ? "explosive shot (moving)" : "explosive shot"))
            return true;
        if (!t->HasAura(Rank(c, HS_BLACKARROW), bot->GetGUID()) && Cast(c, t, HS_BLACKARROW, "black arrow"))
            return true;
        return HunterInstants(c, t, mana, moving);
    }

    RangedSpec const SPEC_HUNTER_SURV = {&KIT_HUNTER, &HunterSurvRotation, &HunterSteady, &HunterSustainMaintain, &AutoShot,
                                         &HunterReflex};
}  // namespace BrainImpl
