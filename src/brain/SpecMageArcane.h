/*
 * mod-bot-tactics - PvP brain: Arcane mage = RANGED role + the mage layer (SpecMageFrost.h) + this rotation.
 * Slow on a free melee, Arcane Blast while it can finish (stacks dropped by Missile Barrage / Arcane Barrage when
 * mana runs short), Arcane Barrage / Fire Blast / Ice Lance on the move, Arcane Power + Presence of Mind burst
 * (PoM = an instant Polymorph when a reset is needed). Frostbolt is the fake cast.
 */

namespace BrainImpl
{
    Kit MakeMageArcaneKit()
    {
        Kit k = MakeMageKit();
        return k;
    }
    Kit const KIT_MAGE_ARCANE = MakeMageArcaneKit();

    MageFlavor const FLAVOR_ARCANE = {SPELL_SCHOOL_MASK_ARCANE, M_FROSTBOLT, M_MAGEARMOR, M_MAGEARMOR};

    bool ArcaneMaintain(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        if (MageReflexes(c, tgt, onMe, mana, FLAVOR_ARCANE))
            return true;
        Player* bot = c.bot;
        // Slow every free enemy melee in reach (a cheap instant: the kite then wins)
        for (Player* e : c.enemies)
            if (IsMeleeP(e) && !Slowed(e) && !Controlled(e) && !InBreakableCc(e) && Dist(bot, e) < 30.0f &&
                !e->HasAura(A_HOF) && Cast(c, e, M_SLOW, "slow melee"))
                return true;
        return false;
    }

    bool ArcaneRotation(Ctx& c, Unit* t, float mana, bool moving)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        float th = Hp(t);
        if (th < 15.0f && Cast(c, t, M_FIREBLAST, "fire blast (execute)"))
            return true;
        if (MageFrozen(c, t) && Cast(c, t, M_ICELANCE, "ice lance (frozen)"))
            return true;
        uint8 stacks = 0;
        if (Aura* a = bot->GetAura(MA_AB_STACK))
            stacks = a->GetStackAmount();
        if (!moving)
        {
            // Missile Barrage: fast Arcane Missiles (a channel: only when nothing reaches us during it)
            if (bot->HasAura(MA_BARRAGE) && MageCastOk(c, 2600) && !MageToRange(c, t, M_AMISSILES) &&
                Cast(c, t, M_AMISSILES, "arcane missiles (barrage)"))
                return true;
            uint32 ms = CastMsOf(c, M_ABLAST);
            if (MageCastOk(c, ms) && (stacks < 3 || mana > 40.0f))
            {
                if (MageRangedBait(c, t, ms, FLAVOR_ARCANE.baitSpell))
                    return true;
                if (MageToRange(c, t, M_ABLAST))
                    return true;
                if (Cast(c, t, M_ABLAST, "arcane blast"))
                    return true;
                // Arcane locked out: Frostbolt / Fireball until it is back
                if (Ready(c, Rank(c, M_ABLAST)) && (Cast(c, t, M_FROSTBOLT, "frostbolt (arcane locked)") || Cast(c, t, M_FIREBALL, "fireball (arcane locked)")))
                    return true;
            }
            else if (!MageCastOk(c, ms) && MageBait(c, t, FLAVOR_ARCANE.baitSpell))
                return true;
        }
        if (Cast(c, t, M_ABARRAGE, moving ? "arcane barrage (moving)" : "arcane barrage"))
            return true;
        Player* tp = t->ToPlayer();
        if (tp && IsMeleeP(tp) && Dist(bot, t) <= 9.0f && !Slowed(t) && Cast(c, t, M_CONE, "cone of cold"))
            return true;
        if (Cast(c, t, M_FIREBLAST, moving ? "fire blast (moving)" : "fire blast"))
            return true;
        if (mana > 35.0f && Cast(c, t, M_ICELANCE, moving ? "ice lance (moving)" : "ice lance"))
            return true;
        return false;
    }

    RangedSpec const SPEC_MAGE_ARCANE = {&KIT_MAGE_ARCANE, &ArcaneRotation, nullptr, &ArcaneMaintain, &MageWand, &MageKick};
}  // namespace BrainImpl
