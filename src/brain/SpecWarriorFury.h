/*
 * mod-bot-tactics - PvP brain: Fury warrior = MELEE role + KIT_FURY + this rotation.
 * Berserker stance home (Charge / Overpower dance through CastM, back after 3 s), Bloodthirst on cooldown, Whirlwind,
 * instant Slam on Bloodsurge, Execute < 20%, Victory Rush, Heroic Strike as rage dump; Heroic Fury off roots / snares
 * (it also resets Intercept), Death Wish / Recklessness as burst, Disarm vs a weapon class, Intimidating Shout /
 * Piercing Howl via the kit, Berserker Rage pre-fear and as rage.
 *
 * fury.fable bits (Fury R1, FABLE_FURY_R1.md; default 0 = the rules above):
 *    1 battle stance (+ Bloodrage) for Shattering Throw while an enemy sits in Divine Shield / Ice Block
 *    2 Heroic Fury only on a root that holds, or on a snare when it gives the Intercept back; no medallion on a Frost
 *      mage's root (RoleMelee.h) - it is kept for Deep Freeze
 *    4 Intimidating Shout on a caster inside 8 yd that we cannot reach (snared / rooted, Intercept has an 8 yd minimum)
 *    8 Recklessness only in the kill window (RoleMelee.h); berserker stance right after the opening Charge
 *   16 Berserker Rage as rage (Improved Berserker Rage) whenever no fear class is around, not only below 20 rage
 *   32 no Disarm into Evasion and none on a shapeshifted druid
 */

namespace BrainImpl
{
    enum : uint32
    {
        WF_BLOODTHIRST = 23881, WF_WHIRLWIND = 1680, WF_DEATHWISH = 12292, WF_HEROICFURY = 60970, WF_BLOODSURGE = 46916
    };
    enum : uint32 { FF_SHATTER = 1, FF_ROOTS = 2, FF_SHOUTGAP = 4, FF_RECK = 8, FF_RAGE = 16, FF_DISARM = 32 };

    Kit MakeFuryKit()
    {
        Kit k;
        k.interrupt[0] = W_PUMMEL;
        k.ccHealer[0] = W_INTIMIDATE;
        k.ccShort = W_INTIMIDATE;
        k.slowMelee = W_HAMSTRING;
        k.slowAoe = W_HOWL;
        // Intercept only: Fury has no Juggernaut, so Charge is out-of-combat only (FuryMaintain opens with it). As an
        // in-combat gap closer it swapped to battle stance, failed, and swapped back 3 s later (rage clamp, no Intercept
        // meanwhile): mv1 Fury vs Frost mage sparring 12-20, ~2k damage in the lost rounds.
        k.gapCloser[0] = W_INTERCEPT;
        k.defMinor = W_ENRAGED_REGEN;
        k.antiFear = W_BERSERKER;
        k.burst[0] = WF_DEATHWISH;
        k.burst[1] = W_RECKLESS;
        k.immunityBreak = W_SHATTER;
        k.disarm = W_DISARM;
        return k;
    }
    Kit const KIT_FURY = MakeFuryKit();

    // fury.fable FF_SHATTER: an enemy sits in Divine Shield / Ice Block (>= 3 s left, in reach) and Shattering Throw is
    // ready. CastM never swaps for it out of berserker stance (25 rage > the swap estimate). Fury R1: 28 Divine Shields
    // in 48 duels vs Ret, the paladin went from 32% to 64% inside them, 0 Shattering Throws, 0 casts of any kind.
    // Battle stance when the rage a swap keeps (+ Bloodrage) pays for the throw; the stance is held for it.
    void FuryShatterPrep(Ctx& c)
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
            uint32 rage = bot->GetPower(POWER_RAGE);
            if (form == FORM_BATTLESTANCE)
            {
                if (rage < 250 && bloodrage)
                    Cast(c, bot, W_BLOODRAGE, "bloodrage (for shattering throw)");
            }
            else if (std::min(rage, StanceKeepRage(bot)) + (bloodrage ? 200u : 0u) >= 250 && c.now - c.s->lastStanceMs > 1200 &&
                     (!StanceHeld(c) || c.s->stanceFor == st) && !(c.s->swapBlockSpell == st && c.now < c.s->swapBlockUntil) &&
                     bot->HasSpell(W_BATTLE) &&
                     bot->CastSpell(bot, W_BATTLE, false) == SPELL_CAST_OK)
            {
                c.s->lastStanceMs = c.now;
                c.s->stanceFor = st;
                c.s->stanceForUntil = c.now + 3000;
                Act(c, "battle stance (for shattering throw)");
                if (bot->GetPower(POWER_RAGE) < 250)
                    Cast(c, bot, W_BLOODRAGE, "bloodrage (for shattering throw)");
            }
            return;
        }
    }

    bool FuryMaintain(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        uint32 const ff = FuryBits(c);
        if (ff & FF_SHATTER)
            FuryShatterPrep(c);
        // opener: Charge while still out of combat (it needs battle stance; the 3 s rule below swaps back)
        if (t && !bot->IsInCombat() && Dist(bot, t) > 8.0f && Dist(bot, t) < 25.0f && CastM(c, t, W_CHARGE, "charge (opener)"))
            return true;
        uint32 form = bot->GetShapeshiftForm();
        // home stance: berserker (from none / defensive at once, from battle 3 s after the last stance swap)
        // FF_RECK / FF_SHATTER: with Recklessness held back (or after a Shattering Throw) nothing swaps us out of battle
        // stance (no Whirlwind there) - in combat berserker stance comes back at once, whatever the rage
        bool const homeNow = (ff & (FF_RECK | FF_SHATTER)) && form == FORM_BATTLESTANCE && bot->IsInCombat();
        if (form != FORM_BERSERKERSTANCE && c.now - c.s->lastStanceMs > (form == FORM_BATTLESTANCE && !homeNow ? uint32(Pm(c, PRM_FURY_ZERKER_BACK_MS)) : 1200u) &&
            !StanceHeld(c) &&
            (homeNow || bot->GetPower(POWER_RAGE) <= uint32(Pm(c, PRM_FURY_ZERKER_RAGE) * 10.0f)) && bot->HasSpell(W_ZERKER) && bot->CastSpell(bot, W_ZERKER, false) == SPELL_CAST_OK)
        {
            c.s->lastStanceMs = c.now;
            Act(c, "berserker stance");
        }
        uint32 shout = Rank(c, W_BATTLESHOUT);
        if (shout && !HasMightBlessing(bot) && !bot->HasAura(shout) && !bot->HasAura(47436) && !bot->HasAura(469) && !bot->HasAura(47440) &&
            Cast(c, bot, W_BATTLESHOUT, "battle shout"))
            return true;
        if (t && bot->GetPower(POWER_RAGE) < uint32(Pm(c, PRM_FURY_BLOODRAGE_RAGE) * 10.0f) && Hp(bot) > Pm(c, PRM_FURY_BLOODRAGE_HP))
        {
            Cast(c, bot, W_BLOODRAGE, "bloodrage");
            // Berserker Rage for rage when no fear class is around to save it for
            bool fearer = false;
            for (Player* e : c.enemies)
                if (e->getClass() == CLASS_PRIEST || e->getClass() == CLASS_WARLOCK || e->getClass() == CLASS_WARRIOR)
                    fearer = true;
            if (!fearer)
                Cast(c, bot, W_BERSERKER, "berserker rage (rage)");
        }
        // FF_RAGE: Improved Berserker Rage is 20 rage every 30 s - in melee, below 70 rage, when no fear class is around to
        // save it for (Fury R1 vs Ret: 0.1 Berserker Rages per 45 s duel)
        if (t && (ff & FF_RAGE) && bot->IsWithinMeleeRange(t) && bot->GetPower(POWER_RAGE) < 700 && !DamageImmune(t) &&
            (Hp(bot) > 70.0f || OnCd(bot, Rank(c, W_ENRAGED_REGEN))))  // below: it is the enrage for Enraged Regeneration
        {
            bool fearer = false;
            for (Player* e : c.enemies)
                if (e->getClass() == CLASS_PRIEST || e->getClass() == CLASS_WARLOCK || e->getClass() == CLASS_WARRIOR)
                    fearer = true;
            if (!fearer)
                Cast(c, bot, W_BERSERKER, "berserker rage (rage)");
        }
        if (ff & FF_ROOTS)
        {
            // Heroic Fury removes roots only (not snares) and resets Intercept. Fury R1 vs Frost mage: it went out on a
            // Frostbolt snare at 7 s in 8 of 16 duels, the Frost Nova 0.6 s later took the medallion. Now: a root that
            // still holds 1.5 s, or a snare when the reset gives an Intercept we can use at once (8+ yd, > 3 s cooldown).
            if (t && !bot->IsWithinMeleeRange(t) && !DamageImmune(t))
            {
                bool held = false;
                for (AuraEffect const* eff : bot->GetAuraEffectsByType(SPELL_AURA_MOD_ROOT))
                    if (eff->GetBase()->GetDuration() > 1500)
                        held = true;
                uint32 icpt = Rank(c, W_INTERCEPT);
                bool reset = icpt && Slowed(bot) && !Rooted(bot) && Dist(bot, t) > 8.5f && Dist(bot, t) < 24.0f && Los(bot, t) &&
                             bot->GetSpellCooldownDelay(icpt) > 3000;
                if ((held || reset) && Cast(c, bot, WF_HEROICFURY, held ? "heroic fury (root)" : "heroic fury (intercept reset)"))
                    return false;  // off-GCD
            }
        }
        // Heroic Fury off a root / snare while the target is out of reach (it also resets Intercept)
        else if (t && Slowed(bot) && !bot->IsWithinMeleeRange(t) && Dist(bot, t) > 6.0f && Cast(c, bot, WF_HEROICFURY, "heroic fury"))
            return false;  // off-GCD
        return false;
    }

    bool FuryTricks(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        // ml9: Retaliation counters attacks from the front only - no swing from the front, walk behind (ml8 Fury vs Arms
        // sparring 14-18: ~7 attacks into each 12 s Retaliation from the front; Sub / Feral already step behind it)
        if (t && t->HasAura(W_RETALIATION) && !t->isInBack(bot) && Dist(bot, t) < 8.0f && !Controlled(t))
        {
            if (bot->GetVictim())
                bot->AttackStop();
            if (!Rooted(bot))
            {
                float o = t->GetOrientation() + float(M_PI);
                MoveTo(c, t->GetPositionX() + std::cos(o) * 1.5f, t->GetPositionY() + std::sin(o) * 1.5f, t->GetPositionZ(),
                       "behind (retaliation)");
            }
            return true;
        }
        for (Player* e : c.enemies)
        {
            if (!IsMeleeP(e) || Controlled(e) || PhysImmune(e) || !bot->IsWithinMeleeRange(e) ||
                e->HasAuraType(SPELL_AURA_MOD_DISARM) || e->HasAura(A_BLADESTORM))
                continue;
            // FF_DISARM: Evasion dodges it (two stance swaps for nothing), a cat / bear does not hit with its weapon
            if ((FuryBits(c) & FF_DISARM) && (e->HasAura(5277) || e->HasAura(26669) ||
                                              (e->getClass() == CLASS_DRUID && e->GetShapeshiftForm() != FORM_NONE)))
                continue;
            bool weaponDmg = e == t && Hp(e) > Pm(c, PRM_FURY_DISARM_TGT_HP) && e->getClass() != CLASS_HUNTER && e->getClass() != CLASS_DRUID;
            if ((weaponDmg || Hp(bot) < Pm(c, PRM_FURY_DISARM_SELF_HP)) && BtPvp::DrAllows(e, Rank(c, W_DISARM)) && CastM(c, e, W_DISARM, "disarm"))
                return true;
        }
        if (Hp(bot) < Pm(c, PRM_FURY_INTIM_HP))
            if (Player* m = MeleeOn(c, bot, 6.0f))
                if (!FearImmune(m) && !PhysImmune(m) && BtPvp::DrAllows(m, Rank(c, W_INTIMIDATE)) &&
                    CastM(c, m, W_INTIMIDATE, "intimidating shout (defensive)"))
                    return true;
        // FF_SHOUTGAP: a caster keeps us snared / rooted just out of reach (Fury R1 vs Frost mage: 63% of the duel at
        // 5-9 yd with 80+ rage, 1.9k damage per duel; Intercept needs 8 yd). Intimidating Shout holds the target in place
        // for the walk up; the CC window (CcWindow.h) then keeps us on it and hits as the fear ends.
        if (t && (FuryBits(c) & FF_SHOUTGAP) && !IsMeleeP(t) && !bot->IsWithinMeleeRange(t) && Dist(bot, t) <= 7.5f &&
            Slowed(bot) && Los(bot, t) && !Controlled(t) && !InBreakableCc(t) && !FearImmune(t) && !DamageImmune(t) &&
            BtPvp::DrAllows(t, Rank(c, W_INTIMIDATE)) && CastM(c, t, W_INTIMIDATE, "intimidating shout (gap)"))
            return true;
        (void)killWindow;
        return false;
    }

    bool FuryRotation(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        uint32 rage = bot->GetPower(POWER_RAGE) / 10;
        if (!bot->IsWithinMeleeRange(t) && Dist(bot, t) > Pm(c, PRM_FURY_THROW_MIN_YD) && CastM(c, t, W_HEROIC_THROW, "heroic throw"))
            return true;
        if (Hp(t) < Pm(c, PRM_FURY_EXECUTE_HP) && CastM(c, t, W_EXECUTE, "execute"))
            return true;
        if (CastM(c, t, WF_BLOODTHIRST, "bloodthirst"))
            return true;
        if (bot->HasAura(WF_BLOODSURGE) && CastM(c, t, W_SLAM, "slam (bloodsurge)"))
            return true;
        if (bot->IsWithinMeleeRange(t) && !OurCcNear(c, 9.0f) && CastM(c, bot, WF_WHIRLWIND, "whirlwind"))
            return true;
        if (CastM(c, t, W_VICTORY, "victory rush"))
            return true;
        if (rage >= uint32(Pm(c, PRM_FURY_HS_RAGE)) && bot->IsWithinMeleeRange(t) && !bot->GetCurrentSpell(CURRENT_MELEE_SPELL))
            Cast(c, t, W_HEROIC, "heroic strike (rage dump)");
        (void)killWindow;
        return false;
    }

    MeleeSpec const SPEC_WARRIOR_FURY = {&KIT_FURY, &FuryRotation, &FuryMaintain, &FuryTricks};
}  // namespace BrainImpl
