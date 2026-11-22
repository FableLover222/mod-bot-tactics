/*
 * mod-bot-tactics - PvP brain: Holy paladin = HEALER role + KIT_HOLY_PALADIN + these hooks.
 * Survival first (Divine Shield, Divine Protection, Hand of Freedom on ourselves, Lay on Hands), self-peel Hammer of
 * Justice, partner saves (Hand of Protection vs physical, Hand of Sacrifice, Hand of Freedom), Cleanse priorities,
 * Holy Shock / Flash of Light / Holy Light (Infusion of Light), Beacon of Light + Sacred Shield on the partner,
 * Divine Plea / Judgement of Light for mana, fake cast (Flash of Light started and cancelled).
 */

namespace BrainImpl
{
    enum : uint32
    {
        HL_HOLYSHOCK = 20473, HL_HOLYLIGHT = 635, HL_BEACON = 53563, HL_SACREDSHIELD = 53601, HL_DIVFAVOR = 20216,
        HL_ILLUM = 31842, HL_AURAMASTERY = 31821, HL_SEAL_WISDOM = 20166, HL_SEAL_LIGHT = 20165, HL_INFUSION = 54149,
        HL_CONC_AURA = 19746, HL_JUDGE_WISDOM = 53408, HL_UA = 30108
    };

    Kit MakeHolyPaladinKit()
    {
        Kit k;
        k.ccShort = R_HOJ;
        k.stun = R_HOJ;
        k.freedomSelf = R_HOF;
        k.freedomAlly = R_HOF;
        k.immune = R_BUBBLE;
        k.defMajor = R_DIVPROT;
        k.allyProtect = R_HOP;
        k.allySave = R_LOH;
        return k;
    }
    Kit const KIT_HOLY_PALADIN = MakeHolyPaladinKit();

    // A dispellable healing cut that is not a chill: Wound Poison yes; a Frostbolt / Mirror Image Frostbolt under
    // Permafrost no (it comes back with the next bolt: ladder 2 vs Frost mage, 9 Cleanses in a 31 s duel)
    bool HPalHealCut(Unit* u)
    {
        for (auto const& kv : u->GetAppliedAuras())
        {
            if (kv.second->IsPositive())
                continue;
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            if (si->Dispel >= 32 || !((DM_MAGIC | DM_POISON | DM_DISEASE) & (1u << si->Dispel)))
                continue;
            if (si->HasAura(SPELL_AURA_MOD_HEALING_PCT) && !si->HasAura(SPELL_AURA_MOD_DECREASE_SPEED))
                return true;
        }
        return false;
    }

    struct HPalMem
    {
        uint32 beaconSeenMs = 0;  // last tick our Beacon of Light was on somebody, and what it had left then
        int32 beaconLeft = 0;
        uint32 beaconLockMs = 0;  // hpal.beacon bit 1: no new Beacon before this time (it was stripped)
        uint32 ssSeenMs = 0;      // the same for Sacred Shield (hpal.beacon bit 4)
        int32 ssLeft = 0;
        uint32 ssLockMs = 0;
        uint32 cleanseMs = 0;     // last Cleanse (hpal.cleanse bit 1)
    };
    std::mutex g_hpalLock;
    std::unordered_map<uint64, HPalMem> g_hpal;
    HPalMem& HPalOf(Ctx& c)
    {
        std::lock_guard<std::mutex> lock(g_hpalLock);
        return g_hpal[c.bot->GetGUID().GetRawValue()];
    }

    // hpal.beacon: our aura was on a teammate a moment ago with time left and is gone now = stripped (Dispel Magic,
    // Purge, Devour Magic; its holder dying counts too). lockS > 0: no new one for that long.
    void HPalTrackAura(Ctx& c, uint32 first, uint32& seenMs, int32& left, uint32& lockMs, float lockS)
    {
        uint32 id = Rank(c, first);
        if (!id)
            return;
        Aura* au = nullptr;
        for (Player* a : c.allies)
            if ((au = a->GetAura(id, c.bot->GetGUID())))
                break;
        if (au)
        {
            seenMs = c.now;
            left = au->GetDuration();
            return;
        }
        if (seenMs && lockS > 0.0f && c.now - seenMs < 4000 && left > int32(c.now - seenMs) + 1500)
            lockMs = c.now + uint32(lockS * 1000.0f);
        seenMs = 0;
    }

    // hpal.beacon (Holy paladin R1). Replays 2026-11-18..20, warrior + Holy paladin vs warrior + Disc: 3 wins of 256,
    // the paladin at 4% mana when its warrior died (below 15% in 227 of 249 such losses), itself at 77% HP. The Disc's
    // Dispel Magic took Beacon of Light off the warrior and the paladin bought it back at once: 5.7 Beacons per 74 s
    // match (35% of base mana each, ~10% of its pool: half a mana bar per match), 4 of them in the first 12 s.
    //   bit 1: a stripped Beacon is not re-bought for hpal.beacon_lock_s
    //   bit 2: in a 2v2 Beacon only pays while both of us take damage (it copies a heal to the other one): cast it only
    //          then, on the one with more HP - the heals go to the lower one, and the enemy's dispels sit on its kill
    //          target
    //   bit 4: Sacred Shield on whoever is attacked (us when only we are), re-cast 10 s after a strip at the earliest
    // pt = the partner (not us) or nullptr. true = used the GCD.
    bool HPalUpkeep(Ctx& c, Player* onMe, Player* pt, HPalMem& m)
    {
        Player* bot = c.bot;
        uint32 bits = uint32(Pm(c, PRM_HPAL_BEACON));
        ObjectGuid me = bot->GetGUID();
        uint32 bl = Rank(c, HL_BEACON);
        if (bl && pt && c.now >= m.beaconLockMs && !bot->HasAura(bl, me) && !pt->HasAura(bl, me))
        {
            Player* tgt = pt;
            bool want = true;
            if ((bits & 2u) && c.allies.size() == 2)
            {
                bool selfPress = onMe || AttackersOf(c, bot) > 0 || Hp(bot) < 80.0f;
                bool ptPress = AttackersOf(c, pt) > 0 || Hp(pt) < 80.0f;
                want = selfPress && ptPress && ManaPct(bot) > 15.0f;
                tgt = Hp(bot) >= Hp(pt) ? bot : pt;
            }
            if (want && Cast(c, tgt, HL_BEACON, "beacon of light"))
                return true;
        }
        uint32 ss = Rank(c, HL_SACREDSHIELD);
        if (!ss)
            return false;
        Player* tgt = pt ? pt : bot;
        if ((bits & 4u) && pt)
        {
            if (c.now < m.ssLockMs)
                return false;
            int aMe = AttackersOf(c, bot) + (onMe ? 1 : 0), aPt = AttackersOf(c, pt);
            tgt = (aMe > 0 && aPt == 0) ? bot : pt;
            Player* other = tgt == bot ? pt : bot;
            // it sits on the other one: move it only when that one is left alone and the new target is hurt
            if (other->HasAura(ss, me) && !(Hp(tgt) < 80.0f && (other == bot ? aMe : aPt) == 0))
                return false;
        }
        return !tgt->HasAura(ss, me) && Cast(c, tgt, HL_SACREDSHIELD, "sacred shield");
    }

    // hpal.cleanse: what one Cleanse (1 magic + 1 poison + 1 disease effect) would be spent on
    struct HPalDeb
    {
        bool cc = false;       // stun / fear / polymorph / silence with > 1.5 s left
        bool root = false;
        bool snare = false;
        bool healCut = false;  // Wound Poison
        bool drain = false;    // Viper Sting
        bool other = false;    // DoTs and the rest
        bool ua = false;       // Unstable Affliction is on it (its dispel hits us and silences us for 5 s)
    };
    HPalDeb HPalScan(Unit* u, uint32 bits)
    {
        HPalDeb d;
        for (auto const& kv : u->GetAppliedAuras())
        {
            if (kv.second->IsPositive())
                continue;
            Aura const* a = kv.second->GetBase();
            SpellInfo const* si = a->GetSpellInfo();
            if (sSpellMgr->GetFirstSpellInChain(si->Id) == HL_UA)
                d.ua = true;
            if (si->Dispel >= 32 || !((DM_MAGIC | DM_POISON | DM_DISEASE) & (1u << si->Dispel)))
                continue;
            bool root = si->HasAura(SPELL_AURA_MOD_ROOT), snare = si->HasAura(SPELL_AURA_MOD_DECREASE_SPEED);
            bool hard = si->HasAura(SPELL_AURA_MOD_STUN) || si->HasAura(SPELL_AURA_MOD_FEAR) ||
                        si->HasAura(SPELL_AURA_MOD_CONFUSE) || si->HasAura(SPELL_AURA_MOD_SILENCE) ||
                        si->HasAura(SPELL_AURA_MOD_PACIFY_SILENCE) || si->HasAura(SPELL_AURA_TRANSFORM) ||
                        (!root && !snare && BtPvp::IsCcSpell(si));
            if (hard)
            {
                if (a->GetDuration() > 1500 || a->GetDuration() < 0)
                    d.cc = true;
                continue;
            }
            if (root)
            {
                d.root = true;
                continue;
            }
            // bit 1: a poison whose owner is still on the target is back with its next hit
            if ((bits & 1u) && si->Dispel == DISPEL_POISON)
            {
                Unit* by = a->GetCaster();
                if (by && by->IsAlive() && !Controlled(by) && by->GetDistance(u) < 8.0f)
                    continue;
            }
            if (snare)
                d.snare = true;  // (a chill that also cuts healing is a snare here: back with the next Frostbolt)
            else if (si->HasAura(SPELL_AURA_MOD_HEALING_PCT))
                d.healCut = true;
            else if (si->HasAura(SPELL_AURA_PERIODIC_MANA_LEECH))
                d.drain = true;
            else
                d.other = true;
        }
        return d;
    }

    // hpal.cleanse (Holy paladin R1; replaces HealerDispel for the Holy paladin when any bit is set). Replays
    // 2026-11-19..20, rogue + Holy paladin vs rogue + Disc: 27 wins of 192, 21.1 Cleanses per 97 s match (17% of base
    // mana each, ~5% of the pool: a whole mana bar per match) - 8.4 "dispel healing reduction" (Wound Poison, back with
    // the next hit of the rogue), 5.5 "dispel partner cc" and 4.4 "dispel self" (mostly Crippling Poison: the shared
    // rule counts a snare as CC) - against 5.3 Flash of Light and 4.4 Holy Shock.
    //   bit 1: a poison whose owner is still within 8 yd of the target stays on; every non-CC Cleanse at most once per
    //          hpal.cleanse_gap_s
    //   bit 2: a snare is the job of Hand of Freedom (6% of base mana, takes all of them): no Cleanse for it; a root
    //          only while Hand of Freedom is on cooldown
    //   bit 4: Unstable Affliction on the target: only a hard CC is worth the backlash, and only above 50% own HP
    // light = the Utility step (team healthy, mana to spare): any other debuff on the low one.
    bool HPalCleanse(Ctx& c, Player* low, Player* partner, HPalMem& m, uint32 bits, bool light)
    {
        Player* bot = c.bot;
        if (!Rank(c, R_CLEANSE))
            return false;
        Player* pt = partner && partner != bot ? partner : nullptr;
        HPalDeb const me = HPalScan(bot, bits), pd = pt ? HPalScan(pt, bits) : HPalDeb();
        HPalDeb const ld = low == bot ? me : (low == pt ? pd : HPalScan(low, bits));
        auto uaOk = [&](HPalDeb const& d, bool hard) { return !(bits & 4u) || !d.ua || (hard && Hp(bot) > 50.0f); };
        bool gapOk = !(bits & 1u) || c.now - m.cleanseMs >= uint32(Pm(c, PRM_HPAL_CLEANSE_GAP_S) * 1000.0f);
        bool rootOk = !(bits & 2u) || OnCd(bot, Rank(c, R_HOF));
        bool snareOk = !(bits & 2u) && gapOk;
        Player* tgt = nullptr;
        char const* what = "dispel healing reduction";
        if (light)
        {
            if (gapOk && uaOk(ld, false) && (ld.other || ld.drain || ld.healCut || (ld.snare && !(bits & 2u))))
                tgt = low;
            what = "cleanse";
        }
        else if (pt && Hp(low) > 25.0f && pd.cc && uaOk(pd, true))
        {
            tgt = pt;
            what = "dispel partner cc";
        }
        else if (me.cc && uaOk(me, true))
        {
            tgt = bot;
            what = "dispel self";
        }
        else if (pt && Hp(low) > 25.0f && uaOk(pd, false) && !pt->HasAura(A_HOF) &&
                 ((pd.root && rootOk) || (pd.snare && snareOk)))
        {
            tgt = pt;
            what = "dispel partner cc";
        }
        else if (uaOk(me, false) && !bot->HasAura(A_HOF) &&
                 ((me.root && rootOk) || (me.snare && snareOk && MeleeOn(c, bot, 8.0f))))
        {
            tgt = bot;
            what = "dispel self";
        }
        else if (gapOk && me.drain && uaOk(me, false))
        {
            tgt = bot;
            what = "dispel mana drain";
        }
        else if (gapOk)
        {
            // a healing reduction that stays off (the rogue is away or controlled) on someone who needs heals
            if (Hp(low) < 80.0f && ld.healCut && uaOk(ld, false))
                tgt = low;
            else if (pt && Hp(pt) < 80.0f && pd.healCut && uaOk(pd, false))
                tgt = pt;
            else if (Hp(bot) < 80.0f && me.healCut && uaOk(me, false))
                tgt = bot;
        }
        if (!tgt || !Cast(c, tgt, R_CLEANSE, what))
            return false;
        m.cleanseMs = c.now;
        return true;
    }

    // A 1v1 (duel / lone world fight) is won by damage, not by topping up. Real Holy paladins walk
    // into the enemy, Judge, Holy Shock, Exorcism, Hammer of Justice into damage, Hammer of Wrath, Avenging Wrath when
    // ahead, and heal themselves in short bursts below ~60%. Before: ladder 2 Holy pal 14% (0-16 vs 19 of 26 specs),
    // ~1 cast per 3 s and Flash of Light top-ups above 85% (vs Fire mage 315 s: 62 Flashes, 11 Exorcisms, 0
    // Judgements; vs Ret 284 s: 48 top-ups). Owns the whole tick (always returns true). Brain mirror, 32 duels per arm,
    // before -> after: Fire mage 0 -> 100%, Affliction 0 -> 53%, Arms 25 -> 53%, Disc 0 -> 50%, Unholy 31 -> 44%,
    // Ret 0 -> 16%, Shadow 0 -> 9-16%, Feral 0 -> 6%; vs the old Arms duel 44% / world 75% (brain before: world 44%,
    // old Holy paladin 12% / 0%). (Tried and dropped: a Cleanse of 2+ enemy DoTs - Shadow 3% vs 16%, Affli 44% vs 53%.)
    bool HPalSolo(Ctx& c, Player* e, Player* onMe)
    {
        Player* bot = c.bot;
        float hp = Hp(bot), eh = Hp(e), mana = ManaPct(bot), d = Dist(bot, e);
        bool forb = bot->HasAura(R_FORBEARANCE), bubbled = bot->HasAura(A_DIVINE_SHIELD);
        bool attacked = onMe || e->GetVictim() == bot;
        bool bursting = EnemyBursting(e);
        bool canHit = !DamageImmune(e) && !InBreakableCc(e);
        bool eStunned = HardCcLeft(e) > 1000;
        SetState(c, onMe ? St::SelfSurvive : St::Heal);

        // survival ------------------------------------------------------------------------------------
        if (hp < 22.0f && attacked && !forb && Cast(c, bot, R_BUBBLE, "divine shield"))
            return true;
        if (hp < 45.0f && attacked && !forb && !bubbled && Cast(c, bot, R_DIVPROT, "divine protection"))
            return true;
        if (hp < 15.0f && !forb && !bubbled && Cast(c, bot, R_LOH, "lay on hands self"))
            return true;
        RacialSustain(c, attacked);
        if (!Controlled(bot) && SelfDispelWorth(c, DM_MAGIC | DM_POISON | DM_DISEASE) && Cast(c, bot, R_CLEANSE, "dispel self"))
            return true;
        if (hp < 80.0f && HPalHealCut(bot) && Cast(c, bot, R_CLEANSE, "dispel healing reduction"))
            return true;
        // heal phase: below 60% (75% while it bursts), or full heals while the enemy cannot be hit
        float healT = bursting ? 75.0f : 60.0f;
        if (eh < 25.0f && hp > 35.0f && canHit)
            healT = 35.0f;  // the kill is close: keep hitting
        bool needHeal = hp < healT || (!canHit && hp < 90.0f) || (bubbled && hp < 95.0f);
        if (needHeal)
        {
            if (hp < 40.0f)
                Cast(c, bot, HL_DIVFAVOR, "divine favor", true);
            if (Cast(c, bot, HL_HOLYSHOCK, "holy shock self"))
                return true;
            if (bot->HasAura(HL_INFUSION) && InstantNow(c, R_FLASH) && Cast(c, bot, R_FLASH, "flash of light (infusion)"))
                return true;
            // a melee with a ready kick on us: stun it first, else bait the kick
            if (onMe && !CastSafe(c, 1700))
            {
                if (!Controlled(onMe) && BtPvp::DrAllows(onMe, Rank(c, R_HOJ)) && Cast(c, onMe, R_HOJ, "hammer of justice (heal window)"))
                    return true;
                if (HealerFakeCast(c, bot, R_FLASH))
                    return true;
            }
            uint32 ss = Rank(c, HL_SACREDSHIELD);
            if (ss && !bot->HasAura(ss) && Cast(c, bot, HL_SACREDSHIELD, "sacred shield self"))
                return true;
            if (hp < 45.0f && CastSafe(c, 2600) && Cast(c, bot, HL_HOLYLIGHT, "holy light self"))
                return true;
            if (CastSafe(c, 1700) && Cast(c, bot, R_FLASH, "flash of light self"))
                return true;
            // nothing castable (kick ready, HoJ down): fall through and hit
        }

        // upkeep -------------------------------------------------------------------------------------
        uint32 ss = Rank(c, HL_SACREDSHIELD);
        if (ss && !bot->HasAura(ss) && attacked && Cast(c, bot, HL_SACREDSHIELD, "sacred shield self"))
            return true;
        if (mana < 70.0f && hp > 70.0f && !bursting && Cast(c, bot, R_PLEA, "divine plea"))
            return true;

        if (!canHit)
            return true;

        // offense ------------------------------------------------------------------------------------
        // walk in: Judgement / Hammer of Justice are 10 yd, Holy Shock 20, auto attack in melee
        if (!Casting(bot) && !Controlled(bot))
        {
            MeleeOnTarget(c, e);
            if (!bot->IsWithinMeleeRange(e))
            {
                if (Slowed(bot) && d > 8.0f && !bot->HasAura(A_HOF) && Cast(c, bot, R_HOF, "hand of freedom (chase)"))
                    return true;
                Chase(c, e, "holy paladin offense");
            }
        }
        if (eh < 20.0f && Cast(c, e, R_WRATH, "hammer of wrath"))
            return true;
        // Hammer of Justice: stop a cast, or open a damage window when we are ahead
        Spell* ecs = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
        bool eCasting = (ecs && ecs->GetCastTimeRemaining() > 300) || e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
        if (!Controlled(e) && BtPvp::DrAllows(e, Rank(c, R_HOJ)) && (eCasting || (eh < 60.0f && hp > 50.0f)) &&
            Cast(c, e, R_HOJ, "hammer of justice (offense)"))
            return true;
        // Avenging Wrath (blocks Divine Shield for 30 s): only when we are well ahead or the enemy is stunned
        // (off the GCD, so the tick goes on)
        if (hp > 70.0f && d < 12.0f && (eStunned || eh < 50.0f) && !forb)
            Cast(c, bot, R_AVENGING, "avenging wrath", true);
        // mana war (ws3 vs Ret: 13 of 16 losses ended at 1-2% mana, the Ret at 70-98%): Judgement of Wisdom (our hits
        // give mana back) whenever we are not full, the expensive spells only with mana to spare
        if (mana < 90.0f && Cast(c, e, HL_JUDGE_WISDOM, "judgement of wisdom"))
            return true;
        if (Cast(c, e, R_LIGHT_J, "judgement"))
            return true;
        if (hp > 60.0f && (mana > 35.0f || eh < 25.0f) && Cast(c, e, HL_HOLYSHOCK, "holy shock (damage)"))
            return true;
        if ((mana > 25.0f || eh < 25.0f) && CastSafe(c, 1600) && (eStunned || d < 6.0f || !MovingNow(e)) &&
            Cast(c, e, R_EXORCISM, "exorcism"))
            return true;
        if (d < 7.0f && mana > 75.0f && Cast(c, bot, R_CONSECRATE, "consecration"))
            return true;
        return true;
    }

    bool HPalEmergency(Ctx& c, Player* low, Player* onMe, Player* partner)
    {
        Player* bot = c.bot;
        if (c.enemies.size() == 1 && c.allies.size() == 1 && c.hidden.empty())
            return HPalSolo(c, c.enemies[0], onMe);
        float hp = Hp(bot), lh = Hp(low);
        int onMeN = AttackersOf(c, bot);
        HPalMem& hm = HPalOf(c);
        uint32 const beaconBits = uint32(Pm(c, PRM_HPAL_BEACON));
        if (beaconBits)
        {
            HPalTrackAura(c, HL_BEACON, hm.beaconSeenMs, hm.beaconLeft, hm.beaconLockMs,
                          (beaconBits & 1u) ? Pm(c, PRM_HPAL_BEACON_LOCK_S) : 0.0f);
            HPalTrackAura(c, HL_SACREDSHIELD, hm.ssSeenMs, hm.ssLeft, hm.ssLockMs, (beaconBits & 4u) ? 10.0f : 0.0f);
        }
        bool forb = bot->HasAura(R_FORBEARANCE);
        bool bubbled = bot->HasAura(A_DIVINE_SHIELD);
        // our own survival
        if (hp < 22.0f && (onMe || onMeN) && !forb && Cast(c, bot, R_BUBBLE, "divine shield"))
            return true;
        if (hp < 50.0f && (onMe || onMeN) && !forb && !bubbled && Cast(c, bot, R_DIVPROT, "divine protection"))
            return true;
        if (low == bot && hp < 18.0f && !forb && !bubbled && Cast(c, bot, R_LOH, "lay on hands self"))
            return true;
        RacialSustain(c, onMe != nullptr);
        // self-peel: Hammer of Justice the melee on us
        if (onMe && hp < 80.0f && !Controlled(onMe) && !InBreakableCc(onMe) && BtPvp::DrAllows(onMe, Rank(c, R_HOJ)) &&
            Cast(c, onMe, R_HOJ, "hammer of justice (self-peel)"))
            return true;
        // snared / rooted while trained: Hand of Freedom
        if (onMe && Slowed(bot) && !bot->HasAura(A_HOF) && Cast(c, bot, R_HOF, "hand of freedom self"))
            return true;
        // hpal.cds bit 2: Righteous Fury kept up (Improved Righteous Fury 3/3: 6% less damage taken); a dispelled one
        // is re-bought after 30 s at the earliest
        if ((uint32(Pm(c, PRM_HPAL_CDS)) & 2u) && !bot->duel && !bot->HasAura(25780) && lh > 60.0f &&
            (!c.s->lastRfMs || c.now - c.s->lastRfMs > 30000) && Cast(c, bot, 25780, "righteous fury"))
        {
            c.s->lastRfMs = c.now;
            return true;
        }
        // healer.kick_trade bits 2 / 4 (arena R1c): a ready melee kick stands on us and a heal is needed - Aura Mastery
        // (6 s without interrupts / silences under Concentration Aura), else Divine Shield as the heal window for a
        // partner below healer.kick_shield_hp (the paladin's partner died with Divine Shield ready in 88 of 89 matches,
        // Aura Mastery in 89 of 89, replays 2026-11-20/21)
        if (uint32 kt = uint32(Pm(c, PRM_HEALER_KICK_TRADE)); (kt & 6u) && !bot->duel && lh < Pm(c, PRM_HEALER_KICK_TRADE_HP) && !bubbled &&
            !bot->HasAura(HL_AURAMASTERY) && InterruptThreat(c, 1500, true))
        {
            if ((kt & 2u) && bot->HasAura(HL_CONC_AURA) && Cast(c, bot, HL_AURAMASTERY, "aura mastery (heal window)", true))
                return true;
            if ((kt & 4u) && low != bot && lh < Pm(c, PRM_HEALER_KICK_SHIELD_HP) && !forb && !bot->HasAura(61987) &&
                Cast(c, bot, R_BUBBLE, "divine shield (heal window)"))
                return true;
        }
        // the partner under pressure
        if (partner && partner != bot)
        {
            float ph = Hp(partner);
            Player* onP = MeleeOn(c, partner, 6.0f);
            if (ph < 15.0f && !partner->HasAura(R_FORBEARANCE) && Cast(c, partner, R_LOH, "lay on hands partner"))
                return true;
            if (ph < 30.0f && onP && !partner->HasAura(R_FORBEARANCE) && !partner->HasAura(A_DIVINE_SHIELD) &&
                Cast(c, partner, R_HOP, "hand of protection partner"))
                return true;
            // hpal.cds (arena R1e; owner's guide "PvP Holy Paladin Rotation, Cooldowns & Abilities", WotLK 3.3.5): the
            // cooldowns of the standard 52/19 build that the brain never pressed. Replays 2026-11-20/21: Divine Sacrifice
            // ready at the partner's death in 89 of 89 matches, Avenging Wrath cast only in duels, Righteous Fury never.
            //   bit 1: Divine Sacrifice (30% of the partner's damage to us for 10 s, Divine Guardian) while the partner is
            //          attacked below 60%, or below 85% under an enemy burst cooldown, and we are above 50%
            //   bit 4: Avenging Wrath (+20% healing, 20 s) for a partner below 50% once Divine Shield is used up
            //          (Forbearance / on cooldown - the two lock each other for 30 s)
            if (uint32 cds = uint32(Pm(c, PRM_HPAL_CDS)); cds && !bot->duel)
            {
                bool pressed = false, burst = false;
                for (Player* e : c.enemies)
                {
                    if (Controlled(e) || IsHealerP(e) || (e->GetVictim() != partner && e->GetTarget() != partner->GetGUID()))
                        continue;
                    pressed = true;
                    if (EnemyBursting(e))
                        burst = true;
                }
                if ((cds & 1u) && pressed && (ph < 60.0f || (burst && ph < 85.0f)) && hp > 50.0f && !bubbled &&
                    Cast(c, bot, 64205, "divine sacrifice (partner pressed)", true))
                    return true;
                if ((cds & 4u) && pressed && ph < 50.0f && (forb || OnCd(bot, Rank(c, R_BUBBLE))) && !bot->HasAura(R_AVENGING))
                    Cast(c, bot, R_AVENGING, "avenging wrath (healing)", true);
            }
            // hpal.guard (Holy paladin R1): the saves by what is coming, not only by HP. In 796 of 819 lost 2v2 replays
            // (2026-11-18..20) the partner died first with the paladin at 49-98% HP; Hand of Sacrifice (0.6-0.9 per
            // match) waited for 45%, Hand of Protection (0.1-0.7) for 30%, the Hammer of Justice peel for 60%.
            //   bit 1: an enemy with a burst cooldown up is on the partner (below hpal.guard_hp): Hand of Sacrifice now
            //   bit 2: the partner is hard-CC'd below 50% with only physical attackers on it: Hand of Protection (it
            //          cannot attack anyway; its own defensives are locked)
            //   bit 4: Hammer of Justice on that burster when it is in reach
            if (uint32 const guard = uint32(Pm(c, PRM_HPAL_GUARD)))
            {
                Player* burster = nullptr;
                bool physOn = false, magicOn = false;
                for (Player* e : c.enemies)
                {
                    if (Controlled(e) || IsHealerP(e))
                        continue;
                    if (e->GetVictim() != partner &&
                        !(e->GetTarget() == partner->GetGUID() && Dist(e, partner) < (IsMeleeP(e) ? 8.0f : 40.0f)))
                        continue;
                    uint8 cls = e->getClass();
                    if (cls == CLASS_WARRIOR || cls == CLASS_ROGUE || cls == CLASS_HUNTER ||
                        (cls == CLASS_DRUID && IsMeleeP(e)))
                        physOn = true;
                    else
                        magicOn = true;
                    if (EnemyBursting(e))
                        burster = e;
                }
                float gh = Pm(c, PRM_HPAL_GUARD_HP);
                if ((guard & 2u) && ph < 50.0f && physOn && !magicOn && HardCcLeft(partner) >= 1500 &&
                    !partner->HasAura(R_FORBEARANCE) && !partner->HasAura(A_DIVINE_SHIELD) &&
                    Cast(c, partner, R_HOP, "hand of protection (partner cc'd)"))
                    return true;
                if ((guard & 1u) && burster && ph < gh && hp > 60.0f && !partner->HasAura(A_DIVINE_SHIELD) &&
                    Cast(c, partner, R_SACRIFICE, "hand of sacrifice (burst)"))
                    return true;
                if ((guard & 4u) && burster && ph < gh && !InBreakableCc(burster) && BtPvp::DrAllows(burster, Rank(c, R_HOJ)) &&
                    Cast(c, burster, R_HOJ, "hammer of justice (burst peel)"))
                    return true;
            }
            if (ph < 45.0f && AttackersOf(c, partner) >= 1 && hp > 60.0f && Cast(c, partner, R_SACRIFICE, "hand of sacrifice"))
                return true;
            if (onP && ph < 60.0f && !Controlled(onP) && BtPvp::DrAllows(onP, Rank(c, R_HOJ)) && Cast(c, onP, R_HOJ, "hammer of justice (peel)"))
                return true;
            if (Slowed(partner) && !partner->HasAura(A_HOF) && (MeleeOn(c, partner, 10.0f) || AttackersOf(c, partner)) &&
                Cast(c, partner, R_HOF, "hand of freedom partner"))
                return true;
        }
        // dispel priorities: partner CC, self CC
        uint32 const cleanseBits = uint32(Pm(c, PRM_HPAL_CLEANSE));
        if (cleanseBits ? HPalCleanse(c, low, partner, hm, cleanseBits, false)
                        : HealerDispel(c, R_CLEANSE, DM_MAGIC | DM_POISON | DM_DISEASE, low, partner))
            return true;
        // hpal.beacon: Beacon of Light / Sacred Shield are part of the healing (the Utility step is only reached with
        // everybody above 95%) - kept up between heals while nobody is about to die
        if (beaconBits && lh > 40.0f && HPalUpkeep(c, onMe, partner && partner != bot ? partner : nullptr, hm))
            return true;
        // hpal.mana (Holy paladin R1). Replays 2026-11-18..20: in 696 of 796 lost 2v2 matches where the partner died
        // first the paladin was below 15% mana at that moment (average 1-4% vs warrior / DK / Ret + Disc, itself at
        // 77-98% HP), out of mana for 20-64% of the match. Divine Plea 0.9-1.8 per match (it waited for the Utility
        // step = everybody above 95%), Divine Illumination 0.0 (no rule), 1-13 Flash of Light top-ups above 85%.
        //   bit 1: Divine Plea as soon as mana is below hpal.plea_mana while nobody is below hpal.plea_safe_hp and no
        //          enemy has a burst cooldown up (it halves our healing for 15 s)
        //   bit 2: Divine Illumination (mana costs halved for 15 s) when real healing starts; Holy Light under it
        //   bit 4: below hpal.topup_mana no Flash of Light top-up above 85% and no damage spells (HPalHeal, HPalDamage)
        uint32 const manaBits = uint32(Pm(c, PRM_HPAL_MANA));
        if (manaBits & 3u)
        {
            float mana = ManaPct(bot);
            if ((manaBits & 2u) && lh < 70.0f && mana < 85.0f)
                Cast(c, bot, HL_ILLUM, "divine illumination", true);
            if ((manaBits & 1u) && mana < Pm(c, PRM_HPAL_PLEA_MANA) && lh > Pm(c, PRM_HPAL_PLEA_SAFE_HP))
            {
                bool burst = false;
                for (Player* e : c.enemies)
                    if (!Controlled(e) && EnemyBursting(e))
                        burst = true;
                if (!burst && Cast(c, bot, R_PLEA, "divine plea (early)"))
                    return true;
            }
        }
        // Divine Favor + Holy Shock in an emergency
        if (lh < 35.0f)
        {
            Cast(c, bot, HL_DIVFAVOR, "divine favor", true);
            if (Cast(c, low, HL_HOLYSHOCK, "holy shock (emergency)"))
                return true;
        }
        if (lh < 75.0f && Cast(c, low, HL_HOLYSHOCK, "holy shock"))
            return true;
        // Infusion of Light: instant Flash of Light
        if (bot->HasAura(HL_INFUSION) && lh < 90.0f && InstantNow(c, R_FLASH) && Cast(c, low, R_FLASH, "flash of light (infusion)"))
            return true;
        return false;
    }

    bool HPalHeal(Ctx& c, Player* low, Player* onMe, Player* partner, bool wantStill)
    {
        Player* bot = c.bot;
        float lh = Hp(low);
        // hpal.mana bit 4: short of mana - heals only where they are needed; bit 2: Holy Light at half price
        uint32 const manaBits = uint32(Pm(c, PRM_HPAL_MANA));
        bool thrifty = (manaBits & 4u) && ManaPct(bot) < Pm(c, PRM_HPAL_TOPUP_MANA);
        if ((manaBits & 2u) && lh < 70.0f && bot->HasAura(HL_ILLUM) && CastSafe(c, 2600) &&
            Cast(c, low, HL_HOLYLIGHT, "holy light (illumination)"))
            return true;
        // hpal.cds bit 8 (arena R1e): Holy Light is the heal under pressure. K7 cell 2026-11-21 (hpal.* + kick_trade on,
        // 32 matches vs warrior + Disc, 1 win): before the partner's death (56 s) the paladin cast 11.5 Flash of Light,
        // 6.5 Holy Shock and 3.3 Holy Light on it - about every GCD used, 41% mana left, 100k healing against 146k
        // damage. Under Mortal Strike a Flash of Light is ~1.3k per 1.5 s; the mana is there for the big heal.
        if ((uint32(Pm(c, PRM_HPAL_CDS)) & 8u) && !bot->duel && lh < Pm(c, PRM_HPAL_HL_HP) && ManaPct(bot) > Pm(c, PRM_HPAL_HL_MANA) && CastSafe(c, 2600) &&
            Cast(c, low, HL_HOLYLIGHT, "holy light (pressure)"))
            return true;
        // healer.kick_trade: uninterruptible (Aura Mastery / Divine Shield) - Holy Light, also with a melee on us
        if ((bot->HasAura(HL_AURAMASTERY) || bot->HasAura(A_DIVINE_SHIELD)) && Pm(c, PRM_HEALER_KICK_TRADE) > 0.5f && lh < 70.0f &&
            Cast(c, low, HL_HOLYLIGHT, "holy light (heal window)"))
            return true;
        if (lh < 50.0f && wantStill && CastSafe(c, 2600) && !onMe && Cast(c, low, HL_HOLYLIGHT, "holy light"))
            return true;
        if (lh < 85.0f && CastSafe(c, 1700) && Cast(c, low, R_FLASH, "flash of light"))
            return true;
        if (HealerFakeCast(c, low, R_FLASH))
            return true;
        if (!thrifty && lh < 95.0f && wantStill && CastSafe(c, 1700) && Cast(c, low, R_FLASH, "flash of light top-up"))
            return true;
        // trained but healthy: hit back (auto attack, Judgement, Hammer of Wrath, Holy Shock, Exorcism when safe) -
        // a healer that only tops up under a melee idles to the timeout
        if (onMe && Hp(bot) >= 70.0f && lh >= 70.0f && !InBreakableCc(onMe) && !DamageImmune(onMe))
        {
            MeleeOnTarget(c, onMe);
            if (Cast(c, onMe, R_LIGHT_J, "judgement (trained)"))
                return true;
            if (Hp(onMe) < 20.0f && Cast(c, onMe, R_WRATH, "hammer of wrath (trained)"))
                return true;
            if (!thrifty && lh > 85.0f && Cast(c, onMe, HL_HOLYSHOCK, "holy shock (trained)"))
                return true;
            if (!thrifty && CastSafe(c, 1600) && Cast(c, onMe, R_EXORCISM, "exorcism (trained)"))
                return true;
        }
        if (onMe && Hp(bot) < (thrifty ? 85.0f : 95.0f) && CastSafe(c, 1700) &&
            Cast(c, bot, R_FLASH, "flash of light self (trained)"))
            return true;
        return false;
    }

    bool HPalUtility(Ctx& c, Player* low, Player* partner, Player* dt)
    {
        Player* bot = c.bot;
        float mana = 100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA));
        Player* pt = partner && partner != bot ? partner : bot;
        if (uint32(Pm(c, PRM_HPAL_BEACON)))
        {
            // hpal.beacon: strip lock, placement, Sacred Shield target (HPalUpkeep)
            if (HPalUpkeep(c, MeleeOn(c, bot, 7.0f), pt != bot ? pt : nullptr, HPalOf(c)))
                return true;
        }
        else
        {
            uint32 bl = Rank(c, HL_BEACON);
            if (bl && pt != bot && !pt->HasAura(bl, bot->GetGUID()) && Cast(c, pt, HL_BEACON, "beacon of light"))
                return true;
            uint32 ss = Rank(c, HL_SACREDSHIELD);
            if (ss && !pt->HasAura(ss, bot->GetGUID()) && Cast(c, pt, HL_SACREDSHIELD, "sacred shield"))
                return true;
        }
        // Divine Plea: mana while the team is fine
        if (mana < 65.0f && Hp(low) > 60.0f && Cast(c, bot, R_PLEA, "divine plea"))
            return true;
        // seal: Wisdom when mana is short, Light otherwise; Judgement of Light on the damage target in reach
        uint32 sw = Rank(c, HL_SEAL_WISDOM), sl = Rank(c, HL_SEAL_LIGHT);
        if (sw && !bot->HasAura(sw) && !(sl && bot->HasAura(sl)) && Cast(c, bot, HL_SEAL_WISDOM, "seal of wisdom"))
            return true;
        if (dt && !InBreakableCc(dt) && Dist(bot, dt) < 10.0f && Cast(c, dt, R_LIGHT_J, "judgement of light"))
            return true;
        // enemy buffs off are not ours (no purge); a lighter debuff on the low one
        if (uint32 const cleanseBits = uint32(Pm(c, PRM_HPAL_CLEANSE)))
        {
            if (Hp(low) > 50.0f && mana > 60.0f && HPalCleanse(c, low, partner, HPalOf(c), cleanseBits, true))
                return true;
        }
        else if (HarmfulDispellable(low, DM_MAGIC | DM_POISON | DM_DISEASE, false) && Hp(low) > 50.0f && mana > 60.0f &&
                 Cast(c, low, R_CLEANSE, "cleanse"))
            return true;
        return false;
    }

    bool HPalDamage(Ctx& c, Player* dt, float lh, bool wantStill)
    {
        Player* bot = c.bot;
        if (!dt || InBreakableCc(dt))
            return false;
        // hpal.mana bit 4: short of mana - Holy Shock / Exorcism only into a target that is about to die
        bool thrifty = (uint32(Pm(c, PRM_HPAL_MANA)) & 4u) && ManaPct(bot) < Pm(c, PRM_HPAL_TOPUP_MANA) &&
                       Hp(dt) >= 25.0f;
        if (!thrifty && lh > 85.0f && Cast(c, dt, HL_HOLYSHOCK, "holy shock (damage)"))
            return true;
        if (Dist(bot, dt) < 10.0f && Cast(c, dt, R_LIGHT_J, "judgement"))
            return true;
        if (Hp(dt) < 20.0f && Cast(c, dt, R_WRATH, "hammer of wrath"))
            return true;
        if (!thrifty && wantStill && lh > 80.0f && CastSafe(c, 1600) && Cast(c, dt, R_EXORCISM, "exorcism"))
            return true;
        return false;
    }

    HealerSpec const SPEC_PALADIN_HOLY = {&KIT_HOLY_PALADIN, 0, &HPalEmergency, &HPalHeal, &HPalUtility, &HPalDamage};
}  // namespace BrainImpl
