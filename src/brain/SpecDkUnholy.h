/*
 * mod-bot-tactics - PvP brain: Unholy death knight = MELEE role + KIT_UNHOLY + this rotation.
 * Diseases (Icy Touch at range, Plague Strike), Scourge Strike, Blood Strike, Death Coil as runic power dump (and
 * self heal under Lichborne), Bone Shield / Horn of Winter upkeep, ghoul on the target with Gnaw on enemy casts and
 * the enemy healer in the kill window, Death Pact when low, Empower Rune Weapon when dry in the kill window.
 */

namespace BrainImpl
{
    // Raise Dead: spell_dk_raise_dead resets 46584's cooldown after the cast (the real cooldown is on the ghoul summon),
    // so a guardian ghoul (no Master of Ghouls: GetPet() stays null) or a failed summon made the brain recast it every
    // GCD - 32 casts in one arena and no damage (Keedori, 2026-11-24). One try per 2 minutes (the talented cooldown).
    inline bool RaiseDeadReady(Ctx& c)
    {
        return !c.s->raiseDeadMs || getMSTimeDiff(c.s->raiseDeadMs, c.now) >= 120000;
    }
    inline bool RaiseDeadDone(Ctx& c)
    {
        c.s->raiseDeadMs = c.now ? c.now : 1;
        return true;
    }

    // ------------------------------------------------------------------------------------------------
    // Fable variant (challenge 2026-11-17): the same Unholy brain with a rune / runic power plan for a 1v1.
    // Switch: dk.fable_variant (Params.h), default 0 = everything below is skipped. 1 = all parts; any other value is a
    // bit mask of the parts (for A/B of one part): 2 rotation, 4 runic power plan, 8 ghoul, 16 Empower Rune Weapon,
    // 32 defensives, 64 Strangulate, 128 anti-magic, 256 Death Strike.
    // What a mirror replay showed (main bench 11-16, 33 s duel): the first Scourge Strike went out at second 15-17 -
    // Chains of Ice, Ghoul Frenzy, Bone Shield and a "spare" Icy Touch had eaten the Frost / Unholy runes it needs; Death
    // Pact (40 runic power) waited 5 s at 4-27% HP for runic power that Death Coil dumps had spent; Gnaw was kept for the
    // kill window, where the enemy trinkets it at once (the trinket rule keeps a short stun above 65% HP).
    // ------------------------------------------------------------------------------------------------
    enum : uint32
    {
        UF_ROT = 2,         // rune plan: runes go to diseases + Scourge / Blood Strike only (no Ghoul Frenzy, spare Icy
                            // Touch, Death and Decay), Blood Tap, Horn of Winter in empty GCDs, ghoul re-raised in melee
        UF_RP = 4,          // runic power is kept for Death Pact / Lichborne heals once we are hurt (needs UF_ROT)
        UF_GNAW = 8,        // 1v1: Gnaw whenever it is ready (not only in the kill window), Claw leaves energy for it
        UF_ERW = 16,        // Empower Rune Weapon the first time all runes are down (not only in the kill window)
        UF_DEF = 32,        // Death Pact at 40%, Icebound Fortitude at 55% (stun immune before the enemy's Gnaw window)
        UF_STRANG = 64,     // DK mirror: Strangulate the enemy below 42% / under Lichborne (no Death Coil heals)
        UF_ANTIMAGIC = 128, // vs DK / paladin: Anti-Magic Shell early, Anti-Magic Zone after it
        UF_DS = 256,        // Death Strike instead of Scourge Strike below 90% (needs UF_ROT; our rule: 65%)
        UF_ALL = 510
    };
    constexpr uint32 D_AMZ = 51052, D_AMZ_AURA = 50461, D_GHOUL_FRENZY = 63560, D_CLAW = 47468;

    uint32 UdkFable(Ctx& c)
    {
        uint32 v = uint32(Pm(c, PRM_DK_FABLE_VARIANT));
        return v == 1 ? uint32(UF_ALL) : (v & ~1u);
    }

    // ------------------------------------------------------------------------------------------------
    // Death knight R1 (FABLE_DK_R1.md, 2026-11-21). Switch: dk.r1 (Params.h), bits, default 0 = nothing below runs.
    // Works with and without dk.fable_variant. Bits 1, 2, 4, 16 are for all three specs, 8 / 32 Unholy, 64 Frost.
    // What the replays showed (mask 816 duels): vs a Frost mage Death Grip was the first action of 100% of the duels
    // and on cooldown at 83-88% of the Blinks; the medallion went on a root / snare in 98% of its uses (at 7.6 s) and was
    // gone at 86% of the Deep Freezes, which land 1.4 s after the root with Anti-Magic Shell ready at 46% of them;
    // Icebound Fortitude was cast inside a stun 0.03-0.39 times per duel (17-37% HP lost in stuns per lost duel);
    // Summon Gargoyle came out at 14-32 s and in only 40-47% of the lost duels vs warrior / rogue / mage (Death Coil
    // had spent the 60 runic power); Frost: Death Strike 2.7-4.6 per won duel, 0.2-0.7 per lost one.
    // ------------------------------------------------------------------------------------------------
    enum : uint32
    {
        DR_GRIP = 1,      // vs a caster / hunter: no Death Grip while Chains of Ice can do the job (not as the opener);
                          // rooted: Death Grip pulls the target into melee
        DR_MEDAL = 2,     // no medallion on a root / snare (Grip, Chains, Death Coil reach); it stays for stuns / Polymorph
        DR_AMS = 4,       // frozen by a mage with Deep Freeze ready: Anti-Magic Shell at once
        DR_GARG = 8,      // Unholy: Summon Gargoyle at the first 60 runic power, also from range; no Death Coil before it
        DR_STUN = 16,     // Icebound Fortitude inside a stun (2.5+ s left, an enemy on us, below 90%)
        DR_GHOUL = 32,    // Unholy: ghoul Leap to a target that got away, Gnaw on a cast our Mind Freeze cannot stop
        DR_FROST_DS = 64  // Frost: Death Strike instead of Obliterate below 85% (not 65%)
    };
    constexpr uint32 D_LEAP = 47482, D_DEEP_FREEZE = 44572;

    uint32 DkR1(Ctx& c) { return c.bot->getClass() == CLASS_DEATH_KNIGHT ? uint32(Pm(c, PRM_DK_R1)) : 0u; }

    // RoleMelee.h, Death Grip rule: true = keep it. A target that does not kite yet is chained first (same tick, the
    // snare rule further down); the Grip is for the Blink / Disengage that follows, a root on us, a long cast.
    bool DkGripHold(Ctx& c, Player* tgt)
    {
        if (!(DkR1(c) & DR_GRIP) || !tgt || IsMeleeP(tgt))
            return false;
        Player* bot = c.bot;
        if (Slowed(bot) || Slowed(tgt) || tgt->HasAura(A_HOF))
            return false;
        if (Spell* sp = tgt->GetCurrentSpell(CURRENT_GENERIC_SPELL))
            if (sp->GetCastTime() >= 1500 && sp->GetCastTimeRemaining() > 400)
                return false;
        uint32 chains = Rank(c, D_CHAINS);
        return chains && Ready(c, chains) && !SnareImmune(c, tgt, D_CHAINS);
    }

    // RoleMelee.h, "snare / root vs kiting target": true = the medallion is not spent on it.
    bool DkKeepMedallion(Ctx& c) { return (DkR1(c) & DR_MEDAL) != 0; }

    // Start of every DK Maintain hook (it runs before the role layer's grip / medallion / snare rules).
    bool DkMaintainR1(Ctx& c, Player* t)
    {
        uint32 r = DkR1(c);
        if (!r)
            return false;
        Player* bot = c.bot;
        // frozen by a mage (Frost Nova, Freeze, Frostbite, Shattered Barrier) whose Deep Freeze is ready: the shell
        // makes the stun fail and takes 75% of the Ice Lance / Frostbolt that comes with it
        if ((r & DR_AMS) && !bot->HasAura(D_AMS))
        {
            bool frozen = false;
            for (AuraEffect const* eff : bot->GetAuraEffectsByType(SPELL_AURA_MOD_ROOT))
                if ((eff->GetSpellInfo()->GetSchoolMask() & SPELL_SCHOOL_MASK_FROST) && eff->GetBase()->GetDuration() > 1000)
                    frozen = true;
            if (frozen)
                for (Player* e : c.enemies)
                    if (e->getClass() == CLASS_MAGE && e->HasSpell(D_DEEP_FREEZE) && SeenCdLeft(e, D_DEEP_FREEZE) == 0 &&
                        !Controlled(e) && Dist(bot, e) < 36.0f && Los(bot, e) && Cast(c, bot, D_AMS, "anti-magic shell (frozen)"))
                        return true;
        }
        // rooted with a caster / hunter out of reach: pull it to us (the role rule wants it unsnared or beyond 15 yd)
        if ((r & DR_GRIP) && t && !IsMeleeP(t) && Rooted(bot) && !bot->IsWithinMeleeRange(t) && Dist(bot, t) > 7.0f &&
            !t->HasAura(A_DETERRENCE) && !DamageImmune(t) && !InBreakableCc(t) && Cast(c, t, D_GRIP, "death grip (rooted: pull)"))
        {
            c.s->lastGapMs = c.now;
            return true;
        }
        return false;
    }

    // BrainImpl.h, Controlled branch: Icebound Fortitude is usable while stunned (the core decides; with the immunity
    // purge it also ends the stun). Before the medallion.
    bool DkControlled(Ctx& c)
    {
        Player* bot = c.bot;
        if (!(DkR1(c) & DR_STUN) || !bot->HasAuraType(SPELL_AURA_MOD_STUN) || bot->HasAura(D_IBF))
            return false;
        if (HardCcLeft(bot) < 2500 || Hp(bot) > 90.0f)
            return false;
        bool attacked = false;
        for (Player* e : c.enemies)
            if (!Controlled(e) && (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()) && Dist(e, bot) < 36.0f)
                attacked = true;
        return attacked && Cast(c, bot, D_IBF, "icebound fortitude (in a stun)", true);
    }

    // Summon Gargoyle is ready and the target can take it: runic power is not spent on Death Coil until it is out.
    bool DkGargSave(Ctx& c, Player* t)
    {
        if (!(DkR1(c) & DR_GARG) || !t)
            return false;
        uint32 g = Rank(c, D_GARGOYLE);
        return g && !OnCd(c.bot, g) && !DamageImmune(t) && Hp(t) > 20.0f;
    }

    bool DkGargEarly(Ctx& c, Player* t)
    {
        return DkGargSave(c, t) && !InBreakableCc(t) && Cast(c, t, D_GARGOYLE, "summon gargoyle (early)");
    }

    // Ghoul vs a target that kites / casts: Leap closes the gap, Gnaw is the interrupt where Mind Freeze does not reach.
    void DkGhoulR1(Ctx& c, Player* t)
    {
        if (!(DkR1(c) & DR_GHOUL) || !t)
            return;
        Player* bot = c.bot;
        Pet* pet = bot->GetPet();
        if (!pet || !pet->IsAlive() || Controlled(pet))
            return;
        if (pet->HasSpell(D_GNAW) && !pet->HasSpellCooldown(D_GNAW))
            for (Player* e : c.enemies)
            {
                Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
                bool channel = false;
                if (!sp)
                {
                    sp = e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
                    channel = sp != nullptr;
                }
                if (!sp || Controlled(e) || InBreakableCc(e) || e->HasAura(D_IBF) || pet->GetDistance(e) > 5.0f)
                    continue;
                if (!channel && (sp->GetCastTime() < 1000 || sp->GetCastTimeRemaining() < 300))
                    continue;
                // our own interrupt is in reach and ready: the role layer takes it
                if (bot->IsWithinMeleeRange(e) && !OnCd(bot, Rank(c, D_FREEZE)))
                    continue;
                if (BtPvp::DrAllows(e, D_GNAW) && BtPetCast(c, pet, e, D_GNAW, false) == SPELL_CAST_OK)
                {
                    Act(c, "ghoul gnaw (cast)");
                    return;
                }
            }
        float pd = pet->GetDistance(t);
        if (pd > 8.0f && pd < 28.0f && pet->GetVictim() == t && !Rooted(pet) && !InBreakableCc(t) && !DamageImmune(t) &&
            pet->HasSpell(D_LEAP) && !pet->HasSpellCooldown(D_LEAP) && pet->IsWithinLOSInMap(t) &&
            BtPetCast(c, pet, t, D_LEAP, false) == SPELL_CAST_OK)
            Act(c, "ghoul leap");
    }

    bool FableMaintain(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        if (!bot->HasAura(D_UNHOLY_PRES) && !bot->HasAura(48266) && !bot->HasAura(48263) && Cast(c, bot, 48266, "blood presence"))
            return true;
        uint32 bone = Rank(c, D_BONESHIELD);
        if (bone && !bot->HasAura(bone) && Cast(c, bot, D_BONESHIELD, "bone shield"))
            return true;
        uint32 horn = Rank(c, D_HORN);
        if (horn && !bot->HasAura(horn) && Cast(c, bot, D_HORN, "horn of winter"))
            return true;
        // the ghoul comes back in melee too (after Death Pact: its damage and the next Gnaw for one GCD)
        Pet* pet = bot->GetPet();
        if ((!pet || !pet->IsAlive()) && t && RaiseDeadReady(c) && Cast(c, bot, D_RAISEDEAD, "raise dead") && RaiseDeadDone(c))
            return true;
        return false;
    }

    // Ghoul: our rules, plus in a 1v1 Gnaw whenever it is ready and the stun lands at full / half length.
    void FableGhoul(Ctx& c, Player* t, bool killWindow, uint32 fv)
    {
        Pet* pet = c.bot->GetPet();
        if (!pet || !pet->IsAlive() || Controlled(pet))
            return;
        bool free1v1 = (fv & UF_GNAW) && c.enemies.size() == 1;
        // dk.r1 DR_GHOUL: vs a caster / hunter the stun is kept for a cast (DkGhoulR1) and the kill window
        if ((DkR1(c) & DR_GHOUL) && t && !IsMeleeP(t))
            free1v1 = false;
        bool gnawUp = pet->HasSpell(D_GNAW) && !pet->HasSpellCooldown(D_GNAW);
        if (gnawUp)
        {
            Unit* best = nullptr;
            for (Player* e : c.enemies)
            {
                if (Controlled(e) || InBreakableCc(e) || e->HasAura(D_IBF) || pet->GetDistance(e) > 5.0f)
                    continue;
                bool casting = e->GetCurrentSpell(CURRENT_GENERIC_SPELL) || e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
                if ((casting && IsHealerP(e)) || (killWindow && (e == t || IsHealerP(e))) || (free1v1 && e == t && !DamageImmune(e)))
                    best = e;
            }
            if (best && BtPvp::DrAllows(best, D_GNAW) && BtPetCast(c, pet, best, D_GNAW, false) == SPELL_CAST_OK)
            {
                Act(c, free1v1 && !killWindow ? "ghoul gnaw (ready)" : "ghoul gnaw");
                return;
            }
        }
        // Claw; with Gnaw ready in a 1v1 it leaves the 30 energy Gnaw costs
        if (Unit* v = pet->GetVictim())
            if (pet->HasSpell(D_CLAW) && !pet->HasSpellCooldown(D_CLAW) && pet->IsWithinMeleeRange(v) && !InBreakableCc(v) &&
                pet->GetPower(POWER_ENERGY) >= uint32(free1v1 && gnawUp ? 70 : 40))
                BtPetCast(c, pet, v, D_CLAW, false);
    }

    bool FableTricks(Ctx& c, Player* t, bool killWindow, uint32 fv)
    {
        Player* bot = c.bot;
        FableGhoul(c, t, killWindow, fv);
        Pet* pet = bot->GetPet();
        bool petUp = pet && pet->IsAlive();
        float hp = Hp(bot);
        uint32 rp = bot->GetPower(POWER_RUNIC_POWER) / 10;
        bool inMelee = t && bot->IsWithinMeleeRange(t);
        bool onUs = t && (t->GetVictim() == bot || t->GetTarget() == bot->GetGUID());
        bool dkMirror = t && t->getClass() == CLASS_DEATH_KNIGHT && c.enemies.size() == 1;

        // Death Pact (40 runic power). Short of it: Empower Rune Weapon gives 25 at once
        uint32 pactId = Rank(c, D_DEATHPACT);
        bool pactUp = petUp && pactId && !OnCd(bot, pactId);
        float pactHp = (fv & UF_DEF) ? std::max(Pm(c, PRM_UDK_DEATHPACT_HP), 40.0f) : Pm(c, PRM_UDK_DEATHPACT_HP);
        if (hp < pactHp && petUp)
        {
            if (Cast(c, bot, D_DEATHPACT, "death pact"))
                return true;
            if ((fv & UF_RP) && pactUp && rp < 40 && rp >= 15 &&
                Cast(c, bot, D_ERW, "empower rune weapon (runic power for death pact)"))
                return false;  // off-GCD
        }
        // Icebound Fortitude while there is HP left to protect; it also makes the enemy ghoul's kill-window Gnaw fail
        if ((fv & UF_DEF) && hp < 55.0f && onUs && Cast(c, bot, D_IBF, "icebound fortitude (early)"))
            return true;
        // Lichborne + Death Coil self heal
        bool lichOn = bot->HasAura(D_LICHBORNE);
        if ((fv & UF_RP) && (fv & UF_ROT))
        {
            // with 80 banked, or 40 when it gets tight and Death Pact is gone; 40 stay for Death Pact while it is up
            // (40% HP for the 40 a Death Coil heals ~8% with). The rotation heals on in its empty GCDs
            if (!lichOn && ((hp < 60.0f && rp >= 80) || (hp < 45.0f && rp >= 40 && !pactUp)) && Cast(c, bot, D_LICHBORNE, "lichborne (self heal)"))
                return false;  // off-GCD
            if (lichOn && hp < 50.0f && rp >= (pactUp ? 80u : 40u) && Cast(c, bot, D_COIL, "death coil self (lichborne)"))
                return true;
        }
        else
        {
            if (hp < Pm(c, PRM_UDK_LICHBORNE_HP) && !lichOn && rp >= uint32(Pm(c, PRM_UDK_LICHBORNE_RP)) &&
                Cast(c, bot, D_LICHBORNE, "lichborne (self heal)"))
                return false;  // off-GCD
            if (lichOn && hp < Pm(c, PRM_UDK_COIL_SELF_HP) && Cast(c, bot, D_COIL, "death coil self (lichborne)"))
                return true;
        }
        // anti-magic vs a DK / paladin on us: much of their damage is magic. The shell when the enemy gargoyle is out
        // (its bolts + the Death Coils that follow) instead of waiting for 65% HP, the zone after the shell
        if ((fv & UF_ANTIMAGIC) && t && onUs && inMelee && (t->getClass() == CLASS_DEATH_KNIGHT || t->getClass() == CLASS_PALADIN))
        {
            bool garg = false;
            for (Unit* u : t->m_Controlled)
                if (u && u->IsAlive() && u->GetEntry() == 27829)
                    garg = true;
            bool shell = bot->HasAura(D_AMS), zone = bot->HasAura(D_AMZ_AURA);
            if (!zone && (garg || hp < 75.0f) && Cast(c, bot, D_AMS, "anti-magic shell (early)"))
                return true;
            if (!shell && !zone && (garg || hp < 70.0f) && hp < 90.0f && Cast(c, bot, D_AMZ, "anti-magic zone"))
                return true;
        }
        // DK mirror: silence the enemy when its heals come (Lichborne Death Coils; no Icy Touch / Death Coil either)
        if ((fv & UF_STRANG) && dkMirror && Hp(t) > 8.0f && (Hp(t) < 42.0f || t->HasAura(D_LICHBORNE)) && !InBreakableCc(t) &&
            !t->HasAuraType(SPELL_AURA_MOD_SILENCE) && Cast(c, t, D_STRANGULATE, "strangulate (no heals)"))
            return true;
        if (!(fv & UF_ROT) && petUp && !pet->HasAura(D_GHOUL_FRENZY) && pet->GetVictim() && Cast(c, pet, D_GHOUL_FRENZY, "ghoul frenzy"))
            return true;
        if (t && Dist(bot, t) < 6.0f && Casting(bot) == false && ((fv & UF_ERW) ? (!DamageImmune(t) && !InBreakableCc(t)) : killWindow))
        {
            // all runes down; the early use only when none is about to come back (the gain is the cooldown left)
            uint32 soonest = 0xFFFFFFFF;
            for (uint8 i = 0; i < MAX_RUNES; ++i)
                soonest = std::min(soonest, bot->GetRuneCooldown(i));
            if (soonest > ((fv & UF_ERW) && !killWindow ? 2500u : 0u) && Cast(c, bot, D_ERW, "empower rune weapon"))
                return false;  // off-GCD
        }
        return false;
    }

    bool FableRotation(Ctx& c, Player* t, bool /*killWindow*/, uint32 fv)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        Aura* ffA = t->GetAura(D_FROST_FEVER, bot->GetGUID());
        Aura* bpA = t->GetAura(D_BLOOD_PLAGUE, bot->GetGUID());
        bool ff = ffA != nullptr, bp = bpA != nullptr;
        int32 ffLeft = ffA ? ffA->GetDuration() : 0, bpLeft = bpA ? bpA->GetDuration() : 0;
        float hp = Hp(bot);
        uint32 rp = bot->GetPower(POWER_RUNIC_POWER) / 10;
        uint32 maxRp = std::max<uint32>(bot->GetMaxPower(POWER_RUNIC_POWER) / 10, 100);
        bool inMelee = bot->IsWithinMeleeRange(t);
        // ready runes by what they are now
        uint32 nB = 0, nF = 0, nU = 0, nD = 0;
        for (uint8 i = 0; i < MAX_RUNES; ++i)
            if (!bot->GetRuneCooldown(i))
                switch (bot->GetCurrentRune(i))
                {
                    case RUNE_BLOOD: ++nB; break;
                    case RUNE_FROST: ++nF; break;
                    case RUNE_UNHOLY: ++nU; break;
                    default: ++nD; break;
                }
        // runic power plan: a Death Coil on us under Lichborne heals about twice what it hits the enemy for, and Death
        // Pact needs 40. So once we are hurt and one of them is still to come, Death Coil only goes out at the cap;
        // never into an Anti-Magic Shell (75% absorbed); freely to finish
        bool lichOn = bot->HasAura(D_LICHBORNE);
        uint32 lich = Rank(c, D_LICHBORNE), pact = Rank(c, D_DEATHPACT);
        Pet* pet = bot->GetPet();
        bool lichUp = lich && !OnCd(bot, lich);
        bool pactUp = pact && !OnCd(bot, pact) && pet && pet->IsAlive();
        bool bank = (fv & UF_RP) && Hp(t) > 12.0f && ((lichOn && hp < 90.0f) || (lichUp && hp < 85.0f) || (pactUp && hp < 65.0f));
        uint32 capRp = bank ? maxRp - 10 : uint32(Pm(c, PRM_UDK_COIL_CAP_RP));
        uint32 rangeRp = bank ? std::max<uint32>(80, uint32(Pm(c, PRM_UDK_COIL_RANGE_RP))) : uint32(Pm(c, PRM_UDK_COIL_RANGE_RP));
        uint32 dumpRp = bank ? maxRp - 10 : uint32(Pm(c, PRM_UDK_COIL_DUMP_RP));
        // dk.r1 DR_GARG: the 60 runic power of a ready Summon Gargoyle are not spent on Death Coil
        bool shell = t->HasAura(D_AMS) || DkGargSave(c, t);
        if (!shell && (rp >= capRp || (rp >= rangeRp && !inMelee)) && Cast(c, t, D_COIL, "death coil"))
            return true;
        if (!ff && Cast(c, t, D_ICY, "icy touch"))
            return true;
        if (!bp && Cast(c, t, D_PLAGUE, "plague strike"))
            return true;
        if (ff && bp && hp < ((fv & UF_DS) ? 90.0f : 65.0f) && Cast(c, t, D_DEATHSTRIKE, "death strike (heal)"))
            return true;
        if (ff && bp && Cast(c, t, D_SCOURGE, "scourge strike"))
            return true;
        // Blood Strike on Blood runes only (Reaping turns them into Death runes = the next Scourge Strike); a Death rune
        // waits for its partner
        if (nB && Cast(c, t, D_BLOODSTRIKE, "blood strike"))
            return true;
        // empty GCD from here on -------------------------------------------------------------------------
        if ((fv & UF_RP) && lichOn && hp < 90.0f && rp >= (pactUp ? 80u : 40u) && Cast(c, bot, D_COIL, "death coil self (lichborne)"))
            return true;
        if (!shell && rp >= dumpRp && Cast(c, t, D_COIL, "death coil (dump)"))
            return true;
        // a rune without a partner refreshes a disease that is about to run out (never a rune Scourge Strike could use)
        if (ff && bp && nF && !nU && !nD && ffLeft < 5000 && Cast(c, t, D_ICY, "icy touch (refresh)"))
            return true;
        if (ff && bp && nU && !nF && !nD && bpLeft < 5000 && Cast(c, t, D_PLAGUE, "plague strike (refresh)"))
            return true;
        // Blood Tap: a Blood rune on cooldown comes back as a Death rune (off-GCD)
        if (inMelee && (bot->GetRuneCooldown(0) || bot->GetRuneCooldown(1)) && Cast(c, bot, D_BLOODTAP, "blood tap"))
            return false;
        if (inMelee && nD == 1 && !nB && !nF && !nU)
        {
            // a lone Death rune and nothing comes back within 3 s: Blood Strike beats an empty GCD
            uint32 soonest = 0xFFFFFFFF;
            for (uint8 i = 0; i < MAX_RUNES; ++i)
                if (bot->GetRuneCooldown(i))
                    soonest = std::min(soonest, bot->GetRuneCooldown(i));
            if (soonest > 3000 && Cast(c, t, D_BLOODSTRIKE, "blood strike (lone death rune)"))
                return true;
        }
        // Horn of Winter: 10 runic power for a GCD nothing else wants
        if (inMelee && Cast(c, bot, D_HORN, "horn of winter (filler)"))
            return true;
        return false;
    }

    bool UnholyMaintain(Ctx& c, Player* t)
    {
        if (DkMaintainR1(c, t))
            return true;
        if (UdkFable(c) & UF_ROT)
            return FableMaintain(c, t);
        Player* bot = c.bot;
        // a presence is always up (prep sets one); none = Blood (+15% damage, the old AI's choice too)
        if (!bot->HasAura(D_UNHOLY_PRES) && !bot->HasAura(48266) && !bot->HasAura(48263) && Cast(c, bot, 48266, "blood presence"))
            return true;
        uint32 bone = Rank(c, D_BONESHIELD);
        if (bone && !bot->HasAura(bone) && Cast(c, bot, D_BONESHIELD, "bone shield"))
            return true;
        uint32 horn = Rank(c, D_HORN);
        if (horn && !bot->HasAura(horn) && Cast(c, bot, D_HORN, "horn of winter"))
            return true;
        Pet* pet = bot->GetPet();
        if ((!pet || !pet->IsAlive()) && t && Dist(bot, t) > Pm(c, PRM_UDK_RAISEDEAD_YD) && RaiseDeadReady(c) &&
            Cast(c, bot, D_RAISEDEAD, "raise dead") && RaiseDeadDone(c))
            return true;
        return false;
    }

    // Ghoul: Gnaw (stun) an enemy cast in reach of the ghoul, or the enemy healer / kill target in the kill window.
    bool GhoulGnaw(Ctx& c, Player* t, bool killWindow)
    {
        Pet* pet = c.bot->GetPet();
        if (!pet || !pet->IsAlive() || !pet->HasSpell(D_GNAW) || pet->HasSpellCooldown(D_GNAW) || Controlled(pet))
            return false;
        Unit* best = nullptr;
        for (Player* e : c.enemies)
        {
            if (Controlled(e) || InBreakableCc(e) || e->HasAura(D_IBF) || pet->GetDistance(e) > 5.0f)
                continue;
            bool casting = e->GetCurrentSpell(CURRENT_GENERIC_SPELL) || e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
            if ((casting && IsHealerP(e)) || (killWindow && (e == t || IsHealerP(e))))
                best = e;
        }
        if (best && BtPvp::DrAllows(best, D_GNAW) && BtPetCast(c, pet, best, D_GNAW, false) == SPELL_CAST_OK)
        {
            Act(c, "ghoul gnaw");
            return false;  // pet ability: not our GCD
        }
        // Claw on the ghoul's victim (autocast is off for bot pets: the ghoul did half the old AI's damage)
        if (Unit* v = pet->GetVictim())
            if (pet->HasSpell(47468) && !pet->HasSpellCooldown(47468) && pet->IsWithinMeleeRange(v) && !InBreakableCc(v) &&
                pet->GetPower(POWER_ENERGY) >= 40)
                BtPetCast(c, pet, v, 47468, false);
        return false;
    }

    bool UnholyTricks(Ctx& c, Player* t, bool killWindow)
    {
        // dk.r1: ghoul Leap / Gnaw on a cast (DR_GHOUL), Summon Gargoyle as soon as it can be paid (DR_GARG)
        DkGhoulR1(c, t);
        if (DkGargEarly(c, t))
            return true;
        if (uint32 fv = UdkFable(c))
            return FableTricks(c, t, killWindow, fv);
        Player* bot = c.bot;
        GhoulGnaw(c, t, killWindow);
        Pet* pet = bot->GetPet();
        if (Hp(bot) < Pm(c, PRM_UDK_DEATHPACT_HP) && pet && pet->IsAlive() && Cast(c, bot, D_DEATHPACT, "death pact"))
            return true;
        // Lichborne + Death Coil self heal when low (the old AI does it), Ghoul Frenzy on the ghoul
        if (Hp(bot) < Pm(c, PRM_UDK_LICHBORNE_HP) && !bot->HasAura(D_LICHBORNE) && bot->GetPower(POWER_RUNIC_POWER) >= uint32(Pm(c, PRM_UDK_LICHBORNE_RP) * 10.0f) &&
            Cast(c, bot, D_LICHBORNE, "lichborne (self heal)"))
            return false;  // off-GCD
        if (bot->HasAura(D_LICHBORNE) && Hp(bot) < Pm(c, PRM_UDK_COIL_SELF_HP) && Cast(c, bot, D_COIL, "death coil self (lichborne)"))
            return true;
        if (pet && pet->IsAlive() && !pet->HasAura(63560) && pet->GetVictim() && Cast(c, pet, 63560, "ghoul frenzy"))
            return true;
        if (killWindow && t && Dist(bot, t) < 6.0f && Casting(bot) == false)
        {
            bool runesDry = true;
            for (uint8 i = 0; i < MAX_RUNES; ++i)
                if (bot->GetRuneCooldown(i) == 0)
                    runesDry = false;
            if (runesDry && Cast(c, bot, D_ERW, "empower rune weapon"))
                return false;  // off-GCD
        }
        return false;
    }

    bool UnholyRotation(Ctx& c, Player* t, bool killWindow)
    {
        if (uint32 fv = UdkFable(c); fv & UF_ROT)
            return FableRotation(c, t, killWindow, fv);
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        bool ff = t->HasAura(D_FROST_FEVER, bot->GetGUID());
        bool bp = t->HasAura(D_BLOOD_PLAGUE, bot->GetGUID());
        uint32 rp = bot->GetPower(POWER_RUNIC_POWER) / 10;
        bool gargSave = DkGargSave(c, t);  // dk.r1 DR_GARG
        // Death Coil when runic power caps / the target is out of reach
        if (!gargSave && (rp >= uint32(Pm(c, PRM_UDK_COIL_CAP_RP)) || (rp >= uint32(Pm(c, PRM_UDK_COIL_RANGE_RP)) && !bot->IsWithinMeleeRange(t))) && Cast(c, t, D_COIL, "death coil"))
            return true;
        if (!ff && Cast(c, t, D_ICY, "icy touch"))
            return true;
        if (!bp && Cast(c, t, D_PLAGUE, "plague strike"))
            return true;
        // Death Strike (same Frost + Unholy runes as Scourge Strike) heals 5% per disease when hurt - the Blood DK's
        // sustain (#1 in ladder 2); Unholy had none outside Lichborne. Brain mirror, 32 duels per arm, sides swapped:
        // vs Feral 36% -> 75%, Ret 17% -> 66%, Arms 25% -> 31%, Enh 6% -> 19%
        if (ff && bp && Hp(bot) < 65.0f && Cast(c, t, D_DEATHSTRIKE, "death strike (heal)"))
            return true;
        if (ff && bp && Cast(c, t, D_SCOURGE, "scourge strike"))
            return true;
        // Death and Decay under a target that stands (not next to our breakable CC)
        if (ff && bp && !t->isMoving() && !OurCcNear(c, 15.0f) && CastAt(c, t, D_DND, "death and decay"))
            return true;
        if (Cast(c, t, D_BLOODSTRIKE, "blood strike"))
            return true;
        if (!gargSave && rp >= uint32(Pm(c, PRM_UDK_COIL_DUMP_RP)) && Cast(c, t, D_COIL, "death coil (dump)"))
            return true;
        if (!ff || !bp)
            return false;
        // nothing else: refresh a disease early with spare runes
        if (Cast(c, t, D_ICY, "icy touch (spare)"))
            return true;
        return false;
    }

    MeleeSpec const SPEC_DK_UNHOLY = {&KIT_UNHOLY, &UnholyRotation, &UnholyMaintain, &UnholyTricks};
}  // namespace BrainImpl
