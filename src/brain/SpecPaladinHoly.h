/*
 * mod-bot-tactics - PvP brain: Holy paladin = HEALER role + KIT_HOLY_PALADIN + these hooks.
 * Survival first (Divine Shield, Divine Protection, Hand of Freedom on ourselves, Lay on Hands), self-peel Hammer of
 * Justice, partner saves (Hand of Protection vs physical, Hand of Sacrifice, Hand of Freedom), Cleanse priorities,
 * Holy Shock / Flash of Light / Holy Light (Infusion of Light), Beacon of Light + Sacred Shield on the partner,
 * Divine Plea / Judgement of Light for mana, fake cast (Flash of Light started and cancelled).
 */

namespace BrainImpl
{
    enum : uint32
    {
        HL_HOLYSHOCK = 20473, HL_HOLYLIGHT = 635, HL_BEACON = 53563, HL_SACREDSHIELD = 53601, HL_DIVFAVOR = 20216,
        HL_ILLUM = 31842, HL_AURAMASTERY = 31821, HL_SEAL_WISDOM = 20166, HL_SEAL_LIGHT = 20165, HL_INFUSION = 54149,
        HL_CONC_AURA = 19746
    };

    Kit MakeHolyPaladinKit()
    {
        Kit k;
        k.ccShort = R_HOJ;
        k.stun = R_HOJ;
        k.freedomSelf = R_HOF;
        k.freedomAlly = R_HOF;
        k.immune = R_BUBBLE;
        k.defMajor = R_DIVPROT;
        k.allyProtect = R_HOP;
        k.allySave = R_LOH;
        return k;
    }
    Kit const KIT_HOLY_PALADIN = MakeHolyPaladinKit();

    bool HPalEmergency(Ctx& c, Player* low, Player* onMe, Player* partner)
    {
        Player* bot = c.bot;
        float hp = Hp(bot), lh = Hp(low);
        int onMeN = AttackersOf(c, bot);
        bool forb = bot->HasAura(R_FORBEARANCE);
        bool bubbled = bot->HasAura(A_DIVINE_SHIELD);
        // our own survival
        if (hp < 22.0f && (onMe || onMeN) && !forb && Cast(c, bot, R_BUBBLE, "divine shield"))
            return true;
        if (hp < 50.0f && (onMe || onMeN) && !forb && !bubbled && Cast(c, bot, R_DIVPROT, "divine protection"))
            return true;
        if (low == bot && hp < 18.0f && !forb && !bubbled && Cast(c, bot, R_LOH, "lay on hands self"))
            return true;
        RacialSustain(c, onMe != nullptr);
        // self-peel: Hammer of Justice the melee on us
        if (onMe && hp < 80.0f && !Controlled(onMe) && !InBreakableCc(onMe) && BtPvp::DrAllows(onMe, Rank(c, R_HOJ)) &&
            Cast(c, onMe, R_HOJ, "hammer of justice (self-peel)"))
            return true;
        // snared / rooted while trained: Hand of Freedom
        if (onMe && Slowed(bot) && !bot->HasAura(A_HOF) && Cast(c, bot, R_HOF, "hand of freedom self"))
            return true;
        // the partner under pressure
        if (partner && partner != bot)
        {
            float ph = Hp(partner);
            Player* onP = MeleeOn(c, partner, 6.0f);
            if (ph < 15.0f && !partner->HasAura(R_FORBEARANCE) && Cast(c, partner, R_LOH, "lay on hands partner"))
                return true;
            if (ph < 30.0f && onP && !partner->HasAura(R_FORBEARANCE) && !partner->HasAura(A_DIVINE_SHIELD) &&
                Cast(c, partner, R_HOP, "hand of protection partner"))
                return true;
            if (ph < 45.0f && AttackersOf(c, partner) >= 1 && hp > 60.0f && Cast(c, partner, R_SACRIFICE, "hand of sacrifice"))
                return true;
            if (onP && ph < 60.0f && !Controlled(onP) && BtPvp::DrAllows(onP, Rank(c, R_HOJ)) && Cast(c, onP, R_HOJ, "hammer of justice (peel)"))
                return true;
            if (Slowed(partner) && !partner->HasAura(A_HOF) && (MeleeOn(c, partner, 10.0f) || AttackersOf(c, partner)) &&
                Cast(c, partner, R_HOF, "hand of freedom partner"))
                return true;
        }
        // dispel priorities: partner CC, self CC
        if (HealerDispel(c, R_CLEANSE, DM_MAGIC | DM_POISON | DM_DISEASE, low, partner))
            return true;
        // Divine Favor + Holy Shock in an emergency
        if (lh < 35.0f)
        {
            Cast(c, bot, HL_DIVFAVOR, "divine favor", true);
            if (Cast(c, low, HL_HOLYSHOCK, "holy shock (emergency)"))
                return true;
        }
        if (lh < 75.0f && Cast(c, low, HL_HOLYSHOCK, "holy shock"))
            return true;
        // Infusion of Light: instant Flash of Light
        if (bot->HasAura(HL_INFUSION) && lh < 90.0f && InstantNow(c, R_FLASH) && Cast(c, low, R_FLASH, "flash of light (infusion)"))
            return true;
        return false;
    }

    bool HPalHeal(Ctx& c, Player* low, Player* onMe, Player* partner, bool wantStill)
    {
        Player* bot = c.bot;
        float lh = Hp(low);
        if (lh < 50.0f && wantStill && CastSafe(c, 2600) && !onMe && Cast(c, low, HL_HOLYLIGHT, "holy light"))
            return true;
        if (lh < 85.0f && CastSafe(c, 1700) && Cast(c, low, R_FLASH, "flash of light"))
            return true;
        if (HealerFakeCast(c, low, R_FLASH))
            return true;
        if (lh < 95.0f && wantStill && CastSafe(c, 1700) && Cast(c, low, R_FLASH, "flash of light top-up"))
            return true;
        // trained but healthy: hit back (auto attack, Judgement, Hammer of Wrath, Holy Shock, Exorcism when safe) -
        // a healer that only tops up under a melee idles to the timeout
        if (onMe && Hp(bot) >= 70.0f && lh >= 70.0f && !InBreakableCc(onMe) && !DamageImmune(onMe))
        {
            MeleeOnTarget(c, onMe);
            if (Cast(c, onMe, R_LIGHT_J, "judgement (trained)"))
                return true;
            if (Hp(onMe) < 20.0f && Cast(c, onMe, R_WRATH, "hammer of wrath (trained)"))
                return true;
            if (lh > 85.0f && Cast(c, onMe, HL_HOLYSHOCK, "holy shock (trained)"))
                return true;
            if (CastSafe(c, 1600) && Cast(c, onMe, R_EXORCISM, "exorcism (trained)"))
                return true;
        }
        if (onMe && Hp(bot) < 95.0f && CastSafe(c, 1700) && Cast(c, bot, R_FLASH, "flash of light self (trained)"))
            return true;
        return false;
    }

    bool HPalUtility(Ctx& c, Player* low, Player* partner, Player* dt)
    {
        Player* bot = c.bot;
        float mana = 100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA));
        Player* pt = partner && partner != bot ? partner : bot;
        uint32 bl = Rank(c, HL_BEACON);
        if (bl && pt != bot && !pt->HasAura(bl, bot->GetGUID()) && Cast(c, pt, HL_BEACON, "beacon of light"))
            return true;
        uint32 ss = Rank(c, HL_SACREDSHIELD);
        if (ss && !pt->HasAura(ss, bot->GetGUID()) && Cast(c, pt, HL_SACREDSHIELD, "sacred shield"))
            return true;
        // Divine Plea: mana while the team is fine
        if (mana < 65.0f && Hp(low) > 60.0f && Cast(c, bot, R_PLEA, "divine plea"))
            return true;
        // seal: Wisdom when mana is short, Light otherwise; Judgement of Light on the damage target in reach
        uint32 sw = Rank(c, HL_SEAL_WISDOM), sl = Rank(c, HL_SEAL_LIGHT);
        if (sw && !bot->HasAura(sw) && !(sl && bot->HasAura(sl)) && Cast(c, bot, HL_SEAL_WISDOM, "seal of wisdom"))
            return true;
        if (dt && !InBreakableCc(dt) && Dist(bot, dt) < 10.0f && Cast(c, dt, R_LIGHT_J, "judgement of light"))
            return true;
        // enemy buffs off are not ours (no purge); a lighter debuff on the low one
        if (HarmfulDispellable(low, DM_MAGIC | DM_POISON | DM_DISEASE, false) && Hp(low) > 50.0f && mana > 60.0f &&
            Cast(c, low, R_CLEANSE, "cleanse"))
            return true;
        return false;
    }

    bool HPalDamage(Ctx& c, Player* dt, float lh, bool wantStill)
    {
        Player* bot = c.bot;
        if (!dt || InBreakableCc(dt))
            return false;
        if (lh > 85.0f && Cast(c, dt, HL_HOLYSHOCK, "holy shock (damage)"))
            return true;
        if (Dist(bot, dt) < 10.0f && Cast(c, dt, R_LIGHT_J, "judgement"))
            return true;
        if (Hp(dt) < 20.0f && Cast(c, dt, R_WRATH, "hammer of wrath"))
            return true;
        if (wantStill && lh > 80.0f && CastSafe(c, 1600) && Cast(c, dt, R_EXORCISM, "exorcism"))
            return true;
        return false;
    }

    HealerSpec const SPEC_PALADIN_HOLY = {&KIT_HOLY_PALADIN, 0, &HPalEmergency, &HPalHeal, &HPalUtility, &HPalDamage};
}  // namespace BrainImpl
