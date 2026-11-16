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
        HL_CONC_AURA = 19746, HL_JUDGE_WISDOM = 53408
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

    // A dispellable healing cut that is not a chill: Wound Poison yes; a Frostbolt / Mirror Image Frostbolt under
    // Permafrost no (it comes back with the next bolt: ladder 2 vs Frost mage, 9 Cleanses in a 31 s duel)
    bool HPalHealCut(Unit* u)
    {
        for (auto const& kv : u->GetAppliedAuras())
        {
            if (kv.second->IsPositive())
                continue;
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            if (si->Dispel >= 32 || !((DM_MAGIC | DM_POISON | DM_DISEASE) & (1u << si->Dispel)))
                continue;
            if (si->HasAura(SPELL_AURA_MOD_HEALING_PCT) && !si->HasAura(SPELL_AURA_MOD_DECREASE_SPEED))
                return true;
        }
        return false;
    }

    // A 1v1 (duel / lone world fight) is won by damage, not by topping up. Real Holy paladins walk
    // into the enemy, Judge, Holy Shock, Exorcism, Hammer of Justice into damage, Hammer of Wrath, Avenging Wrath when
    // ahead, and heal themselves in short bursts below ~60%. Before: ladder 2 Holy pal 14% (0-16 vs 19 of 26 specs),
    // ~1 cast per 3 s and Flash of Light top-ups above 85% (vs Fire mage 315 s: 62 Flashes, 11 Exorcisms, 0
    // Judgements; vs Ret 284 s: 48 top-ups). Owns the whole tick (always returns true). Brain mirror, 32 duels per arm,
    // before -> after: Fire mage 0 -> 100%, Affliction 0 -> 53%, Arms 25 -> 53%, Disc 0 -> 50%, Unholy 31 -> 44%,
    // Ret 0 -> 16%, Shadow 0 -> 9-16%, Feral 0 -> 6%; vs the old Arms duel 44% / world 75% (brain before: world 44%,
    // old Holy paladin 12% / 0%). (Tried and dropped: a Cleanse of 2+ enemy DoTs - Shadow 3% vs 16%, Affli 44% vs 53%.)
    bool HPalSolo(Ctx& c, Player* e, Player* onMe)
    {
        Player* bot = c.bot;
        float hp = Hp(bot), eh = Hp(e), mana = ManaPct(bot), d = Dist(bot, e);
        bool forb = bot->HasAura(R_FORBEARANCE), bubbled = bot->HasAura(A_DIVINE_SHIELD);
        bool attacked = onMe || e->GetVictim() == bot;
        bool bursting = EnemyBursting(e);
        bool canHit = !DamageImmune(e) && !InBreakableCc(e);
        bool eStunned = HardCcLeft(e) > 1000;
        SetState(c, onMe ? St::SelfSurvive : St::Heal);

        // survival ------------------------------------------------------------------------------------
        if (hp < 22.0f && attacked && !forb && Cast(c, bot, R_BUBBLE, "divine shield"))
            return true;
        if (hp < 45.0f && attacked && !forb && !bubbled && Cast(c, bot, R_DIVPROT, "divine protection"))
            return true;
        if (hp < 15.0f && !forb && !bubbled && Cast(c, bot, R_LOH, "lay on hands self"))
            return true;
        RacialSustain(c, attacked);
        if (!Controlled(bot) && SelfDispelWorth(c, DM_MAGIC | DM_POISON | DM_DISEASE) && Cast(c, bot, R_CLEANSE, "dispel self"))
            return true;
        if (hp < 80.0f && HPalHealCut(bot) && Cast(c, bot, R_CLEANSE, "dispel healing reduction"))
            return true;
        // heal phase: below 60% (75% while it bursts), or full heals while the enemy cannot be hit
        float healT = bursting ? 75.0f : 60.0f;
        if (eh < 25.0f && hp > 35.0f && canHit)
            healT = 35.0f;  // the kill is close: keep hitting
        bool needHeal = hp < healT || (!canHit && hp < 90.0f) || (bubbled && hp < 95.0f);
        if (needHeal)
        {
            if (hp < 40.0f)
                Cast(c, bot, HL_DIVFAVOR, "divine favor", true);
            if (Cast(c, bot, HL_HOLYSHOCK, "holy shock self"))
                return true;
            if (bot->HasAura(HL_INFUSION) && InstantNow(c, R_FLASH) && Cast(c, bot, R_FLASH, "flash of light (infusion)"))
                return true;
            // a melee with a ready kick on us: stun it first, else bait the kick
            if (onMe && !CastSafe(c, 1700))
            {
                if (!Controlled(onMe) && BtPvp::DrAllows(onMe, Rank(c, R_HOJ)) && Cast(c, onMe, R_HOJ, "hammer of justice (heal window)"))
                    return true;
                if (HealerFakeCast(c, bot, R_FLASH))
                    return true;
            }
            uint32 ss = Rank(c, HL_SACREDSHIELD);
            if (ss && !bot->HasAura(ss) && Cast(c, bot, HL_SACREDSHIELD, "sacred shield self"))
                return true;
            if (hp < 45.0f && CastSafe(c, 2600) && Cast(c, bot, HL_HOLYLIGHT, "holy light self"))
                return true;
            if (CastSafe(c, 1700) && Cast(c, bot, R_FLASH, "flash of light self"))
                return true;
            // nothing castable (kick ready, HoJ down): fall through and hit
        }

        // upkeep -------------------------------------------------------------------------------------
        uint32 ss = Rank(c, HL_SACREDSHIELD);
        if (ss && !bot->HasAura(ss) && attacked && Cast(c, bot, HL_SACREDSHIELD, "sacred shield self"))
            return true;
        if (mana < 70.0f && hp > 70.0f && !bursting && Cast(c, bot, R_PLEA, "divine plea"))
            return true;

        if (!canHit)
            return true;

        // offense ------------------------------------------------------------------------------------
        // walk in: Judgement / Hammer of Justice are 10 yd, Holy Shock 20, auto attack in melee
        if (!Casting(bot) && !Controlled(bot))
        {
            MeleeOnTarget(c, e);
            if (!bot->IsWithinMeleeRange(e))
            {
                if (Slowed(bot) && d > 8.0f && !bot->HasAura(A_HOF) && Cast(c, bot, R_HOF, "hand of freedom (chase)"))
                    return true;
                Chase(c, e, "holy paladin offense");
            }
        }
        if (eh < 20.0f && Cast(c, e, R_WRATH, "hammer of wrath"))
            return true;
        // Hammer of Justice: stop a cast, or open a damage window when we are ahead
        Spell* ecs = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
        bool eCasting = (ecs && ecs->GetCastTimeRemaining() > 300) || e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
        if (!Controlled(e) && BtPvp::DrAllows(e, Rank(c, R_HOJ)) && (eCasting || (eh < 60.0f && hp > 50.0f)) &&
            Cast(c, e, R_HOJ, "hammer of justice (offense)"))
            return true;
        // Avenging Wrath (blocks Divine Shield for 30 s): only when we are well ahead or the enemy is stunned
        // (off the GCD, so the tick goes on)
        if (hp > 70.0f && d < 12.0f && (eStunned || eh < 50.0f) && !forb)
            Cast(c, bot, R_AVENGING, "avenging wrath", true);
        // mana war (ws3 vs Ret: 13 of 16 losses ended at 1-2% mana, the Ret at 70-98%): Judgement of Wisdom (our hits
        // give mana back) whenever we are not full, the expensive spells only with mana to spare
        if (mana < 90.0f && Cast(c, e, HL_JUDGE_WISDOM, "judgement of wisdom"))
            return true;
        if (Cast(c, e, R_LIGHT_J, "judgement"))
            return true;
        if (hp > 60.0f && (mana > 35.0f || eh < 25.0f) && Cast(c, e, HL_HOLYSHOCK, "holy shock (damage)"))
            return true;
        if ((mana > 25.0f || eh < 25.0f) && CastSafe(c, 1600) && (eStunned || d < 6.0f || !MovingNow(e)) &&
            Cast(c, e, R_EXORCISM, "exorcism"))
            return true;
        if (d < 7.0f && mana > 75.0f && Cast(c, bot, R_CONSECRATE, "consecration"))
            return true;
        return true;
    }

    bool HPalEmergency(Ctx& c, Player* low, Player* onMe, Player* partner)
    {
        Player* bot = c.bot;
        if (c.enemies.size() == 1 && c.allies.size() == 1 && c.hidden.empty())
            return HPalSolo(c, c.enemies[0], onMe);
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
