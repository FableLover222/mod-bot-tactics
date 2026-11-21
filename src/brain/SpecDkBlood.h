/*
 * mod-bot-tactics - PvP brain: Blood death knight = MELEE role + KIT_DK_BLOOD + these hooks.
 * Diseases (Icy Touch at range, Plague Strike), Death Strike as the main heal / damage when hurt, Heart Strike,
 * Blood Strike, Death Coil as runic power dump; Rune Tap and Vampiric Blood when low, Mark of Blood on a target that
 * beats on us, Hysteria + Dancing Rune Weapon as burst, Lichborne / AMS / IBF / Grip / Chains / Strangulate through
 * the kit, Horn of Winter and a presence kept up.
 */

namespace BrainImpl
{
    enum : uint32
    {
        DB_HEART = 55050, DB_RUNETAP = 48982, DB_VAMPIRIC = 55233, DB_MARK = 49005, DB_HYSTERIA = 49016, DB_DRW = 49028
    };

    Kit MakeDkBloodKit()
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
    Kit const KIT_DK_BLOOD = MakeDkBloodKit();

    bool DkBloodMaintain(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        if (DkMaintainR1(c, t))  // dk.r1 (SpecDkUnholy.h): Anti-Magic Shell when frozen, Death Grip out of a root
            return true;
        if (!bot->HasAura(D_UNHOLY_PRES) && !bot->HasAura(48266) && !bot->HasAura(48263) && Cast(c, bot, 48266, "blood presence"))
            return true;
        uint32 horn = Rank(c, D_HORN);
        if (horn && !bot->HasAura(horn) && Cast(c, bot, D_HORN, "horn of winter"))
            return true;
        (void)t;
        return false;
    }

    bool DkBloodTricks(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        float hp = Hp(bot);
        // Hysteria costs 1% max HP per second for 30 s: drop it when low (mv4 Blood vs Frost mage: cast at 39% HP, it
        // killed us at 45 s -> duel draw)
        if (hp < 35.0f && bot->HasAura(DB_HYSTERIA))
            bot->RemoveAurasDueToSpell(DB_HYSTERIA);
        // off-GCD heals / reductions
        if (hp < 50.0f)
            Cast(c, bot, DB_RUNETAP, "rune tap");
        if (hp < 45.0f)
            Cast(c, bot, DB_VAMPIRIC, "vampiric blood");
        if (hp < 40.0f && !bot->HasAura(D_LICHBORNE) && bot->GetPower(POWER_RUNIC_POWER) >= 400 &&
            Cast(c, bot, D_LICHBORNE, "lichborne (self heal)"))
            return false;
        if (bot->HasAura(D_LICHBORNE) && hp < 60.0f && Cast(c, bot, D_COIL, "death coil self (lichborne)"))
            return true;
        if (!t)
            return false;
        // Mark of Blood on a target that beats on us
        if ((t->GetVictim() == bot) && hp < 80.0f && !t->HasAura(Rank(c, DB_MARK)) && Cast(c, t, DB_MARK, "mark of blood"))
            return true;
        if (bot->IsWithinMeleeRange(t) && (killWindow || Hp(t) < 80.0f) && !DamageImmune(t))
        {
            if (hp > 70.0f && Cast(c, bot, DB_HYSTERIA, "hysteria"))
                return false;
            if (Cast(c, t, DB_DRW, "dancing rune weapon"))
                return true;
        }
        return false;
    }

    bool DkBloodRotation(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        bool ff = t->HasAura(D_FROST_FEVER, bot->GetGUID());
        bool bp = t->HasAura(D_BLOOD_PLAGUE, bot->GetGUID());
        uint32 rp = bot->GetPower(POWER_RUNIC_POWER) / 10;
        if ((rp >= 80 || (rp >= 40 && !bot->IsWithinMeleeRange(t))) && Cast(c, t, D_COIL, "death coil"))
            return true;
        if (!ff && Cast(c, t, D_ICY, "icy touch"))
            return true;
        if (!bp && Cast(c, t, D_PLAGUE, "plague strike"))
            return true;
        if (Hp(bot) < 80.0f && Cast(c, t, D_DEATHSTRIKE, "death strike (heal)"))
            return true;
        if (Cast(c, t, DB_HEART, "heart strike"))
            return true;
        if (Cast(c, t, D_DEATHSTRIKE, "death strike"))
            return true;
        if (Cast(c, t, D_BLOODSTRIKE, "blood strike"))
            return true;
        if (rp >= 40 && Cast(c, t, D_COIL, "death coil (dump)"))
            return true;
        (void)killWindow;
        return false;
    }

    MeleeSpec const SPEC_DK_BLOOD = {&KIT_DK_BLOOD, &DkBloodRotation, &DkBloodMaintain, &DkBloodTricks};
}  // namespace BrainImpl
