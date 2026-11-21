/*
 * mod-bot-tactics - PvP brain: Retribution paladin = MELEE role + KIT_RET + this rotation.
 * Seal upkeep, Hammer of Wrath < 20%, Judgement, Crusader Strike, Divine Storm (never next to our breakable CC),
 * Exorcism / Flash of Light only on an Art of War proc (instant), Cleanse a teammate's magic CC, Hand of Freedom /
 * Protection / Lay on Hands via the kit, Divine Plea when low on mana and safe.
 *
 * Ret R1 (ret.fable bits, FABLE_RET_R1.md; all off by default): hard-cast heals where nothing can stop them (under
 * our Divine Shield, under our Hammer of Justice, inside our Repentance), Avenging Wrath once the bubble is used,
 * Hammer of Justice before the kill window, a root is answered with Hand of Freedom / Cleanse (the medallion stays
 * for Deep Freeze), Sacred Shield whenever we are attacked.
 */

namespace BrainImpl
{
    enum : uint32
    {
        RT_HOLYLIGHT = 635, RT_WRATH_MARK = 61987, RT_SHIELD_MARK = 61988, RT_BLINK = 1953
    };

    // ret.fable bits (Ret R1; all off by default)
    enum : uint32
    {
        RF_BUBBLE_HEAL = 1,  // under our Divine Shield: Holy Light / Flash of Light below ret.bubble_heal_hp
        RF_REPENT = 2,       // 1v1, below ret.window_heal_hp: Repentance, heals while it lasts
        RF_WRATH = 4,        // Avenging Wrath once the bubble is used (Forbearance / on cooldown)
        RF_HOJ = 8,          // Hammer of Justice before the kill window; heals under it when hurt
        RF_ROOT = 16,        // a root: Hand of Freedom / Cleanse (the GCD is waited out), not the medallion
        RF_SACRED = 32,      // Sacred Shield whenever we are attacked (+ duel countdown, Prebuff.h)
        RF_WRATH_OPEN = 64   // Avenging Wrath with the bubble ready: our Hammer of Justice holds the target, we > 80%
    };
    uint32 RetBits(Ctx& c) { return uint32(Pm(c, PRM_RET_FABLE)); }

    // ms left of our own stun (Hammer of Justice) on u; 0 = none
    int32 RetStunLeft(Ctx& c, Unit* u)
    {
        int32 best = 0;
        for (AuraEffect const* eff : u->GetAuraEffectsByType(SPELL_AURA_MOD_STUN))
            if (eff->GetCasterGUID() == c.bot->GetGUID())
                best = std::max(best, eff->GetBase()->GetDuration());
        return best;
    }

    // ms left of our Repentance on the lone enemy (1v1 only); 0 = none
    int32 RetRepentLeft(Ctx& c)
    {
        if (c.enemies.size() != 1)
            return 0;
        uint32 id = Rank(c, R_REPENT);
        Aura* a = id ? c.enemies[0]->GetAura(id, c.bot->GetGUID()) : nullptr;
        return a ? a->GetDuration() : 0;
    }

    // a magic root on u that still holds (Frost Nova, Freeze, Entangling Roots): Cleanse takes it
    bool RetMagicRoot(Unit* u)
    {
        for (AuraEffect const* eff : u->GetAuraEffectsByType(SPELL_AURA_MOD_ROOT))
            if (eff->GetSpellInfo()->Dispel == DISPEL_MAGIC && eff->GetBase()->GetDuration() > 1500)
                return true;
        return false;
    }

    // A heal that finishes inside windowMs, where nothing can stop the cast (our bubble / our stun / our Repentance):
    // the Art of War instant first, Holy Light, else Flash of Light.
    bool RetWindowHeal(Ctx& c, Player* who, int32 windowMs, char const* holyLight, char const* flash)
    {
        Player* bot = c.bot;
        if ((bot->HasAura(R_ARTOFWAR) || bot->HasAura(R_ARTOFWAR1)) && Cast(c, who, R_FLASH, "flash of light (art of war)"))
            return true;
        for (uint32 first : {uint32(RT_HOLYLIGHT), uint32(R_FLASH)})
        {
            uint32 id = Rank(c, first);
            SpellInfo const* si = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
            if (!si || int32(si->CalcCastTime(bot)) + 300 > windowMs)
                continue;
            if (Cast(c, who, first, first == RT_HOLYLIGHT ? holyLight : flash))
                return true;
        }
        return false;
    }

    // Cast `first` on ourselves; when only the global cooldown is in the way the tick is held for it (true), so the
    // role layer does not answer the root with the medallion in the meantime (R1 replay: seal at the duel start, the
    // Water Elemental's Freeze 0.8 s later, Every Man for Himself 0.1 s after that - with Hand of Freedom ready).
    bool RetCastOrWait(Ctx& c, uint32 first, char const* what, char const* wait)
    {
        Player* bot = c.bot;
        uint32 id = Rank(c, first);
        SpellInfo const* si = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
        if (!si || bot->HasSpellCooldown(id))
            return false;
        if (Cast(c, bot, first, what))
            return true;
        if (si->StartRecoveryTime && bot->GetGlobalCooldownMgr().HasGlobalCooldown(si))
        {
            Act(c, wait);
            return true;
        }
        return false;
    }

    // ret.fable bit 8: a reason for Hammer of Justice before the kill window (nullptr = keep it)
    char const* RetHojWhy(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        // a cast worth the stun: a CC or a heal (the hammer interrupts it)
        Spell* sp = t->GetCurrentSpell(CURRENT_GENERIC_SPELL);
        if (sp && sp->GetCastTime() >= 1000 && sp->GetCastTimeRemaining() > 300 &&
            (BtPvp::IsCcSpell(sp->GetSpellInfo()) || sp->GetSpellInfo()->IsPositive()))
            return "hammer of justice (interrupt)";
        // a mage Blinks out of a stun: only while we saw the Blink go out
        if (t->getClass() == CLASS_MAGE && SeenCdLeft(t, RT_BLINK) < 3000)
            return nullptr;
        if (uint32 aw = Rank(c, R_AVENGING))
            if (bot->HasAura(aw) && bot->IsWithinMeleeRange(t))
                return "hammer of justice (avenging wrath)";
        bool onUs = false;
        for (Player* a : c.allies)
            if (t->GetVictim() == a || t->GetTarget() == a->GetGUID())
                onUs = true;
        if (!onUs)
            return nullptr;
        if (GuardBurst(t))
            return "hammer of justice (enemy burst)";
        if (Hp(bot) < Pm(c, PRM_RET_WINDOW_HEAL_HP) && Hp(t) > 25.0f)
            return "hammer of justice (to heal)";
        return nullptr;
    }

    bool RetMaintain(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        uint32 const bits = RetBits(c);
        // ret.fable bit 1: under Divine Shield nothing interrupts or pushes back a cast and we hit for half: heal up
        // (R1 replays: bubble at 34%, 64% when it ended - potions and Art of War procs -, the enemy lost 12%)
        if ((bits & RF_BUBBLE_HEAL) && bot->HasAura(A_DIVINE_SHIELD))
        {
            Aura* sh = bot->GetAura(A_DIVINE_SHIELD);
            Player* low = bot;
            for (Player* a : c.allies)
                if (Hp(a) < Hp(low) && Dist(bot, a) < 38.0f && Los(bot, a))
                    low = a;
            if (Hp(low) < Pm(c, PRM_RET_BUBBLE_HEAL_HP) &&
                RetWindowHeal(c, low, sh ? sh->GetDuration() : 0, "holy light (divine shield)", "flash of light (divine shield)"))
                return true;
        }
        // ret.fable bit 2: the lone enemy sits in our Repentance - heal while it lasts (ahead of the bandage / the
        // one Flash of Light of the shared CC window)
        if ((bits & RF_REPENT) && Hp(bot) < 90.0f)
        {
            int32 left = RetRepentLeft(c);
            if (left > 0 && RetWindowHeal(c, bot, left, "holy light (repentance)", "flash of light (repentance)"))
                return true;
        }
        // ret.fable bit 8: 1v1, our Hammer of Justice holds the target and we are the one losing - heal under it
        if ((bits & RF_HOJ) && t && c.enemies.size() == 1 && Hp(bot) < Pm(c, PRM_RET_WINDOW_HEAL_HP) && Hp(t) > 25.0f)
        {
            int32 left = RetStunLeft(c, t);
            if (left > 0 && RetWindowHeal(c, bot, left, "holy light (hammer of justice)", "flash of light (hammer of justice)"))
                return true;
        }
        // ret.fable bit 16: a root with the target out of reach is answered with Hand of Freedom, then Cleanse (a magic
        // root); the medallion / Every Man for Himself stay for a stun (R1: 421 Deep Freezes in 288 Frost mage duels,
        // 2 broken - both breaks went on a root / snare in the first 5 s). Vs a mage a snare is never trinketed.
        if ((bits & RF_ROOT) && t && !bot->IsWithinMeleeRange(t))
        {
            if (Rooted(bot))
            {
                if (RetCastOrWait(c, R_HOF, "freedom self (root)", "wait: hand of freedom (gcd)"))
                    return true;
                if (RetMagicRoot(bot) && RetCastOrWait(c, R_CLEANSE, "cleanse self (root)", "wait: cleanse (gcd)"))
                    return true;
            }
            else if (t->getClass() == CLASS_MAGE && c.s->deadZoneSince)
                c.s->deadZoneSince = c.now;
        }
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
        // ret.fable bit 32: also vs a caster / hunter (anyone targeting us), not only a melee in reach
        uint32 sacred = Rank(c, R_SACRED);
        bool hit = MeleeOn(c, bot, 8.0f) != nullptr;
        if (!hit && (bits & RF_SACRED))
            for (Player* e : c.enemies)
                if (!Controlled(e) && !InBreakableCc(e) && (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()) &&
                    Dist(e, bot) < 40.0f)
                    hit = true;
        if (sacred && !bot->HasAura(sacred) && hit && Cast(c, bot, R_SACRED, "sacred shield"))
            return true;
        float mana = ManaPct(bot);
        if (mana < Pm(c, PRM_RET_PLEA_MANA) && !MeleeOn(c, bot, 10.0f) && Cast(c, bot, R_PLEA, "divine plea"))
            return true;
        return false;
    }

    bool RetTricks(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        uint32 const bits = RetBits(c);
        bool aow = bot->HasAura(R_ARTOFWAR) || bot->HasAura(R_ARTOFWAR1);
        // Cleanse a teammate's magic CC (fear / poly / root) - e.g. a Psychic Scream on our partner
        for (Player* a : c.allies)
            if (a != bot && Controlled(a) && DispelUseful(a, true) && Cast(c, a, R_CLEANSE, "cleanse partner cc"))
                return true;
        bool hittable = t && !InBreakableCc(t) && !DamageImmune(t);
        // ret.fable bits 4 / 64: Avenging Wrath. The role layer holds it while the bubble is ready (it locks Divine
        // Shield for 30 s) and, with the bubble used, for the 2 min of Forbearance as well: 0 casts in 288 Frost mage
        // and 167 Unholy duels. With the bubble used there is nothing left to lock - it goes out on contact (bit 4).
        // Bit 64: also with the bubble ready while our Hammer of Justice holds the target and we are healthy.
        if ((bits & (RF_WRATH | RF_WRATH_OPEN)) && hittable && bot->IsWithinMeleeRange(t) && Hp(t) > 15.0f &&
            !bot->HasAura(RT_WRATH_MARK) && !bot->HasAura(RT_SHIELD_MARK))
        {
            uint32 bub = Rank(c, R_BUBBLE);
            bool bubbleUsed = !bub || bot->HasAura(R_FORBEARANCE) || bot->GetSpellCooldownDelay(bub) > 30000;
            if ((bits & RF_WRATH) && bubbleUsed && Cast(c, bot, R_AVENGING, "avenging wrath (bubble used)"))
                return true;
            if ((bits & RF_WRATH_OPEN) && Hp(bot) > 80.0f && RetStunLeft(c, t) >= 3000 &&
                Cast(c, bot, R_AVENGING, "avenging wrath (hammer of justice)"))
                return true;
        }
        // ret.fable bit 8: Hammer of Justice before the kill window (R1: first hammer at 43 s vs a Frost mage, 30-35 s
        // vs Unholy, at 41% enemy HP; 0.6-0.8 per lost duel - in the lost duels the enemy ended at 52%)
        if ((bits & RF_HOJ) && hittable && !Controlled(t) && !t->HasAura(D_IBF))
            if (char const* why = RetHojWhy(c, t))
                if (Cast(c, t, R_HOJ, why))
                    return true;
        // ret.fable bit 2: 1v1 and losing, the hammer is not there: Repentance (nothing of ours ticks on the target
        // that would break it), then RetMaintain heals while it lasts
        if ((bits & RF_REPENT) && hittable && c.enemies.size() == 1 && !Controlled(t) &&
            Hp(bot) < Pm(c, PRM_RET_WINDOW_HEAL_HP) && Hp(t) > 30.0f && ManaPct(bot) > 20.0f && !bot->HasAura(A_DIVINE_SHIELD))
        {
            bool dot = false;
            for (AuraEffect const* eff : t->GetAuraEffectsByType(SPELL_AURA_PERIODIC_DAMAGE))
                if (eff->GetCasterGUID() == bot->GetGUID())
                    dot = true;
            if (!dot && Cast(c, t, R_REPENT, "repentance (to heal)"))
                return true;
        }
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
