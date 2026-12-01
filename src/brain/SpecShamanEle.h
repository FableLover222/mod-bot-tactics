/*
 * mod-bot-tactics - PvP brain: Elemental shaman = RANGED role + KIT_SHAMAN_ELE + these hooks.
 * Flame Shock + Lava Burst, Lightning Bolt / Chain Lightning when the cast can finish, Frost Shock on a free melee
 * (layer slow), Thunderstorm on a melee next to us, Earthbind, Wind Shear (layer interrupt reflex), Grounding Totem
 * vs a CC / big cast on us, Purge, Hex with DR, Tremor Totem vs fear, self heals (Nature's Swiftness, Healing Wave),
 * Water Shield, Elemental Mastery. Cast gate / in-flight hold from the caster helpers (SpecMageFrost.h /
 * SpecPriestShadow.h).
 */

namespace BrainImpl
{
    enum : uint32
    {
        E_LB = 403, E_CL = 421, E_LVB = 51505, E_FLAMESHOCK = 8050, E_EARTHSHOCK = 8042, E_FROSTSHOCK = 8056,
        E_SHEAR = 57994, E_THUNDER = 51490, E_GROUNDING = 8177, E_PURGE = 370, E_HEX = 51514, E_EARTHBIND = 2484,
        E_TREMOR = 8143, E_EM = 16166, E_WATERSHIELD = 52127, E_HW = 331, E_LHW = 8004, E_NS = 16188,
        E_CLEANSE = 51886, E_FIREELE = 2894, E_RIPTIDE = 61295, E_EARTHSHIELD = 974, E_CHAINHEAL = 1064,
        E_MANATIDE = 16190, E_TIDALFORCE = 55198, E_STONECLAW = 5730, E_BLOODLUST = 2825, E_HEROISM = 32182,
        E_CURETOX = 526, E_CLEANSETOTEM = 8170
    };

    Kit MakeEleKit()
    {
        Kit k;
        k.interrupt[0] = E_SHEAR;
        k.ccHealer[0] = E_HEX;
        k.slowRanged = E_FROSTSHOCK;
        k.slowMelee = E_FROSTSHOCK;
        k.slowAoe = E_EARTHBIND;
        k.burst[0] = E_EM;
        return k;
    }
    Kit const KIT_SHAMAN_ELE = MakeEleKit();

    struct ShamMem
    {
        uint32 hexMs = 0;
        uint32 groundMs = 0;
        uint32 purgeMs = 0;   // last Purge (casters: Ele vs Frost mage purged Mana Shield every 1.6 s for 150 s = timeout)
        uint32 shieldMs = 0;  // last Water / Earth Shield cast (a melee strips the charges in seconds)
        uint32 selfHealMs = 0;
        uint32 cleanseMs = 0;
        uint32 cleanseTotemMs = 0;  // last Cleansing Totem (shaman.cure bit 2)
        uint32 esMs = 0;      // Restoration: last Earth Shield cast (shaman.resto bit 1)
        uint32 tremorMs = 0;  // Restoration: last Tremor Totem dropped ahead of a fear (shaman.resto bit 4)
        uint32 wolfMs = 0;    // Restoration: last Ghost Wolf (shaman.resto bit 16)
        uint32 lustMs = 0;    // Arena R2: last Heroism / Bloodlust try
        uint32 wfMs = 0;      // Arena R2 (shaman.resto2 bit 64): last Windfury Totem for the melee partner
        uint32 soeMs = 0;     // ... last Strength of Earth Totem
        uint32 springMs = 0;  // RSHAM R4 (shaman.resto4 bit 2): last Mana Spring Totem
        uint32 wsKeepMs = 0;  // RSHAM R4 (shaman.resto4 bit 1): last Water Shield of the keep-up rule
    };
    std::mutex g_shamLock;
    std::unordered_map<uint64, ShamMem> g_sham;
    ShamMem& ShamOf(Ctx& c)
    {
        std::lock_guard<std::mutex> lock(g_shamLock);
        return g_sham[c.bot->GetGUID().GetRawValue()];
    }

    // An enemy casting a CC or a long cast at u (Grounding / LOS answer)
    Player* CastingAt(Ctx& c, Unit* u, bool ccOnly)
    {
        for (Player* e : c.enemies)
        {
            Spell* sp = CastingNow(e);
            if (!sp || sp->m_targets.GetUnitTarget() != u)
                continue;
            // (1.5 s: a hasted Frostbolt is under 2 s - casters22 Ele vs Frost mage grounded 1 cast in 33 s, 1-15)
            if (BtPvp::IsCcSpell(sp->GetSpellInfo()) || (!ccOnly && sp->GetCastTime() >= 1500))
                return e;
        }
        return nullptr;
    }

    // Shaman utility shared by Elemental and Restoration: Grounding, Tremor, Purge, Cleanse Spirit, Water Shield.
    bool ShamanUtility(Ctx& c, Player* onMe, float mana, bool healer, bool noWaterShield = false,
                       bool noCleanse = false, bool noPurge = false)
    {
        Player* bot = c.bot;
        ShamMem& sm = ShamOf(c);
        // Grounding Totem: a CC / long cast coming at us or our teammate
        for (Player* a : c.allies)
            if (Player* caster = CastingAt(c, a, a != bot))
                if (Dist(bot, a) < 20.0f && c.now - sm.groundMs > 1000 && Cast(c, bot, E_GROUNDING, "grounding totem"))
                {
                    sm.groundMs = c.now;
                    (void)caster;
                    return true;
                }
        // ele.r1 ER1_GROUNDDK (LSD_REVIEW.md, Fable 2026-12-01: vs Ret/DK/RSham our Disc is gripped at 6 s in 24/24 losses
        // and dies 25 s later; the Elemental never had Grounding down before the grip, 0/24, while Shadowplay's kept-up
        // Grounding ate 0.77 grips per match): a Death Knight within 35 yd whose Death Grip we have not seen used ->
        // Grounding kept up while a teammate is within 20 yd of us (the totem takes one harmful spell aimed at a party
        // member near it)
        if (!healer && (ShamDpsR1(c) & ER1_GROUNDDK) && mana >= 20.0f && c.now - sm.groundMs > 16000 &&
            !TotemNear(c, E_GROUNDING, 20.0f))
        {
            bool mateNear = false;
            for (Player* a : c.allies)
                if (a != bot && a->IsAlive() && Dist(bot, a) < 20.0f)
                    mateNear = true;
            if (mateNear)
                for (Player* e : c.enemies)
                    if (e->getClass() == CLASS_DEATH_KNIGHT && e->IsAlive() && !Controlled(e) && Dist(bot, e) <= 35.0f &&
                        Los(bot, e) && SeenCdLeft(e, D_GRIP) == 0 && Cast(c, bot, E_GROUNDING, "grounding totem (vs grip)"))
                    {
                        sm.groundMs = c.now;
                        return true;
                    }
        }
        // Stoneclaw Totem taunts the enemy pets / guardians on us (Mirror Image, Water Elemental, warlock demons): the old
        // shaman's wins vs Frost mage had 2-3 Stoneclaws each (casters25 brain Ele 0-16, 33 image Frostbolts per duel)
        for (Player* e : c.enemies)
        {
            bool petOnUs = false;
            for (Unit* m : e->m_Controlled)
                if (m && m->IsAlive() && m->GetVictim() == bot && Dist(bot, m) < 20.0f)
                    petOnUs = true;
            if (petOnUs && Cast(c, bot, E_STONECLAW, "stoneclaw totem (pets)"))
                return true;
        }
        // Tremor Totem: a teammate (or we) feared / charmed / asleep
        for (Player* a : c.allies)
            if ((a->HasAuraType(SPELL_AURA_MOD_FEAR) || a->HasAuraType(SPELL_AURA_MOD_CHARM)) && Dist(bot, a) < 25.0f &&
                Cast(c, bot, E_TREMOR, "tremor totem"))
                return true;
        // Cleanse Spirit (curses / poisons / diseases) on a teammate under a nasty one. A CC one at once; any other one at
        // most every 10 s (casters34 Resto vs Sub rogue: 20 Cleanse Spirits per duel on re-applied poisons, OOM, 13-3 vs
        // old 16-0)
        bool anyCleanse = c.now - sm.cleanseMs > 10000;
        for (Player* a : c.allies)
            for (auto const& kv : a->GetAppliedAuras())
            {
                if (kv.second->IsPositive() || noCleanse)
                    continue;
                uint32 d = kv.second->GetBase()->GetSpellInfo()->Dispel;
                if ((d == DISPEL_CURSE || d == DISPEL_POISON || d == DISPEL_DISEASE) &&
                    (BtPvp::IsCcSpell(kv.second->GetBase()->GetSpellInfo()) || (anyCleanse && (healer || a == bot))) &&
                    Cast(c, a, E_CLEANSE, "cleanse spirit"))
                {
                    sm.cleanseMs = c.now;
                    return true;
                }
            }
        // shaman.cure (FABLE_SHAMAN_R1.md): the loop above needs Cleanse Spirit, a Restoration talent - an Elemental
        // never removed a poison (vs Assassination 10 of 64 duels won, Crippling Poison on it the whole duel, 0 cures).
        // Bit 2: Cleansing Totem (8170: one poison and one disease off every party member within 30 yd every 3 s) while a
        // teammate carries one, at most every 20 s (a kite walks out of its range). Bit 1: Cure Toxins (526) when Cleanse
        // Spirit is not known: a CC poison / disease on a teammate at once, another one on ourselves at most every 10 s.
        uint32 const cureBits = uint32(Pm(c, PRM_SHAMAN_CURE));
        if (cureBits)
        {
            bool const knowsCleanse = Rank(c, E_CLEANSE) != 0;
            Player* toxOn = nullptr;
            Player* cureOn = nullptr;
            for (Player* a : c.allies)
            {
                if (Dist(bot, a) > 30.0f)
                    continue;
                for (auto const& kv : a->GetAppliedAuras())
                {
                    if (kv.second->IsPositive())
                        continue;
                    SpellInfo const* tsi = kv.second->GetBase()->GetSpellInfo();
                    if (tsi->Dispel != DISPEL_POISON && tsi->Dispel != DISPEL_DISEASE)
                        continue;
                    if (!toxOn)
                        toxOn = a;
                    if (!cureOn && (BtPvp::IsCcSpell(tsi) || (anyCleanse && a == bot)))
                        cureOn = a;
                }
            }
            if ((cureBits & 2u) && toxOn && mana > 15.0f && c.now - sm.cleanseTotemMs > 20000 &&
                !TotemNear(c, E_CLEANSETOTEM, 30.0f) && Cast(c, bot, E_CLEANSETOTEM, "cleansing totem"))
            {
                sm.cleanseTotemMs = c.now;
                return true;
            }
            if ((cureBits & 1u) && !knowsCleanse && cureOn && Los(bot, cureOn) && Cast(c, cureOn, E_CURETOX, "cure toxins"))
            {
                sm.cleanseMs = c.now;
                return true;
            }
        }
        // Purge enemy buffs (freedom / protection / heals / mana)
        if (!noPurge && mana > 20.0f && !onMe && c.now - sm.purgeMs > 6000)
            for (Player* e : c.enemies)
                if (StealWorth(e, false, DispMust(c)) && Dist(bot, e) < 30.0f && Los(bot, e) && Cast(c, e, E_PURGE, "purge"))
                    {
                        sm.purgeMs = c.now;
                        return true;
                    }
        uint32 ws = Rank(c, E_WATERSHIELD);
        // under a melee the orbs go in seconds: recast only every 15 s or when mana runs short (casters17 Resto vs Arms:
        // 15 Water Shields and 16 Earth Shields per duel, the old shaman 2 and 3)
        if (ws && !bot->HasAura(ws) && !noWaterShield && (!onMe || mana < 50.0f || c.now - sm.shieldMs > 30000) &&
            Cast(c, bot, E_WATERSHIELD, "water shield"))
        {
            sm.shieldMs = c.now;
            return true;
        }
        return false;
    }

    // shaman.ele_arena (Arena R2, FABLE_ARENA_R2.md): Elemental in a team fight with a healer of ours alive
    enum : uint32 { EA_STAND = 1, EA_PURGE = 2, EA_HEX = 4, EA_LUST = 8 };
    inline uint32 EleArena(Ctx& c)
    {
        return !c.bot->duel && c.healer && c.healer != c.bot && c.enemies.size() >= 2 ? uint32(Pm(c, PRM_SHAMAN_ELE_ARENA)) : 0u;
    }

    // Arena R2: Heroism / Bloodlust once per fight (Sated 57724 / Exhaustion 57723 block the next one for 10 min)
    bool ShamLust(Ctx& c)
    {
        ShamMem& sm = ShamOf(c);
        if (c.now - sm.lustMs < 5000 || c.bot->HasAura(57724) || c.bot->HasAura(57723))
            return false;
        sm.lustMs = c.now;
        return Cast(c, c.bot, E_HEROISM, "heroism") || Cast(c, c.bot, E_BLOODLUST, "bloodlust");
    }

    // a magic absorb shield on e (Power Word: Shield, Ice Barrier ...)
    bool ElePurgeShield(Player* e)
    {
        for (auto const& kv : e->GetAppliedAuras())
        {
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            if (kv.second->IsPositive() && si->Dispel == DISPEL_MAGIC && si->HasAura(SPELL_AURA_SCHOOL_ABSORB))
                return true;
        }
        return false;
    }

    // ele.r1 ER1_EM (SHAMAN_DPS_R1.md): Elemental Mastery (3 min; the next Lightning Bolt / Chain Lightning / Lava Burst is
    // instant, plus 15% spell haste for 15 s - Spell.dbc 16166 / 64701) only when Lava Burst is off its cooldown and our
    // Flame Shock is on the target: the instant is a Lava Burst that crits (Flame Shock up) and the haste covers the casts
    // after it. live55 baseline: EM at 6 s, before any contact, in 6 of 8 matches; its instant waited 11 s for a Lava Burst.
    bool EleEmLvb(Ctx& c, Unit* t, bool fsUp)
    {
        if (!(ShamDpsR1(c) & ER1_EM) || !fsUp || !t)
            return false;
        Player* bot = c.bot;
        uint32 const lvb = Rank(c, E_LVB);
        if (!lvb || bot->HasSpellCooldown(lvb) || bot->HasAura(E_EM) || Dist(bot, t) > 30.0f || !Los(bot, t))
            return false;
        // the target is hurt (below 90%): not on the opener - sh2 vs warrior + Disc cast it at 6.5 s, right after the first Flame
        // Shock, and sat the haste out in the Charge stun ("we are attacked" was true from the Charge on)
        if (Hp(t) >= 90.0f || MovingNow(bot))
            return false;
        if (!Cast(c, bot, E_EM, "elemental mastery (lava burst)", true))
            return false;
        Cast(c, t, E_LVB, "lava burst (em)");
        return true;
    }

    // ele.r1 ER1_NOHEALFS (SHAMAN_DPS_R1.md): in a team fight no Flame Shock on the enemy healer while our Hex can be used on
    // it within the DoT's 18 s - Hex breaks on damage, and the Hex rules (EleMaintain, EA_HEX, Control.h CF_NODOT) skip a
    // target with a DoT. live55 baseline: the opener Flame Shock went on the enemy Disc at 6.2 s (31 yd) in 5 of 8 matches.
    bool EleFsOk(Ctx& c, Unit* t)
    {
        if (!(ShamDpsR1(c) & ER1_NOHEALFS) || c.bot->duel)
            return true;
        Player* tp = t ? t->ToPlayer() : nullptr;
        // (an arena counts as a team fight from the gate on: the rogue of rogue + Disc is in stealth and never seen yet -
        // sh1 still put the opener Flame Shock on the Disc at 6.1 s in 8 of 8 matches)
        if (!tp || !IsHealerP(tp) || (c.enemies.size() + c.hidden.size() < 2 && !c.bot->InArena()))
            return true;
        uint32 const hex = Rank(c, E_HEX);
        return !hex || c.bot->GetSpellCooldownDelay(hex) > 18000;
    }

    bool EleMaintain(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        Player* bot = c.bot;
        ShamMem& sm = ShamOf(c);
        float hp = Hp(bot);
        bool attacked = AttackersOf(c, bot) > 0 || onMe;
        if (CasterInFlight(c, 0))
            return true;
        RacialSustain(c, attacked);
        // Thunderstorm: a free melee next to us (knock back + daze), then the kite. Vs a rogue it waits for the Kidney
        // Shot (owner feedback 2026-11-14: knock it away right after its second stun ends - not while Kidney is still
        // ready to stun us again on arrival) unless we are low.
        if (Player* m = MeleeOn(c, bot, 9.0f))
            if (!Rooted(m) && !InBreakableCc(m) &&
                (m->getClass() != CLASS_ROGUE || SeenCdLeft(m, 408) > 0 || hp < 75.0f) &&
                Cast(c, bot, E_THUNDER, m->getClass() == CLASS_ROGUE ? "thunderstorm (after kidney)" : "thunderstorm"))
            {
                c.s->kiteUntil = c.now + 2000;
                return true;
            }
        // emergency heal: Nature's Swiftness + Healing Wave, else Healing Wave / Lesser Healing Wave when it can finish
        if (hp < 40.0f && attacked)
        {
            if (!bot->HasAura(E_NS) && Cast(c, bot, E_NS, "nature's swiftness"))
                return true;
            if (bot->HasAura(E_NS) && Cast(c, bot, E_HW, "healing wave (ns)"))
                return true;
        }
        // Lesser Healing Wave is Nature like our Lightning Bolt: a kick on it locks our damage too. One per 6 s, and into a
        // ready interrupt only when really low (casters20 Ele vs Frost mage: 26 self-heals per duel, 11 Counterspelled,
        // 6.6k damage, 0-14)
        if (hp < 55.0f && c.now - sm.selfHealMs > 6000 && MageCastOk(c, CastMsOf(c, E_LHW)) &&
            (hp < 30.0f || !InterruptThreat(c, CastMsOf(c, E_LHW) + 200)) && Cast(c, bot, E_LHW, "lesser healing wave self"))
        {
            sm.selfHealMs = c.now;
            return true;
        }
        if (ShamanUtility(c, onMe, mana, false))
            return true;
        // shaman.ele_arena EA_LUST: Heroism / Bloodlust once the fight is on (the kill target in reach and hurt, or we are hit)
        if ((EleArena(c) & EA_LUST) && tgt && Dist(bot, tgt) < 30.0f && Los(bot, tgt) && (attacked || Hp(tgt) < 85.0f) && ShamLust(c))
            return true;
        // shaman.ele_arena EA_PURGE (nobody on us; the turret has its own copy): the absorb shield / heal buffs of the kill target
        if ((EleArena(c) & EA_PURGE) && tgt && mana > 35.0f && c.now - sm.purgeMs > 10000 && !InBreakableCc(tgt) && !DamageImmune(tgt) &&
            Dist(bot, tgt) < 30.0f && Los(bot, tgt) && ElePurgeShield(tgt) && Cast(c, tgt, E_PURGE, "purge (arena)"))
        {
            sm.purgeMs = c.now;
            return true;
        }
        // shaman.fire_elemental: Fire Elemental Totem once the fight is on and an enemy is close enough for it to reach
        // (the Elemental brain had no line for it: 0.1-0.5 per duel, all from the old AI). Not next to a breakable CC of
        // ours (its Fire Nova breaks it).
        if (Pm(c, PRM_SHAMAN_ELE_FIRE_ELE) > 0.5f && tgt && mana > 25.0f && (attacked || Hp(tgt) < 85.0f) &&
            !InBreakableCc(tgt) && !OurCcNear(c, 20.0f))
        {
            bool close = false;
            for (Player* e : c.enemies)
                if (Dist(bot, e) < 15.0f && !DamageImmune(e))
                    close = true;
            if (close && Cast(c, bot, E_FIREELE, "fire elemental totem"))
                return true;
        }
        // Hex: team fight kill window (the healer / the other enemy); duel: a reset when low and tools are down
        if (c.now - sm.hexMs > 2000 && MageCastOk(c, CastMsOf(c, E_HEX)))
        {
            Player* hexT = nullptr;
            // shaman.team_hex: the free enemy healer / off-target is hexed whenever Hex is ready and the cast is safe,
            // not only in the kill window (a healed target rarely drops below 50% first: FABLE_SHAMAN_R1.md)
            bool const teamHex = Pm(c, PRM_SHAMAN_TEAM_HEX) > 0.5f;
            if (c.enemies.size() >= 2 && tgt && (Hp(tgt) < 50.0f || teamHex))
            {
                for (Player* e : c.enemies)
                    if (e != tgt && (IsHealerP(e) || !hexT))
                        hexT = e;
            }
            else if (c.enemies.size() == 1 && hp < 45.0f && Hp(c.enemies[0]) > 45.0f && OnCd(bot, Rank(c, E_THUNDER)))
                hexT = c.enemies[0];
            if (hexT && !InBreakableCc(hexT) && !Controlled(hexT) && !BtPvp::HasDamageOverTime(hexT) &&
                BtPvp::DrAllows(hexT, Rank(c, E_HEX)) && Cast(c, hexT, E_HEX, "hex"))
            {
                sm.hexMs = c.now;
                return true;
            }
        }
        // Earthbind vs a free melee coming in
        if (Player* m = MeleeOn(c, bot, 12.0f))
            if (!Slowed(m) && Cast(c, bot, E_EARTHBIND, "earthbind totem"))
                return true;
        return false;
    }

    bool EleRotation(Ctx& c, Unit* t, float mana, bool moving)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        uint32 fs = Rank(c, E_FLAMESHOCK);
        bool fsUp = fs && t->HasAura(fs, bot->GetGUID());
        // a Fire Ward (Frost Warding) reflects Flame Shock / Lava Burst back on us: a reflected one killed us at low HP
        // for real (casters20 Ele vs Frost mage, 2 draws in 16)
        bool fireWard = HasWard(t, M_FIREWARD);
        if (!fireWard && !fsUp && EleFsOk(c, t) && Cast(c, t, E_FLAMESHOCK, "flame shock"))
            return true;
        // ele.r1 ER1_EM: Elemental Mastery (off the GCD) right before a Lava Burst that is ready, onto our Flame Shock
        if (EleEmLvb(c, t, fsUp && !fireWard))
            return true;
        // Elemental Mastery: the next Lava Burst / Lightning Bolt is instant
        if (bot->HasAura(E_EM) || bot->HasAura(64701))
        {
            if (!fireWard && fsUp && Cast(c, t, E_LVB, "lava burst (em)"))
                return true;
            if (InstantNow(c, E_LB) && Cast(c, t, E_LB, "lightning bolt (em)"))
                return true;
        }
        if (!moving)
        {
            if (!fireWard && fsUp && LockCast(c, t, E_LVB, "lava burst"))
                return true;
            int near2 = 0;
            for (Player* e : c.enemies)
                if (e != t && Dist(e, t) < 10.0f && !InBreakableCc(e))
                    ++near2;
            // the target's pets / guardians next to it (Mirror Image, Water Elemental): Chain Lightning jumps to them
            // (casters24 Ele vs Frost mage: 33 Mirror Image Frostbolts landed on us per duel, 0-16; the old shaman's
            // Chain Lightning killed the images)
            if (!near2)
                for (Unit* m : t->m_Controlled)
                    if (m && m->IsAlive() && t->GetDistance(m) < 12.0f)
                        ++near2;
            // Chain Lightning on cooldown even single-target: more damage per cast than Lightning Bolt (the old Ele cast it 4-7x
            // per duel vs a Shadow priest, 15-1; brain 0x, 12-4)
            if (LockCast(c, t, E_CL, near2 ? "chain lightning" : "chain lightning (single)"))
                return true;
            if (LockCast(c, t, E_LB, "lightning bolt"))
                return true;
        }
        Player* tp = t->ToPlayer();
        if (tp && IsMeleeP(tp) && !Slowed(tp) && !HasWard(t, M_FROSTWARD) && Dist(bot, t) < 20.0f && Cast(c, t, E_FROSTSHOCK, "frost shock"))
            return true;
        if ((fsUp || fireWard) && Cast(c, t, E_EARTHSHOCK, moving ? "earth shock (moving)" : "earth shock"))
            return true;
        return false;
    }

    // A melee without an interrupt or gap closer (Ret) is fought standing, not kited. An Elemental shaman
    // cannot outrun anything (no Blink, no Disengage); kiting left it one instant per GCD (ladder 2: 0-12% vs every
    // melee spec, dead in 20-25 s with ~28 "move kite" and ~10 casts per duel). Standing: Thunderstorm, Frost Shock /
    // Earthbind, Flame Shock, Elemental Mastery, hard-cast Lava Burst / Chain Lightning, Lesser Healing Wave when low.
    // Measured (32 duels per arm): brain Ret 0% -> 22-28%. Vs a kicker (warrior, rogue, DK, Enh) standing gained
    // nothing vs the brain (0-2 of 32 either way) and lost vs the old warrior (78% -> 53%): those are still kited.
    // Owns the tick while such a melee is on us.
    bool EleTurret(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        Player* bot = c.bot;
        Player* m = onMe ? onMe : MeleeOn(c, bot, 10.0f);
        if (!m || PhysImmune(m) || (m->GetVictim() != bot && Dist(bot, m) > 6.0f))
            return false;
        // shaman.ele_arena EA_STAND (Arena R2): a team fight with our healer alive - stand under any melee. 2v2 with a
        // Disc vs rogue + Disc (64 matches, 0 won): 84 "move kite" and 38 "state Kite" per match, 0.7 Lightning Bolts,
        // 0 Lava Bursts, 0 Chain Lightnings, 27k damage in 127 s; the rogue kicked 0.2 times per match. A kick on Lava
        // Burst locks Fire only, so casts are not dropped for a ready kick either.
        uint32 const ea = EleArena(c);
        bool const arena = (ea & EA_STAND) != 0 && !m->HasAura(A_BLADESTORM);
        // (a Feral has no kick either, but Feral Charge / Dash: standing vs the old Feral in the open world fell from
        // 75% to 34%, duel 97% -> 94%, brain Feral 0 -> 0; so only a paladin - no kick, no gap closer)
        if (!arena)
        {
            if (m->getClass() != CLASS_PALADIN)
                return false;
            for (uint32 id : INTERRUPTS)
                if (m->HasSpell(id))
                    return false;
        }
        if (Spell* cs = CastingNow(bot))
        {
            int32 left = cs->GetCastTimeRemaining();
            if (!arena && left > 200 && KickThreat(c, uint32(left)))
            {
                bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                Act(c, "cancel cast (kick)");
            }
            else
                return true;  // let it land; no kite step that would cancel it
        }
        ShamMem& sm = ShamOf(c);
        float hp = Hp(bot), d = Dist(bot, m);
        bool canHit = !InBreakableCc(m) && !DamageImmune(m);
        if (c.s->moving && MovingNow(bot))
            StopMove(c);
        RacialSustain(c, true);
        if (hp < 40.0f)
        {
            if (!bot->HasAura(E_NS) && Cast(c, bot, E_NS, "nature's swiftness"))
                return true;
            if (bot->HasAura(E_NS) && Cast(c, bot, E_HW, "healing wave (ns)"))
                return true;
        }
        if (d < 9.0f && !Rooted(m) && !InBreakableCc(m) && (m->getClass() != CLASS_ROGUE || SeenCdLeft(m, 408) > 0 || hp < 75.0f) &&
            Cast(c, bot, E_THUNDER, "thunderstorm"))
            return true;
        if (arena)
        {
            if ((ea & EA_LUST) && ShamLust(c))
                return true;
            // totems / Grounding / Tremor / cures / Water Shield (the Maintain hook never runs while the turret owns the tick)
            if (ShamanUtility(c, m, mana, false))
                return true;
            Player* other = nullptr;
            for (Player* e : c.enemies)
                if (e != tgt && e != m && (IsHealerP(e) || !other))
                    other = e;
            // EA_HEX: the enemy that nobody hits (the healer first) - Hex when no kick reaches the cast (Hex is Nature:
            // a kick on it would lock Lightning Bolt and our heals), not into a DoT (it breaks on damage), DR checked
            if ((ea & EA_HEX) && other && c.now - sm.hexMs > 2000 && Dist(bot, other) < 30.0f && Los(bot, other) &&
                !InBreakableCc(other) && !Controlled(other) && !DamageImmune(other) && !BtPvp::HasDamageOverTime(other) &&
                BtPvp::DrAllows(other, Rank(c, E_HEX)) && !KickThreat(c, CastMsOf(c, E_HEX) + 200) &&
                Cast(c, other, E_HEX, "hex (arena)"))
            {
                sm.hexMs = c.now;
                return true;
            }
            // EA_PURGE: the absorb shield / heal buffs of the enemy we are killing (Purge takes 2 magic effects)
            // (R2i: an absorb shield only, at most every 10 s - 8.2 Purges per match took the place of the casts)
            if ((ea & EA_PURGE) && mana > 35.0f && c.now - sm.purgeMs > 10000)
                for (Player* e : c.enemies)
                    if ((e == tgt || e == m) && !InBreakableCc(e) && !DamageImmune(e) && Dist(bot, e) < 30.0f && Los(bot, e) &&
                        ElePurgeShield(e) && Cast(c, e, E_PURGE, "purge (arena)"))
                    {
                        sm.purgeMs = c.now;
                        return true;
                    }
        }
        // (EA_STAND: the shocks share one cooldown - Frost Shock on the melee would take Flame Shock, and with it Lava Burst)
        if (!arena && canHit && !Slowed(m) && !m->HasAura(A_HOF) && !HasWard(m, M_FROSTWARD) && Cast(c, m, E_FROSTSHOCK, "frost shock (turret)"))
            return true;
        // (EA_STAND: nobody runs - no Earthbind; 4.6 per match)
        if (!arena && !Slowed(m) && !m->HasAura(A_HOF) && Cast(c, bot, E_EARTHBIND, "earthbind totem"))
            return true;
        if (hp < 50.0f && c.now - sm.selfHealMs > 4000 && (hp < 35.0f || !KickThreat(c, CastMsOf(c, E_LHW) + 200)) &&
            Cast(c, bot, E_LHW, "lesser healing wave self (turret)"))
        {
            sm.selfHealMs = c.now;
            return true;
        }
        Unit* t = canHit ? m : (tgt && !InBreakableCc(tgt) && !DamageImmune(tgt) ? tgt : nullptr);
        // (EA_STAND: the kill target of the team when it is in reach, else the melee on us)
        if (arena && tgt && !InBreakableCc(tgt) && !DamageImmune(tgt) && Dist(bot, tgt) < 30.0f && Los(bot, tgt))
            t = tgt;
        if (!t)
            return true;
        bool fireWard = HasWard(t, M_FIREWARD);
        uint32 fs = Rank(c, E_FLAMESHOCK);
        bool fsUp = fs && t->HasAura(fs, bot->GetGUID());
        if (!fireWard && !fsUp && EleFsOk(c, t) && Cast(c, t, E_FLAMESHOCK, "flame shock"))
            return true;
        if (ShamDpsR1(c) & ER1_EM)
        {
            if (EleEmLvb(c, t, fsUp && !fireWard))
                return true;
        }
        else if (!bot->HasAura(E_EM) && fsUp && Hp(t) < 85.0f)
            Cast(c, bot, E_EM, "elemental mastery", true);
        if (bot->HasAura(E_EM) || bot->HasAura(64701))
        {
            if (!fireWard && fsUp && Cast(c, t, E_LVB, "lava burst (em)"))
                return true;
            if (InstantNow(c, E_LB) && Cast(c, t, E_LB, "lightning bolt (em)"))
                return true;
        }
        // (cast through a ready kick: waiting for it idled the Ele 15 s of a 22 s duel vs Arms; a kicked Lava Burst only locks Fire)
        if (!fireWard && fsUp && Cast(c, t, E_LVB, "lava burst (turret)"))
            return true;
        if (Cast(c, t, E_CL, "chain lightning (turret)"))
            return true;
        if (Cast(c, t, E_LB, "lightning bolt (turret)"))
            return true;
        if ((fsUp || fireWard) && Cast(c, t, E_EARTHSHOCK, "earth shock"))
            return true;
        (void)mana;
        return true;
    }

    // ele.r1 ER1_TSPEEL (SHAMAN_DPS_R1.md): Thunderstorm (10 yd around us, knock back + 50% daze, 45 s - Spell.dbc 59159) for
    // our healer: a free melee on her within its reach is knocked off her. The old rule only fired for a melee on the
    // shaman itself; the ranged layer's healer peel only knew the Frost Shock snare.
    bool EleTsPeel(Ctx& c)
    {
        Player* bot = c.bot;
        Player* h = c.healer;
        if (!(ShamDpsR1(c) & ER1_TSPEEL) || !h || h == bot || !h->IsAlive() || HardCcLeft(bot) > 0)
            return false;
        Player* m = MeleeOn(c, h, 8.0f);
        if (!m || Dist(bot, m) > 9.0f || Rooted(m) || InBreakableCc(m) || m->HasAura(A_BLADESTORM) || DamageImmune(m))
            return false;
        // really on her (her attacker) or she is hurt; not next to a breakable CC of ours (the damage breaks it)
        if ((m->GetVictim() != h && Hp(h) > 70.0f) || OurCcNear(c, 12.0f))
            return false;
        return Cast(c, bot, E_THUNDER, "thunderstorm (peel healer)", true);
    }

    bool EleKick(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        // ele.r1 bit 16 (SHAMAN_DPS_R1.md, SpecShamanEnh.h ShamWolf): Ghost Wolf at the gate / as an escape to our healer
        if (ShamWolf(c))
            return true;
        if (CasterKick(c, E_SHEAR, "wind shear (cast)"))
            return true;
        if (EleTsPeel(c))
            return true;
        return EleTurret(c, tgt, onMe, mana);
    }

    RangedSpec const SPEC_SHAMAN_ELE = {&KIT_SHAMAN_ELE, &EleRotation, nullptr, &EleMaintain, nullptr, &EleKick};
}  // namespace BrainImpl
