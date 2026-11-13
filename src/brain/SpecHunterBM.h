/*
 * mod-bot-tactics - PvP brain: Beast Mastery hunter = RANGED role + KIT_HUNTER + the shared hunter layer of
 * SpecHunterMM.h (instants, Steady Shot, aspects, Auto Shot, caster reflexes) + these BM pieces:
 *   Bestial Wrath (pet burst; The Beast Within makes us CC-immune too) with the pet on the target in the kill window or
 *   when we are about to be controlled, Intimidation (pet stun) as an interrupt on a cast / a peel off us / a kill-window
 *   stun. Silencing / Scatter / Chimera / Aimed / Readiness are MM talents: the shared layer's casts of them just fail.
 */

namespace BrainImpl
{
    enum : uint32
    {
        HB_BESTIAL = 19574, HB_INTIMIDATION = 19577
    };

    // mv23 world vs Frost mage: the brain hunters drank no healing potion and used no Gift of the Naaru (the MM layer's
    // Maintain never calls RacialSustain), the old AI 0.4 potions + 0.6 Naaru per round. Upkeep = racials /
    // consumables first (off-GCD), then the aspects.
    bool HunterSustainMaintain(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        Player* bot = c.bot;
        bool attacked = onMe != nullptr;
        for (Player* e : c.enemies)
            if (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID())
                attacked = true;
        RacialSustain(c, attacked);
        return HunterAspects(c, tgt, onMe, mana);
    }

    bool HunterBmPetOn(Player* bot, Unit* t, float range)
    {
        Pet* pet = bot->GetPet();
        return pet && pet->IsAlive() && t && pet->GetDistance(t) < range && !pet->HasUnitState(UNIT_STATE_CONTROLLED);
    }

    bool HunterBmRotation(Ctx& c, Unit* t, float mana, bool moving)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        Player* tp = t->ToPlayer();
        // Intimidation (off-GCD pet stun): a cast on the target we can stop, a melee beating on us, or the kill window
        if (tp && HunterBmPetOn(bot, t, 6.0f) && !Controlled(t) && !PhysImmune(t) && BtPvp::DrAllows(t, Rank(c, HB_INTIMIDATION)))
        {
            Spell* sp = t->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            if (!sp)
                sp = t->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
            bool stopCast = sp && (sp->GetSpellInfo()->IsChanneled() || sp->GetCastTimeRemaining() > 400);
            bool peel = IsMeleeP(tp) && Dist(bot, t) < 8.0f && Hp(bot) < 70.0f;
            bool kill = Hp(t) < 35.0f;
            if ((stopCast || peel || kill) && Cast(c, bot, HB_INTIMIDATION, stopCast ? "intimidation (interrupt)" :
                                                   (peel ? "intimidation (peel)" : "intimidation (kill window)"), true))
                return false;  // off-GCD
        }
        // Bestial Wrath (off-GCD): pet on the target and the target in reach of a kill, or a big fight start
        if (HunterBmPetOn(bot, t, 8.0f) && (Hp(t) < 60.0f || (Hp(t) > 90.0f && Hp(bot) > 80.0f)))
            Cast(c, bot, HB_BESTIAL, "bestial wrath", true);
        return HunterInstants(c, t, mana, moving);
    }

    // reflexes: the shared caster reflexes, plus Bestial Wrath as a pre-CC shield (The Beast Within) when a CC cast is
    // coming at us
    bool HunterBmReflex(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        Player* bot = c.bot;
        for (Player* e : c.enemies)
        {
            Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            if (sp && sp->m_targets.GetUnitTarget() == bot && BtPvp::IsCcSpell(sp->GetSpellInfo()) &&
                sp->GetCastTimeRemaining() < 600 && bot->GetPet() && bot->GetPet()->IsAlive() &&
                Cast(c, bot, HB_BESTIAL, "bestial wrath (cc immunity)", true))
                return false;  // off-GCD
        }
        return HunterReflex(c, tgt, onMe, mana);
    }

    RangedSpec const SPEC_HUNTER_BM = {&KIT_HUNTER, &HunterBmRotation, &HunterSteady, &HunterSustainMaintain, &AutoShot,
                                       &HunterBmReflex};
}  // namespace BrainImpl
