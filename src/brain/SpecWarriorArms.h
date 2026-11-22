/*
 * mod-bot-tactics - PvP brain: Arms warrior = MELEE role + KIT_ARMS + this rotation.
 * Mortal Strike on cooldown at the highest known rank (playerbots casts it ~1.5/min, half rank 1), Overpower on
 * every proc, Rend kept up (Taste for Blood), Execute < 20%, Heroic Strike as rage dump, Sweeping Strikes with two
 * enemies in reach, Disarm vs a bursting / healer-training melee, Bloodrage for rage.
 */

namespace BrainImpl
{
    // Arms R1 (FABLE_ARMS_R1.md): Sudden Death proc buff; rogue Evasion (every melee ability but Overpower is dodged)
    uint32 const ARMS_SUDDEN_DEATH_BUFF = 52437;
    bool ArmsEvading(Unit* u) { return u->HasAura(5277) || u->HasAura(26669); }

    // arms.shatter_swap: an enemy sits in Divine Shield / Ice Block (>= 3 s left, in reach) and Shattering Throw is ready,
    // but CastM never swaps for it out of berserker stance (25 rage > the 10 a swap keeps) and Bloodrage is not pressed
    // without a target. Battle stance + Bloodrage (10 + 20 rage), the stance is held for the throw.
    void ArmsShatterPrep(Ctx& c)
    {
        Player* bot = c.bot;
        uint32 st = Rank(c, W_SHATTER);
        if (!st || bot->HasSpellCooldown(st))
            return;
        uint32 form = bot->GetShapeshiftForm();
        for (Player* e : c.enemies)
        {
            Aura* imm = e->GetAura(A_DIVINE_SHIELD);
            if (!imm)
                imm = e->GetAura(A_ICE_BLOCK);
            if (!imm || imm->GetDuration() < 3000 || Dist(bot, e) > 28.0f || !Los(bot, e))
                continue;
            bool bloodrage = bot->HasSpell(W_BLOODRAGE) && !bot->HasSpellCooldown(W_BLOODRAGE);
            if (form == FORM_BATTLESTANCE)
            {
                if (bot->GetPower(POWER_RAGE) < 250 && bloodrage)
                    Cast(c, bot, W_BLOODRAGE, "bloodrage (for shattering throw)");
            }
            else if (bloodrage && c.now - c.s->lastStanceMs > 1200 && (!StanceHeld(c) || c.s->stanceFor == st) &&
                     bot->HasSpell(W_BATTLE) && bot->CastSpell(bot, W_BATTLE, false) == SPELL_CAST_OK)
            {
                c.s->lastStanceMs = c.now;
                c.s->stanceFor = st;
                c.s->stanceForUntil = c.now + 3000;
                Act(c, "battle stance (for shattering throw)");
                Cast(c, bot, W_BLOODRAGE, "bloodrage (for shattering throw)");
            }
            return;
        }
    }

    bool ArmsMaintain(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        if (Pm(c, PRM_ARMS_SHATTER_SWAP) >= 0.5f)
            ArmsShatterPrep(c);
        // a stance is always needed (prep may leave us in none / defensive): battle
        uint32 form = bot->GetShapeshiftForm();
        if (form != FORM_BATTLESTANCE && form != FORM_BERSERKERSTANCE && c.now - c.s->lastStanceMs > 1200 &&
            !StanceHeld(c) && bot->HasSpell(W_BATTLE) && bot->CastSpell(bot, W_BATTLE, false) == SPELL_CAST_OK)
        {
            c.s->lastStanceMs = c.now;
            Act(c, "battle stance");
        }
        // back to battle stance (Overpower / Charge) a while after a berserker-only spell
        if (form == FORM_BERSERKERSTANCE && c.now - c.s->lastStanceMs > uint32(Pm(c, PRM_ARMS_BATTLE_BACK_MS)) &&
            !StanceHeld(c) && bot->GetPower(POWER_RAGE) <= uint32(Pm(c, PRM_ARMS_BATTLE_BACK_RAGE) * 10.0f) &&
            bot->CastSpell(bot, W_BATTLE, false) == SPELL_CAST_OK)
        {
            c.s->lastStanceMs = c.now;
            Act(c, "battle stance (back)");
        }
        // arms.stance_keep: Disarm is cast from defensive stance (-10% damage done, no Overpower) - back to battle at once
        if (form == FORM_DEFENSIVESTANCE && Pm(c, PRM_ARMS_STANCE_KEEP) >= 0.5f && c.now - c.s->lastStanceMs > 1200 && !StanceHeld(c) &&
            bot->HasSpell(W_BATTLE) && bot->CastSpell(bot, W_BATTLE, false) == SPELL_CAST_OK)
        {
            c.s->lastStanceMs = c.now;
            Act(c, "battle stance (from defensive)");
        }
        uint32 shout = Rank(c, W_BATTLESHOUT);
        if (shout && !HasMightBlessing(bot) && !bot->HasAura(shout) && !bot->HasAura(47436) && !bot->HasAura(469) && !bot->HasAura(47440) &&
            Cast(c, bot, W_BATTLESHOUT, "battle shout"))
            return true;
        if (t && bot->GetPower(POWER_RAGE) < uint32(Pm(c, PRM_ARMS_BLOODRAGE_RAGE) * 10.0f) && Hp(bot) > Pm(c, PRM_ARMS_BLOODRAGE_HP) &&
            Cast(c, bot, W_BLOODRAGE, "bloodrage"))
            return false;  // off-GCD
        return false;
    }

    bool ArmsTricks(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        // Disarm an enemy melee that is bursting or training our healer (not a DK / Ret in an immunity)
        for (Player* e : c.enemies)
        {
            if (!IsMeleeP(e) || Controlled(e) || PhysImmune(e) || !bot->IsWithinMeleeRange(e) ||
                e->HasAuraType(SPELL_AURA_MOD_DISARM) || e->HasAura(A_BLADESTORM))
                continue;
            // arms.dodge_play bit 2: Disarm is a melee ability - Evasion dodges it (1 min cooldown gone)
            if ((uint32(Pm(c, PRM_ARMS_DODGE_PLAY)) & 2u) && ArmsEvading(e))
                continue;
            bool burst = e->HasAura(1719) || e->HasAura(R_AVENGING) || e->HasAura(51271) || e->HasAura(12292) ||
                         e->HasAura(13750) || e->HasAura(49016);
            bool onHealer = c.healer && c.healer != bot && Dist(e, c.healer) <= 5.0f && Hp(c.healer) < Pm(c, PRM_ARMS_DISARM_HEALER_HP);
            // v108: also our own target whenever it has its weapon (v106 duel mirror: the old Arms disarmed us once per
            // duel, we disarmed it 0.47 times - 10 s of no weapon damage on our side only)
            bool weaponDmg = e == t && Hp(e) > Pm(c, PRM_ARMS_DISARM_TGT_HP) && e->getClass() != CLASS_HUNTER;
            // arms.r3 AR_DISARM: not on contact - with 20-35 rage right after a Mortal Strike (the two swaps lose nothing)
            if (weaponDmg && !burst && ArmsR3(c, AR_DISARM))
            {
                uint32 const msId = Rank(c, W_MORTAL);
                uint32 const rg = bot->GetPower(POWER_RAGE);
                weaponDmg = rg >= 200 && rg <= 350 && msId && bot->GetSpellCooldownDelay(msId) >= 2000 && c.s->engageMs &&
                            c.now - c.s->engageMs > 3000;
            }
            if ((burst || onHealer || weaponDmg || Hp(bot) < Pm(c, PRM_ARMS_DISARM_SELF_HP)) && BtPvp::DrAllows(e, Rank(c, W_DISARM)) &&
                CastM(c, e, W_DISARM, "disarm"))
                return true;
        }
        // Retaliation when a melee beats on us below 70% (battle stance; v108: was 50%, the old Arms casts it every duel);
        // v110: at once vs a melee in contact (a 1v1 warrior fight lasts ~25 s: below 70% it came too late, 0.5 per
        // fight vs the old Arms 1.0)
        if ((Hp(bot) < Pm(c, PRM_ARMS_RETAL_HP) || (c.enemies.size() == 1 && Pm(c, PRM_ARMS_RETAL_1V1) >= 0.5f)) && MeleeOn(c, bot, 5.0f) && CastM(c, bot, W_RETALIATION, "retaliation"))
            return true;
        // v108: Intimidating Shout as a defensive when low and a melee is on us (time for Enraged Regeneration / a
        // potion): the rotation does not hit a target in our breakable CC
        if (Hp(bot) < Pm(c, PRM_ARMS_INTIM_HP))
            if (Player* m = MeleeOn(c, bot, 6.0f))
                if (!FearImmune(m) && !PhysImmune(m) && BtPvp::DrAllows(m, Rank(c, W_INTIMIDATE)) && CastM(c, m, W_INTIMIDATE, "intimidating shout (defensive)"))
                    return true;
        // Sweeping Strikes with two enemies in reach (off-GCD)
        int n = 0;
        for (Player* e : c.enemies)
            if (bot->IsWithinMeleeRange(e) && !InBreakableCc(e))
                ++n;
        if (n >= 2 && !OurCcNear(c, 8.0f))
            CastM(c, bot, W_SWEEPING, "sweeping strikes");
        return false;
    }

    bool ArmsRotation(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        uint32 rage = bot->GetPower(POWER_RAGE) / 10;
        // kiting target out of reach: Heroic Throw (30 yd, 1 min cd; the Prot brain has it, Arms never threw)
        if (!bot->IsWithinMeleeRange(t) && Dist(bot, t) > Pm(c, PRM_ARMS_THROW_MIN_YD) && CastM(c, t, W_HEROIC_THROW, "heroic throw"))
            return true;
        // arms.r3 AR_OPCAST: Unrelenting Assault - an Overpower on a casting target halves its spell damage and healing
        // for 6 s; a Taste for Blood proc (60503, 9 s) on a caster waits for that cast while it has > 4 s left
        bool opHold = false;
        if (ArmsR3(c, AR_OPCAST) && !PhysImmune(t))
        {
            Spell* cs = t->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            bool casting = cs && cs->getState() == SPELL_STATE_PREPARING && cs->GetCastTime() >= 500 && cs->GetCastTimeRemaining() > 100;
            if (!casting && t->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
                casting = true;
            if (casting && CastM(c, t, W_OVERPOWER, "overpower (casting target)"))
                return true;
            if (!casting && !IsMeleeP(t) && !ArmsEvading(t) && Hp(t) > 25.0f)
                if (Aura* tfb = bot->GetAura(60503))
                    opHold = tfb->GetDuration() > 4000;
        }
        if (Hp(t) < Pm(c, PRM_ARMS_EXECUTE_HP) && CastM(c, t, W_EXECUTE, "execute"))
            return true;
        // arms.dodge_play bit 1: Overpower (cannot be dodged, 5 rage) ahead of Mortal Strike under Evasion, and whenever
        // the healing debuff still holds >= 3 s (Mortal Strike uptime is not at stake)
        if (uint32(Pm(c, PRM_ARMS_DODGE_PLAY)) & 1u)
        {
            Aura* ms = t->GetAura(Rank(c, W_MORTAL), bot->GetGUID());
            if (!opHold && (ArmsEvading(t) || (ms && ms->GetDuration() >= 3000 && !ArmsMsReserve(c, t, 5))) && CastM(c, t, W_OVERPOWER, "overpower (first)"))
                return true;
        }
        // arms.ms_uptime: a Mortal Strike that a spender was held back for in the last 3 s
        if (CastM(c, t, W_MORTAL, c.s->armsReserveMs && c.now - c.s->armsReserveMs < 3000 ? "mortal strike (reserved)" : "mortal strike"))
        {
            c.s->armsReserveMs = 0;
            return true;
        }
        if (!opHold && !ArmsMsReserve(c, t, 5) && CastM(c, t, W_OVERPOWER, "overpower"))
            return true;
        // arms.sudden_death: Execute on the proc at any HP - after Mortal Strike / Overpower, and only while Mortal
        // Strike is >= 1.5 s away or rage is plenty (the Execute drains rage down to the 10 the talent keeps)
        if (Pm(c, PRM_ARMS_SUDDEN_DEATH) >= 0.5f && bot->HasAura(ARMS_SUDDEN_DEATH_BUFF) && !PhysImmune(t) && !ArmsEvading(t) &&
            !ArmsMsReserve(c, t, 1000))
        {
            uint32 msId = Rank(c, W_MORTAL);
            if ((rage >= 60 || (msId && bot->GetSpellCooldownDelay(msId) >= 1500)) && CastM(c, t, W_EXECUTE, "execute (sudden death)"))
                return true;
        }
        uint32 rend = Rank(c, W_REND);
        if (rend && !t->HasAura(rend, bot->GetGUID()) && !PhysImmune(t) && Hp(t) > Pm(c, PRM_ARMS_REND_MIN_HP) && !ArmsMsReserve(c, t, 10) && CastM(c, t, W_REND, "rend"))
            return true;
        // Slam only with an instant proc (Bloodsurge-like aura 46916); Victory Rush when it lights up
        if (bot->HasAura(46916) && CastM(c, t, W_SLAM, "slam (instant)"))
            return true;
        if (CastM(c, t, W_VICTORY, "victory rush"))
            return true;
        // Heroic Strike: next-swing rage dump (off-GCD), keep rage for Mortal Strike / Pummel
        // (arms.r3 AR_RAGE: a real dump only - 65 rage, or 50 while Mortal Strike is 3+ s away)
        uint32 hsRage = uint32(Pm(c, PRM_ARMS_HS_RAGE));
        if (ArmsR3(c, AR_RAGE))
        {
            uint32 const msId = Rank(c, W_MORTAL);
            hsRage = msId && bot->GetSpellCooldownDelay(msId) >= 3000 ? 50 : 65;
        }
        if (rage >= hsRage && bot->IsWithinMeleeRange(t) && !bot->GetCurrentSpell(CURRENT_MELEE_SPELL) &&
            !ArmsMsReserve(c, t, 15))
            Cast(c, t, W_HEROIC, "heroic strike (rage dump)");
        return false;
    }

    MeleeSpec const SPEC_WARRIOR_ARMS = {&KIT_ARMS, &ArmsRotation, &ArmsMaintain, &ArmsTricks};
}  // namespace BrainImpl
