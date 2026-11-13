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
        return k;
    }
    Kit const KIT_MAGE_FIRE = MakeMageFireKit();

    MageFlavor const FLAVOR_FIRE = {SPELL_SCHOOL_MASK_FIRE, M_FROSTBOLT, M_MOLTEN, M_MOLTEN};

    bool FireMaintain(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        if (MageReflexes(c, tgt, onMe, mana, FLAVOR_FIRE))
            return true;
        Player* bot = c.bot;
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
        return false;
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
        if (!fireWard && lb && !t->HasAura(lb, bot->GetGUID()) && Cast(c, t, M_LIVINGBOMB, moving ? "living bomb (moving)" : "living bomb"))
            return true;
        if (MageFrozen(c, t) && Cast(c, t, M_ICELANCE, "ice lance (frozen)"))
            return true;
        // Fire Blast on cooldown: an instant hit that also rolls Hot Streak (casters11: Fire stood in 3.8 s Fireballs
        // and used Fire Blast only on the move - 9 Fireballs in 76 s vs a Shadow priest)
        if (!fireWard && mana > 25.0f && Cast(c, t, M_FIREBLAST, "fire blast"))
            return true;
        if (!moving)
        {
            uint32 ms = CastMsOf(c, M_FIREBALL);
            if (MageCastOk(c, ms))
            {
                if (MageRangedBait(c, t, ms, FLAVOR_FIRE.baitSpell))
                    return true;
                if (MageToRange(c, t, M_FIREBALL))
                    return true;
                // a Fire Ward up on the target eats Fireballs: Frostbolt through it
                uint32 main = HasWard(t, 543) ? M_FROSTBOLT : (Rank(c, M_FFB) && MageFrozen(c, t) ? M_FFB : M_FIREBALL);
                if (Cast(c, t, main, "fireball"))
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

    RangedSpec const SPEC_MAGE_FIRE = {&KIT_MAGE_FIRE, &FireRotation, nullptr, &FireMaintain, &MageWand, &MageKick};
}  // namespace BrainImpl
