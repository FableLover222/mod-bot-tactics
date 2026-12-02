/*
 * mod-bot-tactics - PvP brain: Restoration shaman = HEALER role + KIT_SHAMAN_RESTO + these hooks (shaman helpers in
 * SpecShamanEle.h). Wind Shear on heals / CC casts, Grounding vs a CC at us / the partner, Tremor vs fear, Earthbind +
 * Frost Shock self-peel, Hex on the melee on us, Nature's Swiftness + Healing Wave, Riptide, Earth Shield on the
 * partner under pressure, Chain Heal when both are hurt, Lesser Healing Wave, Mana Tide, Cleanse Spirit, Purge,
 * fake cast (Lesser Healing Wave started and cancelled).
 *
 * Staged: the SPECS[] row is hidden while shaman.resto_brain is 0 (BrainImpl.h FindSpecFor), so the bot plays the
 * playerbots AI. The rules added on top of the file recovered from 136f586 sit behind the bits of shaman.resto
 * (RS_*, default 15 = all but Ghost Wolf); shaman.resto=0 is the recovered file (FABLE_SHAMAN_R1.md, Restoration).
 */

namespace BrainImpl
{
    enum : uint32
    {
        RS_ES = 1,     // Earth Shield: one holder (whoever is trained), re-cast limits instead of a cast per missing aura
        RS_HEAL = 2,   // heal choice: Riptide early, Healing Wave on Tidal Waves, Chain Heal only when it can jump, no Chain Heal top-ups
        RS_TOTEM = 4,  // totems by enemy comp: Tremor kept up vs a warlock / priest, Grounding also for a long cast at us
        RS_MANA = 8,   // mana: Mana Tide at shaman.resto_tide_mana, Cleanse Spirit / offense limits, Water Shield kept up
        RS_WOLF = 16,  // Ghost Wolf away from a slowed melee while the team is healthy (needs the instant Ghost Wolf talent)
        E_MANASPRING = 5675,  // Mana Spring Totem rank 1 (RSHAM R4)
        E_TIDALWAVES = 53390  // Tidal Waves buff: Healing Wave cast time -30% (2 charges, from Riptide / Chain Heal)
    };

    bool RShamBit(Ctx& c, uint32 bit) { return (uint32(Pm(c, PRM_SHAMAN_RESTO)) & bit) != 0; }

    // shaman.resto2 (Arena R2, FABLE_ARENA_R2.md; team fights only). First brain 2v2 (warrior + Restoration vs warrior +
    // Disc, 12 matches, 1 won): mana 51% at 30 s, 11% at 60 s, the partner dead at 67 s; per match 4.6 Frost Shocks
    // (18% of base mana each) on the enemy warrior, 2.6 damage spells, 1.7 top-ups, 0 Purges, 0 Hexes.
    //   RS2_ECO   mana: Frost Shock on the partner's melee only with the partner below 45%, on the melee on us only below
    //             60% (Earthbind stays); no top-up heals; damage spells only above 70% mana.
    //   RS2_PURGE Purge on the enemy our partner is hitting while it carries a magic absorb shield, a heal over time or
    //             Prayer of Mending (8% of base mana against a 23% Power Word: Shield), every 2.5 s at most, team above 55%.
    //   RS2_HEX   Hex on the enemy healer that nobody hits, while the team is above 60% and no kick reaches the cast.
    //   8         RoleHealer.h: stand and cast while somebody is below 80% (no distance / peek / pillar walks).
    //   16        Earth Shield stays on the partner a melee is on (RShamEarthShield).
    //   32        Heroism / Bloodlust when the partner is on its target.
    //   64        Windfury + Strength of Earth totems next to a fighting melee partner.
    //   128       RoleHealer.h: step into Wind Shear range (25 yd) and sight of the enemy healer, no pillar hiding from it.
    enum : uint32 { RS2_ECO = 1, RS2_PURGE = 2, RS2_HEX = 4 };
    bool RSham2(Ctx& c, uint32 bit)
    {
        return c.enemies.size() >= 2 && !c.bot->duel && (uint32(Pm(c, PRM_SHAMAN_RESTO2)) & bit) != 0;
    }

    // shaman.resto3 (Restoration R1, 2026-11-24, RSHAM_R1.md). First rogue + Restoration 2v2 runs with the brain (vs rogue
    // + Disc, 16 matches, 1 won; the rogue partner died first in 14): per match 9.6 Cleanse Spirits (5.1 of them on the
    // Crippling Poison of the partner, back with the next hit) against 8.3 Riptides and 4.2 Lesser Healing Waves; Earth
    // Shield on ourselves 3.0 and Water Shield 2.1 replacing each other; 7.3 shocks; 27% mana at 60 s.
    //   RS3_SHIELD  no Water Shield while our own Earth Shield is on us.
    //   RS3_GROUND  Grounding Totem kept up (every 16 s, mana above 20%) while an enemy that has spell CC or a caster is
    //               within 36 yd and has one of us within 20 yd of the totem as its target: the instant ones (Death Coil,
    //               Psychic Horror, Hammer of Justice, Silence) leave no cast to react to.
    //   RS3_CLEANSE Cleanse Spirit: a real control (stun / fear / silence / Hex ...) at once, a curse snare or a root every
    //               12 s, Wound Poison only on a target below 50% every 12 s; no poison snares.
    //   RS3_ECO     team fight: the mana rules of shaman.resto2 bit 1 without its Healing Wave rule.
    //   RS3_CLAW    Stoneclaw Totem as a shield (Glyph of Stoneclaw Totem, in the PvP premade: an absorb of 4x the
    //               totem's health on us for 15 s, 30 s cooldown) when we are attacked and below 75%. It takes the earth
    //               slot: not over a Tremor Totem against a priest / warlock / warrior unless we are below 40%.
    //   RS3_PURGE   Purge any enemy buff worth it (shield / HoT / Prayer of Mending / Spellsteal list), every 4 s.
    //   64          RoleHealer.h: arena, an enemy alive but unseen (stealth): no walk toward the enemy (peek / shear step).
    //   RS3_OPENER  (RSHAM R3) arena opener vs a stealthed rogue. Rogue + Restoration vs rogue + Disc (rsham4 / rsham5, 32
    //               brain matches): in 19 the enemy rogue Sapped our rogue at 4.9-5.6 s and Cheap Shot the shaman 1.3-1.8 s
    //               later, 6-10 yd from it - the shaman kept walking to its sapped partner, that is into the rogue. While
    //               an enemy is unseen Earth Shield goes on us (RShamEarthShield); a partner in Sap: Stoneclaw shield
    //               (glyph) or Earthbind at our feet, Riptide on us, and RoleHealer.h backs off from the partner.
    enum : uint32
    {
        RS3_SHIELD = 1, RS3_GROUND = 2, RS3_CLEANSE = 4, RS3_ECO = 8, RS3_CLAW = 16, RS3_PURGE = 32, RS3_OPENER = 128
    };

    bool RSham3(Ctx& c, uint32 bit) { return (uint32(Pm(c, PRM_SHAMAN_RESTO3)) & bit) != 0; }

    // shaman.resto4 (RSHAM R4, 2026-11-25). Rogue + Restoration vs rogue + Disc, resto3=255 + mana floor 50 (bench5, 15
    // matches, 1 won): the partner died first in 12, after the shaman ran dry (24% mana at 60 s; the enemy Disc ~70%).
    // Casts in the first 60 s: 6.1 Riptides, 4.9 Lesser Healing Waves, 6.4 Purges, 3.2 Earth Shields, but 1.2 Water
    // Shields - with Improved Water Shield (3/3 in the PvP premade) every Riptide and most Lesser Healing Waves eat an
    // orb (428 mana each), and the shield was gone most of the time (recast only every 15 s, never over our own Earth
    // Shield). Team fights only (two enemies or more, no duel).
    //   RS4_WSKEEP Water Shield back as soon as it is gone (lowest ally above 60%, 2 s apart), and refreshed at 1 orb
    //              while everyone is above 80% and no melee is on us. Not over our own Earth Shield.
    //   RS4_SPRING Mana Spring Totem within 28 yd (the gate one stays behind): team above 70%, mana below 95%, every 12
    //              s at most, not while Mana Tide stands.
    //   RS4_TRAINED we are the one attacked and below 60% (owner's live matches vs Resto shaman teams: the shaman died
    //              first in 14 of 23, 15-40 s in; bench: 3 Tremors, Grounding, Purge and Water Shield went out between
    //              25% and 40% under the rogue): Stoneclaw shield below 45%, own Riptide, Earth Shield on us (held
    //              there while trained); no Tremor ahead of a fear, kept-up Grounding, Purge or enemy-healer Hex.
    //   RS4_DOTS    Cleanse Spirit also a damaging disease / curse (Devouring Plague, Curse of Agony) every 5 s with
    //              mana above 30% (bit 4 of shaman.resto3 cleansed only real control).
    //   RS4_HEALECO (R0 Ret partner vs rogue + Disc: 14.4 LHW + 10.6 Riptide in 120 s, dry when the partner died) Healing
    //              Wave on Tidal Waves from 70% down to 35%; no LHW on a target above 65% with our Riptide ticking on it and
    //              fewer than two enemies on it; Riptide below 75% (85) unless two enemies are on the target.
    //   RS4_PURGEECO the every-4-s RS3_PURGE only for an absorb shield (kill target, partner's target, a healer) or a heal
    //              buff on the kill target / partner's target every 6 s - no Spellsteal-list buffs.
    //   RS4_SHIELDPURGE (R1 Ret partner vs rogue + Disc: the enemy rogue went below 30% in 5 of 15 matches, PW:S / heals
    //              ate the Ret's damage) the absorb shield on our partner's target is Purged at once (1.5 s apart, team
    //              above 50%, mana above 15%), right after Riptide - 350 mana against the Disc's 900-mana shield.
    //   128         RoleHealer.h: stand and heal under a melee in an arena (no pillar / slowed-melee kite).
    //   RS4_LVBBAIT (Unholy DK + Disc: Mind Freeze landed on the "fake cast" Lesser Healing Wave 70 ms in, every heal and
    //              totem of ours is Nature - 4 s of nothing) the bait for a ready melee kick is a Lava Burst at the kicker
    //              (Fire; an interrupted cast costs no mana); RoleHealer.h lets a Fire cast run into the kick.
    enum : uint32 { RS4_WSKEEP = 1, RS4_SPRING = 2, RS4_TRAINED = 4, RS4_DOTS = 8, RS4_HEALECO = 16, RS4_PURGEECO = 32, RS4_SHIELDPURGE = 64, RS4_LVBBAIT = 256 };
    bool RSham4(Ctx& c, uint32 bit)
    {
        return (c.enemies.size() >= 2 || (c.bg && c.bg->isArena())) && !c.bot->duel &&
               (uint32(Pm(c, PRM_SHAMAN_RESTO4)) & bit) != 0;
    }
    bool RShamTrained(Ctx& c, Player* onMe)
    {
        return RSham4(c, RS4_TRAINED) && Hp(c.bot) < 60.0f && (onMe || AttackersOf(c, c.bot) > 0);
    }

    // rsham.r5 (RSHAM R5, 2026-11-26, RSHAM_R5.md). Resto vs Disc on the same comps (bench replays 11-25/26, 2700
    // matches): with mana left both heal at about the same rate under pressure (shaman 5.1-8.2, Disc 4.5-9.0 heals per
    // 10 s with a teammate below 50%), but the shaman regains 33-36% of its mana in the first 60 s against 41-62% for
    // the Disc and is below 10% mana at 70-80 s (Disc 84-101 s); the partner dies with both healers at 1-3% mana.
    //   RS5_MANAPOT   both healers carry a Runic Mana Potion / Injector (4200 mana, ~27% of the shaman's pool; not
    //                 flagged "not usable in arena") and never drank one: the only potion of the match was a healing
    //                 potion at 1-2% mana. Below rsham.pot_mana, own HP 50%+, off the GCD.
    //   RS5_ESPARTNER the partner was below 70% for 59 s per match (Ret + Resto vs rogue + Disc) and had an Earth Shield
    //                 cast on it in the last 25 s for only 42% of that time: the shield went to us whenever a melee
    //                 touched us (and replaced our Water Shield). It stays on the partner; on us only below
    //                 rsham.es_self_hp with the partner above 70%; a shield that is gone comes back at once.
    //   RS5_KEYPURGE  Purge a key magic buff (Hand of Protection / Freedom / Sacrifice, Power Infusion, Innervate,
    //                 Divine Plea, Icy Veins, Sacred Shield, Fear Ward while our team has a fear) every 3 s, also below
    //                 shaman.resto_mana_floor (which only lets absorb shields through).
    //   RS5_ESTRAIN   (SPRIEST_R2, 3v3 Aff+SP+RSham vs warrior+UH+HPal: the shaman is the train, dead at 26-32 s, 12 s from
    //                 the first hit, while bit 2 kept her Earth Shield on the warlock) - we are the target (2+ enemies on
    //                 us, or a melee on us and none on the partner): the shield is ours, above rsham.es_self_hp too.
    //   RS5_CLAW2     the glyphed Stoneclaw shield below 90% (was 75%) once 2+ enemies are on us.
    enum : uint32
    {
        RS5_MANAPOT = 1, RS5_ESPARTNER = 2, RS5_KEYPURGE = 4, RS5_ESTRAIN = 8, RS5_CLAW2 = 16, RS5_LUST = 32, RS5_HEXGO = 64,
        RS5_PANIC = 128, RS5_PEEL = 256
    };
    bool RSham5(Ctx& c, uint32 bit)
    {
        return (c.enemies.size() >= 2 || (c.bg && c.bg->isArena())) && !c.bot->duel &&
               (uint32(Pm(c, PRM_RSHAM_R5)) & bit) != 0;
    }
    // rsham.r6 (RSHAM_MANA_DESIGN.md, Fable 2026-11-29): 1 heal first, 2 Healing Wave on Tidal Waves, 4 Cleanse only what stays off
    bool RSham6(Ctx& c, uint32 bit)
    {
        return !c.bot->duel && (uint32(Pm(c, PRM_RSHAM_R6)) & bit) != 0;
    }
    // rsham.r6 bit 16 (RSHAM_DK_REVIEW.md test 3: 12 of 64 Nature's Swiftness presses went into a Mind Freeze lock, the
    // Healing Wave came 1.3 s late): Nature's Swiftness only when the Healing Wave can go out now (not silenced, not
    // school-locked - Player::ProhibitSpellSchool puts a cooldown on every spell of the school)
    bool RShamNsOk(Ctx& c)
    {
        if (!RSham6(c, 16))
            return true;
        uint32 const hw = Rank(c, E_HW);
        return hw && !c.bot->HasUnitFlag(UNIT_FLAG_SILENCED) && !c.bot->HasSpellCooldown(hw);
    }
    // rsham.r6 bit 1 (design rule 1: with a teammate below 50%, 44% of her globals were not heals - Frost Shock, Cleanse,
    // Earthbind, Grounding; every non-heal rule sits in RShamEmergency ahead of RShamHeal): someone below
    // rsham.heal_first_hp in reach and a heal can go out now -> Core.h Cast refuses the non-heals (g_rshHealFirst)
    bool RShamHealFirstNow(Ctx& c, Player* low)
    {
        Player* bot = c.bot;
        if (!RSham6(c, 1) || !low || !low->IsAlive() || Hp(low) >= Pm(c, PRM_RSHAM_HEAL_FIRST_HP) || Dist(bot, low) > 40.0f ||
            !Los(bot, low) || DamageImmune(low) || bot->HasAuraType(SPELL_AURA_MOD_SILENCE))
            return false;
        uint32 const lhw = Rank(c, E_LHW);
        SpellInfo const* si = lhw ? sSpellMgr->GetSpellInfo(lhw) : nullptr;
        if (!si || bot->GetPower(POWER_MANA) < int32(si->CalcPowerCost(bot, si->GetSchoolMask())))
            return false;
        uint32 const rip = Rank(c, E_RIPTIDE);
        return (rip && Ready(c, rip)) || bot->HasAura(E_NS) || (!MovingNow(bot) && CastSafe(c, CastMsOf(c, E_LHW) + 200));
    }
    struct RShamHealFirstScope
    {
        bool old;
        explicit RShamHealFirstScope(bool on) : old(g_rshHealFirst) { g_rshHealFirst = on; }
        ~RShamHealFirstScope() { g_rshHealFirst = old; }
    };

    // RS5_MANAPOT (see above). Off the GCD: the caller goes on.
    void RShamManaPotion(Ctx& c)
    {
        Player* bot = c.bot;
        if (!RSham5(c, RS5_MANAPOT) || !bot->IsInCombat() || Hp(bot) < 50.0f || Controlled(bot) ||
            c.now - c.s->lastPotionTryMs < 2000)
            return;
        float const mana = 100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA));
        if (mana >= Pm(c, PRM_RSHAM_POT_MANA))
            return;
        c.s->lastPotionTryMs = c.now;
        uint32 sp = 0;
        if (Item* it = DiscManaItem(bot, false, sp))
            if (bot->CastSpell(bot, sp, false, it) == SPELL_CAST_OK)
                Act(c, "mana potion (rsham.r5)");
    }

    // RS5_KEYPURGE: a buff of e worth a Purge on its own
    bool RShamKeyBuff(Ctx& c, Player* e)
    {
        static uint32 const ids[] = {1022, 1044, 6940, 10060, 29166, 54428, 12472, 53601};
        bool fearTeam = false;
        for (Player* a : c.allies)
            if (a->getClass() == CLASS_WARLOCK || a->getClass() == CLASS_PRIEST || a->getClass() == CLASS_WARRIOR)
                fearTeam = true;
        for (auto const& kv : e->GetAppliedAuras())
        {
            if (!kv.second->IsPositive())
                continue;
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            if (si->Dispel != DISPEL_MAGIC)
                continue;
            uint32 const first = sSpellMgr->GetFirstSpellInChain(si->Id);
            if (first == 6346 && fearTeam)
                return true;
            for (uint32 id : ids)
                if (first == id)
                    return true;
        }
        return false;
    }

    // arena: an enemy alive that none of us has in sight (a rogue in stealth since the gates)
    bool RShamArenaUnseen(Ctx& c)
    {
        return c.bg && c.bg->isArena() &&
               c.bg->GetAlivePlayersCountByTeam(c.bot->GetBgTeamId() == TEAM_ALLIANCE ? TEAM_HORDE : TEAM_ALLIANCE) >
                   c.enemies.size();
    }
    Player* RShamSappedMate(Ctx& c)
    {
        for (Player* a : c.allies)
            if (a != c.bot && a->IsAlive() && ai::pvp::IsSapped(a))
                return a;
        return nullptr;
    }

    // shaman.resto_mana_floor (RSHAM R3, the idea of disc.mana_floor). The brain spent its early mana on damage and Purge
    // with the team full (rsham4 / rsham5 vs rogue + Disc: Purge every 4 s, Flame Shock / Lava Burst / Lightning Bolt,
    // and while the enemy rogue was still in stealth the 1v1 "flame shock (duel)" rule on the Disc - c.enemies held only
    // the priest) and was dry at 80-90 s with the enemy Disc at 25%. With the floor set: no offense while an arena enemy
    // is unseen; in a team fight with an enemy healer alive, damage and buff Purges only above the floor unless the target
    // is below 35%. true = offense on t is allowed.
    bool RShamOffOk(Ctx& c, Player* t)
    {
        float const minMana = Pm(c, PRM_SHAMAN_RESTO_MANA_FLOOR);
        if (minMana <= 0.0f)
            return true;
        if (RShamArenaUnseen(c))
            return false;
        if (c.enemies.size() < 2 || c.bot->duel)
            return true;
        bool healer = false;
        for (Player* e : c.enemies)
            if (IsHealerP(e))
                healer = true;
        if (!healer || (t && Hp(t) < 35.0f))
            return true;
        return 100.0f * c.bot->GetPower(POWER_MANA) / std::max<uint32>(1, c.bot->GetMaxPower(POWER_MANA)) > minMana;
    }
    bool RShamEco(Ctx& c)
    {
        return RSham2(c, RS2_ECO) || (c.enemies.size() >= 2 && !c.bot->duel && RSham3(c, RS3_ECO));
    }
    bool RShamOwnEarthShield(Ctx& c)
    {
        uint32 es = Rank(c, E_EARTHSHIELD);
        return es && c.bot->HasAura(es, c.bot->GetGUID());
    }

    // RS3_CLEANSE (see above). true = Cleanse Spirit went out.
    bool RShamCleanse(Ctx& c, Player* low, Player* partner)
    {
        Player* bot = c.bot;
        ShamMem& sm = ShamOf(c);
        if (!Rank(c, E_CLEANSE))
            return false;
        bool const slowOk = c.now - sm.cleanseMs > 12000;
        bool const dotOk = RSham4(c, RS4_DOTS) && c.now - sm.cleanseMs > 5000 &&
                           100.0f * bot->GetPower(POWER_MANA) > 30.0f * float(bot->GetMaxPower(POWER_MANA));
        for (Player* a : {partner, bot, low})
        {
            if (!a || !a->IsAlive() || Dist(bot, a) > 38.0f)
                continue;
            bool want = false;
            for (auto const& kv : a->GetAppliedAuras())
            {
                if (kv.second->IsPositive())
                    continue;
                SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
                if (si->Dispel != DISPEL_CURSE && si->Dispel != DISPEL_POISON && si->Dispel != DISPEL_DISEASE)
                    continue;
                if (si->HasAura(SPELL_AURA_MOD_STUN) || si->HasAura(SPELL_AURA_MOD_FEAR) ||
                    si->HasAura(SPELL_AURA_MOD_SILENCE) || si->HasAura(SPELL_AURA_MOD_CONFUSE) ||
                    si->HasAura(SPELL_AURA_MOD_PACIFY_SILENCE) || si->HasAura(SPELL_AURA_TRANSFORM) ||
                    si->HasAura(SPELL_AURA_MOD_CHARM))
                    want = true;
                // rsham.r6 bit 1: heal-first ticks cleanse only a real control (above)
                else if (g_rshHealFirst)
                    continue;
                // rsham.r6 bit 4 (design rule 3): no Wound Poison (the next hit puts it back), no DK disease, no DoT
                // cleanse with anyone below 60%
                else if (RSham6(c, 4) && si->Dispel == DISPEL_POISON && si->HasAura(SPELL_AURA_MOD_HEALING_PCT))
                    continue;
                else if (RSham6(c, 4) && si->HasAura(SPELL_AURA_PERIODIC_DAMAGE) &&
                         ((kv.second->GetBase()->GetCaster() && kv.second->GetBase()->GetCaster()->getClass() == CLASS_DEATH_KNIGHT) ||
                          (low && Hp(low) < 60.0f)))
                    continue;
                else if (slowOk && (si->HasAura(SPELL_AURA_MOD_ROOT) ||
                                    (si->Dispel == DISPEL_CURSE && si->HasAura(SPELL_AURA_MOD_DECREASE_SPEED))))
                    want = true;
                else if (slowOk && Hp(a) < 50.0f && si->HasAura(SPELL_AURA_MOD_HEALING_PCT))
                    want = true;
                // RS4_DOTS: a disease / curse that deals damage (Devouring Plague heals the Shadow priest too, Curse of Agony)
                else if (dotOk && (si->Dispel == DISPEL_DISEASE || si->Dispel == DISPEL_CURSE) &&
                         si->HasAura(SPELL_AURA_PERIODIC_DAMAGE))
                    want = true;
            }
            if (want && Cast(c, a, E_CLEANSE, "cleanse spirit (control)"))
            {
                sm.cleanseMs = c.now;
                return true;
            }
        }
        return false;
    }

    // RS3_GROUND (see above). true = the totem went down.
    bool RShamGroundKeep(Ctx& c, float mana)
    {
        Player* bot = c.bot;
        ShamMem& sm = ShamOf(c);
        if (mana < 20.0f || c.now - sm.groundMs < 16000 || TotemNear(c, E_GROUNDING, 20.0f))
            return false;
        for (Player* e : c.enemies)
        {
            if (Controlled(e) || Dist(bot, e) > 36.0f || !Los(bot, e))
                continue;
            uint8 const cl = e->getClass();
            // rsham.r6 bit 8 (FERAL_REVIEW.md, Fable 2026-12-01: vs Feral/Rogue/Disc a Feral lands 4.3 Cyclones per
            // match, almost all instant off Predator's Swiftness, 1.52 more eaten by 2.28 Groundings; the kill lands
            // in a Cyclone on our healer in 33 of 58 first deaths): a Feral within 30 yd counts too, whoever it targets
            bool const feral = cl == CLASS_DRUID && IsMeleeP(e) && RSham6(c, 8) && Dist(bot, e) <= 30.0f;
            bool const spellCc = cl == CLASS_PRIEST || cl == CLASS_WARLOCK || cl == CLASS_MAGE || cl == CLASS_PALADIN ||
                                 cl == CLASS_SHAMAN || (cl == CLASS_DRUID && !IsMeleeP(e)) || cl == CLASS_DEATH_KNIGHT ||
                                 feral;
            if (!spellCc)
                continue;
            Unit* t = ObjectAccessor::GetUnit(*e, e->GetTarget());
            Player* tp = t ? t->ToPlayer() : nullptr;
            if (!feral && (!tp || tp->IsHostileTo(bot) || Dist(bot, tp) > 20.0f))
                continue;
            if (Cast(c, bot, E_GROUNDING, "grounding totem (kept up)"))
            {
                sm.groundMs = c.now;
                return true;
            }
        }
        return false;
    }

    // RS2_PURGE: a magic buff on e that is worth the Purge - absorb shield, heal over time, Prayer of Mending
    bool RShamPurgeWorth(Player* e)
    {
        for (auto const& kv : e->GetAppliedAuras())
        {
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            if (!kv.second->IsPositive() || si->Dispel != DISPEL_MAGIC)
                continue;
            if (si->HasAura(SPELL_AURA_SCHOOL_ABSORB) || si->HasAura(SPELL_AURA_PERIODIC_HEAL) || si->Id == 41635)
                return true;
        }
        return false;
    }

    Kit MakeRestoShamanKit()
    {
        Kit k;
        k.interrupt[0] = E_SHEAR;
        k.ccShort = E_HEX;
        k.slowRanged = E_FROSTSHOCK;
        k.slowAoe = E_EARTHBIND;
        return k;
    }
    Kit const KIT_SHAMAN_RESTO = MakeRestoShamanKit();

    // RS_WOLF: in Ghost Wolf nothing can be cast, so this owns the tick while the form is up: run from the melee for at
    // most 5 s, back out as soon as someone needs a heal or the gap is open. true = keep running.
    bool RShamWolfRun(Ctx& c, Player* low, Player* partner)
    {
        Player* bot = c.bot;
        if (!bot->HasAura(SH_GHOSTWOLF))
            return false;
        Player* m = MeleeOn(c, bot, 20.0f);
        float x, y, z;
        if (m && Hp(low) >= 70.0f && Dist(bot, m) < 16.0f && c.now - ShamOf(c).wolfMs < 5000 && !Rooted(bot) &&
            AwayPoint(c, m, 10.0f, partner, x, y, z))
        {
            MoveTo(c, x, y, z, "ghost wolf (kite)");
            return true;
        }
        bot->RemoveAurasDueToSpell(SH_GHOSTWOLF);
        Act(c, "leave ghost wolf");
        return false;
    }

    // RS_ES: Earth Shield has one holder. It goes to whoever a melee is on (we first: a dead healer heals nobody), in a
    // duel always to us. A missing shield comes back after 4 s at the earliest (its charges have a 3.5 s internal
    // cooldown, so a shield that is gone was eaten, and one cast per missing aura was 16 Earth Shields per duel vs Arms);
    // a standing shield moves to the new target only every 10 s and only when that target is hurt.
    bool RShamEarthShield(Ctx& c, Player* onMe, Player* partner)
    {
        Player* bot = c.bot;
        ShamMem& sm = ShamOf(c);
        uint32 es = Rank(c, E_EARTHSHIELD);
        if (!es)
            return false;
        Player* pt = partner && partner != bot ? partner : bot;
        if (!RShamBit(c, RS_ES))
        {
            Player* esOn = (onMe && (!partner || !MeleeOn(c, partner, 8.0f))) ? bot : pt;
            if (!esOn->HasAura(es, bot->GetGUID()) && (esOn != bot || !onMe || c.now - sm.shieldMs > 25000) &&
                Cast(c, esOn, E_EARTHSHIELD, "earth shield"))
            {
                sm.shieldMs = c.now;
                return true;
            }
            return false;
        }
        Player* holder = nullptr;
        for (Player* a : c.allies)
            if (a->HasAura(es, bot->GetGUID()))
                holder = a;
        // RS5_ESPARTNER (see RSham5): the partner keeps it; on us only when we are low and it is not
        bool const esKeep = RSham5(c, RS5_ESPARTNER) && pt != bot && pt->IsAlive() && Dist(bot, pt) < 40.0f;
        if (esKeep)
        {
            bool const self = Hp(bot) < Pm(c, PRM_RSHAM_ES_SELF_HP) && Hp(pt) > 70.0f && (onMe || AttackersOf(c, bot) > 0) ||
                              (RSham5(c, RS5_ESTRAIN) && c.allies.size() >= 3 &&
                               (AttackersOf(c, bot) >= 2 || (onMe && !MeleeOn(c, pt, 8.0f))) && Hp(pt) > 45.0f);
            Player* const w = self ? bot : pt;
            if (holder == w)
                return false;
            // gone: back at once (1.5 s for the aura of our last cast to land); moved: 4 s after the last cast
            if (c.now - sm.esMs < (holder ? 4000u : 1500u))
                return false;
            if (Cast(c, w, E_EARTHSHIELD, holder ? "earth shield (moved, rsham.r5)" : "earth shield (partner, rsham.r5)"))
            {
                sm.esMs = c.now;
                return true;
            }
            return false;
        }
        // (RS4_TRAINED: the shield stays on us while we are the one trained)
        if (holder == bot && RShamTrained(c, onMe))
            return false;
        bool ptPressed = pt != bot && (MeleeOn(c, pt, 8.0f) || AttackersOf(c, pt) > 0);
        Player* want = onMe ? bot : (ptPressed ? pt : (holder ? holder : (AttackersOf(c, bot) > 0 ? bot : pt)));
        // shaman.resto2 bit 16 (Arena R2): the partner that a melee is on keeps the shield also while a melee is on us (it
        // went to ourselves 2.0 times and to the partner 1.3 times per match with the enemy warrior 79% of the time on the
        // partner); to us only when we are the one below 50% and the partner is above 70%
        // (R2j: always the partner - Earth Shield on ourselves replaces our Water Shield, the Water Shield rule then
        // replaces the Earth Shield: 3.9 Earth Shields on ourselves and 4.0 Water Shields per match in the first run)
        bool const esPartner = (uint32(Pm(c, PRM_SHAMAN_RESTO2)) & 16u) && c.enemies.size() >= 2 && !bot->duel && pt != bot &&
                               !(onMe && Hp(bot) < 50.0f && Hp(pt) > 70.0f);
        if (esPartner)
            want = pt;
        // RS3_OPENER: while an arena enemy is unseen the shield is on us (the stealthed rogue opens on the healer once it
        // has Sapped the partner); once the fight is on, the rules above move it
        bool const opener = RSham3(c, RS3_OPENER) && !ptPressed && RShamArenaUnseen(c);
        if (opener)
            want = bot;
        if (holder == want)
            return false;
        if (opener)
        {
            if (c.now - sm.esMs >= 6000 && Cast(c, bot, E_EARTHSHIELD, "earth shield (unseen enemy)"))
            {
                sm.esMs = c.now;
                return true;
            }
            return false;
        }
        if (esPartner && holder == bot ? c.now - sm.esMs < 4000 : holder ? (c.now - sm.esMs < 10000 || Hp(want) >= 85.0f) : c.now - sm.esMs < 4000)
            return false;
        if (Cast(c, want, E_EARTHSHIELD, holder ? "earth shield (moved)" : "earth shield"))
        {
            sm.esMs = c.now;
            return true;
        }
        return false;
    }

    bool RShamEmergency(Ctx& c, Player* low, Player* onMe, Player* partner)
    {
        Player* bot = c.bot;
        ShamMem& sm = ShamOf(c);
        float lh = Hp(low), hp = Hp(bot);
        float mana = 100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA));
        bool const fixMana = RShamBit(c, RS_MANA), fixHeal = RShamBit(c, RS_HEAL), fixTotem = RShamBit(c, RS_TOTEM);
        RShamHealFirstScope const hfs(RShamHealFirstNow(c, low));  // rsham.r6 bit 1
        // shaman.resto4 bit 512 (SHAMAN_DPS_R1.md, SpecShamanEnh.h ShamWolf): Ghost Wolf at the gate / out of a train to the
        // partner; its form is not the RS_WOLF kite form
        if (ShamWolf(c))
            return true;
        if (WolfOf(c).mode == GWM_NONE && RShamWolfRun(c, low, partner))
            return true;
        if (InterruptReflex(c, KIT_SHAMAN_RESTO, "wind shear"))
            return true;
        // any heal of a non-healer (Shadow priest, Ret, Feral ...), and in a duel any cast of a caster: Wind Shear is
        // off the global cooldown and back in 6 s (the old file sheared only healers, CC and casts of 1.8 s and more)
        if (fixHeal && CasterKick(c, E_SHEAR, "wind shear (cast)"))
            return true;
        // RS3_OPENER (see the enum): our partner Sapped by the unseen rogue - it comes for us next
        if (RSham3(c, RS3_OPENER) && !onMe && RShamArenaUnseen(c) && RShamSappedMate(c))
        {
            bool const glyph = bot->HasAura(SH_GLYPH_STONECLAW);
            if (glyph && !bot->HasAura(SH_STONECLAW_SHIELD) && Cast(c, bot, E_STONECLAW, "stoneclaw totem (opener shield)"))
                return true;
            if (!glyph && !TotemNear(c, E_EARTHBIND, 8.0f) && Cast(c, bot, E_EARTHBIND, "earthbind totem (opener)"))
                return true;
            uint32 const rt = Rank(c, E_RIPTIDE);
            if (rt && !bot->HasAura(rt, bot->GetGUID()) && Cast(c, bot, E_RIPTIDE, "riptide (opener)"))
                return true;
        }
        // RS5_PANIC (RSHAM R6; guides: "Panic Button" /cast Tidal Force, /cast Nature's Swiftness, /cast Healing Wave
        // when the partner is critically low or under heavy burst): before the trained branch, which ended the tick
        // ahead of the old NS rule (a trained shaman never NS-healed herself; 0.55 NS per match, and only below 35%).
        if (RSham5(c, RS5_PANIC) && !bot->HasAuraType(SPELL_AURA_MOD_SILENCE) &&
            !bot->HasAuraType(SPELL_AURA_MOD_PACIFY_SILENCE))
        {
            Player* pt = nullptr;
            float worst = 101.0f;
            for (Player* a : c.allies)
            {
                if (!a->IsAlive() || Dist(bot, a) > 40.0f || !Los(bot, a) || DamageImmune(a))
                    continue;
                float const ah = Hp(a);
                if (ah < (AttackersOf(c, a) >= 2 ? 50.0f : 38.0f) && ah < worst)
                {
                    pt = a;
                    worst = ah;
                }
            }
            uint32 const ns = Rank(c, E_NS);
            if (pt && ns && !bot->HasAura(E_NS) && Ready(c, ns) && RShamNsOk(c))
            {
                Cast(c, bot, E_TIDALFORCE, "tidal force (panic)", true);
                Cast(c, bot, E_NS, "nature's swiftness (panic)", true);
            }
            if (pt && bot->HasAura(E_NS) && Cast(c, pt, E_HW, "healing wave (panic, ns)"))
                return true;
        }
        // RS5_PEEL (RSHAM R6; guides: keep the melee off with Frost Shock / Earthbind, Hex): the melee on our partner is
        // slowed and, with the partner low and no DoT on it, Hexed (bot: Frost Shock 0.66, Earthbind 1.9, Hex 0.16 per
        // match, the Frost Shock only below 45% under shaman.resto3 bit 8)
        // rsham.peel_any (night 2026-11-28): the teammate with a melee on it and the lowest HP, not a fixed partner (in 3v3
        // the "partner" was simply the first teammate in the list while the Shadow priest died under the train)
        Player* pward = partner;
        if (Pm(c, PRM_RSHAM_PEEL_ANY) > 0.5f)
        {
            Player* best = nullptr;
            for (Player* a : c.allies)
                if (a != bot && a->IsAlive() && MeleeOn(c, a, 6.0f) && (!best || Hp(a) < Hp(best)))
                    best = a;
            if (best)
                pward = best;
        }
        if (RSham5(c, RS5_PEEL) && pward && pward != bot && pward->IsAlive())
            if (Player* m = MeleeOn(c, pward, 6.0f))
                if ((m->GetVictim() == pward || m->GetTarget() == pward->GetGUID()) && Hp(pward) < 85.0f &&
                    !Controlled(m) && !InBreakableCc(m) && !DamageImmune(m))
                {
                    if (!Slowed(m) && Hp(pward) < 65.0f && mana > 30.0f && Dist(bot, m) < 20.0f && Los(bot, m) &&
                        Cast(c, m, E_FROSTSHOCK, "frost shock (peel pward)"))
                        return true;
                    if (!Slowed(m) && Dist(bot, m) <= 9.0f && !TotemNear(c, E_EARTHBIND, 10.0f) &&
                        Cast(c, bot, E_EARTHBIND, "earthbind totem (peel pward)"))
                        return true;
                    if (Hp(pward) < 55.0f && !BtPvp::HasDamageOverTime(m) && BtPvp::DrAllows(m, Rank(c, E_HEX)) &&
                        Dist(bot, m) < 30.0f && Los(bot, m) && CastSafe(c, CastMsOf(c, E_HEX) + 200) &&
                        Cast(c, m, E_HEX, "hex (peel pward)"))
                    {
                        sm.hexMs = c.now;
                        return true;
                    }
                }
        // RS4_TRAINED (see the enum): our own survival first
        bool const trained = RShamTrained(c, onMe);
        if (trained)
        {
            if (hp < 45.0f && bot->HasAura(SH_GLYPH_STONECLAW) && !bot->HasAura(SH_STONECLAW_SHIELD) &&
                Cast(c, bot, E_STONECLAW, "stoneclaw totem (trained)"))
                return true;
            uint32 const rt = Rank(c, E_RIPTIDE);
            if (rt && !bot->HasAura(rt, bot->GetGUID()) && Cast(c, bot, E_RIPTIDE, "riptide (trained)"))
                return true;
            uint32 const es = Rank(c, E_EARTHSHIELD);
            // (RS5_ESPARTNER: only on RShamEarthShield's own terms - we low, the partner above 70%)
            bool const esOk = !RSham5(c, RS5_ESPARTNER) || !partner || partner == bot ||
                              (hp < Pm(c, PRM_RSHAM_ES_SELF_HP) && Hp(partner) > 70.0f);
            if (es && esOk && !bot->HasAura(es, bot->GetGUID()) && c.now - sm.esMs > 3000 &&
                (!partner || partner == bot || Hp(partner) > 50.0f) && Cast(c, bot, E_EARTHSHIELD, "earth shield (trained)"))
            {
                sm.esMs = c.now;
                return true;
            }
        }
        RacialSustain(c, onMe != nullptr);
        RShamManaPotion(c);  // RS5_MANAPOT, off the GCD
        if (mana < (fixMana ? Pm(c, PRM_SHAMAN_RESTO_TIDE_MANA) : 35.0f) && Cast(c, bot, E_MANATIDE, "mana tide totem"))
            return true;
        // shaman.resto2 bit 32: Heroism / Bloodlust when the damage dealer of the team is on its target (30% haste for 40 s:
        // its damage and our casts). bit 64: Windfury and Strength of Earth totems next to a melee partner that fights
        // (the totems of the preparation stand at the gate, 40+ yd from the fight); each at most every 40 s, with mana
        // above 50%, nobody below 60% and no melee on us (the earth slot is Earthbind's then).
        if (partner && partner != bot && !IsHealerP(partner))
            if (Unit* pv = partner->GetVictim())
                if (Dist(partner, pv) < (IsMeleeP(partner) ? 8.0f : 36.0f) && Dist(bot, partner) < 36.0f)
                {
                    if (RSham2(c, 32) && mana > 20.0f && ShamLust(c))
                        return true;
                    if (RSham2(c, 64) && IsMeleeP(partner) && mana > 50.0f && lh >= 60.0f && !onMe && Dist(bot, partner) < 20.0f)
                    {
                        if (c.now - sm.wfMs > 40000 && !TotemNear(c, SH_WFTOTEM, 28.0f) && Cast(c, bot, SH_WFTOTEM, "windfury totem (partner)"))
                        {
                            sm.wfMs = c.now;
                            return true;
                        }
                        if (c.now - sm.soeMs > 40000 && !TotemNear(c, SH_SOE, 28.0f) && !TotemNear(c, E_TREMOR, 28.0f) &&
                            Cast(c, bot, SH_SOE, "strength of earth totem (partner)"))
                        {
                            sm.soeMs = c.now;
                            return true;
                        }
                    }
                }
        if (lh < Pm(c, PRM_SHAMAN_RESTO_NS_HP))
        {
            if (!bot->HasAura(E_NS) && RShamNsOk(c))
                Cast(c, bot, E_NS, "nature's swiftness", true);
            if (bot->HasAura(E_NS) && Cast(c, low, E_HW, "healing wave (ns)"))
                return true;
            Cast(c, bot, E_TIDALFORCE, "tidal force", true);
        }
        // Riptide: the instant heal, and it arms Tidal Waves for the cast that follows. RS_HEAL: on anyone who is being
        // hit and below 85% (a duel: 75%), not only once the target is already low
        float ripHp = c.enemies.size() == 1 ? 65.0f : 80.0f;
        if (fixHeal)
            ripHp = c.enemies.size() == 1 ? 75.0f : 85.0f;
        if (RSham4(c, RS4_HEALECO) && AttackersOf(c, low) < 2)
            ripHp = std::min<float>(ripHp, 75.0f);
        if (lh < ripHp && Cast(c, low, E_RIPTIDE, "riptide"))
            return true;
        // RS5_KEYPURGE (see RSham5)
        if (RSham5(c, RS5_KEYPURGE) && !trained && lh >= 40.0f && mana > 15.0f && c.now - sm.purgeMs > 3000)
            for (Player* e : c.enemies)
                if (e->IsAlive() && !InBreakableCc(e) && !e->HasAura(A_DIVINE_SHIELD) && Dist(bot, e) < 30.0f && Los(bot, e) &&
                    RShamKeyBuff(c, e) && Cast(c, e, E_PURGE, "purge (key buff, rsham.r5)"))
                {
                    sm.purgeMs = c.now;
                    return true;
                }
        // RS4_SHIELDPURGE (see the enum): the absorb shield on the enemy our partner hits comes off at once
        if (RSham4(c, RS4_SHIELDPURGE) && !trained && lh >= 50.0f && mana > 15.0f && c.now - sm.purgeMs > 1500 &&
            partner && partner != bot)
            if (Unit* pvU = partner->GetVictim())
                if (Player* pv = pvU->ToPlayer())
                    if (pv->IsAlive() && !InBreakableCc(pv) && !DamageImmune(pv) && Dist(partner, pv) < 30.0f &&
                        Dist(bot, pv) < 30.0f && Los(bot, pv) && ElePurgeShield(pv) &&
                        Cast(c, pv, E_PURGE, "purge (shield on partner's target)"))
                    {
                        sm.purgeMs = c.now;
                        return true;
                    }
        // self-peel: Earthbind / Frost Shock the melee on us, Hex it when we are low
        if (onMe)
        {
            bool lone = c.enemies.size() == 1 && hp > 40.0f;  // a slowed melee makes the healer layer kite (casters54 vs Sub rogue: 39 kites, OOM at 60 s, 2-30): fight it instead
            if (!lone && !Slowed(onMe) && Cast(c, bot, E_EARTHBIND, "earthbind totem"))
                return true;
            if (!lone && !Slowed(onMe) && (!RShamEco(c) || hp < 60.0f) && Cast(c, onMe, E_FROSTSHOCK, "frost shock (self-peel)"))
                return true;
            // (RS_HEAL: not into a DoT - our own Flame Shock breaks the Hex on its next tick)
            if (hp < 55.0f && !Controlled(onMe) && !InBreakableCc(onMe) && BtPvp::DrAllows(onMe, Rank(c, E_HEX)) &&
                (!fixHeal || !BtPvp::HasDamageOverTime(onMe)) && CastSafe(c, 1700) && Cast(c, onMe, E_HEX, "hex (self-peel)"))
                return true;
        }
        if (RSham3(c, RS3_CLAW) && (hp < 75.0f || (RSham5(c, RS5_CLAW2) && hp < 90.0f && AttackersOf(c, bot) >= 2)) &&
            (onMe || AttackersOf(c, bot) > 0) && bot->HasAura(SH_GLYPH_STONECLAW) &&
            !bot->HasAura(SH_STONECLAW_SHIELD))
        {
            bool fearTeam = false;
            for (Player* e : c.enemies)
                if (e->getClass() == CLASS_PRIEST || e->getClass() == CLASS_WARLOCK || e->getClass() == CLASS_WARRIOR)
                    fearTeam = true;
            if ((hp < 40.0f || !(fearTeam && TotemNear(c, E_TREMOR, 28.0f))) &&
                Cast(c, bot, E_STONECLAW, "stoneclaw totem (shield)"))
                return true;
        }
        // the partner under pressure: Earth Shield on it, Frost Shock its melee
        if (RShamEarthShield(c, onMe, partner))
            return true;
        if (partner && partner != bot)
            if (Player* onP = MeleeOn(c, partner, 6.0f))
                if (Hp(partner) < (RShamEco(c) ? 45.0f : 70.0f) && !Slowed(onP) && Cast(c, onP, E_FROSTSHOCK, "frost shock (peel)"))
                    return true;
        // Cleanse Spirit (CC first). RS_MANA: a hard CC on the partner at once; everything else HealerDispel takes (a
        // snare on us under a melee, Wound Poison) at most every 8 s - a rogue re-applies its poisons with every hit
        // (casters34 Resto vs Sub rogue: 20 Cleanse Spirits per duel, out of mana). Cleansing Totem (shaman.cure bit 2)
        // is the cheap answer to those.
        bool hardCcMate = partner && partner != bot && Controlled(partner) &&
                          HarmfulDispellable(partner, DM_CURSE | DM_POISON | DM_DISEASE, true);
        if (RSham3(c, RS3_CLEANSE))
        {
            if (RShamCleanse(c, low, partner))
                return true;
        }
        else if ((!fixMana || hardCcMate || c.now - sm.cleanseMs > 8000) &&
                 HealerDispel(c, E_CLEANSE, DM_CURSE | DM_POISON | DM_DISEASE, low, partner))
        {
            sm.cleanseMs = c.now;
            return true;
        }
        // Grounding Totem: a CC cast at one of us (RS_TOTEM: also a long cast at ourselves - Wind Shear went first)
        for (Player* a : c.allies)
            if (Player* caster = CastingAt(c, a, !fixTotem || a != bot))
            {
                (void)caster;
                if (Dist(bot, a) < 20.0f && Cast(c, bot, E_GROUNDING, "grounding totem"))
                    return true;
            }
        if (RSham3(c, RS3_GROUND) && !trained && lh >= 35.0f && RShamGroundKeep(c, mana))
            return true;
        // Tremor Totem: a teammate (or we) feared / charmed
        for (Player* a : c.allies)
            if ((a->HasAuraType(SPELL_AURA_MOD_FEAR) || a->HasAuraType(SPELL_AURA_MOD_CHARM)) && Dist(bot, a) < 25.0f &&
                Cast(c, bot, E_TREMOR, "tremor totem"))
                return true;
        // RS_TOTEM: against a warlock / priest the Tremor Totem stands before the fear (a feared shaman drops nothing).
        // Not while a melee is on us (the earth slot is Earthbind's then), at most every 20 s, not below 20% mana.
        if (fixTotem && !onMe && !trained && mana > 20.0f && c.now - sm.tremorMs > 20000 && !TotemNear(c, E_TREMOR, 28.0f))
            for (Player* e : c.enemies)
                if ((e->getClass() == CLASS_WARLOCK || e->getClass() == CLASS_PRIEST) && Dist(bot, e) < 36.0f &&
                    Cast(c, bot, E_TREMOR, "tremor totem (fear comp)"))
                {
                    sm.tremorMs = c.now;
                    return true;
                }
        // RS4_WSKEEP / RS4_SPRING (see the enum)
        if (RSham4(c, RS4_WSKEEP) && !RShamOwnEarthShield(c) && c.now - sm.wsKeepMs > 2000)
        {
            uint32 ws = Rank(c, E_WATERSHIELD);
            Aura* wa = ws ? bot->GetAura(ws) : nullptr;
            if (ws && ((!wa && lh >= 60.0f) || (wa && wa->GetCharges() <= 1 && lh >= 80.0f && !onMe)) &&
                Cast(c, bot, E_WATERSHIELD, wa ? "water shield (refresh)" : "water shield (keep)"))
            {
                sm.wsKeepMs = c.now;
                sm.shieldMs = c.now;
                return true;
            }
        }
        if (RSham4(c, RS4_SPRING) && lh >= 70.0f && mana < 95.0f && c.now - sm.springMs > 12000 &&
            !TotemNear(c, E_MANASPRING, 28.0f) && !TotemNear(c, E_MANATIDE, 28.0f))
        {
            sm.springMs = c.now;
            if (Cast(c, bot, E_MANASPRING, "mana spring totem (keep)"))
                return true;
        }
        // RS_MANA: Water Shield is the mana of a long fight; the shared utility recasts it only once nothing else is
        // left to do, which under pressure is never
        if (fixMana && lh >= 50.0f)
        {
            uint32 ws = Rank(c, E_WATERSHIELD);
            if (ws && !bot->HasAura(ws) && c.now - sm.shieldMs > 15000 && !(RSham3(c, RS3_SHIELD) && RShamOwnEarthShield(c)) &&
                Cast(c, bot, E_WATERSHIELD, "water shield"))
            {
                sm.shieldMs = c.now;
                return true;
            }
        }
        // shaman.resto2 RS2_PURGE / RS2_HEX (see the enum)
        // (R2i: only with nobody below 75%, an absorb shield only, at most every 6 s - the first run purged 7.2 times per
        // match ahead of the heals and was dry at 60 s)
        if (RSham2(c, RS2_PURGE) && !trained && lh >= 75.0f && mana > 30.0f && c.now - sm.purgeMs > 6000)
        {
            Player* pv = partner && partner != bot && partner->GetVictim() ? partner->GetVictim()->ToPlayer() : nullptr;
            Player* kill = c.co->kill ? ObjectAccessor::FindPlayer(c.co->kill) : nullptr;
            for (Player* e : c.enemies)
                if ((e == pv || e == kill) && !InBreakableCc(e) && !DamageImmune(e) && Dist(bot, e) < 30.0f && Los(bot, e) &&
                    ElePurgeShield(e) && Cast(c, e, E_PURGE, "purge (kill target)"))
                {
                    sm.purgeMs = c.now;
                    return true;
                }
        }
        // RS3_PURGE: Purge is "highly spammable" (guides): any enemy in reach with an absorb shield, a heal over time,
        // Prayer of Mending or a Spellsteal-worthy buff, every 4 s, team above 60%, mana above 35% (the old AI 6.8 per
        // match, the brain 0 - the RS2_PURGE rule wants the kill target and nobody below 75%)
        if (RSham3(c, RS3_PURGE) && !trained && c.enemies.size() >= 2 && lh >= 60.0f && mana > 35.0f && c.now - sm.purgeMs > 4000)
        {
            // (shaman.resto_mana_floor: below the floor only the absorb shield on the enemy we are killing)
            Player* pv = partner && partner != bot && partner->GetVictim() ? partner->GetVictim()->ToPlayer() : nullptr;
            Player* kill = c.co->kill ? ObjectAccessor::FindPlayer(c.co->kill) : nullptr;
            for (Player* e : c.enemies)
                if (!InBreakableCc(e) && !DamageImmune(e) && Dist(bot, e) < 30.0f && Los(bot, e) &&
                    (!RSham4(c, RS4_PURGEECO) || ((e == pv || e == kill || IsHealerP(e)) && ElePurgeShield(e)) ||
                     ((e == pv || e == kill) && c.now - sm.purgeMs > 6000 && RShamPurgeWorth(e))) &&
                    (RShamOffOk(c, e) ? (RShamPurgeWorth(e) || StealWorth(e, Pm(c, PRM_TEAM_DISPEL_LEAN) > 0.5f, DispMust(c))) : ((e == pv || e == kill) && ElePurgeShield(e))) &&
                    Cast(c, e, E_PURGE, "purge (buff)"))
                {
                    sm.purgeMs = c.now;
                    return true;
                }
        }
        // RS5_LUST / RS5_HEXGO (RSHAM R6, owner 2026-11-27: "the plan sounds like shit" - judge the shaman against a good
        // 3.3 arena Resto): in 64 bench arenas the bot cast Heroism / Bloodlust 0 times (usable in arena: Spell.dbc
        // attr4 has no NOT_IN_ARENA) and Hex 0.16 times per match. The kill window is an enemy (not immune) below 45%.
        // rsham.lust_open (Icy Veins 3v3 tier list, Shadowplay: "particularly during the first 40 seconds of the game,
        // where Heroism / Bloodlust causes your damage to be truly terrifying" - the bot cast it 0.15 times per match, late):
        // in an arena, Heroism as soon as two of our DPS are in the fight with an enemy in their reach, team not in trouble
        if (Pm(c, PRM_RSHAM_LUST_OPEN) > 0.5f && c.bg && c.bg->isArena() && lh >= 60.0f)
        {
            int engaged = 0;
            for (Player* a : c.allies)
                if (a != bot && !IsHealerP(a) && a->IsInCombat())
                    for (Player* e : c.enemies)
                        if (Dist(a, e) < 36.0f)
                        {
                            ++engaged;
                            break;
                        }
            int dps = 0;
            for (Player* a : c.allies)
                if (a != bot && !IsHealerP(a))
                    ++dps;
            if (engaged >= std::min(dps, 2) && engaged > 0 && ShamLust(c))
                return true;
        }
        if (RSham5(c, RS5_LUST) || RSham5(c, RS5_HEXGO))
        {
            Player* low = nullptr;
            for (Player* e : c.enemies)
                if (Hp(e) < 45.0f && !DamageImmune(e) && !IsHealerP(e) && Dist(bot, e) < 40.0f)
                    low = e;
            // Heroism / Bloodlust once per fight for the kill (team not in an emergency)
            if (low && RSham5(c, RS5_LUST) && lh >= 35.0f && ShamLust(c))
                return true;
            // Hex the enemy healer so the kill goes through (no DoT on it, DR, no kick in reach of the cast)
            if (low && RSham5(c, RS5_HEXGO) && !TeamLockOwns(c) && lh >= 40.0f && c.now - sm.hexMs > 2000)
                for (Player* e : c.enemies)
                    if (IsHealerP(e) && !Controlled(e) && !InBreakableCc(e) && !DamageImmune(e) &&
                        !BtPvp::HasDamageOverTime(e) && BtPvp::DrAllows(e, Rank(c, E_HEX)) && Dist(bot, e) < 30.0f &&
                        Los(bot, e) && CastSafe(c, CastMsOf(c, E_HEX) + 200) &&
                        Cast(c, e, E_HEX, "hex (enemy healer, kill window)"))
                    {
                        sm.hexMs = c.now;
                        return true;
                    }
        }
        if (RSham2(c, RS2_HEX) && !TeamLockOwns(c) && !trained && lh >= 60.0f && c.now - sm.hexMs > 2000)
        {
            Player* pv = partner && partner != bot && partner->GetVictim() ? partner->GetVictim()->ToPlayer() : nullptr;
            Player* kill = c.co->kill ? ObjectAccessor::FindPlayer(c.co->kill) : nullptr;
            for (Player* e : c.enemies)
                if (IsHealerP(e) && e != pv && e != kill && !Controlled(e) && !InBreakableCc(e) && !DamageImmune(e) &&
                    !BtPvp::HasDamageOverTime(e) && BtPvp::DrAllows(e, Rank(c, E_HEX)) && Dist(bot, e) < 30.0f && Los(bot, e) &&
                    CastSafe(c, CastMsOf(c, E_HEX) + 200) && Cast(c, e, E_HEX, "hex (enemy healer)"))
                {
                    sm.hexMs = c.now;
                    return true;
                }
        }
        // RS_WOLF: the melee on us is slowed and we are not, everyone is healthy: Ghost Wolf and open the gap (the
        // healer layer only kites when we are low). Instant Ghost Wolf only (Improved Ghost Wolf), at most every 12 s.
        if (RShamBit(c, RS_WOLF) && onMe && lh >= 80.0f && Slowed(onMe) && !Slowed(bot) && Dist(bot, onMe) < 8.0f &&
            c.now - sm.wolfMs > 12000 && InstantNow(c, SH_GHOSTWOLF) && Cast(c, bot, SH_GHOSTWOLF, "ghost wolf (kite)"))
        {
            sm.wolfMs = c.now;
            return true;
        }
        return false;
    }

    bool RShamHeal(Ctx& c, Player* low, Player* onMe, Player* partner, bool wantStill)
    {
        Player* bot = c.bot;
        float lh = Hp(low);
        float mana = 100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA));
        bool const fixMana = RShamBit(c, RS_MANA), fixHeal = RShamBit(c, RS_HEAL);
        // Chain Heal when two are hurt (RS_HEAL: and stand within its 10 yd jump of each other)
        int hurt = 0;
        for (Player* a : c.allies)
            if (Hp(a) < 80.0f && (!fixHeal || a == low || Dist(a, low) < 10.0f))
                ++hurt;
        if (hurt >= 2 && CastSafe(c, 2100) && Cast(c, low, E_CHAINHEAL, "chain heal"))
            return true;
        // RS_HEAL: Tidal Waves up (Riptide / Chain Heal just went out): the Healing Wave is a 2 s cast now and the big
        // heal, also with a melee on us as long as no kick reaches it
        // shaman.resto2 RS2_ECO: Healing Wave is the main heal between 35% and 75% (twice a Lesser Healing Wave for 1.67x
        // its mana; the old AI cast 9.3 Healing Waves and 2.1 Lesser Healing Waves per match and had 28% mana at 60 s, the
        // brain 4.1 / 9.4 and 10%). Below 35% the fast heals.
        if (RSham2(c, RS2_ECO) && lh < 75.0f && lh >= 35.0f && wantStill && CastSafe(c, CastMsOf(c, E_HW) + 200) &&
            Cast(c, low, E_HW, "healing wave (main heal)"))
            return true;
        // rsham.r6 bit 2 (design rule 2: 7.4 Lesser Healing Waves vs 2.8 Healing Waves per match, 77% of the LHW on targets at
        // 50-79%): the Tidal Waves Healing Wave up to rsham.hw_tw_hp
        if (fixHeal && lh < (RSham6(c, 2) ? Pm(c, PRM_RSHAM_HW_TW_HP) : 55.0f) && bot->HasAura(E_TIDALWAVES) &&
            CastSafe(c, CastMsOf(c, E_HW) + 200) &&
            Cast(c, low, E_HW, "healing wave (tidal waves)"))
            return true;
        if (lh < 50.0f && wantStill && !onMe && CastSafe(c, 2600) && Cast(c, low, E_HW, "healing wave"))
            return true;
        // RS4_HEALECO (see the enum): the big heal on Tidal Waves up to 70%, no Lesser Healing Wave on a target above 65%
        // with our Riptide ticking on it and at most one enemy on it
        bool const healEco = RSham4(c, RS4_HEALECO);
        if (healEco && lh < 70.0f && lh >= 35.0f && bot->HasAura(E_TIDALWAVES) && CastSafe(c, CastMsOf(c, E_HW) + 200) &&
            Cast(c, low, E_HW, "healing wave (tidal waves, eco)"))
            return true;
        uint32 const ripId = Rank(c, E_RIPTIDE);
        bool const lhwHold = healEco && lh >= 65.0f && ripId && low->HasAura(ripId, bot->GetGUID()) && AttackersOf(c, low) < 2;
        if (lh < 80.0f && !lhwHold && CastSafe(c, 1600) && Cast(c, low, E_LHW, "lesser healing wave"))
            return true;
        // RS4_LVBBAIT (see the enum): the bait is a Lava Burst at the kicker, not a Lesser Healing Wave
        if (RSham4(c, RS4_LVBBAIT))
        {
            BotState& s = *c.s;
            if (lh <= 85.0f && lh >= 25.0f && c.now - s.lastBaitMs >= 6000)
                if (Player* thr = InterruptThreat(c, 1600, true))
                    if (!InBreakableCc(thr) && !DamageImmune(thr) && Dist(bot, thr) < 30.0f && Los(bot, thr) &&
                        Cast(c, thr, E_LVB, "bait: lava burst at the kicker"))
                    {
                        s.lastBaitMs = c.now;
                        return true;
                    }
        }
        else if (HealerFakeCast(c, low, E_LHW))
            return true;
        if (fixHeal)
        {
            // top-ups with the cheap heal and only with mana to spare (a Chain Heal top-up is the dearest heal we have)
            if (lh < 90.0f && wantStill && mana > 50.0f && !RShamEco(c) && CastSafe(c, 1600) && Cast(c, low, E_LHW, "lesser healing wave top-up"))
                return true;
        }
        else if (lh < 92.0f && wantStill && CastSafe(c, 2100) && Cast(c, low, E_CHAINHEAL, "chain heal top-up"))
            return true;
        // RS_MANA: shocks cost mana the heals need (casters54 vs Sub rogue: out of mana at 60 s) - offense above 45% only
        bool const offenseMana = (!fixMana || mana > 45.0f) && (!RShamEco(c) || mana > 70.0f);
        // duel vs a caster: keep the instant shocks going while we hold up (casters17 Resto vs Frost mage: 0 damage in
        // 133 s - the Damage hook needs the team above 60% and the mage never let us get there)
        if (offenseMana && c.enemies.size() == 1 && lh >= 50.0f)
        {
            Player* e = c.enemies[0];
            uint32 fs = Rank(c, E_FLAMESHOCK);
            if (!InBreakableCc(e) && !DamageImmune(e) && RShamOffOk(c, e))
            {
                if (fs && !e->HasAura(fs, bot->GetGUID()) && Cast(c, e, E_FLAMESHOCK, "flame shock (duel)"))
                    return true;
                if (lh >= 65.0f && Cast(c, e, E_EARTHSHOCK, "earth shock (duel)"))
                    return true;
            }
        }
        // trained but healthy: offense on the melee with the instant shocks (casters14p Holy priest: healers that only
        // top up under a melee wand or idle until the timeout)
        if (offenseMana && onMe && Hp(bot) >= 70.0f && lh >= 70.0f && !InBreakableCc(onMe) && !DamageImmune(onMe) &&
            RShamOffOk(c, onMe))
        {
            uint32 fs = Rank(c, E_FLAMESHOCK);
            if (fs && !onMe->HasAura(fs, bot->GetGUID()) && Cast(c, onMe, E_FLAMESHOCK, "flame shock (trained)"))
                return true;
            // Lava Burst into our Flame Shock always crits (the old shaman's main damage vs the warrior)
            if (fs && onMe->HasAura(fs, bot->GetGUID()) && CastSafe(c, 2000) && Cast(c, onMe, E_LVB, "lava burst (trained)"))
                return true;
            if (Cast(c, onMe, E_EARTHSHOCK, "earth shock (trained)"))
                return true;
            if (CastSafe(c, 2600) && Cast(c, onMe, E_LB, "lightning bolt (trained)"))
                return true;
        }
        if (onMe && Hp(bot) < 92.0f && CastSafe(c, 1600) && Cast(c, bot, E_LHW, "lesser healing wave self (trained)"))
            return true;
        (void)partner;
        return false;
    }

    bool RShamUtility(Ctx& c, Player* low, Player* partner, Player* dt)
    {
        Player* bot = c.bot;
        RShamHealFirstScope const hfs(RShamHealFirstNow(c, low));  // rsham.r6 bit 1 (Mana Tide stays: not in the Cast filter)
        float mana = 100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA));
        if (mana < 40.0f && Cast(c, bot, E_MANATIDE, "mana tide totem"))
            return true;
        (void)low;
        (void)partner;
        (void)dt;
        // Grounding, Stoneclaw vs pets, Tremor, Cleanse Spirit, Cleansing Totem (shaman.cure), Purge, Water Shield
        // (RS3_SHIELD / RS3_CLEANSE: without its Water Shield over our Earth Shield / without its Cleanse Spirit)
        // (shaman.resto_mana_floor: its Purge of a Spellsteal-list buff is offense too)
        return ShamanUtility(c, MeleeOn(c, bot, 7.0f), mana, true, RSham3(c, RS3_SHIELD) && RShamOwnEarthShield(c),
                             RSham3(c, RS3_CLEANSE), !RShamOffOk(c, nullptr));
    }

    bool RShamDamage(Ctx& c, Player* dt, float lh, bool wantStill)
    {
        if (TeamKeepClean(c, dt))
            return false;  // team.lock bit 1: no shock on the lock target
        Player* bot = c.bot;
        if (!dt || InBreakableCc(dt) || DamageImmune(dt) || !RShamOffOk(c, dt))
            return false;
        // (shaman.resto2 RS2_ECO: damage costs the mana the match is decided by - only above 70%)
        if (RShamEco(c) && 100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA)) < 70.0f)
            return false;
        uint32 fs = Rank(c, E_FLAMESHOCK);
        if (fs && !dt->HasAura(fs, bot->GetGUID()) && Cast(c, dt, E_FLAMESHOCK, "flame shock"))
            return true;
        if (fs && dt->HasAura(fs, bot->GetGUID()) && lh >= 70.0f && CastSafe(c, 2000) && Cast(c, dt, E_LVB, "lava burst (team safe)"))
            return true;
        if (wantStill && lh >= 80.0f && CastSafe(c, 2600) && Cast(c, dt, E_LB, "lightning bolt (team safe)"))
            return true;
        // an interrupt held on us: the instant shocks still hit
        if (lh >= 80.0f && Dist(bot, dt) < 20.0f && Cast(c, dt, E_EARTHSHOCK, "earth shock (team safe)"))
            return true;
        return false;
    }

    HealerSpec const SPEC_SHAMAN_RESTO = {&KIT_SHAMAN_RESTO, 0, &RShamEmergency, &RShamHeal, &RShamUtility, &RShamDamage};
}  // namespace BrainImpl
