/*
 * mod-bot-tactics - PvP brain: Retribution paladin = MELEE role + KIT_RET + this rotation.
 * Seal upkeep, Hammer of Wrath < 20%, Judgement, Crusader Strike, Divine Storm (never next to our breakable CC),
 * Exorcism / Flash of Light only on an Art of War proc (instant), Cleanse a teammate's magic CC, Hand of Freedom /
 * Protection / Lay on Hands via the kit, Divine Plea when low on mana and safe.
 */

namespace BrainImpl
{
    bool RetMaintain(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        bool seal = false;
        for (uint32 s : {R_COMMAND, R_RIGHTEOUS, R_VENGEANCE, R_CORRUPTION})
        {
            uint32 id = Rank(c, s);
            if (id && bot->HasAura(id))
                seal = true;
        }
        if (!seal && (Cast(c, bot, R_COMMAND, "seal of command") || Cast(c, bot, R_RIGHTEOUS, "seal of righteousness")))
            return true;
        // Sacred Shield on ourselves while something hits us (absorb + Flash of Light procs)
        uint32 sacred = Rank(c, R_SACRED);
        if (sacred && !bot->HasAura(sacred) && MeleeOn(c, bot, 8.0f) && Cast(c, bot, R_SACRED, "sacred shield"))
            return true;
        float mana = ManaPct(bot);
        if (mana < Pm(c, PRM_RET_PLEA_MANA) && !MeleeOn(c, bot, 10.0f) && Cast(c, bot, R_PLEA, "divine plea"))
            return true;
        return false;
    }

    bool RetTricks(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        bool aow = bot->HasAura(R_ARTOFWAR) || bot->HasAura(R_ARTOFWAR1);
        // Cleanse a teammate's magic CC (fear / poly / root) - e.g. a Psychic Scream on our partner
        for (Player* a : c.allies)
            if (a != bot && Controlled(a) && DispelUseful(a, true) && Cast(c, a, R_CLEANSE, "cleanse partner cc"))
                return true;
        // Art of War: instant Flash of Light on a low teammate / ourselves first, else instant Exorcism
        if (aow)
        {
            Player* low = bot;
            for (Player* a : c.allies)
                if (Hp(a) < Hp(low))
                    low = a;
            if (Hp(low) < Pm(c, PRM_RET_FLASH_AOW_HP) && Cast(c, low, R_FLASH, "flash of light (art of war)"))
                return true;
            if (t && !InBreakableCc(t) && !DamageImmune(t) && Cast(c, t, R_EXORCISM, "exorcism (art of war)"))
                return true;
        }
        // Hand of Sacrifice on a teammate taking a beating while we are healthy
        for (Player* a : c.allies)
            if (a != bot && Hp(a) < Pm(c, PRM_RET_SACRIFICE_ALLY_HP) && Hp(bot) > Pm(c, PRM_RET_SACRIFICE_SELF_HP) && Cast(c, a, R_SACRIFICE, "hand of sacrifice"))
                return true;
        return false;
    }

    bool RetRotation(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        if (Hp(t) < Pm(c, PRM_RET_HAMMER_HP) && Cast(c, t, R_WRATH, "hammer of wrath"))
            return true;
        if (Cast(c, t, R_LIGHT_J, "judgement"))
            return true;
        if (Cast(c, t, R_CRUSADER, "crusader strike"))
            return true;
        if (!OurCcNear(c, 10.0f) && bot->IsWithinMeleeRange(t) && Cast(c, bot, R_STORM, "divine storm"))
            return true;
        return false;
    }

    MeleeSpec const SPEC_PALADIN_RET = {&KIT_RET, &RetRotation, &RetMaintain, &RetTricks};
}  // namespace BrainImpl
