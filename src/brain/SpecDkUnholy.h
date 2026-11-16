/*
 * mod-bot-tactics - PvP brain: Unholy death knight = MELEE role + KIT_UNHOLY + this rotation.
 * Diseases (Icy Touch at range, Plague Strike), Scourge Strike, Blood Strike, Death Coil as runic power dump (and
 * self heal under Lichborne), Bone Shield / Horn of Winter upkeep, ghoul on the target with Gnaw on enemy casts and
 * the enemy healer in the kill window, Death Pact when low, Empower Rune Weapon when dry in the kill window.
 */

namespace BrainImpl
{
    bool UnholyMaintain(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        // a presence is always up (prep sets one); none = Blood (+15% damage, the old AI's choice too)
        if (!bot->HasAura(D_UNHOLY_PRES) && !bot->HasAura(48266) && !bot->HasAura(48263) && Cast(c, bot, 48266, "blood presence"))
            return true;
        uint32 bone = Rank(c, D_BONESHIELD);
        if (bone && !bot->HasAura(bone) && Cast(c, bot, D_BONESHIELD, "bone shield"))
            return true;
        uint32 horn = Rank(c, D_HORN);
        if (horn && !bot->HasAura(horn) && Cast(c, bot, D_HORN, "horn of winter"))
            return true;
        Pet* pet = bot->GetPet();
        if ((!pet || !pet->IsAlive()) && t && Dist(bot, t) > Pm(c, PRM_UDK_RAISEDEAD_YD) && Cast(c, bot, D_RAISEDEAD, "raise dead"))
            return true;
        return false;
    }

    // Ghoul: Gnaw (stun) an enemy cast in reach of the ghoul, or the enemy healer / kill target in the kill window.
    bool GhoulGnaw(Ctx& c, Player* t, bool killWindow)
    {
        Pet* pet = c.bot->GetPet();
        if (!pet || !pet->IsAlive() || !pet->HasSpell(D_GNAW) || pet->HasSpellCooldown(D_GNAW) || Controlled(pet))
            return false;
        Unit* best = nullptr;
        for (Player* e : c.enemies)
        {
            if (Controlled(e) || InBreakableCc(e) || e->HasAura(D_IBF) || pet->GetDistance(e) > 5.0f)
                continue;
            bool casting = e->GetCurrentSpell(CURRENT_GENERIC_SPELL) || e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
            if ((casting && IsHealerP(e)) || (killWindow && (e == t || IsHealerP(e))))
                best = e;
        }
        if (best && BtPvp::DrAllows(best, D_GNAW) && pet->CastSpell(best, D_GNAW, false) == SPELL_CAST_OK)
        {
            Act(c, "ghoul gnaw");
            return false;  // pet ability: not our GCD
        }
        // Claw on the ghoul's victim (autocast is off for bot pets: the ghoul did half the old AI's damage)
        if (Unit* v = pet->GetVictim())
            if (pet->HasSpell(47468) && !pet->HasSpellCooldown(47468) && pet->IsWithinMeleeRange(v) && !InBreakableCc(v) &&
                pet->GetPower(POWER_ENERGY) >= 40)
                pet->CastSpell(v, 47468, false);
        return false;
    }

    bool UnholyTricks(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        GhoulGnaw(c, t, killWindow);
        Pet* pet = bot->GetPet();
        if (Hp(bot) < Pm(c, PRM_UDK_DEATHPACT_HP) && pet && pet->IsAlive() && Cast(c, bot, D_DEATHPACT, "death pact"))
            return true;
        // Lichborne + Death Coil self heal when low (the old AI does it), Ghoul Frenzy on the ghoul
        if (Hp(bot) < Pm(c, PRM_UDK_LICHBORNE_HP) && !bot->HasAura(D_LICHBORNE) && bot->GetPower(POWER_RUNIC_POWER) >= uint32(Pm(c, PRM_UDK_LICHBORNE_RP) * 10.0f) &&
            Cast(c, bot, D_LICHBORNE, "lichborne (self heal)"))
            return false;  // off-GCD
        if (bot->HasAura(D_LICHBORNE) && Hp(bot) < Pm(c, PRM_UDK_COIL_SELF_HP) && Cast(c, bot, D_COIL, "death coil self (lichborne)"))
            return true;
        if (pet && pet->IsAlive() && !pet->HasAura(63560) && pet->GetVictim() && Cast(c, pet, 63560, "ghoul frenzy"))
            return true;
        // dk.exp bit 2: Summon Gargoyle as the opener once we stand on the target (it needs ~5 s to arrive and hits for
        // 30 s); the kill window (target < 45%) came too late for it in most 25-30 s duels
        if ((uint32(Pm(c, PRM_DK_EXP)) & 2u) && t && bot->IsWithinMeleeRange(t) && !DamageImmune(t) && !InBreakableCc(t) &&
            Hp(t) < 97.0f && Cast(c, t, D_GARGOYLE, "summon gargoyle (opener)"))
            return true;
        if (killWindow && t && Dist(bot, t) < 6.0f && Casting(bot) == false)
        {
            bool runesDry = true;
            for (uint8 i = 0; i < MAX_RUNES; ++i)
                if (bot->GetRuneCooldown(i) == 0)
                    runesDry = false;
            if (runesDry && Cast(c, bot, D_ERW, "empower rune weapon"))
                return false;  // off-GCD
        }
        return false;
    }

    bool UnholyRotation(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        bool ff = t->HasAura(D_FROST_FEVER, bot->GetGUID());
        bool bp = t->HasAura(D_BLOOD_PLAGUE, bot->GetGUID());
        uint32 rp = bot->GetPower(POWER_RUNIC_POWER) / 10;
        // Death Coil when runic power caps / the target is out of reach
        if ((rp >= uint32(Pm(c, PRM_UDK_COIL_CAP_RP)) || (rp >= uint32(Pm(c, PRM_UDK_COIL_RANGE_RP)) && !bot->IsWithinMeleeRange(t))) && Cast(c, t, D_COIL, "death coil"))
            return true;
        if (!ff && Cast(c, t, D_ICY, "icy touch"))
            return true;
        if (!bp && Cast(c, t, D_PLAGUE, "plague strike"))
            return true;
        // Death Strike (same Frost + Unholy runes as Scourge Strike) heals 5% per disease when hurt - the Blood DK's
        // sustain (#1 in ladder 2); Unholy had none outside Lichborne. Brain mirror, 32 duels per arm, sides swapped:
        // vs Feral 36% -> 75%, Ret 17% -> 66%, Arms 25% -> 31%, Enh 6% -> 19%
        if (ff && bp && Hp(bot) < 65.0f && Cast(c, t, D_DEATHSTRIKE, "death strike (heal)"))
            return true;
        if (ff && bp && Cast(c, t, D_SCOURGE, "scourge strike"))
            return true;
        // Death and Decay under a target that stands (not next to our breakable CC)
        if (ff && bp && !t->isMoving() && !OurCcNear(c, 15.0f) && CastAt(c, t, D_DND, "death and decay"))
            return true;
        if (Cast(c, t, D_BLOODSTRIKE, "blood strike"))
            return true;
        if (rp >= uint32(Pm(c, PRM_UDK_COIL_DUMP_RP)) && Cast(c, t, D_COIL, "death coil (dump)"))
            return true;
        if (!ff || !bp)
            return false;
        // nothing else: refresh a disease early with spare runes (dk.exp bit 4: not - the Frost rune is half a Scourge
        // Strike / Death Strike a moment later)
        if (!(uint32(Pm(c, PRM_DK_EXP)) & 4u) && Cast(c, t, D_ICY, "icy touch (spare)"))
            return true;
        return false;
    }

    MeleeSpec const SPEC_DK_UNHOLY = {&KIT_UNHOLY, &UnholyRotation, &UnholyMaintain, &UnholyTricks};
}  // namespace BrainImpl
