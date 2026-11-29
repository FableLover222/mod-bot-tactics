/*
 * mod-bot-tactics - PvP brain: Demonology warlock = RANGED role + the warlock layer (SpecWarlockAffliction.h) + this
 * rotation. Corruption / Immolate / curse, Metamorphosis when a melee sticks to us (Immolation Aura, Shadow Cleave)
 * or in the kill window, Demonic Empowerment, Soul Fire on Decimation, Incinerate on Molten Core, Shadow Bolt
 * filler. Immolate (fire) is the fake cast.
 */

namespace BrainImpl
{
    Kit const KIT_WARLOCK_DEMO = MakeWarlockKit();
    LockFlavor const FLAVOR_DEMO = {SPELL_SCHOOL_MASK_SHADOW, L_IMMO};

    enum : uint32 { L_SHADOWWARD = 6229 };

    // Felguard Intercept (charge + 3 s stun) on the target; returns true when it went out (pet ability: no GCD of ours)
    bool FelguardIntercept(Ctx& c, Unit* t)
    {
        Pet* pet = c.bot->GetPet();
        if (!pet || !pet->IsAlive() || !t || Controlled(t) || InBreakableCc(t))
            return false;
        for (uint32 id : {47996u, 30198u, 30194u, 30151u})
            if (pet->HasSpell(id))
            {
                if (pet->HasSpellCooldown(id) || pet->GetDistance(t) > 25.0f || pet->GetDistance(t) < 8.0f ||
                    !BtPvp::DrAllows(t, id))
                    return false;
                if (BtPetCast(c, pet, t, id, false) == SPELL_CAST_OK)
                {
                    Act(c, "felguard intercept");
                    return true;
                }
                return false;
            }
        return false;
    }

    // Demo PvP branch: Death Coil / Howl vs a melee or a ranged attacker when hurt, Fear a non-warrior that is not dotted by
    // us, Shadow Ward vs a shadow caster, Felguard Intercept on a ranged attacker / a fleeing target. true = used the GCD.
    bool DemoPeel(Ctx& c, Player* tgt, Player* onMe, float hp, int attackers, bool inMeta)
    {
        (void)onMe;
        (void)attackers;
        Player* bot = c.bot;
        // Felguard first (off our GCD): a hunter / caster at range gets the charge-stun
        if (tgt && !IsMeleeP(tgt) && Dist(bot, tgt) > 10.0f)
            FelguardIntercept(c, tgt);
        // in Metamorphosis the normal spells are locked (casters52 Demo vs Arms: 267 Howl of Terror attempts in 4 duels, 14-18 vs old 30-2)
        if (inMeta && tgt && IsMeleeP(tgt))
            return false;
        for (Player* e : c.enemies)
        {
            if (Controlled(e) || InBreakableCc(e) || DamageImmune(e) || (e->GetVictim() != bot && e->GetTarget() != bot->GetGUID()))
                continue;
            float d = Dist(bot, e);
            // Death Coil: horror + heal, any attacker when we are hurt
            if (hp < 65.0f && d < 30.0f && BtPvp::DrAllows(e, Rank(c, L_COIL)) && Cast(c, e, L_COIL, "death coil (attacker)"))
                return true;
            // Howl of Terror: an attacker in reach
            if (hp < 80.0f && d <= 9.0f && e->getClass() != CLASS_WARRIOR && !FearImmune(e) && BtPvp::DrAllows(e, Rank(c, L_HOWL)) && Cast(c, bot, L_HOWL, "howl of terror (attacker)"))
                return true;
            // Fear: a non-warrior (no Berserker Rage) that carries none of our DoTs (they would break it at once), the cast can
            // finish, and we are pressed
            if (!inMeta && hp < 75.0f && e->getClass() != CLASS_WARRIOR && !FearImmune(e) && !BtPvp::HasDamageOverTime(e) &&
                BtPvp::DrAllows(e, Rank(c, L_FEAR)) && MageCastOk(c, CastMsOf(c, L_FEAR)) && Cast(c, e, L_FEAR, "fear (attacker)"))
                return true;
            // Shadow Ward vs a shadow caster on us (Shadow priest, warlock)
            if ((e->getClass() == CLASS_WARLOCK || (e->getClass() == CLASS_PRIEST && AiFactory::GetPlayerSpecTab(e) == 2)) &&
                hp < 90.0f && Rank(c, L_SHADOWWARD) && !bot->HasAura(Rank(c, L_SHADOWWARD)) && Cast(c, bot, L_SHADOWWARD, "shadow ward"))
                return true;
        }
        return false;
    }

    bool DemoRotation(Ctx& c, Unit* t, float mana, bool moving);

    bool DemoFearSetup(Ctx& c, Unit* t, FearWin const& w)
    {
        if (LockDots(c, t, true, L_COA, "curse of agony (fear window)"))
            return true;
        uint32 immo = Rank(c, L_IMMO);
        return immo && !t->HasAura(immo, c.bot->GetGUID()) && LockEstHit(c, t, L_IMMO) < float(w.budget) * 0.6f &&
               w.endMs > int32(CastMsOf(c, L_IMMO) + CastMsOf(c, L_SB)) + 500 && LockCast(c, t, L_IMMO, "immolate (fear window)");
    }

    LockFearPlan const PLAN_DEMO = {&DemoFearSetup, {L_SB, 0}, &DemoRotation};

    // lock.vanish_fix (2026-11-18, owner: caught out of Vanish by Demonology): a player we can no longer see (Vanish, stealth) is
    // not swung at. The queued next-swing Shadow Cleave stays queued until the next swing and the auto-attack on the
    // old victim goes on, so the Meta warlock hit the vanished rogue from the spot he had just left (breaks stealth;
    // the cone ignores stealth). Retail: the client drops the target of a vanished unit.
    // lock.vanish_fix bit 4: no Immolation Aura for 2.5 s after a stealth user dropped out of sight
    bool ImmoHeld(Ctx& c)
    {
        if (!(uint32(Pm(c, PRM_LOCK_VANISH_FIX)) & 4u))
            return false;
        for (Ctx::Ghost const& g : c.hidden)
            if (g.p && g.age < 2500 && g.p->HasStealthAura())
                return true;
        return false;
    }

    void VanishRespect(Ctx& c)
    {
        uint32 const fix = uint32(Pm(c, PRM_LOCK_VANISH_FIX));
        if (!fix || c.hidden.empty())
            return;
        Player* bot = c.bot;
        if ((fix & 4u) && bot->HasAura(L_IMMOAURA))
            for (Ctx::Ghost const& g : c.hidden)
                if (g.p && g.age < 2500 && g.p->HasStealthAura())
                {
                    bot->RemoveAurasDueToSpell(L_IMMOAURA);
                    Act(c, "vanish: immolation aura off");
                    break;
                }
        for (Ctx::Ghost const& g : c.hidden)
        {
            if (!g.p || g.age > 6000 || !g.p->HasStealthAura())
                continue;
            if ((fix & 1u) && bot->GetVictim() == g.p)
            {
                if (Spell* ms = bot->GetCurrentSpell(CURRENT_MELEE_SPELL))
                    if (ms->m_spellInfo->Id == L_SHADOWCLEAVE)
                        bot->InterruptSpell(CURRENT_MELEE_SPELL, false);
                bot->AttackStop();
                Act(c, "vanish: drop swing");
            }
            if (fix & 2u)
                for (Unit* u : std::vector<Unit*>(bot->m_Controlled.begin(), bot->m_Controlled.end()))
                    if (u && u->IsAlive() && u->GetVictim() == g.p)
                    {
                        u->AttackStop();
                        if (CharmInfo* ci = u->GetCharmInfo())
                            ci->SetIsCommandAttack(false);
                    }
        }
    }

    bool DemoMaintain(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        VanishRespect(c);
        if (LockReflexes(c, tgt, onMe, mana, FLAVOR_DEMO))
            return true;
        {
            FearWin w;
            if (LockFearWindowOf(c, tgt, w) && LockFearWindow(c, w, mana, PLAN_DEMO))
                return true;
        }
        Player* bot = c.bot;
        uint32 meta = Rank(c, L_META);
        bool inMeta = meta && bot->HasAura(meta);
        float hp = Hp(bot);
        int attackers = AttackersOf(c, bot);
        // PvP peel / defensive branch (ladder 2026-11-14: Demo 24%, 0-16 vs every hunter, dead in 13-16 s - only DoTs,
        // Shadow Bolt and Drain Life, never a Coil, Fear, Meta or the Felguard)
        if (DemoPeel(c, tgt, onMe, hp, attackers, inMeta))
            return true;
        // Metamorphosis: a melee on us we cannot shake, or the kill window
        if (!inMeta && ((onMe && hp < 75.0f) || (attackers && hp < 55.0f) || (tgt && tgt->getClass() == CLASS_HUNTER && Dist(bot, tgt) < 30.0f) || (tgt && Hp(tgt) < 40.0f && Dist(bot, tgt) < 15.0f)) &&
            Cast(c, bot, L_META, "metamorphosis"))
            return true;
        if (inMeta)
        {
            Player* close = MeleeOn(c, bot, 8.0f);
            Unit* hit = close ? close : (tgt && Dist(bot, tgt) < 8.0f ? tgt : nullptr);
            if (hit && !InBreakableCc(hit))
            {
                if (!ImmoHeld(c) && Cast(c, bot, L_IMMOAURA, "immolation aura"))
                    return true;
                // lock.demo_fix bit 1: one Shadow Cleave queued per swing; re-queueing it every tick returned true each time
                // and the rotation (Immolate / Shadow Bolt, castable in Metamorphosis) never ran
                bool queued = false;
                if ((uint32(Pm(c, PRM_LOCK_DEMO_FIX)) & 1u) != 0)
                    if (Spell* ms = bot->GetCurrentSpell(CURRENT_MELEE_SPELL))
                        queued = ms->m_spellInfo->Id == L_SHADOWCLEAVE;
                if (!queued && Cast(c, hit, L_SHADOWCLEAVE, "shadow cleave"))
                    return true;
            }
            // Demon Charge onto a ranged target (a hunter at range: Meta melee + Immolation Aura under 600% armor) or a low one
            if (tgt && Dist(bot, tgt) > 8.0f && Dist(bot, tgt) < 25.0f && (Hp(tgt) < 40.0f || !IsMeleeP(tgt)) && !InBreakableCc(tgt) &&
                Cast(c, tgt, L_DCHARGE, "demon charge"))
                return true;
        }
        if (bot->GetPet() && (onMe || (tgt && Hp(tgt) < 50.0f)) && Cast(c, bot, L_DEMEMP, "demonic empowerment"))
            return true;
        return false;
    }

    bool DemoRotation(Ctx& c, Unit* t, float mana, bool moving)
    {
        Player* bot = c.bot;
        if (!t || LockNoHit(c, t) || DamageImmune(t))
            return false;
        if (LockDots(c, t, true, L_COA, "curse of agony"))
            return true;
        if (!moving)
        {
            uint32 immo = Rank(c, L_IMMO);
            if (immo && !t->HasAura(immo, bot->GetGUID()) && LockCast(c, t, L_IMMO, "immolate"))
                return true;
            if (bot->HasAura(LA_DECIMATION) && LockCast(c, t, L_SOULFIRE, "soul fire (decimation)"))
                return true;
            if (bot->HasAura(LA_MOLTENCORE) && LockCast(c, t, L_INCIN, "incinerate (molten core)"))
                return true;
            if (LockCast(c, t, L_SB, "shadow bolt"))
                return true;
            if (!MageCastOk(c, CastMsOf(c, L_SB)) && LockBait(c, t, FLAVOR_DEMO.baitSpell))
                return true;
        }
        for (Player* e : c.enemies)
            if (e != t && !InBreakableCc(e) && !DamageImmune(e) && Dist(bot, e) < 35.0f && Los(bot, e) &&
                LockDots(c, e, true, L_COA, "curse of agony (2nd)"))
                return true;
        if (mana < 60.0f && Hp(bot) > 70.0f && Cast(c, bot, L_LIFETAP, "life tap (moving)"))
            return true;
        return false;
    }

    RangedSpec const SPEC_WARLOCK_DEMO = {&KIT_WARLOCK_DEMO, &DemoRotation, nullptr, &DemoMaintain, nullptr, nullptr, &LockKeepCcCast};
}  // namespace BrainImpl
