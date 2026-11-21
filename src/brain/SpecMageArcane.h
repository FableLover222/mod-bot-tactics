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
        k.interrupt[0] = 0;  // Counterspell goes out from AfKick (SpecMageFire.h; the spec reflex, same place in the tick)
        return k;
    }
    Kit const KIT_MAGE_ARCANE = MakeMageArcaneKit();

    MageFlavor const FLAVOR_ARCANE = {SPELL_SCHOOL_MASK_ARCANE, M_FROSTBOLT, M_MAGEARMOR, M_MAGEARMOR};

    bool ArcaneRotation(Ctx& c, Unit* t, float mana, bool moving);

    // mage.af (SpecMageFire.h): AF_MANA, AF_STAND, AF_DISPEL here; AF_KICK is the spec reflex AfKick
    bool ArcaneMaintain(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        Player* bot = c.bot;
        AfManaShield(c, mana);
        if (AfHoldCast(c, SPELL_SCHOOL_MASK_ARCANE))
            return true;
        if (MageReflexes(c, tgt, onMe, mana, FLAVOR_ARCANE))
            return true;
        // Slow every free enemy melee in reach (a cheap instant: the kite then wins)
        // (AF_DISPEL: at most every 8 s - Hand of Freedom, a powershift or Cleanse takes it off at once: 5.3 Slows per
        // duel vs Ret, 1.9 vs Feral)
        bool const slowOk = !AfOn(c, AF_DISPEL) || c.now - AfOf(c).slowMs > 8000;
        if (slowOk)
            for (Player* e : c.enemies)
                if (IsMeleeP(e) && !Slowed(e) && !Controlled(e) && !InBreakableCc(e) && Dist(bot, e) < 30.0f &&
                    !e->HasAura(A_HOF) && Cast(c, e, M_SLOW, "slow melee"))
                {
                    AfOf(c).slowMs = c.now;
                    return true;
                }
        // AF_STAND: Arcane Blasts under the melee (Scorch is the bait: a Fire lock costs Arcane only Fire Blast)
        return AfStand(c, tgt, onMe, mana, Rank(c, M_SCORCH) ? uint32(M_SCORCH) : uint32(M_FROSTBOLT),
                       CastMsOf(c, M_ABLAST), &ArcaneRotation);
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
        // Presence of Mind (off the GCD): the next Arcane Blast goes out instant - in Arcane Power, in the kill window or
        // on the move vs a hurt target (audit 2026-11-17: the header promised it, the brain never cast it - 0 PoM in 768
        // Arcane bot-matches, the old AI 0.2 per fight)
        uint32 pom = Rank(c, M_POM);
        if (pom && Pm(c, PRM_ARCANE_POM) >= 0.5f &&!bot->HasAura(pom) && Ready(c, pom) && Dist(bot, t) <= 30.0f && Los(bot, t) &&
            (bot->HasAura(Rank(c, M_APOWER)) || th < 40.0f || (moving && th < 60.0f)))
            Cast(c, bot, M_POM, "presence of mind", true);
        if (pom && bot->HasAura(pom))
        {
            if (MageToRange(c, t, M_ABLAST))
                return true;
            if (Cast(c, t, M_ABLAST, "arcane blast (presence of mind)"))
                return true;
        }
        if (!moving)
        {
            // Missile Barrage: fast Arcane Missiles (a channel: only when nothing reaches us during it)
            if (bot->HasAura(MA_BARRAGE) && MageCastOk(c, 2600) && !MageToRange(c, t, M_AMISSILES) &&
                Cast(c, t, M_AMISSILES, "arcane missiles (barrage)"))
                return true;
            uint32 ms = CastMsOf(c, M_ABLAST);
            // (g_afStand: AF_STAND decided the cast under the melee - SpecMageFire.h AfStand)
            bool const stand = g_afStand;
            if ((stand || MageCastOk(c, ms)) && (stacks < 3 || mana > 40.0f))
            {
                if (!stand && MageRangedBait(c, t, ms, FLAVOR_ARCANE.baitSpell))
                    return true;
                if (MageToRange(c, t, M_ABLAST))
                    return true;
                if (Cast(c, t, M_ABLAST, "arcane blast"))
                    return true;
                // Arcane locked out: Frostbolt / Fireball until it is back
                if (Ready(c, Rank(c, M_ABLAST)) && (Cast(c, t, M_FROSTBOLT, "frostbolt (arcane locked)") || Cast(c, t, M_FIREBALL, "fireball (arcane locked)")))
                    return true;
            }
            else if (!stand && !MageCastOk(c, ms) && MageBait(c, t, FLAVOR_ARCANE.baitSpell))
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

    RangedSpec const SPEC_MAGE_ARCANE = {&KIT_MAGE_ARCANE, &ArcaneRotation, nullptr, &ArcaneMaintain, &MageWand, &AfKick};
}  // namespace BrainImpl
