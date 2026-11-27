/*
 * mod-bot-tactics - PvP brain: Enhancement shaman = MELEE role + KIT_ENH + these hooks.
 *
 *   upkeep      Lightning Shield (Water Shield when low on mana and nobody hits us), Strength of Earth / Windfury
 *               totems once in melee (only when the fight stands still), Ghost Wolf to close a long gap
 *   reactive    Grounding Totem vs a CC / big cast at us, Tremor Totem vs a fear class in reach (or a feared mate),
 *               Earthbind Totem vs a target that kites us, Purge of a defensive buff (Ice Barrier, PW:Shield, Hand of
 *               Freedom / Protection) on the target
 *   survival    Shamanistic Rage below 60% with an attacker on us, instant Healing Wave with 5 Maelstrom stacks below 50%
 *               (Lesser Healing Wave when nothing can interrupt us below 35%)
 *   rotation    Stormstrike, Lava Lash, Earth Shock (Flame Shock first when it is missing and the target does not
 *               kite; Frost Shock on a runner via the kit), Maelstrom 5 = Lightning Bolt, Feral Spirit / Heroism as burst
 *   control     Wind Shear (kit interrupt, 25 yd), Hex on the enemy healer in the kill window / as a reset when losing
 *
 * Enhancement R1 (FABLE_ENH_R1.md): the rules behind the enh.fable bits (EF_*), all off by default.
 */

namespace BrainImpl
{
    enum : uint32
    {
        SH_STORMSTRIKE = 17364, SH_LAVALASH = 60103, SH_EARTHSHOCK = 8042, SH_FLAMESHOCK = 8050, SH_FROSTSHOCK = 8056,
        SH_LBOLT = 403, SH_HW = 331, SH_LHW = 8004, SH_FERAL = 51533, SH_SRAGE = 30823, SH_WINDSHEAR = 57994,
        SH_PURGE = 370, SH_HEX = 51514, SH_GROUNDING = 8177, SH_TREMOR = 8143, SH_EARTHBIND = 2484, SH_SOE = 8075,
        SH_WFTOTEM = 8512, SH_LSHIELD = 324, SH_WSHIELD = 52127, SH_HEROISM = 32182, SH_BLOODLUST = 2825,
        SH_GHOSTWOLF = 2645, SH_MAELSTROM = 53817, SH_SATED = 57724, SH_EXHAUSTION = 57723, SH_FIREELE = 2894,
        SH_STONECLAW = 5730, SH_GLYPH_STONECLAW = 63298, SH_STONECLAW_SHIELD = 55277
    };

    // enh.fable bits (Params.h ENH_FABLE)
    enum : uint32
    {
        EF_GROUND = 1,  // Grounding Totem on cooldown vs a caster / hunter that has us as its target
        EF_EARTH = 2,   // earth slot by comp: Earthbind vs our own snares (Earthen Power), Tremor ahead of a shout
        EF_WOLF = 4,    // instant Ghost Wolf between shocks on a kiting ranged target
        EF_CLAW = 8,    // Stoneclaw Totem as a shield (Glyph of Stoneclaw Totem)
        EF_SURV = 16    // Shamanistic Rage / Maelstrom heal earlier
    };

    // enh.r1 bits (Params.h ENH_R1, SHAMAN_DPS_R1.md); bit 1 (Wind Shear kept for heals) is RoleRanged.h SDR_KICKSAVE
    enum : uint32
    {
        NR1_TOTEM = 2,   // totem economy: the Tremor a fear team needs stays, no Strength of Earth over it
        NR1_MW = 4,      // Maelstrom 5: instant Hex on the free enemy healer in a kill window, instant heal for our healer
        NR1_SR = 8,      // Shamanistic Rage below 80% under attack, or inside a stun with an enemy on us
        NR1_LUST = 16,   // Heroism once the team fight is on
        NR1_PURGE = 32   // Purge economy: a defensive buff only when the strikes are on cooldown (or HoF / HoP / target low)
    };

    struct EnhMem
    {
        uint32 groundMs = 0;   // last Grounding Totem try (EF_GROUND)
        uint32 tremorMs = 0;   // last Tremor Totem (EF_EARTH)
        uint32 bindMs = 0;     // last Earthbind against our own snares (EF_EARTH)
        uint32 wolfMs = 0;     // Ghost Wolf entered (EF_WOLF)
        uint32 wolfOffMs = 0;  // Ghost Wolf left (EF_WOLF)
        uint32 clawMs = 0;     // last Stoneclaw Totem (EF_CLAW)
    };
    std::mutex g_enhLock;
    std::unordered_map<uint64, EnhMem> g_enh;
    EnhMem& EnhOf(Ctx& c)
    {
        std::lock_guard<std::mutex> lock(g_enhLock);
        return g_enh[c.bot->GetGUID().GetRawValue()];
    }

    Kit MakeEnhKit()
    {
        Kit k;
        k.interrupt[0] = SH_WINDSHEAR;
        k.ccHealer[0] = SH_HEX;
        k.slowRanged = SH_FROSTSHOCK;
        k.burst[0] = SH_FERAL;
        return k;
    }
    Kit const KIT_ENH = MakeEnhKit();

    // Our totem of this spell (any rank) alive within r yd
    bool TotemNear(Ctx& c, uint32 first, float r)
    {
        uint32 id = Rank(c, first);
        if (!id)
            return true;  // unknown spell: count as present (nothing to cast)
        for (uint8 i = SUMMON_SLOT_TOTEM_FIRE; i < MAX_TOTEM_SLOT; ++i)
        {
            ObjectGuid g = c.bot->m_SummonSlot[i];
            if (!g)
                continue;
            Creature* tot = c.bot->GetMap()->GetCreature(g);
            if (tot && tot->IsAlive() && tot->GetUInt32Value(UNIT_CREATED_BY_SPELL) == id && Dist(c.bot, tot) <= r)
                return true;
        }
        return false;
    }

    // SHAMAN_DPS_R1 Ghost Wolf, all three shaman specs (ele.r1 16, enh.r1 64, shaman.resto4 512). Narrow on purpose:
    //   (a) arena, out of combat (preparation / gate), moving, nobody in reach: the form for the walk (mana refills in prep);
    //   (b) escape to our healer (the healer: to the partner) when it is more than 15 yd away: a melee on us that is out of
    //       melee range and slowed / rooted / controlled, we are neither rooted nor snared, no free enemy caster (ranged
    //       DPS) within 40 yd to punish the run, mana >= 40%, Elemental / Restoration below 85% (Enhancement below 50%);
    //       one straight run (out once the healer is within 8 yd, a melee is back within 6 yd, or after 6 s), 20 s apart;
    //   (c) Enhancement: the old gap closer on a fleeing target keeps working, with the 40% mana guard in combat.
    // No wolf-kiting inside melee range, no kite loop. Data: Spell.dbc 2645 +40% run speed (MOD_INCREASE_SPEED 40), 2 s
    // cast that Improved Ghost Wolf 16287 (2/2 in the ele / enh / resto pvp premades) makes instant; the form is Beast
    // (SpellShapeshiftForm.dbc 16, creatureType 1) and Sap rank 4 (51724, TargetCreatureType 0x47 = Beast, Dragonkin,
    // Demon, Humanoid) still lands on it - no Sap protection on 3.3.5 (ranks 1-3: Humanoid only). The form does not remove
    // snares (core RemoveAurasByShapeShift only for druid forms); the 40% applies on top of a snare.
    enum : uint8 { GWM_NONE = 0, GWM_PREP = 1, GWM_ESCAPE = 2 };
    struct WolfMem
    {
        uint32 inMs = 0;
        uint32 outMs = 0;
        uint8 mode = GWM_NONE;
    };
    std::mutex g_wolfLock;
    std::unordered_map<uint64, WolfMem> g_wolf;
    WolfMem& WolfOf(Ctx& c)
    {
        std::lock_guard<std::mutex> lock(g_wolfLock);
        return g_wolf[c.bot->GetGUID().GetRawValue()];
    }
    bool ShamWolfBit(Ctx& c)
    {
        if (c.bot->getClass() != CLASS_SHAMAN)
            return false;
        switch (c.s->tab)
        {
            case 0: return (uint32(Pm(c, PRM_ELE_R1)) & 16u) != 0;
            case 1: return (uint32(Pm(c, PRM_ENH_R1)) & 64u) != 0;
            case 2: return (uint32(Pm(c, PRM_SHAMAN_RESTO4)) & 512u) != 0;
            default: return false;
        }
    }
    Player* WolfDest(Ctx& c)
    {
        Player* d = c.healer && c.healer != c.bot ? c.healer : c.partner;
        return d && d != c.bot && d->IsAlive() ? d : nullptr;
    }
    // true = owns the tick (cast the form / runs the escape)
    bool ShamWolf(Ctx& c)
    {
        Player* bot = c.bot;
        if (!ShamWolfBit(c) || bot->duel || !bot->InArena())
            return false;
        WolfMem& w = WolfOf(c);
        float nearE = 999.0f;
        for (Player* e : c.enemies)
            nearE = std::min(nearE, Dist(bot, e));
        float const reach = c.s->tab == 1 ? 8.0f : 30.0f;  // where the spec starts to fight
        // "out of combat": the flag, or (sh5 bench: no gate wolf in 24 matches - the flag is set from the gate on) the opener
        // has not happened yet - everybody above 95%, nobody on us - with mana above 40%
        bool calm = !bot->IsInCombat();
        if (!calm && ManaPct(bot) >= 40.0f)
        {
            calm = true;
            for (Player* a : c.allies)
                if (Hp(a) < 95.0f)
                    calm = false;
            for (Player* e : c.enemies)
                if (Hp(e) < 95.0f || (e->GetVictim() == bot && Dist(bot, e) < 8.0f))  // (a target alone is no opener: the enemy picks us at the gate)
                    calm = false;
        }
        if (bot->HasAura(SH_GHOSTWOLF))
        {
            if (w.mode == GWM_NONE)
                return false;  // another rule's form (Enhancement gap closer / enh.fable EF_WOLF)
            if (w.mode == GWM_PREP && calm && nearE > reach && c.now - w.inMs < 20000)
                return false;  // the layers walk us on, faster
            if (w.mode == GWM_ESCAPE)
            {
                Player* d = WolfDest(c);
                if (d && !MeleeOn(c, bot, 6.0f) && !Rooted(bot) && Dist(bot, d) > 8.0f && c.now - w.inMs < 6000)
                {
                    MoveTo(c, d->GetPositionX(), d->GetPositionY(), d->GetPositionZ(), "ghost wolf (escape)");
                    return true;
                }
            }
            bot->RemoveAurasDueToSpell(SH_GHOSTWOLF);
            w.mode = GWM_NONE;
            w.outMs = c.now;
            Act(c, "leave ghost wolf");
            return false;
        }
        if (!(bot->HasSpell(16287) || bot->HasAura(16287)) || Rooted(bot) || Slowed(bot) || c.now - w.outMs < 3000)
            return false;
        // (a) preparation / gate
        if (calm)
        {
            if (nearE > reach + 10.0f && Cast(c, bot, SH_GHOSTWOLF, "ghost wolf (gate)"))
            {
                w.mode = GWM_PREP;
                w.inMs = c.now;
                return true;
            }
            return false;
        }
        // (b) escape
        float const hpMax = c.s->tab == 1 ? 50.0f : 85.0f;
        Player* d = WolfDest(c);
        if (ManaPct(bot) < 40.0f || Hp(bot) >= hpMax || c.now - w.inMs < 20000 || !d || Dist(bot, d) <= 15.0f)
            return false;
        bool threat = false;
        for (Player* e : c.enemies)
        {
            float de = Dist(bot, e);
            if (!IsMeleeP(e))
            {
                if (!IsHealerP(e) && !Controlled(e) && de < 40.0f)
                    return false;  // a free enemy caster punishes the run (no cast in the form)
                continue;
            }
            if (de > 15.0f)
                continue;
            bool const onUs = e->GetVictim() == bot || e->GetTarget() == bot->GetGUID();
            if (Controlled(e) || Rooted(e) || Slowed(e))
            {
                if (onUs && de >= 5.0f)
                    threat = true;
                continue;
            }
            if (de < 12.0f)
                return false;  // a free melee in reach: the run is a wolf-kite in melee range
        }
        if (!threat || !Cast(c, bot, SH_GHOSTWOLF, "ghost wolf (escape)"))
            return false;
        w.mode = GWM_ESCAPE;
        w.inMs = c.now;
        MoveTo(c, d->GetPositionX(), d->GetPositionY(), d->GetPositionZ(), "ghost wolf (escape)");
        return true;
    }

    uint32 MaelstromStacks(Player* bot)
    {
        Aura* a = bot->GetAura(SH_MAELSTROM);
        return a ? a->GetStackAmount() : 0;
    }

    bool EnhMaintain(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        uint32 const fb = uint32(Pm(c, PRM_ENH_FABLE));
        EnhMem& em = EnhOf(c);
        // enh.r1 bit 64 (SHAMAN_DPS_R1.md): Ghost Wolf at the gate / as an escape to our healer; its own form is left by
        // ShamWolf, not by the reach rule below
        if (ShamWolf(c))
            return true;
        bool const wolfBit = ShamWolfBit(c);
        // out of Ghost Wolf once in reach (no attack / spell in the form)
        if (bot->HasAura(SH_GHOSTWOLF) && t && WolfOf(c).mode == GWM_NONE)
        {
            bool leave = Dist(bot, t) < 8.0f;
            // EF_WOLF: also out when the form does nothing for us (rooted, 6 s without getting there, we need a heal)
            // or when a cast in Wind Shear range wants the interrupt (no spell in the form)
            if ((fb & EF_WOLF) && !leave)
            {
                if (Rooted(bot) || c.now - em.wolfMs > 6000 || Hp(bot) < 35.0f)
                    leave = true;
                if (!OnCd(bot, SH_WINDSHEAR))
                    for (Player* e : c.enemies)
                    {
                        Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
                        if (sp && sp->GetCastTime() >= 1000 && sp->GetCastTimeRemaining() > 300 && Dist(bot, e) < 24.0f)
                            leave = true;
                    }
            }
            if (leave)
            {
                bot->RemoveAurasDueToSpell(SH_GHOSTWOLF);
                em.wolfOffMs = c.now;
                Act(c, "cancel ghost wolf");
            }
        }
        float mana = ManaPct(bot);
        uint32 ls = Rank(c, SH_LSHIELD), ws = Rank(c, SH_WSHIELD);
        bool shield = (ls && bot->HasAura(ls)) || (ws && bot->HasAura(ws));
        if (!shield)
        {
            if (mana < 25.0f && !MeleeOn(c, bot, 8.0f) && Cast(c, bot, SH_WSHIELD, "water shield"))
                return true;
            if (Cast(c, bot, SH_LSHIELD, "lightning shield"))
                return true;
        }
        // EF_WOLF: instant Ghost Wolf (Improved Ghost Wolf 2/2, +40% speed) on a ranged target that keeps us out: only
        // between shocks (Frost Shock on cooldown, or the target is slowed already), not with 5 Maelstrom stacks (the
        // instant bolt / heal comes first), at most every 4 s. R1: 0.02 Ghost Wolves per Frost mage duel, 75% of the
        // duel spent at 5.5-20 yd.
        if ((fb & EF_WOLF) && t && !bot->HasAura(SH_GHOSTWOLF) && bot->HasSpell(16287) && !IsMeleeP(t) && !InBreakableCc(t) &&
            Dist(bot, t) > 11.0f && !Rooted(bot) && Hp(bot) >= 35.0f && MaelstromStacks(bot) < 5 &&
            c.now - em.wolfOffMs > 4000 && (OnCd(bot, Rank(c, SH_FROSTSHOCK)) || Slowed(t)) &&
            Cast(c, bot, SH_GHOSTWOLF, "ghost wolf (kiter)"))
        {
            em.wolfMs = c.now;
            return true;
        }
        // Ghost Wolf to close a long gap on a runner (the form drops in reach, above)
        if (t && !bot->HasAura(SH_GHOSTWOLF) && Dist(bot, t) > 18.0f && t->isMoving() && !Rooted(bot) &&
            (!wolfBit || !bot->IsInCombat() || ManaPct(bot) >= 40.0f) &&  // enh.r1 bit 64: mana guard
            (!(fb & EF_WOLF) || c.now - em.wolfOffMs > 4000) && Cast(c, bot, SH_GHOSTWOLF, "ghost wolf (gap)"))
        {
            em.wolfMs = c.now;
            return true;
        }
        return false;
    }

    // Shamanistic Rage rule (off-GCD), also run by BrainImpl before cohesion / movement (owner 3v3 parena_20261127_135225:
    // the Enhancement went 57% -> dead in 5 s moving "back to healer" - EnhTricks never ran, no Shamanistic Rage)
    void EnhRage(Ctx& c)
    {
        Player* bot = c.bot;
        if (!bot->HasSpell(SH_SRAGE) || bot->HasSpellCooldown(SH_SRAGE) || Controlled(bot))
            return;
        bool attacked = false;
        for (Player* e : c.enemies)
            if (!Controlled(e) && (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()))
                attacked = true;
        uint32 const fb = uint32(Pm(c, PRM_ENH_FABLE));
        uint32 const nr1 = ShamDpsR1(c);
        float const srHp = (nr1 & NR1_SR) ? 80.0f : ((fb & EF_SURV) ? 75.0f : 60.0f);
        if ((Hp(bot) < srHp && attacked) || ManaPct(bot) < 15.0f)
            Cast(c, bot, SH_SRAGE, "shamanistic rage");
    }

    bool EnhTricks(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        float hp = Hp(bot);
        uint32 const fb = uint32(Pm(c, PRM_ENH_FABLE));
        EnhMem& em = EnhOf(c);
        bool attacked = false;
        for (Player* e : c.enemies)
            if (!Controlled(e) && (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()))
                attacked = true;
        // Shamanistic Rage (off-GCD): damage reduction + mana
        // EF_SURV: at 75% (30% less damage for 15 s on a 1 min cooldown: R1 Arms duels last 22 s, at 60% half of it is
        // lost with us)
        uint32 const nr1 = ShamDpsR1(c);
        // enh.r1 NR1_SR: at 80% (SHAMAN_DPS_R1.md: one Shamanistic Rage per match at 56-59% health while the owner's rogue
        // killed the Enhancement in 45-63 s); the stun case is EnhControlled
        float const srHp = (nr1 & NR1_SR) ? 80.0f : ((fb & EF_SURV) ? 75.0f : 60.0f);
        if ((hp < srHp && attacked) || ManaPct(bot) < 15.0f)
            Cast(c, bot, SH_SRAGE, "shamanistic rage");
        uint32 mw = MaelstromStacks(bot);
        // instant heal with 5 Maelstrom stacks
        // EF_SURV: below 60%; only below 35% while the target is below 30% (then the stacks are the kill)
        float mwHealHp = 50.0f;
        if (fb & EF_SURV)
            mwHealHp = (t && Hp(t) < 30.0f && !DamageImmune(t) && !InBreakableCc(t)) ? 35.0f : 60.0f;
        if (mw >= 5 && hp < mwHealHp && Cast(c, bot, SH_HW, "healing wave (maelstrom)"))
            return true;
        // enh.r1 NR1_MW (SHAMAN_DPS_R1.md): five Maelstrom stacks make Hex and Healing Wave instant too (Spell.dbc 53817
        // EffectSpellClassMask: Lightning Bolt, Chain Lightning, Healing Wave, Lesser Healing Wave, Chain Heal, Hex).
        // Our healer below 40% gets the instant Healing Wave; in a kill window (target below 60% or in a hard CC) the free
        // enemy healer gets the instant Hex (a 1.5 s cast otherwise).
        if ((nr1 & NR1_MW) && mw >= 5 && !bot->duel)
        {
            Player* h = c.healer;
            if (h && h != bot && h->IsAlive() && Hp(h) < 40.0f && Dist(bot, h) < 38.0f && Los(bot, h) &&
                Cast(c, h, SH_HW, "healing wave (maelstrom, healer)"))
                return true;
            if (t && (Hp(t) < 60.0f || HardCcLeft(t) > 1000) && !DamageImmune(t))
                for (Player* e : c.enemies)
                    if (e != t && IsHealerP(e) && !InBreakableCc(e) && !Controlled(e) && !DamageImmune(e) &&
                        !BtPvp::HasDamageOverTime(e) && BtPvp::DrAllows(e, Rank(c, SH_HEX)) && Dist(bot, e) < 30.0f && Los(bot, e) &&
                        Cast(c, e, SH_HEX, "hex (maelstrom, healer)"))
                        return true;
        }
        // EF_CLAW: Stoneclaw Totem as a shield. With Glyph of Stoneclaw Totem (in the PvP build) the drop puts an absorb
        // of 4x the totem's health on us for 15 s; 30 s cooldown, earth slot (the totem also taunts pets). Under attack
        // below 80%, not while the shield is still on. R1: 0.0 Stoneclaws per duel.
        if ((fb & EF_CLAW) && attacked && hp < 80.0f && bot->HasAura(SH_GLYPH_STONECLAW) && !bot->HasAura(SH_STONECLAW_SHIELD) &&
            Cast(c, bot, SH_STONECLAW, "stoneclaw totem (shield)"))
        {
            em.clawMs = c.now;
            return true;
        }
        // a hard cast heal only when nothing can interrupt us
        if (hp < 35.0f && !InterruptThreat(c, 1500) && !MeleeOn(c, bot, 8.0f) && Cast(c, bot, SH_LHW, "lesser healing wave"))
            return true;

        // EF_GROUND: a caster / hunter (not a healer) has us, or a teammate standing next to us, as its target: Grounding
        // Totem whenever it is ready (15 s cooldown) and none stands. R1: a brain Frost mage sends 6.3 Ice Lances, 3.6 Fire
        // Blasts, 1.4 Deep Freezes (6.9 s of stun) and 1 Brain Freeze bolt per duel, all instant - the cast rule below
        // grounded 0.12 of them. Retail: the totem takes the next single-target harmful spell aimed at a party member
        // within 10 yd and dies with it.
        if ((fb & EF_GROUND) && c.now - em.groundMs > 1500 && !TotemNear(c, SH_GROUNDING, 20.0f))
        {
            bool want = false;
            for (Player* e : c.enemies)
            {
                if (IsMeleeP(e) || IsHealerP(e) || Controlled(e) || Dist(bot, e) > 36.0f || !Los(bot, e))
                    continue;
                for (Player* a : c.allies)
                    if ((a == bot || Dist(bot, a) < 8.0f) && (e->GetVictim() == a || e->GetTarget() == a->GetGUID()))
                        want = true;
            }
            if (want)
            {
                em.groundMs = c.now;
                if (Cast(c, bot, SH_GROUNDING, "grounding totem (caster)"))
                    return true;
            }
        }
        // Grounding Totem vs a CC / big cast at us (or at our healer)
        for (Player* e : c.enemies)
        {
            Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            if (!sp || Dist(bot, e) > 35.0f)
                continue;
            Unit* st = sp->m_targets.GetUnitTarget();
            bool atUs = st == bot || (st && st == c.healer && Dist(bot, st) < 25.0f);
            if (atUs && (BtPvp::IsCcSpell(sp->GetSpellInfo()) || sp->GetCastTime() >= 2000) && sp->GetCastTimeRemaining() < 1200 &&
                !TotemNear(c, SH_GROUNDING, 30.0f) && Cast(c, bot, SH_GROUNDING, "grounding totem"))
                return true;
        }
        // Tremor Totem: a fear class close (priest / warlock), or a feared teammate
        bool fear = false, feared = false;
        for (Player* e : c.enemies)
            if ((e->getClass() == CLASS_PRIEST || e->getClass() == CLASS_WARLOCK) && Dist(bot, e) < 20.0f && !Controlled(e))
                fear = true;
        for (Player* a : c.allies)
            if (a->HasAuraType(SPELL_AURA_MOD_FEAR) && Dist(bot, a) < 25.0f)
                fear = feared = true;
        // EF_EARTH: a warrior next to us whose Intimidating Shout we have not seen on cooldown (2 min): Tremor stands
        // before the shout (R1: 0.8 shouts and 6.2 s of fear on us per Arms duel, Tremor 0.0). Once it is used the slot
        // goes back to Strength of Earth.
        if (fb & EF_EARTH)
            for (Player* e : c.enemies)
                if (e->getClass() == CLASS_WARRIOR && Dist(bot, e) < 15.0f && !Controlled(e) && e->HasSpell(5246) &&
                    SeenCdLeft(e, 5246) == 0)
                    fear = true;
        // EF_EARTH: a Tremor that was just replaced / left behind comes back after 8 s at the earliest unless somebody is
        // feared right now (R1 vs Shadow priest: 4.6 Tremor + 1.9 Strength of Earth per 25 s duel, each replacing the other)
        // enh.r1 NR1_TOTEM: the same limit (10 s) without the rest of EF_EARTH. Live: 2 Tremors + 1 Strength of Earth per
        // 53 s match vs the owner's rogue + Disc; bench 11-22: 8.1 Tremors + 6.1 Strength of Earth per 103 s match vs
        // warrior + Disc - the two replaced each other every GCD while a priest stood within 20 yd.
        bool const tremorOk = (!(fb & EF_EARTH) && !(nr1 & NR1_TOTEM)) || feared ||
                              c.now - em.tremorMs > ((fb & EF_EARTH) ? 8000u : 10000u);
        if (fear && tremorOk && !TotemNear(c, SH_TREMOR, 25.0f) && Cast(c, bot, SH_TREMOR, "tremor totem"))
        {
            em.tremorMs = c.now;
            return true;
        }
        if (!t)
            return false;
        float d = Dist(bot, t);
        // EF_EARTH: Earthbind Totem at our feet against our own snares. Earthen Power (2/2 in the PvP build): each pulse
        // (on the drop, then every 3 s) takes all snares off party members within reach of the totem. Only when a snare
        // really sits on us, we are not rooted, and the target is out of reach; not while the slot is Tremor's.
        // R1 vs a brain Frost mage: 150 s of snare auras summed per 47 s duel, 75% of the duel at 5.5-20 yd.
        if ((fb & EF_EARTH) && !fear && (bot->HasSpell(51524) || bot->HasSpell(51523)) &&
            bot->HasAuraWithMechanic(1 << MECHANIC_SNARE) && !Rooted(bot) && !bot->IsWithinMeleeRange(t) && d > 5.0f &&
            d < 30.0f && c.now - em.bindMs > 4000 && !TotemNear(c, SH_EARTHBIND, 8.0f))
        {
            em.bindMs = c.now;
            if (Cast(c, bot, SH_EARTHBIND, "earthbind totem (earthen power)"))
                return true;
        }
        // Earthbind vs a target that kites us (in reach of the totem)
        if (d > 5.0f && d < 10.0f && !Slowed(t) && !t->HasAura(A_HOF) && t->isMoving() && !TotemNear(c, SH_EARTHBIND, 15.0f) &&
            Cast(c, bot, SH_EARTHBIND, "earthbind totem"))
            return true;
        // Purge a defensive buff off the target (Ice Barrier, PW: Shield, Hand of Freedom / Protection, Innervate)
        // enh.r1 NR1_PURGE (SHAMAN_DPS_R1.md): a Purge is a GCD the strikes do not get (bench 11-22: 8-9 Purges per match,
        // 5 Stormstrikes in 103 s). Hand of Freedom / Protection always; the shields only when no strike is ready or the
        // target is below 50%.
        bool const purgeAll = !(nr1 & NR1_PURGE) || Hp(t) < 50.0f ||
                              (OnCd(bot, Rank(c, SH_STORMSTRIKE)) && OnCd(bot, Rank(c, SH_LAVALASH)) && OnCd(bot, Rank(c, SH_EARTHSHOCK)));
        if (!InBreakableCc(t))
            for (uint32 b : {11426u, 13031u, 13032u, 13033u, 27134u, 33405u, 43038u, 43039u, 48065u, 48066u, 1044u, 1022u,
                             5599u, 10278u, 29166u, 17u, 592u, 600u, 3747u, 6065u, 6066u, 10898u, 10899u, 10900u, 10901u,
                             25217u, 25218u, 48065u})
                if (t->HasAura(b) && (purgeAll || b == 1044u || b == 1022u || b == 5599u || b == 10278u) &&
                    Cast(c, t, SH_PURGE, "purge (defensive buff)"))
                    return true;
        // Hex as a reset when we lose the trade (target not in a DR'd / immune state)
        if (hp < 35.0f && Hp(t) > hp + 20.0f && !Controlled(t) && c.enemies.size() == 1 && Cast(c, t, SH_HEX, "hex (reset)"))
            return true;
        // totems for the fight once in melee and the fight stands (both standing)
        if (bot->IsWithinMeleeRange(t) && !t->isMoving() && Hp(t) > 40.0f)
        {
            // EF_EARTH: not over a Tremor we want, nor (vs a ranged target) over the Earthbind that keeps our snares off
            // EF_CLAW: the Stoneclaw Totem keeps the slot for 8 s (it taunts pets; the next totem is one more GCD)
            bool const earthBusy = ((fb & EF_EARTH) && (fear || (!IsMeleeP(t) && c.now - em.bindMs < 15000))) ||
                                   ((nr1 & NR1_TOTEM) && fear) ||
                                   ((fb & EF_CLAW) && c.now - em.clawMs < 8000);
            if (!earthBusy && !TotemNear(c, SH_SOE, 20.0f) && Cast(c, bot, SH_SOE, "strength of earth totem"))
                return true;
            // EF_GROUND: vs a caster / hunter target the air slot is Grounding's (each Windfury Totem would be replaced
            // 15 s later, a GCD each way)
            bool const airForGround = (fb & EF_GROUND) && !IsMeleeP(t) && !IsHealerP(t);
            if (!airForGround && ManaPct(bot) > 40.0f && !TotemNear(c, SH_WFTOTEM, 20.0f) && !TotemNear(c, SH_GROUNDING, 30.0f) &&
                Cast(c, bot, SH_WFTOTEM, "windfury totem"))
                return true;
        }
        // Fire Elemental Totem (10 min cooldown, 2 min of Fire Nova / Fire Blast) once the fight is on: in melee, target
        // below 85% or in the kill window, no breakable CC of ours it could break (audit 2026-11-17: the old Enh drops it
        // 0.9 per fight, the brain never)
        if (Pm(c, PRM_ENH_FIRE_ELE) >= 0.5f && bot->IsWithinMeleeRange(t) && (killWindow || Hp(t) < 85.0f) &&
            !InBreakableCc(t) && !OurCcNear(c, 20.0f) && ManaPct(bot) > 25.0f && Cast(c, bot, SH_FIREELE, "fire elemental totem"))
            return true;
        // Heroism / Bloodlust in the kill window
        // enh.r1 NR1_LUST (SHAMAN_DPS_R1.md): in a team fight once it is on - the target below 80% or the enemy healer in a
        // hard CC - not only in the kill window
        bool lustNow = killWindow;
        if ((nr1 & NR1_LUST) && !bot->duel && c.enemies.size() >= 2 && !DamageImmune(t))
        {
            lustNow = lustNow || Hp(t) < 80.0f;
            for (Player* e : c.enemies)
                if (IsHealerP(e) && e != t && HardCcLeft(e) > 2000)
                    lustNow = true;
        }
        if (lustNow && bot->IsWithinMeleeRange(t) && !bot->HasAura(SH_SATED) && !bot->HasAura(SH_EXHAUSTION) &&
            (Cast(c, bot, SH_HEROISM, "heroism") || Cast(c, bot, SH_BLOODLUST, "bloodlust")))
            return false;
        return false;
    }

    // enh.r1 NR1_SR: Shamanistic Rage is usable while stunned (Spell.dbc 30823 AttributesEx5 0x8): inside a stun with an
    // enemy on us below 95% it goes out before the trinket logic (BrainImpl.h Controlled branch).
    bool EnhControlled(Ctx& c)
    {
        Player* bot = c.bot;
        if (bot->getClass() != CLASS_SHAMAN || c.s->tab != 1 || !(ShamDpsR1(c) & NR1_SR) || !bot->HasAuraType(SPELL_AURA_MOD_STUN) ||
            Hp(bot) >= 95.0f || bot->HasAura(SH_SRAGE))
            return false;
        bool on = false;
        for (Player* e : c.enemies)
            if (!Controlled(e) && e->GetVictim() == bot && Dist(e, bot) < 8.0f)
                on = true;
        uint32 const id = Rank(c, SH_SRAGE);
        SpellInfo const* si = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
        return on && si && si->HasAttribute(SPELL_ATTR5_ALLOW_WHILE_STUNNED) && Cast(c, bot, SH_SRAGE, "shamanistic rage (stunned)", true);
    }

    bool EnhRotation(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        if (bot->HasAura(SH_GHOSTWOLF))
            return false;
        uint32 mw = MaelstromStacks(bot);
        if (mw >= 5 && Cast(c, t, SH_LBOLT, "lightning bolt (maelstrom)"))
            return true;
        if (Cast(c, t, SH_STORMSTRIKE, "stormstrike"))
            return true;
        uint32 fs = Rank(c, SH_FLAMESHOCK);
        if (fs && !t->HasAura(fs, bot->GetGUID()) && Hp(t) > 25.0f && Cast(c, t, SH_FLAMESHOCK, "flame shock"))
            return true;
        if (Cast(c, t, SH_EARTHSHOCK, "earth shock"))
            return true;
        if (Cast(c, t, SH_LAVALASH, "lava lash"))
            return true;
        if (mw >= 4 && Hp(t) < 25.0f && Cast(c, t, SH_LBOLT, "lightning bolt (finish)"))
            return true;
        (void)killWindow;
        return false;
    }

    MeleeSpec const SPEC_SHAMAN_ENH = {&KIT_ENH, &EnhRotation, &EnhMaintain, &EnhTricks};
}  // namespace BrainImpl
