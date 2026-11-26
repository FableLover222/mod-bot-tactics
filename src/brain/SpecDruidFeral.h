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
 *   defensives  no Berserk into Evasion / Divine Protection / Icebound Fortitude / Shield Wall / Pain Suppression or at
 *               a rogue whose Evasion is unused; behind an Evading (no dodge from behind) or stunned target; Maim into
 *               Evasion, pool energy instead of the filler from the front; heal in caster form while the enemy sits in
 *               Divine Shield / Ice Block / Deterrence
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
        FD_HT = 5185, FD_REGROWTH = 8936, FD_CYCLONE = 33786, FD_ROOTS = 339, FD_PREDSWIFT = 69369,
        FD_REJUV = 774, FD_NOURISH = 50464, FD_EVASION1 = 5277, FD_EVASION2 = 26669
    };

    // druid.feral bits (Feral R1, FABLE_FERAL_R1.md; all off by default)
    enum : uint32
    {
        FR_OPENER = 1,        // Cat Form + Prowl inside the duel countdown (Prebuff.h)
        FR_KEEP_CHARGE = 2,   // Feral Charge is not spent on the stealth approach
        FR_ROOT_SHIFT = 4,    // a root is shifted off (waiting out the GCD), never trinketed
        FR_RETAL = 8,         // Maim at 1+ points into Retaliation
        FR_CYCLONE_HEAL = 16, // 1v1, hurt: Cyclone under our own stun, heals while it lasts
        FR_STUN_DEF = 32      // Barkskin inside a stun / fear, Berserk out of a long fear
    };
    uint32 FeralBits(Ctx& c) { return uint32(Pm(c, PRM_DRUID_FERAL)); }

    Kit MakeFeralKit()
    {
        Kit k;
        k.gapCloser[0] = FD_CHARGE;
        k.defMajor = FD_SURVIVAL;
        k.defMinor = FD_BARKSKIN;
        // Berserk is not a kit burst: FeralBerserk() casts it (the role layer would pop it into Evasion)
        return k;
    }
    Kit const KIT_FERAL = MakeFeralKit();

    bool FeralTricks(Ctx& c, Player* t, bool killWindow);
    bool FeralRotation(Ctx& c, Player* t, bool killWindow);
    // feral.ctl (FeralCtl.h, arena control play)
    bool FeralCtl(Ctx& c, Player* t);
    bool FeralMaimHeld(Ctx& c, Player* t, bool killWindow);
    bool FeralProcKept(Ctx& c);
    // feral.def (FeralCtl.h, low-HP bear)
    bool FeralDef(Ctx& c, Player* t);

    bool HasEvasion(Unit* u) { return u->HasAura(FD_EVASION1) || u->HasAura(FD_EVASION2); }

    // Evasion only works against attacks from the front (Unit::RollMeleeOutcomeAgainst: a player cannot dodge an
    // attacker behind it) and not while stunned / controlled
    bool EvasionFront(Player* bot, Unit* t) { return HasEvasion(t) && !t->isInBack(bot) && !Controlled(t); }

    // Berserk (15 s, 3 min): the role layer's burst rule (in reach, kill window or target below burst_tgt_hp), but not
    // into an Evasion from the front / a big damage reduction, nor at a healthy rogue whose Evasion is still unused (the
    // rogue answers Berserk with it: Evasion came within 0.1 s of all 384 Berserks in the old replays). A/B vs Combat,
    // 64 rounds: all fixes 26 wins, without this one 16.
    bool FeralBerserk(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        if (!bot->IsWithinMeleeRange(t) || DamageImmune(t) || !(killWindow || Hp(t) < Pm(c, PRM_MELEE_BURST_TGT_HP)))
            return false;
        uint32 b = Rank(c, FD_BERSERK);
        if (!b || !Ready(c, b))
            return false;
        if (Hp(t) > 20.0f && Hp(bot) > 35.0f)
        {
            if (EvasionFront(bot, t))
                return false;
            // Divine Protection, Icebound Fortitude, Shield Wall, Pain Suppression
            for (uint32 id : {498u, 48792u, 871u, 33206u})
                if (t->HasAura(id))
                    return false;
            if (t->getClass() == CLASS_ROGUE && (t->HasSpell(FD_EVASION2) || t->HasSpell(FD_EVASION1)) &&
                SeenCdLeft(t, FD_EVASION1) == 0 && Hp(t) > 45.0f && !Controlled(t))
                return false;
        }
        return Cast(c, bot, FD_BERSERK, "burst (kill window)");
    }

    // A point behind the target while it Evades (every 2 s at most, held up to 1.2 s) or is stunned (always, for Shred).
    // Two repositions in a row that end in front: no more for 10 s (a target that keeps turning to face us).
    // The old brain stood behind a rogue 0-1% of the time. A/B vs Combat, 64 rounds: all fixes 26 wins, without this 15.
    std::mutex g_fdLock;
    std::unordered_map<uint64, uint32> g_fdBehindStart, g_fdRearFails, g_fdRearCounted, g_fdRearBlockedTo;

    bool FeralWantsBehind(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        if (!t)
            return false;
        uint64 key = bot->GetGUID().GetRawValue();
        if (t->isInBack(bot))
        {
            std::lock_guard<std::mutex> lock(g_fdLock);
            g_fdRearFails[key] = 0;
            return false;
        }
        if (Rooted(bot) || !bot->IsWithinMeleeRange(t) || DamageImmune(t) || InBreakableCc(t))
            return false;
        bool held = StunLeft(t) > 800;
        if (!held && !HasEvasion(t))
            return false;
        std::lock_guard<std::mutex> lock(g_fdLock);
        uint32& start = g_fdBehindStart[key];
        if (start && c.now - start < 1200)
            return true;
        uint32& fails = g_fdRearFails[key];
        uint32& counted = g_fdRearCounted[key];
        if (start && counted != start)
        {
            ++fails;
            counted = start;
        }
        if (!held && g_fdRearBlockedTo[key] > c.now)
            return false;
        if (!held && fails >= 2)
        {
            g_fdRearBlockedTo[key] = c.now + 10000;
            fails = 0;
            return false;
        }
        if (held || !start || c.now - start > 2000)
        {
            start = c.now;
            return true;
        }
        return false;
    }

    // a heal out of Cat Form (no Predator's Swiftness needed): only when it goes out now
    bool FormlessHeal(Ctx& c, uint32 spell, char const* what)
    {
        Player* bot = c.bot;
        uint32 id = Rank(c, spell);
        SpellInfo const* si = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
        if (!si || bot->HasSpellCooldown(id) || bot->GetGlobalCooldownMgr().HasGlobalCooldown(si) || Casting(bot))
            return false;
        if (bot->GetShapeshiftForm() != FORM_NONE)
            bot->RemoveAurasByType(SPELL_AURA_MOD_SHAPESHIFT);
        return Cast(c, bot, spell, what);
    }

    // An enemy sits in Divine Shield / Ice Block / Deterrence and nobody else can hit us - top up in caster form
    // (Rejuvenation, Regrowth, Nourish when low) instead of standing next to it; back to Cat Form ~3 s before it ends
    // (Maintain shifts back as soon as there is nothing left to cast). The old brain idled through the Ret's bubble
    // (on average at 53% HP, 10.5 s per duel) while the paladin healed to full. A/B vs Ret (with the other fixes),
    // 64 rounds: 17 -> 38 wins.
    bool FeralImmuneHeal(Ctx& c)
    {
        Player* bot = c.bot;
        if (Hp(bot) > 80.0f || ManaPct(bot) < 25.0f || bot->HasStealthAura() || Controlled(bot))
            return false;
        int32 left = 0;
        for (Player* e : c.enemies)
        {
            int32 l = 0;
            for (uint32 id : {uint32(A_DIVINE_SHIELD), uint32(A_ICE_BLOCK), uint32(A_DETERRENCE)})
                if (Aura* a = e->GetAura(id))
                    l = std::max(l, a->GetDuration());
            // druid.feral bit 16: a Cyclone on the enemy is the same window
            if (FeralBits(c) & FR_CYCLONE_HEAL)
                if (Aura* a = e->GetAura(FD_CYCLONE))
                    l = std::max(l, a->GetDuration());
            if (l > 0)
                left = std::max(left, l);
            else if (!Controlled(e) && !InBreakableCc(e) && Dist(bot, e) < 40.0f)
                return false;  // someone else can hit us: stay a cat
        }
        if (left < 3000)
            return false;
        uint32 rej = Rank(c, FD_REJUV), rg = Rank(c, FD_REGROWTH);
        bool wantRej = rej && !bot->HasAura(rej, bot->GetGUID());
        bool wantRg = rg && left > 3500 && !bot->HasAura(rg, bot->GetGUID());
        bool wantNou = Rank(c, FD_NOURISH) && left > 3500 && Hp(bot) < 60.0f;
        if (!wantRej && !wantRg && !wantNou)
            return false;
        if (wantRej && FormlessHeal(c, FD_REJUV, "rejuvenation (enemy immune)"))
            return true;
        if (wantRg && FormlessHeal(c, FD_REGROWTH, "regrowth (enemy immune)"))
            return true;
        if (wantNou && FormlessHeal(c, FD_NOURISH, "nourish (enemy immune)"))
            return true;
        // already out of the form, waiting for the GCD: do not shift back in between
        SpellInfo const* gi = sSpellMgr->GetSpellInfo(rej ? rej : Rank(c, FD_NOURISH));
        return bot->GetShapeshiftForm() == FORM_NONE && gi && bot->GetGlobalCooldownMgr().HasGlobalCooldown(gi);
    }

    int32 FeralStunLeft(Unit* u)
    {
        int32 best = 0;
        for (AuraEffect const* eff : u->GetAuraEffectsByType(SPELL_AURA_MOD_STUN))
            best = std::max(best, eff->GetBase()->GetDuration());
        return best;
    }

    bool InCat(Player* bot) { return bot->GetShapeshiftForm() == FORM_CAT; }

    int32 FeralRootLeft(Unit* u)
    {
        int32 best = 0;
        for (AuraEffect const* eff : u->GetAuraEffectsByType(SPELL_AURA_MOD_ROOT))
            best = std::max(best, eff->GetBase()->GetDuration());
        return best;
    }

    // druid.feral bit 32, called from the Controlled branch of the brain tick (BrainImpl.h) ahead of the trinket:
    // Barkskin is usable while stunned / feared / frozen (1 min cooldown; the kit only cast it below melee.defminor_hp
    // and never inside a CC, i.e. after the stun burst); Berserk breaks a fear and keeps the medallion for a stun.
    bool FeralControlled(Ctx& c)
    {
        Player* bot = c.bot;
        if (bot->getClass() != CLASS_DRUID || AiFactory::GetPlayerSpecTab(bot) != 1 || !(FeralBits(c) & FR_STUN_DEF))
            return false;
        int32 left = HardCcLeft(bot);
        if (left < 2000)
            return false;
        bool attacked = false;
        for (Player* e : c.enemies)
            if (!Controlled(e) && (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()) && Dist(e, bot) < 30.0f)
                attacked = true;
        if (!attacked)
            return false;
        uint32 bark = Rank(c, FD_BARKSKIN);
        if (bark && Hp(bot) < 85.0f && !bot->HasAura(bark) && Cast(c, bot, FD_BARKSKIN, "barkskin (in cc)", true))
            return true;
        if (left >= 3000 && bot->HasAuraType(SPELL_AURA_MOD_FEAR) && InCat(bot) &&
            Cast(c, bot, FD_BERSERK, "berserk (fear break)", true))
            return true;
        return false;
    }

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
        // druid.feral bit 2: the target cannot see us - walk in and keep Feral Charge (30 s) for the Blink / Disengage /
        // knockback after the opener (vs Frost mage it went out on 0.37 approaches per duel, then the first pet Freeze
        // was trinketed); still used on a target that runs from us far away
        bool keepCharge = (FeralBits(c) & FR_KEEP_CHARGE) && !(d > 15.0f && t->isMoving() && !t->HasInArc(float(M_PI), bot));
        if (!keepCharge && d > 8.0f && d < 25.0f && Cast(c, t, FD_CHARGE, "feral charge (opener)"))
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
        if (FeralDef(c, t))
            return true;
        if (FeralCtl(c, t))
            return true;
        if (FeralImmuneHeal(c))
            return true;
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
        uint32 bits = FeralBits(c);
        // druid.feral bit 4: a root with the target out of reach is always shifted off. When Cat Form is still on the
        // GCD we wait for it (Faerie Fire meanwhile) instead of falling through to the role layer, which spent the
        // medallion on the root (vs Frost mage 0.9 per duel, mostly on the pet Freeze right after the opener - the Deep
        // Freeze that followed was then eaten in full).
        if ((bits & FR_ROOT_SHIFT) && !inMelee && Rooted(bot) && FeralRootLeft(bot) > 800)
        {
            uint32 cat = Rank(c, FD_CAT);
            SpellInfo const* ci = cat ? sSpellMgr->GetSpellInfo(cat) : nullptr;
            if (ci && int32(bot->GetPower(POWER_MANA)) >= ci->CalcPowerCost(bot, ci->GetSchoolMask()) && !bot->HasSpellCooldown(cat))
            {
                if (Powershift(c, "powershift (root)"))
                    return true;
                if (bot->GetGlobalCooldownMgr().HasGlobalCooldown(ci))
                {
                    if (Rank(c, FD_FFF) && !DamageImmune(t) && !InBreakableCc(t))
                        Cast(c, t, FD_FFF, "faerie fire (rooted)");
                    return true;
                }
            }
        }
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
            // druid.feral bit 8: a stunned warrior does not retaliate - Maim at any combo points, then Shred from behind
            // (FeralWantsBehind). Without it the cat walked after the warrior's back for 4-5 s per duel doing nothing.
            if ((bits & FR_RETAL) && InCat(bot) && inMelee && bot->GetComboPoints(t) >= 1 && !PhysImmune(t) &&
                Cast(c, t, FD_MAIM, "maim (retaliation)"))
                return true;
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
        // walk behind an Evading / stunned target (the role layer's chase keeps us in front); attack on the way
        if (FeralWantsBehind(c, t))
        {
            float x, y, z;
            BehindPoint(t, x, y, z);
            MoveTo(c, x, y, z, HasEvasion(t) ? "behind (evasion)" : "behind (stunned)");
            if (bot->GetVictim() != t || !bot->HasUnitState(UNIT_STATE_MELEE_ATTACKING))
            {
                bot->SetSelection(t->GetGUID());
                bot->Attack(t, true);
            }
            // only when already facing it: Cast() would stop the walk to turn
            bool kw = Hp(t) < Pm(c, PRM_MELEE_KILLWINDOW_HP);
            if (bot->HasInArc(float(M_PI) * 0.8f, t) && !FeralTricks(c, t, kw))
                FeralRotation(c, t, kw);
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
            if (t && !FeralProcKept(c) && !bot->IsWithinMeleeRange(t) && Dist(bot, t) > 8.0f && !Rooted(t) && !t->HasAura(A_HOF) &&
                BtPvp::DrAllows(t, FD_ROOTS) && SwiftCast(c, t, FD_ROOTS, "entangling roots (swiftness)"))
                return true;
        }
        // druid.feral bit 16 (1v1 only): hurt, the target sits in our stun (Maim / Pounce) and cannot interrupt - leave
        // the form and cast Cyclone so that it lands as the stun ends; FeralImmuneHeal then casts Rejuvenation /
        // Regrowth / Nourish while it lasts and Maintain shifts back before it ends. Not on a target we are about to kill.
        if (t && (FeralBits(c) & FR_CYCLONE_HEAL) && c.enemies.size() == 1 && hp < 60.0f && Hp(t) > 30.0f &&
            ManaPct(bot) > 30.0f && !bot->HasAura(FD_BERSERK) && !Casting(bot) && !t->HasAura(FD_CYCLONE))
        {
            uint32 cyc = Rank(c, FD_CYCLONE);
            SpellInfo const* si = cyc ? sSpellMgr->GetSpellInfo(cyc) : nullptr;
            int32 stun = FeralStunLeft(t);
            if (si && stun > 0 && Ready(c, cyc))
            {
                int32 castMs = bot->HasAura(FD_PREDSWIFT) ? 0 : int32(si->CalcCastTime(bot));
                if (stun >= castMs - 200 && stun <= castMs + 600 && Dist(bot, t) < si->GetMaxRange(false, bot) - 0.5f &&
                    Los(bot, t) && !t->IsImmunedToSpell(si, bot) && BtPvp::DrAllows(t, cyc))
                {
                    if (bot->GetShapeshiftForm() != FORM_NONE)
                        bot->RemoveAurasByType(SPELL_AURA_MOD_SHAPESHIFT);
                    if (Cast(c, t, FD_CYCLONE, "cyclone (under our stun, to heal)"))
                        return true;
                }
            }
        }
        if (!t || !InCat(bot) || ((FeralBits(c) & FR_CYCLONE_HEAL) && t->HasAura(FD_CYCLONE)))
            return false;
        if (FeralBerserk(c, t, killWindow))
            return true;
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
        if ((FeralBits(c) & FR_CYCLONE_HEAL) && t->HasAura(FD_CYCLONE))
            return false;  // immune to everything: keep the energy
        uint8 cp = bot->GetComboPoints(t);
        int32 stun = FeralStunLeft(t);
        uint32 maim = Rank(c, FD_MAIM);
        bool maimUp = maim && !OnCd(bot, maim) && !PhysImmune(t) && BtPvp::DrAllows(t, maim);
        // stun lock: Maim as the opener stun runs out
        if (maimUp && stun < 400 && !Controlled(t) && cp >= (killWindow ? 2 : 4) && !FeralMaimHeld(c, t, killWindow) &&
            Cast(c, t, FD_MAIM, "maim"))
            return true;
        // a stunned rogue cannot dodge - Maim into Evasion at 2+ points; no filler into it from the front
        // (A/B vs Combat, 64 rounds: all fixes 26 wins, without this 21)
        bool evadeFront = EvasionFront(bot, t);
        if (evadeFront && maimUp && cp >= 2 && Cast(c, t, FD_MAIM, "maim (evasion)"))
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
        if (evadeFront && bot->GetPower(POWER_ENERGY) < 80)
            return false;  // pool: most of it would be dodged
        if (Cast(c, t, FD_MANGLE, "mangle (filler)"))
            return true;
        return false;
    }

    MeleeSpec const SPEC_DRUID_FERAL = {&KIT_FERAL, &FeralRotation, &FeralMaintain, &FeralTricks};
}  // namespace BrainImpl
