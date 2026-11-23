/*
 * mod-bot-tactics - PvP brain: Marksmanship hunter = RANGED role + KIT_HUNTER + this rotation.
 */

namespace BrainImpl
{
    // v115: Tranquilizing Shot targets - enemy buffs worth a purge (first rank ids) and every enrage
    bool TranqUseful(Unit* u)
    {
        // v133: no Mana Shield (it burns the mage's own mana), no Fire / Frost Ward (they do not stop our shots), and
        // only when the one random magic buff it takes is likely a worthwhile one (world vs Frost mage: 3.3 Tranqs per
        // round, mostly on Mana Shield / Arcane Intellect, brain 9-7 vs old 14-2)
        static uint32 const PURGE[] = {11426, 12472, 12042, 11129, 10060, 1044, 1022, 6940, 29166,
                                       17, 6346, 17116, 16188, 16166, 2825, 32182, 54428, 53601, 31842};
        uint32 total = 0;
        uint32 worth = 0;
        for (auto const& kv : u->GetAppliedAuras())
        {
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            if (!kv.second->IsPositive() || (si->Dispel != DISPEL_MAGIC && si->Dispel != DISPEL_ENRAGE))
                continue;
            if (si->Dispel == DISPEL_ENRAGE)
                return true;
            if (kv.second->GetBase()->IsPassive() || !(kv.second->GetSlot() < MAX_AURAS))
                continue;
            ++total;
            uint32 first = sSpellMgr->GetFirstSpellInChain(si->Id);
            for (uint32 id : PURGE)
                if (id == first || id == si->Id)
                {
                    ++worth;
                    break;
                }
        }
        return worth && worth * 2 >= total;
    }

    // hunter.fable_variant (Params.h; 0 = the rules before; MM only). Bits:
    //   HF_STEADY  Steady Shot fills every GCD no instant takes. The role layer holds the filler while any enemy has a
    //              ready interrupt in reach (InterruptThreat), but Steady Shot is a physical shot: no kick, Counterspell
    //              or Silencing Shot stops it. In a hunter mirror both Silencing Shots stay ready all duel, so the brain
    //              never cast Steady Shot at all (same vs a mage's Counterspell, a DK's Strangulate ...). Still held
    //              while a free melee is within 15 yd, as before.
    //   HF_READY   Readiness as a second burst: right after Chimera + Aimed went out on a non-melee target (both back
    //              at once, Arcane Shot not spent yet), and for a second Kill Shot on a target in execute range. Before
    //              it only came after Rapid Fire ran out and a defensive was on cooldown - in a 20 s duel never.
    //   HF_STING   Serpent Sting before Chimera Shot (Chimera deals 40% of the sting at once and refreshes it).
    //   HF_TSA     Trueshot Aura (+10% attack power; never cast by the brain) in a free moment: nothing to shoot, on
    //              the run with no instant ready, or instead of one Steady Shot early in the fight.
    enum : uint32 { HF_STEADY = 1, HF_READY = 2, HF_STING = 4, HF_TSA = 8 };
    inline bool HunterFv(Ctx& c, uint32 bit)
    {
        return c.s->tab == 1 && (uint32(Pm(c, PRM_HUNTER_FABLE_VARIANT)) & bit) != 0;
    }

    bool HunterTrueshot(Ctx& c)
    {
        uint32 tsa = Rank(c, 19506);
        return tsa && !c.bot->HasAura(tsa) && Cast(c, c.bot, 19506, "trueshot aura");
    }

    // Hunter instant shots (all usable on the move: Cast() turns to a target behind us for one tick). Shared by the
    // kiting state and the standing rotation. Returns true when one went out.
    bool HunterInstants(Ctx& c, Unit* t, float mana, bool kiting)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        float th = Hp(t);
        if (th < 20.0f && Cast(c, t, H_KILL, kiting ? "kill shot (moving)" : "kill shot"))
            return true;
        // variant: a second Kill Shot now beats everything else (Readiness resets it)
        if (th < 20.0f && HunterFv(c, HF_READY) && Dist(bot, t) < 40.0f && Los(bot, t))
            if (uint32 ks = Rank(c, H_KILL))
                if (bot->GetSpellCooldownDelay(ks) > 2500 && Cast(c, bot, H_READINESS, "readiness (second kill shot)"))
                    return true;
        // v115: Kill Command whenever the pet is on the target (old AI 1.75 / round, brain 0)
        if (Pet* pet = bot->GetPet())
            if (pet->IsAlive() && pet->GetDistance(t) < 8.0f && Cast(c, bot, H_KILLCMD, "kill command"))
                return true;
        // round 2 (HF_NOWASTE): Hunter's Mark, and a Tranquilizing Shot on a melee (its enrage), only once no damage
        // shot is ready - the first GCD of every duel went to the Mark, 2.3 per duel to a warrior's enrages
        bool const late = HunterV2(c, HF_NOWASTE);
        // v133: Hunter's Mark on the target (+ranged AP; old AI 1.9 per world round vs Frost mage, brain 0.2)
        if (uint32 hm = Rank(c, 1130))
            if (!late && !t->HasAura(hm) && Cast(c, t, 1130, "hunter's mark"))
                return true;
        // v115: Tranquilizing Shot - Ice Barrier / Icy Veins / PI / HoF / BoP ... and enrages
        for (Player* e : c.enemies)
            if (!(late && IsMeleeP(e)) && !InBreakableCc(e) && Dist(bot, e) < 35.0f && TranqUseful(e) &&
                Cast(c, e, H_TRANQ, "tranquilizing shot"))
                return true;
        // Scatter the enemy healer while the kill target is low (healer CC), never our kill target
        for (Player* e : c.enemies)
            if (e != t && IsHealerP(e) && th < 40.0f && Dist(bot, e) <= 15.0f && !InBreakableCc(e) &&
                BtPvp::DrAllows(e, Rank(c, H_SCATTER)) && Cast(c, e, H_SCATTER, "scatter healer (kill window)"))
                return true;
        Player* tp = t->ToPlayer();
        // hunter.r1 HR_VIPER: the target is a healer with mana - Viper Sting is our one sting on it (a hunter has one
        // sting per target: Serpent Sting replaced 2.9 of 3.3 Viper Stings per Disc duel within 8 s)
        uint32 const vs = Rank(c, H_VIPERSTING);
        bool const drain = vs && tp && HunterR1(c, HR_VIPER) && IsHealerP(tp) && tp->GetMaxPower(POWER_MANA) > 0 &&
                           tp->GetPower(POWER_MANA) * 100 / tp->GetMaxPower(POWER_MANA) > 8;
        Aura* const vsOn = drain ? t->GetAura(vs, bot->GetGUID()) : nullptr;
        if (drain && !vsOn && mana > 8.0f && Cast(c, t, H_VIPERSTING, "viper sting (drain target)"))
            return true;
        bool stingOk = tp && !IsMeleeP(tp) && !t->HasAura(Rank(c, H_SERPENT), bot->GetGUID());
        if (drain && (vsOn || bot->GetSpellCooldownDelay(vs) < 6000))
            stingOk = false;
        // ... and Chimera Shot refreshes it (and returns 60% of the drained mana to us): late in the sting, while
        // Aimed / Arcane Shot fill the GCD and the target is not in reach of a kill
        bool const holdChimera = vsOn && vsOn->GetDuration() > 3500 && th > 35.0f &&
                                 (Ready(c, Rank(c, H_AIMED)) || Ready(c, Rank(c, H_ARCANE)));
        // variant: the sting first, so Chimera Shot has it to work with
        if (stingOk && HunterFv(c, HF_STING) && Cast(c, t, H_SERPENT, kiting ? "serpent sting (moving)" : "serpent sting"))
            return true;
        if (!holdChimera && Cast(c, t, H_CHIMERA, kiting ? "chimera shot (moving)" : "chimera shot"))
            return true;
        if (Cast(c, t, H_AIMED, kiting ? "aimed shot (moving)" : "aimed shot"))
            return true;
        // (HR_VIPER: Chimera Shot held for the sting - Arcane Shot fills this GCD, the sting loop below is not for it)
        if (holdChimera && Cast(c, t, H_ARCANE, kiting ? "arcane shot (moving)" : "arcane shot"))
            return true;
        // Viper Sting the enemy healer (no damage: never breaks CC)
        for (Player* e : c.enemies)
            if (IsHealerP(e) && e->GetMaxPower(POWER_MANA) && e->GetPower(POWER_MANA) * 100 / e->GetMaxPower(POWER_MANA) > 25 &&
                !e->HasAura(Rank(c, H_VIPERSTING)) && Dist(bot, e) < (c.s->shotFar > 34.0f ? c.s->shotFar - 0.5f : 33.0f) && mana > 25.0f &&
                Cast(c, e, H_VIPERSTING, "viper sting healer"))
                return true;
        // Serpent Sting only on a target our healer will not fear (non-melee)
        if (stingOk && Cast(c, t, H_SERPENT, kiting ? "serpent sting (moving)" : "serpent sting"))
            return true;
        if (Cast(c, t, H_ARCANE, kiting ? "arcane shot (moving)" : "arcane shot"))
            return true;
        if (late)
        {
            if (uint32 hm = Rank(c, 1130))
                if (!t->HasAura(hm) && Cast(c, t, 1130, "hunter's mark"))
                    return true;
            for (Player* e : c.enemies)
                if (IsMeleeP(e) && !InBreakableCc(e) && Dist(bot, e) < 35.0f && TranqUseful(e) &&
                    Cast(c, e, H_TRANQ, "tranquilizing shot"))
                    return true;
        }
        // variant: no instant left for this GCD
        if (kiting)
            return HunterFv(c, HF_TSA) && HunterTrueshot(c);
        if (HunterFv(c, HF_STEADY) && !Casting(bot) && !MovingNow(bot) && HunterCastRoom(c))
        {
            // a big instant back within a moment: wait for it instead of locking it out behind a cast
            for (uint32 first : {uint32(H_CHIMERA), uint32(H_AIMED)})
                if (uint32 id = Rank(c, first))
                {
                    uint32 left = bot->GetSpellCooldownDelay(id);
                    if (left > 0 && left <= 350)
                        return false;
                }
            if (HunterFv(c, HF_TSA) && th > 50.0f && Hp(bot) > 40.0f && HunterTrueshot(c))
                return true;
            if (Cast(c, t, H_STEADY, "steady shot (fill)"))
                return true;
        }
        return false;
    }

    bool HunterSteady(Ctx& c, Unit* t) { return Cast(c, t, H_STEADY, "steady shot"); }

    // Aspects: Viper while low (earlier when there is nothing to shoot, e.g. a bubbled healer), Dragonhawk back at
    // 50% (or at 25% for a kill target in execute range).
    bool HunterAspects(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        Player* bot = c.bot;
        uint32 dh = Rank(c, H_DRAGONHAWK);
        uint32 vip = Rank(c, H_VIPER);
        bool killWin = tgt && Hp(tgt) < 35.0f;
        bool wantViper = vip && (mana < 12.0f || (!tgt && mana < 45.0f)) && !killWin;
        // hunter.r3 H3_MANA: a healer duel is long - Viper from 30% mana, until 60%
        if (vip && tgt && !killWin && IsHealerP(tgt) && HunterR3(c, H3_MANA))
        {
            if (mana < 30.0f)
                c.s->viperLow = true;
            else if (mana >= 60.0f)
                c.s->viperLow = false;
            wantViper = wantViper || c.s->viperLow;
        }
        else
            c.s->viperLow = false;
        if (wantViper && !onMe && !bot->HasAura(vip) && Cast(c, bot, H_VIPER, "aspect of the viper"))
            return true;
        if (dh && !bot->HasAura(dh) && !wantViper && (mana > 50.0f || !bot->HasAura(vip) || (killWin && mana > 25.0f)) && !c.s->viperLow &&
            Cast(c, bot, H_DRAGONHAWK, "aspect of the dragonhawk"))
            return true;
        return false;
    }

    // v115 reflexes vs casters (matrix: brain hunter 9-7 vs old Frost mage, old AI 15-1; the brain never used
    // Deterrence, Readiness or Master's Call outside melee pressure and stood rooted in Frost Nova eating Shatter)
    bool HunterReflex(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        Player* bot = c.bot;
        uint32 deter = Rank(c, H_DETER);
        if (deter && bot->HasAura(deter))
            return false;
        // a caster on us, and whether a harmful cast is coming at us right now
        Player* caster = nullptr;
        bool castAtMe = false;
        for (Player* e : c.enemies)
        {
            if (IsMeleeP(e) || Controlled(e) || Dist(bot, e) > 40.0f || !Los(e, bot))
                continue;
            Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            if (!sp)
                sp = e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
            bool atMe = sp && sp->m_targets.GetUnitTarget() == bot && !sp->GetSpellInfo()->IsPositive();
            if (atMe || e->GetVictim() == bot || e->GetTarget() == bot->GetGUID())
            {
                caster = e;
                castAtMe = castAtMe || atMe;
            }
        }
        // hunter.r3 H3_FEIGN: Feign Death under a harmful cast at us (1 s+ cast or a channel, 0.3 s reaction): the core
        // ends every enemy cast that targets us. We stand up at once (a player moves / jumps out of it).
        if (HunterR3(c, H3_FEIGN))
            for (Player* e : c.enemies)
            {
                if (IsMeleeP(e) || Controlled(e))
                    continue;
                Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
                bool hit = sp && sp->getState() == SPELL_STATE_PREPARING && sp->GetCastTime() >= 1000 &&
                           sp->GetCastTime() - sp->GetCastTimeRemaining() >= 300 && sp->GetCastTimeRemaining() >= 200;
                if (!hit)
                    if ((sp = e->GetCurrentSpell(CURRENT_CHANNELED_SPELL)))
                        hit = true;
                if (!hit || sp->m_targets.GetUnitTarget() != bot || sp->GetSpellInfo()->IsPositive())
                    continue;
                uint32 const fd = Rank(c, 5384);
                if (fd && Cast(c, bot, 5384, "feign death (cast at us)", true))
                {
                    bot->RemoveAurasDueToSpell(fd);
                    return true;
                }
            }
        // hunter.r3 H3_TRAP: the lone caster - Viper Sting into our trap, Freezing Arrow on it when it stands still
        if (HunterR3(c, H3_TRAP) && c.enemies.size() == 1 && !IsMeleeP(c.enemies[0]) && !Casting(bot))
        {
            Player* e = c.enemies[0];
            float const de = Dist(bot, e);
            if (InBreakableCc(e))
            {
                uint32 const vs = Rank(c, H_VIPERSTING);
                if (vs && !e->HasAura(vs, bot->GetGUID()) && e->GetMaxPower(POWER_MANA) > 0 &&
                    e->GetPower(POWER_MANA) * 100 / e->GetMaxPower(POWER_MANA) > 8 && mana > 8.0f && de < 34.0f && Los(bot, e) &&
                    Cast(c, e, H_VIPERSTING, "viper sting (into our trap)"))
                    return true;
            }
            else if (!Controlled(e) && !e->isMoving() && !DamageImmune(e) && !FearImmune(e) && Hp(e) > 45.0f && de > 8.0f && de < 38.0f &&
                     Los(bot, e) && !OwnDotOn(c, e) && Ready(c, Rank(c, H_FREEZEARROW)) &&
                     BtPvp::DrAllows(e, Rank(c, H_FREEZEARROW)) && CastAt(c, e, H_FREEZEARROW, "freezing arrow (caster)"))
            {
                if (Pet* pet = bot->GetPet())
                    if (pet->IsAlive() && pet->GetVictim() == e)
                        PetAttack(c, nullptr);
                return true;
            }
        }
        // hunter.r3 H3_SCREAM: a priest with Psychic Scream ready walks into its 8 yd - Scatter Shot, else Disengage
        if (HunterR3(c, H3_SCREAM) && !onMe && !Casting(bot))
            for (Player* e : c.enemies)
            {
                if (e->getClass() != CLASS_PRIEST || Controlled(e) || InBreakableCc(e) || Dist(bot, e) > 12.0f || !Los(bot, e))
                    continue;
                uint32 sc = 0;
                for (uint32 r : {10890u, 10888u, 8124u, 8122u})
                    if (e->HasSpell(r))
                    {
                        sc = r;
                        break;
                    }
                if (!sc || e->GetSpellCooldownDelay(sc) != 0)
                    continue;
                if (BtPvp::DrAllows(e, Rank(c, H_SCATTER)) && Cast(c, e, H_SCATTER, "scatter shot (scream range)"))
                    return true;
                float lf = 0.0f;
                if (!Rooted(bot) && Ready(c, Rank(c, H_DISENGAGE)) && LeapFacing(c, e, lf))
                {
                    if (MovingNow(bot))
                        StopMove(c);
                    bot->SetOrientation(lf);
                    bot->SetFacingTo(lf);
                    if (Cast(c, bot, H_DISENGAGE, "disengage (scream range)"))
                        return true;
                }
            }
        // Deterrence deflects spells too: a cast coming in while low, rooted under a mage (Shatter), or very low
        if (caster && !onMe &&
            ((castAtMe && Hp(bot) < 45.0f) ||
             (Rooted(bot) && Hp(bot) < 65.0f && caster->getClass() == CLASS_MAGE && Dist(bot, caster) < 30.0f) ||
             Hp(bot) < 25.0f) &&
            Cast(c, bot, H_DETER, "deterrence (spells)", true))
            return true;
        // round 2 (HF_TRAP): Scatter Shot -> Freezing Arrow on the lone melee on us. Not with our bleed on it (Piercing
        // Shots would break both at once), not into Bladestorm, and only with the trap ready to follow.
        if (HunterV2(c, HF_TRAP) && c.enemies.size() == 1 && IsMeleeP(c.enemies[0]))
        {
            Player* e = c.enemies[0];
            if (Aura* sc = e->GetAura(Rank(c, H_SCATTER), bot->GetGUID()))
            {
                if (sc->GetDuration() > 500 && !OwnDotOn(c, e) &&
                    CastAt(c, e, H_FREEZEARROW, "freezing arrow (melee, after scatter)"))
                    return true;
            }
            else if (onMe == e && Dist(bot, e) <= 10.0f && !Casting(bot) && !InBreakableCc(e) && !OwnDotOn(c, e) &&
                     !e->HasAura(A_BLADESTORM) && !DamageImmune(e) && Rank(c, H_FREEZEARROW) &&
                     !OnCd(bot, Rank(c, H_FREEZEARROW)) && Cast(c, e, H_SCATTER, "scatter (melee on us, trap next)"))
                return true;
        }
        // hunter.r1 HR_FIEND: a priest's Shadowfiend (entry 19668) standing in melee - Freezing Arrow on it. It gives
        // the priest 5% mana per hit for 15 s; frozen it gives nothing (our pet and shots stay on the priest).
        if (HunterR1(c, HR_FIEND) && !Casting(bot) && Ready(c, Rank(c, H_FREEZEARROW)))
            for (Player* e : c.enemies)
            {
                if (e->getClass() != CLASS_PRIEST)
                    continue;
                for (Unit* m : e->m_Controlled)
                {
                    if (!m || m->GetEntry() != 19668 || !m->IsAlive() || InBreakableCc(m) || Controlled(m))
                        continue;
                    Unit* mv = m->GetVictim();
                    if (mv && m->IsWithinMeleeRange(mv) && CastAt(c, m, H_FREEZEARROW, "freezing arrow (shadowfiend)"))
                        return true;
                }
            }
        // Frost Nova / root: free ourselves when it keeps us in the dead zone or out of range / LOS of the target
        if (Rooted(bot) && !onMe && tgt && (Dist(bot, tgt) < 8.0f || Dist(bot, tgt) > 35.0f || !Los(bot, tgt)) &&
            Cast(c, bot, H_MASTERSCALL, "master's call (root)", true))
            return true;
        // a caster in our dead zone: Disengage away from it (facing it = leap back)
        if (tgt && !onMe && !IsMeleeP(tgt) && !Rooted(bot) && Dist(bot, tgt) < 5.5f && !InBreakableCc(tgt) &&
            Ready(c, Rank(c, H_DISENGAGE)) && !Casting(bot))
        {
            if (MovingNow(bot))
                StopMove(c);
            Face(bot, tgt);
            if (Cast(c, bot, H_DISENGAGE, "disengage (caster in dead zone)"))
                return true;
        }
        // Scatter -> Freezing Arrow on a caster: Scatter as the second interrupt (Silencing Shot down), then the
        // trap on the scattered caster when we need the time (burst cooldowns / mana / health)
        for (Player* e : c.enemies)
        {
            if (IsMeleeP(e) || (IsHealerP(e) && e != tgt))
                continue;
            if (Aura* sc = e->GetAura(Rank(c, H_SCATTER), bot->GetGUID()))
            {
                if (sc->GetDuration() > 800 && (OnCd(bot, Rank(c, H_RAPID)) || mana < 50.0f || Hp(bot) < 70.0f) &&
                    !FearImmune(e) && CastAt(c, e, H_FREEZEARROW, "freezing arrow (after scatter)"))
                    return true;
                continue;
            }
            Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            if (!sp)
                sp = e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
            if (!sp || (sp->GetSpellInfo()->IsPositive() && !IsHealerP(e)))
                continue;
            if (!OnCd(bot, Rank(c, H_SILENCE)) || Dist(bot, e) > 15.0f || InBreakableCc(e))
                continue;
            if ((sp->GetSpellInfo()->IsChanneled() || sp->GetCastTimeRemaining() > 300) &&
                Cast(c, e, H_SCATTER, "scatter (interrupt, silencing shot down)", true))
                return true;
        }
        // variant: Readiness as a second burst on a non-melee target - Chimera and Aimed Shot both just went out
        if (HunterFv(c, HF_READY) && tgt && !onMe && !IsMeleeP(tgt) && !InBreakableCc(tgt) && Dist(bot, tgt) < 35.0f &&
            Los(bot, tgt))
        {
            uint32 ch = Rank(c, H_CHIMERA);
            uint32 ai = Rank(c, H_AIMED);
            if (ch && ai && bot->GetSpellCooldownDelay(ch) > 4000 && bot->GetSpellCooldownDelay(ai) > 4000 &&
                !(HunterR3(c, H3_PS) && tgt->HasAura(P_PAINSUP)) &&
                Cast(c, bot, H_READINESS, "readiness (second burst)"))
                return true;
        }
        // Readiness: a second Rapid Fire (and Deterrence / Silencing / Scatter back) once the first one ran out
        uint32 rapid = Rank(c, H_RAPID);
        if (tgt && rapid && OnCd(bot, rapid) && !bot->HasAura(rapid) && bot->GetSpellCooldownDelay(rapid) > 30000 &&
            !(HunterR3(c, H3_PS) && tgt->HasAura(P_PAINSUP)) &&
            Hp(tgt) < 75.0f && (OnCd(bot, deter) || OnCd(bot, Rank(c, H_SILENCE)) || OnCd(bot, Rank(c, H_SCATTER))) &&
            Cast(c, bot, H_READINESS, "readiness (second rapid fire)"))
            return true;
        return false;
    }

    // v131: upkeep = racials / consumables (off-GCD: healing potion, Gift of the Naaru ...) first, then the aspects. The
    // MM Maintain was HunterAspects only, so the brain hunter never drank a potion (melee agent mv23: old AI 0.4 potions +
    // 0.6 Naaru per round vs Frost mage world)
    bool HunterMmMaintain(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        Player* bot = c.bot;
        bool attacked = onMe != nullptr;
        for (Player* e : c.enemies)
            if (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID())
                attacked = true;
        RacialSustain(c, attacked);
        if (HunterAspects(c, tgt, onMe, mana))
            return true;
        // variant: nothing to shoot (enemy immune / in our CC / out of sight) - the free moment for Trueshot Aura
        return !tgt && HunterFv(c, HF_TSA) && HunterTrueshot(c);
    }

    RangedSpec const SPEC_HUNTER_MM = {&KIT_HUNTER, &HunterInstants, &HunterSteady, &HunterMmMaintain, &AutoShot,
                                       &HunterReflex};
}  // namespace BrainImpl
