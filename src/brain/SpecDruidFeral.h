/*
 * mod-bot-tactics - PvP brain: Feral (cat) druid = MELEE role + KIT_FERAL + these hooks.
 *
 *   form        always back into Cat Form; powershift (out of the form and back in, which drops roots / snares) when
 *               rooted or snared while the target is out of reach or runs; Dash on a runner
 *   stealth     out of combat: Prowl, approach (Feral Charge into the opener when it is ready), Pounce while the opening
 *               stun DR is free, else Ravage from behind; owns the tick while prowling (an auto attack would break it)
 *   rotation    Savage Roar upkeep, Mangle / Rake debuffs, Shred from behind, Rip at 5 points on a healthy target,
 *               Ferocious Bite at 5 points or to kill, Maim as a stun at 4+ points (DR aware) and as an interrupt;
 *               Tiger's Fury on low energy, Berserk as burst (also a fear immunity), Faerie Fire on stealth classes
 *   survival    Barkskin / Survival Instincts (kit), Predator's Swiftness: instant Healing Touch when low, instant
 *               Cyclone on the enemy healer in the kill window, instant Entangling Roots on a target that kites us
 */

namespace BrainImpl
{
    enum : uint32
    {
        FD_CAT = 768, FD_PROWL = 5215, FD_POUNCE = 9005, FD_RAVAGE = 6785, FD_SHRED = 5221, FD_MANGLE = 33876,
        FD_RAKE = 1822, FD_RIP = 1079, FD_BITE = 22568, FD_ROAR = 52610, FD_TIGER = 5217, FD_BERSERK = 50334,
        FD_MAIM = 22570, FD_CHARGE = 49376, FD_DASH = 1850, FD_SURVIVAL = 61336, FD_FFF = 16857, FD_BARKSKIN = 22812,
        FD_HT = 5185, FD_REGROWTH = 8936, FD_CYCLONE = 33786, FD_ROOTS = 339, FD_PREDSWIFT = 69369
    };

    Kit MakeFeralKit()
    {
        Kit k;
        k.gapCloser[0] = FD_CHARGE;
        k.defMajor = FD_SURVIVAL;
        k.defMinor = FD_BARKSKIN;
        k.burst[0] = FD_BERSERK;
        return k;
    }
    Kit const KIT_FERAL = MakeFeralKit();

    int32 FeralStunLeft(Unit* u)
    {
        int32 best = 0;
        for (AuraEffect const* eff : u->GetAuraEffectsByType(SPELL_AURA_MOD_STUN))
            best = std::max(best, eff->GetBase()->GetDuration());
        return best;
    }

    bool InCat(Player* bot) { return bot->GetShapeshiftForm() == FORM_CAT; }

    // Out of the current form and straight back into Cat Form: drops roots / snares (shapeshift immunity)
    bool Powershift(Ctx& c, char const* why)
    {
        Player* bot = c.bot;
        uint32 cat = Rank(c, FD_CAT);
        if (!cat || !Ready(c, cat))
            return false;
        if (bot->GetShapeshiftForm() != FORM_NONE)
            bot->RemoveAurasByType(SPELL_AURA_MOD_SHAPESHIFT);
        return Cast(c, bot, FD_CAT, why);
    }

    // instant nature spell with Predator's Swiftness: leaves Cat Form (Maintain shifts back next tick)
    bool SwiftCast(Ctx& c, Unit* t, uint32 spell, char const* what)
    {
        Player* bot = c.bot;
        if (!bot->HasAura(FD_PREDSWIFT) || !Rank(c, spell))
            return false;
        uint32 id = Rank(c, spell);
        SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
        if (!si || (t != bot && (Dist(bot, t) > si->GetMaxRange(t->IsFriendlyTo(bot) || t == bot, bot) - 0.5f || !Los(bot, t))))
            return false;
        // ml3: only leave the form when the spell goes out now (ml2: the form dropped on the GCD, the heal failed and the
        // druid stood in caster form)
        if (bot->HasSpellCooldown(id) || bot->GetGlobalCooldownMgr().HasGlobalCooldown(si) || Casting(bot))
            return false;
        if (t != bot && bot->IsHostileTo(t) && BtPvp::IsCcSpell(si) && (t->IsImmunedToSpell(si, bot) || !BtPvp::DrAllows(t, id)))
            return false;
        if (bot->GetShapeshiftForm() != FORM_NONE)
            bot->RemoveAurasByType(SPELL_AURA_MOD_SHAPESHIFT);
        return Cast(c, t, spell, what);
    }

    bool FeralProwlPhase(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        if (!t)
            for (Player* e : c.enemies)
                if (!t || Dist(bot, e) < Dist(bot, t))
                    t = e;
        SetState(c, St::Approach);
        if (!t)
        {
            for (Ctx::Ghost const& g : c.hidden)
                if (g.age < 10000)
                {
                    MoveTo(c, g.x, g.y, g.z, "prowl to last seen");
                    return true;
                }
            return true;
        }
        float d = Dist(bot, t);
        if (d > 8.0f && d < 25.0f && Cast(c, t, FD_CHARGE, "feral charge (opener)"))
            return true;
        if (bot->IsWithinMeleeRange(t))
        {
            if (!Controlled(t) && !PhysImmune(t) && BtPvp::DrAllows(t, FD_POUNCE) && Cast(c, t, FD_POUNCE, "pounce (opener)"))
                return true;
            if (t->isInBack(bot) && Cast(c, t, FD_RAVAGE, "ravage (opener)"))
                return true;
            if (c.now - c.s->stSince > 4000)
                return false;  // nothing works: break prowl with a normal attack
        }
        // a target at / over the fight-area edge: no clamped approach point, follow it directly (see ChaseOverEdge)
        if (ChaseOverEdge(c, t, "prowl chase (area edge)"))
            return true;
        bool behind = !BtPvp::DrAllows(t, FD_POUNCE) || Controlled(t);
        float x = t->GetPositionX(), y = t->GetPositionY(), z = t->GetPositionZ();
        if (behind && !t->isMoving())
        {
            float o = t->GetOrientation() + float(M_PI);
            x += std::cos(o) * 1.5f;
            y += std::sin(o) * 1.5f;
        }
        MoveTo(c, x, y, z, "prowl approach");
        return true;
    }

    bool FeralMaintain(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        if (bot->HasStealthAura())
            return FeralProwlPhase(c, t);
        // Cat Form whenever we are out of it (after a Predator's Swiftness heal, a fear, a reset)
        if (!InCat(bot))
        {
            if (Powershift(c, "cat form"))
                return true;
            return false;
        }
        Player* closest = nullptr;
        for (Player* e : c.enemies)
            if (!closest || Dist(bot, e) < Dist(bot, closest))
                closest = e;
        if (!bot->IsInCombat() && closest && Dist(bot, closest) > 8.0f && Cast(c, bot, FD_PROWL, "prowl"))
            return true;
        if (!t)
            return false;
        float d = Dist(bot, t);
        bool inMelee = bot->IsWithinMeleeRange(t);
        // powershift out of roots / snares when they cost us the target
        // ml3: only when the snare costs us the target (out of reach); in contact the warrior just re-Hamstrings
        if (!inMelee && d > 5.0f && Slowed(bot))
            if (ManaPct(bot) > 20.0f && Powershift(c, "powershift (root / snare)"))
                return true;
        if (!inMelee && d > 10.0f && t->isMoving() && !Slowed(bot) && Cast(c, bot, FD_DASH, "dash"))
            return false;
        // Retaliation counters attacks from the front only: no swing from the front, walk behind
        if (t->HasAura(W_RETALIATION) && !t->isInBack(bot) && d < 8.0f && !Controlled(t))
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
        return false;
    }

    bool FeralTricks(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        float hp = Hp(bot);
        // Predator's Swiftness: instant heal when low, else instant Cyclone on the healer (kill window) / Roots on a kiter
        if (bot->HasAura(FD_PREDSWIFT))
        {
            if (hp < 50.0f && SwiftCast(c, bot, FD_HT, "healing touch (swiftness)"))
                return true;
            if (killWindow && c.enemies.size() > 1)
                for (Player* e : c.enemies)
                    if (e != t && IsHealerP(e) && !Controlled(e) && !InBreakableCc(e) && BtPvp::DrAllows(e, FD_CYCLONE) &&
                        SwiftCast(c, e, FD_CYCLONE, "cyclone healer (swiftness)"))
                        return true;
            if (t && !bot->IsWithinMeleeRange(t) && Dist(bot, t) > 8.0f && !Rooted(t) && !t->HasAura(A_HOF) &&
                BtPvp::DrAllows(t, FD_ROOTS) && SwiftCast(c, t, FD_ROOTS, "entangling roots (swiftness)"))
                return true;
        }
        if (!t || !InCat(bot))
            return false;
        uint8 cp = bot->GetComboPoints(t);
        // Maim as an interrupt on a heal / CC / long cast
        Spell* sp = t->GetCurrentSpell(CURRENT_GENERIC_SPELL);
        if (sp && cp >= 1 && (IsHealerP(t) || BtPvp::IsCcSpell(sp->GetSpellInfo()) || sp->GetCastTime() >= 1500) &&
            !Controlled(t) && Cast(c, t, FD_MAIM, "maim (interrupt)"))
            return true;
        // Faerie Fire (Feral) on a stealth class (no stealth while it lasts), also free damage at range
        uint32 fff = Rank(c, FD_FFF);
        if (fff && (t->getClass() == CLASS_ROGUE || t->getClass() == CLASS_DRUID) && !t->HasAura(fff) &&
            Cast(c, t, FD_FFF, "faerie fire (anti stealth)"))
            return true;
        if (!bot->IsWithinMeleeRange(t) && Dist(bot, t) > 6.0f && fff && Cast(c, t, FD_FFF, "faerie fire (range)"))
            return true;
        // Tiger's Fury on low energy (off-GCD)
        if (bot->GetPower(POWER_ENERGY) < 35 && bot->IsWithinMeleeRange(t) && !bot->HasAura(FD_BERSERK))
            Cast(c, bot, FD_TIGER, "tiger's fury");
        return false;
    }

    bool FeralRotation(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t) || !InCat(bot))
            return false;
        uint8 cp = bot->GetComboPoints(t);
        int32 stun = FeralStunLeft(t);
        uint32 maim = Rank(c, FD_MAIM);
        bool maimUp = maim && !OnCd(bot, maim) && !PhysImmune(t) && BtPvp::DrAllows(t, maim);
        // stun lock: Maim as the opener stun runs out
        if (maimUp && stun < 400 && !Controlled(t) && cp >= (killWindow ? 2 : 4) && Cast(c, t, FD_MAIM, "maim"))
            return true;
        uint32 roar = Rank(c, FD_ROAR);
        if (roar && !bot->HasAura(roar) && cp >= 1 && Hp(t) > 30.0f && Cast(c, t, FD_ROAR, "savage roar"))
            return true;
        if (cp >= 5 || (cp >= 2 && Hp(t) < 20.0f))
        {
            uint32 rip = Rank(c, FD_RIP);
            if (rip && cp >= 5 && Hp(t) > 45.0f && !t->HasAura(rip, bot->GetGUID()) && Cast(c, t, FD_RIP, "rip"))
                return true;
            if (Cast(c, t, FD_BITE, "ferocious bite"))
                return true;
            if (bot->GetPower(POWER_ENERGY) < 35)
                return false;  // pool for the finisher
        }
        uint32 mangle = Rank(c, FD_MANGLE);
        if (mangle && !t->HasAura(mangle, bot->GetGUID()) && Cast(c, t, FD_MANGLE, "mangle"))
            return true;
        uint32 rake = Rank(c, FD_RAKE);
        if (rake && !t->HasAura(rake, bot->GetGUID()) && Hp(t) > 20.0f && Cast(c, t, FD_RAKE, "rake"))
            return true;
        if (t->isInBack(bot) && Cast(c, t, FD_SHRED, "shred"))
            return true;
        if (Cast(c, t, FD_MANGLE, "mangle (filler)"))
            return true;
        return false;
    }

    MeleeSpec const SPEC_DRUID_FERAL = {&KIT_FERAL, &FeralRotation, &FeralMaintain, &FeralTricks};
}  // namespace BrainImpl
