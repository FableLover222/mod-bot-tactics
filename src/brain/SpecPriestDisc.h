/*
 * mod-bot-tactics - PvP brain: Discipline priest = HEALER role + KIT_DISC + these hooks.
 */

namespace BrainImpl
{
    bool DispelUseful(Unit* u, bool friendly)
    {
        for (auto const& kv : u->GetAppliedAuras())
        {
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            if (si->Dispel != DISPEL_MAGIC)
                continue;
            if (friendly)
            {
                if (kv.second->IsPositive())
                    continue;
                if (BtPvp::IsCcSpell(si) || si->HasAura(SPELL_AURA_MOD_STUN) || si->HasAura(SPELL_AURA_MOD_FEAR) ||
                    si->HasAura(SPELL_AURA_MOD_SILENCE) || si->HasAura(SPELL_AURA_MOD_ROOT) ||
                    si->HasAura(SPELL_AURA_MOD_CONFUSE))
                    return true;
            }
            else
            {
                if (!kv.second->IsPositive())
                    continue;
                uint32 id = si->Id;
                if (id == A_HOF || id == 1022 || id == 5599 || id == 10278 || id == 53601 || id == 54428 ||
                    id == 6940 || id == 10060 || id == 12472 || id == 29166 || id == 53563)
                    return true;
            }
        }
        return false;
    }

    bool DiscEmergency(Ctx& c, Player* low, Player* onMe, Player* partner)
    {
        Player* bot = c.bot;
        BotState& s = *c.s;
        float lh = Hp(low);
        bool lowAttacked = MeleeOn(c, low, 6.0f) != nullptr;
        int onLow = 0, onBot = 0;
        for (Player* e : c.enemies)
            if (IsMeleeP(e) && !Controlled(e))
            {
                if (Dist(e, low) <= 8.0f)
                    ++onLow;
                if (Dist(e, bot) <= 8.0f)
                    ++onBot;
            }
        // earlier vs two melee (v77): at 35% the second melee finished the target before the save mattered
        // v82: 45% with a melee on the target (v81: the trained priest went 47% -> 0 in 10 s, Pain Suppression 0.3
        // per death)
        if ((lh < 35.0f || (lh < 55.0f && onLow >= 2) || (lh < 45.0f && lowAttacked)) && Cast(c, low, P_PAINSUP, "pain suppression"))
            return true;
        if (onMe && Hp(bot) < 90.0f && !bot->HasAura(P_WEAKSOUL) && Cast(c, bot, P_SHIELD, "pw:shield self"))
            return true;
        // no fear on a unit carrying a DoT / bleed (ours: Piercing Shots, Serpent Sting): it breaks at once,
        // unless we are low and need the seconds anyway
        if (onMe && Dist(bot, onMe) <= 7.0f && !FearImmune(onMe) && !InBreakableCc(onMe) &&
            (!BtPvp::HasDamageOverTime(onMe) || Hp(bot) < 40.0f || (onBot >= 2 && Hp(bot) < 80.0f)) &&
            BtPvp::DrAllows(onMe, Rank(c, P_SCREAM)) && (Hp(bot) < 85.0f || c.now - s.stSince > 1500))
        {
            // announce the fear so the hunter stops shooting the target (in-flight shots break it), then fear
            // ~0.5 s later; at low HP fear at once
            uint32 sid = Rank(c, P_SCREAM);
            if (sid && Ready(c, sid))
            {
                bool announced = c.co->ccPending == onMe->GetGUID() && c.now - c.co->ccPendingMs < 1500;
                if (!announced)
                {
                    c.co->ccPending = onMe->GetGUID();
                    c.co->ccPendingMs = c.now;
                    Act(c, "announce scream");
                }
                if ((announced && c.now - c.co->ccPendingMs >= 500) || Hp(bot) < 45.0f)
                    if (Cast(c, bot, P_SCREAM, "psychic scream peel"))
                        return true;
            }
        }
        if (onMe && Rank(c, P_FEARWARD) && !bot->HasAura(Rank(c, P_FEARWARD)) && IsMeleeP(onMe) &&
            onMe->getClass() == CLASS_WARRIOR && Cast(c, bot, P_FEARWARD, "fear ward self"))
            return true;
        // friendly dispel of hard CC on the partner (HoJ, Repentance, Polymorph, Fear, root)
        if (partner && Hp(low) > 25.0f && DispelUseful(partner, true) && Cast(c, partner, P_DISPEL, "dispel partner cc"))
            return true;
        if (!Controlled(bot) && DispelUseful(bot, true) && Cast(c, bot, P_DISPEL, "dispel self"))
            return true;
        if (lh < 95.0f && (lowAttacked || lh < 80.0f) && !low->HasAura(P_WEAKSOUL) && Cast(c, low, P_SHIELD, "pw:shield"))
            return true;
        // trained by melee: keep instant heals rolling on ourselves (no cast can land here)
        if (onMe && Hp(bot) < 97.0f && !bot->HasAura(Rank(c, P_RENEW), bot->GetGUID()) && Cast(c, bot, P_RENEW, "renew self"))
            return true;
        // Fake cast: the melee on us holds a ready interrupt. Bait it with a shadow cast (Mind Blast on it): a kick
        // locks only Shadow, and Penance / Flash Heal are safe until the interrupt is back.
        // Any interrupter in reach (warrior on us, DK with Mind Freeze at range) is baited the same way.
        if (lh < 85.0f && c.now - s.lastBaitMs > 4000)
            if (Player* thr = InterruptThreat(c, 1600))
                if (std::find(c.enemies.begin(), c.enemies.end(), thr) != c.enemies.end() && !InBreakableCc(thr) &&
                    Cast(c, thr, P_MINDBLAST, "bait mind blast (fake cast)"))
                {
                    s.lastBaitMs = c.now;
                    return true;
                }
        return false;
    }

    bool DiscHeal(Ctx& c, Player* low, Player* onMe, Player* partner, bool wantStill)
    {
        Player* bot = c.bot;
        float lh = Hp(low);
        bool lowAttacked = MeleeOn(c, low, 6.0f) != nullptr;
        if (lh < 50.0f && CastSafe(c, 2000) && Cast(c, low, P_PENANCE, "penance"))
            return true;
        if (lh < 70.0f && CastSafe(c, 1600) && (wantStill || lh < 45.0f) && Cast(c, low, P_FLASH, "flash heal"))
            return true;
        // v80: below 35% heal through a ready interrupt (Penance ticks at once; the gate blocked every Penance /
        // Flash while a warrior with Pummel stood next to the priest and the target died slowly)
        if (lh < 35.0f && Cast(c, low, P_PENANCE, "penance (through threat)"))
            return true;
        // Prayer of Mending on the attacked ally
        bool pomUp = false;
        for (Player* a : c.allies)
            if (a->HasAura(P_POM_BUFF))
                pomUp = true;
        if (!pomUp && Cast(c, lowAttacked ? low : (partner ? partner : bot), P_POM, "prayer of mending"))
            return true;
        if (lh < 90.0f && !low->HasAura(Rank(c, P_RENEW), bot->GetGUID()) && Cast(c, low, P_RENEW, "renew"))
            return true;
        if (lh < 80.0f && CastSafe(c, 2000) && Cast(c, low, P_PENANCE, "penance top-up"))
            return true;
        if (lh < 85.0f && CastSafe(c, 1600) && wantStill && Cast(c, low, P_FLASH, "flash heal top-up"))
            return true;
        // trained and nothing else to press: no empty GCD - top ourselves up, else hit the melee with Mind Blast
        if (onMe && CastSafe(c, 2000))
        {
            if (Hp(bot) < 98.0f && Cast(c, bot, P_PENANCE, "penance self (trained)"))
                return true;
            if (Hp(bot) < 92.0f && Cast(c, bot, P_FLASH, "flash heal self (trained)"))
                return true;
            if (!InBreakableCc(onMe) && Cast(c, onMe, P_MINDBLAST, "mind blast (trained filler)"))
                return true;
        }
        return false;
    }

    bool DiscUtility(Ctx& c, Player* low, Player* partner, Player* dt)
    {
        Player* bot = c.bot;
        float lh = Hp(low);
        float mana = 100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA));
        for (Player* e : c.enemies)
            if (lh >= 70.0f && !MeleeOn(c, bot, 8.0f) && DispelUseful(e, false) && Dist(bot, e) < 30.0f &&
                Cast(c, e, P_DISPEL, "dispel enemy buff"))
                return true;
        if (Rank(c, P_INNERFIRE) && !bot->HasAura(Rank(c, P_INNERFIRE)) && lh > 70.0f && Cast(c, bot, P_INNERFIRE, "inner fire"))
            return true;
        if (mana < 55.0f && dt && Cast(c, dt, P_FIEND, "shadowfiend"))
            return true;
        if (lh > 92.0f && partner && !partner->HasAura(P_WEAKSOUL) && MeleeOn(c, partner, 8.0f) && Cast(c, partner, P_SHIELD, "pw:shield partner"))
            return true;
        return false;
    }

    // SW:P on the enemies (on a melee only when our Scream is far from ready or it is the last enemy - a DoT breaks
    // the fear), Mind Blast and Smite on the kill target.
    bool DiscDamage(Ctx& c, Player* dt, float lh, bool wantStill)
    {
        Player* bot = c.bot;
        bool lastOne = c.enemies.size() == 1;
        bool screamFar = OnCd(bot, Rank(c, P_SCREAM)) && bot->GetSpellCooldownDelay(Rank(c, P_SCREAM)) > 8000;
        uint32 swp = Rank(c, P_SWP);
        for (Player* e : c.enemies)
        {
            if (InBreakableCc(e) || DamageImmune(e) || e->HasAura(swp, bot->GetGUID()))
                continue;
            if (c.co->ccPending == e->GetGUID() && c.now - c.co->ccPendingMs < 1500)
                continue;
            if (IsMeleeP(e) && !lastOne && !screamFar)
                continue;
            if (Dist(bot, e) < 30.0f && Cast(c, e, P_SWP, lastOne ? "sw:pain (last enemy)" : "sw:pain"))
                return true;
        }
        if (dt && !InBreakableCc(dt))
        {
            if (CastSafe(c, 1600) && Cast(c, dt, P_MINDBLAST, lastOne ? "mind blast (last enemy)" : "mind blast (team safe)"))
                return true;
            if (lh >= 75.0f && wantStill && CastSafe(c, 2600) && Cast(c, dt, P_SMITE, lastOne ? "smite (last enemy)" : "smite (team safe)"))
                return true;
        }
        return false;
    }

    HealerSpec const SPEC_PRIEST_DISC = {&KIT_DISC, SPELL_SCHOOL_MASK_SHADOW, &DiscEmergency, &DiscHeal, &DiscUtility,
                                         &DiscDamage};
}  // namespace BrainImpl
