/*
 * mod-bot-tactics - PvP brain: Shadow priest = RANGED role + KIT_SHADOW + these hooks.
 * Dots (Vampiric Touch, Devouring Plague, SW:Pain), Mind Blast, Mind Flay as the kite (its slow holds the melee off
 * while we channel), SW:Death execute / on the move, Psychic Scream + Psychic Horror on melee, Silence (layer
 * interrupt reflex), Dispersion, PW:Shield, Fear Ward, Shadowfiend, Dispel Magic. Cast gate: MageCastOk (a cast only
 * when it can finish); CasterInFlight (shared with the other caster specs) holds or cancels a cast in flight.
 */

namespace BrainImpl
{
    enum : uint32
    {
        S_FLAY = 15407, S_VT = 34914, S_DP = 2944, S_SWD = 32379, S_SILENCE = 15487, S_HORROR = 64044,
        S_DISPERSION = 47585, S_FORM = 15473, S_VE = 15286, S_FADE = 586
    };



    Kit MakeShadowKit()
    {
        Kit k;
        k.interrupt[0] = S_SILENCE;
        k.ccHealer[0] = S_HORROR;
        k.ccShort = S_HORROR;
        k.immunityBreak = P_MASSDISPEL;
        return k;
    }
    Kit const KIT_SHADOW = MakeShadowKit();

    bool ShadowMaintain(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        Player* bot = c.bot;
        float hp = Hp(bot);
        int attackers = AttackersOf(c, bot);
        bool attacked = attackers > 0 || onMe;
        if (CasterInFlight(c, 0))
            return true;
        RacialSustain(c, attacked);
        // Dispersion: low, or out of mana with nothing else to do
        if ((hp < 28.0f && attacked) || (mana < 8.0f && !onMe))
            if (Cast(c, bot, S_DISPERSION, hp < 28.0f ? "dispersion (low)" : "dispersion (mana)"))
                return true;
        if (bot->HasAura(S_DISPERSION))
            return true;
        // Psychic Scream: free melee next to us (no DoT of ours on it unless we are low)
        int screamN = 0;
        for (Player* e : c.enemies)
            if (IsMeleeP(e) && !Controlled(e) && !FearImmune(e) && !InBreakableCc(e) && Dist(bot, e) <= 7.5f &&
                BtPvp::DrAllows(e, Rank(c, P_SCREAM)))
                ++screamN;
        if (screamN && (hp < 85.0f || screamN >= 2) && Cast(c, bot, P_SCREAM, "psychic scream"))
            return true;
        // Psychic Horror on the melee on us (Scream down / it is fear-immune)
        if (onMe && !Controlled(onMe) && !InBreakableCc(onMe) && hp < 75.0f && BtPvp::DrAllows(onMe, Rank(c, S_HORROR)) &&
            Cast(c, onMe, S_HORROR, "psychic horror (self-peel)"))
            return true;
        // PW:Shield while attacked
        if (attacked && hp < 95.0f && !bot->HasAura(P_WEAKSOUL) && Cast(c, bot, P_SHIELD, "pw:shield self"))
            return true;
        if (onMe && onMe->getClass() == CLASS_WARRIOR && Rank(c, P_FEARWARD) && !bot->HasAura(Rank(c, P_FEARWARD)) &&
            Cast(c, bot, P_FEARWARD, "fear ward self"))
            return true;
        // Psychic Horror the enemy healer in the kill window
        if (c.enemies.size() >= 2 && tgt && Hp(tgt) < 40.0f)
            for (Player* e : c.enemies)
                if (e != tgt && IsHealerP(e) && !InBreakableCc(e) && !Controlled(e) && BtPvp::DrAllows(e, Rank(c, S_HORROR)) &&
                    Cast(c, e, S_HORROR, "psychic horror (healer)"))
                    return true;
        // teammate CC off, enemy buffs off
        for (Player* a : c.allies)
            if (a != bot && DispelUseful(a, true) && Cast(c, a, P_DISPEL, "dispel teammate cc"))
                return true;
        if (!onMe && mana > 20.0f)
            for (Player* e : c.enemies)
                if (StealWorth(e) && Dist(bot, e) < 30.0f && Cast(c, e, P_DISPEL, "dispel enemy buff"))
                    return true;
        if (mana < 50.0f && tgt && !InBreakableCc(tgt) && Cast(c, tgt, P_FIEND, "shadowfiend"))
            return true;
        // forms / buffs
        uint32 form = Rank(c, S_FORM);
        if (form && !bot->HasAura(form) && Cast(c, bot, S_FORM, "shadowform"))
            return true;
        uint32 ve = Rank(c, S_VE);
        if (ve && !bot->HasAura(ve) && !onMe && Cast(c, bot, S_VE, "vampiric embrace"))
            return true;
        if (Rank(c, P_INNERFIRE) && !bot->HasAura(Rank(c, P_INNERFIRE)) && !onMe && Cast(c, bot, P_INNERFIRE, "inner fire"))
            return true;
        return false;
    }

    bool ShadowRotation(Ctx& c, Unit* t, float mana, bool moving)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        float th = Hp(t);
        if (th < 25.0f && Hp(bot) > 30.0f && Cast(c, t, S_SWD, "sw:death (execute)"))
            return true;
        uint32 dp = Rank(c, S_DP), swp = Rank(c, P_SWP), vt = Rank(c, S_VT);
        if (dp && !t->HasAura(dp, bot->GetGUID()) && Cast(c, t, S_DP, "devouring plague"))
            return true;
        if (swp && !t->HasAura(swp, bot->GetGUID()) && Cast(c, t, P_SWP, "sw:pain"))
            return true;
        if (!moving)
        {
            if (vt && !t->HasAura(vt, bot->GetGUID()) && LockCast(c, t, S_VT, "vampiric touch"))
                return true;
            if (LockCast(c, t, P_MINDBLAST, "mind blast"))
                return true;
            // Mind Flay: its slow is the kite - a melee in it stays away while we channel
            if (MageCastOk(c, 1200) && !MageToRange(c, t, S_FLAY) && Cast(c, t, S_FLAY, "mind flay"))
                return true;
        }
        // the other enemies get SW:Pain on the move
        for (Player* e : c.enemies)
            if (e != t && swp && !InBreakableCc(e) && !DamageImmune(e) && !e->HasAura(swp, bot->GetGUID()) &&
                Dist(bot, e) < 30.0f && Los(bot, e) && Cast(c, e, P_SWP, "sw:pain (2nd)"))
                return true;
        if (moving && Hp(bot) > 50.0f && Cast(c, t, S_SWD, "sw:death (moving)"))
            return true;
        return false;
    }

    bool ShadowKick(Ctx& c, Player*, Player*, float) { return CasterKick(c, S_SILENCE, "silence (cast)"); }

    RangedSpec const SPEC_PRIEST_SHADOW = {&KIT_SHADOW, &ShadowRotation, nullptr, &ShadowMaintain, nullptr, &ShadowKick};
}  // namespace BrainImpl
