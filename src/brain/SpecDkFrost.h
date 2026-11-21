/*
 * mod-bot-tactics - PvP brain: Frost death knight = MELEE role + KIT_DK_FROST + these hooks.
 * Diseases (Icy Touch at range, Plague Strike), Obliterate, Frost Strike as runic power dump (Killing Machine first),
 * Howling Blast on a Rime proc, Blood Strike filler; Deathchill before the kill-window Obliterate / Frost Strike,
 * Unbreakable Armor with a melee on us or in the kill window, Empower Rune Weapon when dry in the kill window,
 * Hungering Cold vs a cast in 10 yd when Mind Freeze is down (diseases do not break it), Lichborne / AMS / IBF / Grip /
 * Chains / Strangulate through the kit, Horn of Winter and a presence kept up.
 */

namespace BrainImpl
{
    enum : uint32
    {
        DF_DEATHCHILL = 49796, DF_UA = 51271, DF_RIME = 59052, DF_KM = 51124, DF_BLOOD_PRES = 48266
    };

    Kit MakeDkFrostKit()
    {
        Kit k;
        k.interrupt[0] = D_FREEZE;
        k.interrupt[1] = D_STRANGULATE;
        k.ccHealer[0] = D_STRANGULATE;
        k.slowRanged = D_CHAINS;
        k.gapPull = D_GRIP;
        k.defMajor = D_IBF;
        k.antiMagic = D_AMS;
        k.antiFear = D_LICHBORNE;
        return k;
    }
    Kit const KIT_DK_FROST = MakeDkFrostKit();

    bool RunesDry(Player* bot)
    {
        for (uint8 i = 0; i < MAX_RUNES; ++i)
            if (bot->GetRuneCooldown(i) == 0)
                return false;
        return true;
    }

    bool DkFrostMaintain(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        if (DkMaintainR1(c, t))  // dk.r1 (SpecDkUnholy.h): Anti-Magic Shell when frozen, Death Grip out of a root
            return true;
        if (!bot->HasAura(D_UNHOLY_PRES) && !bot->HasAura(48266) && !bot->HasAura(48263) && Cast(c, bot, DF_BLOOD_PRES, "blood presence"))
            return true;
        uint32 horn = Rank(c, D_HORN);
        if (horn && !bot->HasAura(horn) && Cast(c, bot, D_HORN, "horn of winter"))
            return true;
        (void)t;
        return false;
    }

    bool DkFrostTricks(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        float hp = Hp(bot);
        // Lichborne + Death Coil self heal when low
        if (hp < 40.0f && !bot->HasAura(D_LICHBORNE) && bot->GetPower(POWER_RUNIC_POWER) >= 400 &&
            Cast(c, bot, D_LICHBORNE, "lichborne (self heal)"))
            return false;
        if (bot->HasAura(D_LICHBORNE) && hp < 60.0f && Cast(c, bot, D_COIL, "death coil self (lichborne)"))
            return true;
        // Unbreakable Armor (off-GCD): a melee on us, or our kill window
        if ((MeleeOn(c, bot, 6.0f) && hp < 75.0f) || (killWindow && t && bot->IsWithinMeleeRange(t)))
            Cast(c, bot, DF_UA, "unbreakable armor");
        // Hungering Cold vs a cast within 10 yd while Mind Freeze is down (not next to our breakable CC)
        if (OnCd(bot, Rank(c, D_FREEZE)) && !OurCcNear(c, 12.0f))
            for (Player* e : c.enemies)
                if (Dist(bot, e) < 9.0f && (e->GetCurrentSpell(CURRENT_GENERIC_SPELL) || e->GetCurrentSpell(CURRENT_CHANNELED_SPELL)) &&
                    !Controlled(e) && Cast(c, bot, D_HUNGERING, "hungering cold (cast)"))
                    return true;
        if (!t)
            return false;
        if (killWindow && bot->IsWithinMeleeRange(t))
        {
            Cast(c, bot, DF_DEATHCHILL, "deathchill");
            if (RunesDry(bot) && Cast(c, bot, D_ERW, "empower rune weapon"))
                return false;
        }
        return false;
    }

    bool DkFrostRotation(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        bool ff = t->HasAura(D_FROST_FEVER, bot->GetGUID());
        bool bp = t->HasAura(D_BLOOD_PLAGUE, bot->GetGUID());
        uint32 rp = bot->GetPower(POWER_RUNIC_POWER) / 10;
        bool km = bot->HasAura(DF_KM);
        if ((km || rp >= 80) && Cast(c, t, D_FROSTSTRIKE, "frost strike"))
            return true;
        if (bot->HasAura(DF_RIME) && Cast(c, t, D_HOWLING, "howling blast (rime)"))
            return true;
        if (!ff && Cast(c, t, D_ICY, "icy touch"))
            return true;
        if (!bp && Cast(c, t, D_PLAGUE, "plague strike"))
            return true;
        // Death Strike instead of Obliterate when hurt (same runes, heals 5% per disease): brain mirror, 32 duels per
        // arm, vs Arms 41% -> 91%, vs Feral 34% -> 78%
        // dk.r1 DR_FROST_DS: from 85% (R1 replays: 2.7-4.6 Death Strikes per won duel, 0.2-0.7 per lost one)
        if (ff && bp && Hp(bot) < ((DkR1(c) & DR_FROST_DS) ? 85.0f : 65.0f) && Cast(c, t, D_DEATHSTRIKE, "death strike (heal)"))
            return true;
        if (Cast(c, t, D_OBLITERATE, "obliterate"))
            return true;
        if (Cast(c, t, D_BLOODSTRIKE, "blood strike"))
            return true;
        if (rp >= 40 && Cast(c, t, D_FROSTSTRIKE, "frost strike (dump)"))
            return true;
        // out of reach with runic power: Death Coil
        if (rp >= 40 && !bot->IsWithinMeleeRange(t) && Cast(c, t, D_COIL, "death coil (range)"))
            return true;
        (void)killWindow;
        return false;
    }

    MeleeSpec const SPEC_DK_FROST = {&KIT_DK_FROST, &DkFrostRotation, &DkFrostMaintain, &DkFrostTricks};
}  // namespace BrainImpl
